/* bc_host_amiga.c - AmigaOS 3.x host, where the rubber meets the Zorro
 * bus: bsdsocket.library (Roadshow, or any stack with the same API),
 * timer.device (E-clock), dos.library (ENV:, ENVARC:), exec memory, and the
 * public port the AHI driver finds the frame ring through. Built with vbcc,
 * the NDK 3.2 includes and the Roadshow netinclude. */
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <devices/timer.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/timer.h>
#include <proto/bsdsocket.h>
#include <clib/alib_protos.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <string.h>
#include <stdio.h>

#include "../bc_host.h"
#include "../../core/bc_rng.h"
#include "../../crypto/bc_hash.h"
#include "../../crypto/bc_crypto_ref.h"
#include "../../net/bc_mdns.h"
#include "../../ahi/bc_audio_port.h"
#include "bc_ppc.h"
#include "bc_zz9k.h"

#define QMAX (64 * 1024)                /* per-connection TCP send queue */
#define RXMAX 16384                     /* one receive buffer for every socket */

struct Library *SocketBase;
struct Device *TimerBase;

typedef struct tcpslot {
    LONG fd;
    bc_bool connecting, close_after_flush;
    bc_bool broken;             /* the queue overflowed: reported as lost at the next poll */
    uint8_t *q;
    size_t qlen;
} tcpslot;

struct bc_host {
    bc_io io;
    bc_env env;
    bc_sender *s;
    tcpslot tcp[BC_TCP_COUNT];
    LONG udp[BC_UDP_COUNT];
    LONG listen_fd;                 /* Google Cast: the receiver fetches the stream here */
    /* opened during this poll's callbacks: bsdsocket reuses fd numbers, so
     * the select result for the old socket must not be read for the new one */
    bc_bool tcp_fresh[BC_TCP_COUNT], udp_fresh[BC_UDP_COUNT];
    bc_kernels k;
    bc_rng rng;
    struct MsgPort *tport;
    struct timerequest *treq;
    ULONG efreq;
    uint64_t base_ticks, base_us;   /* the clock at the last whole second (env_now_us) */
    ULONG us_scale;                 /* microseconds per E-clock tick, 20.12 fixed point */
    bc_bool debug;                  /* ENV:BoingCast/Debug, read once */
    ULONG wait_mask, got_sigs;
    bc_audio_port *aport;
    bc_ring *mirror;
    bc_host_search *search;         /* a receiver search to wake up for */
    unsigned long udp_failed;
    uint8_t rx[RXMAX];
};

/* A sockaddr_in, BSD style with sin_len. No htonl()/htons() dance needed:
 * the 68k is big-endian, so host order is network order. */
static struct sockaddr_in sin_of(uint32_t addr, uint16_t port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_len = sizeof a;
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = addr;           /* big-endian host: network order already */
    a.sin_port = port;
    return a;
}

static void nonblock(LONG fd)
{
    LONG one = 1;
    IoctlSocket(fd, FIONBIO, (char *)&one);
}

/* ---- io seam ---- */

/* Close a channel on the spot and drop whatever was still queued. */
static void tcp_close_now(bc_host *h, bc_tcp ch)
{
    tcpslot *t = &h->tcp[ch];
    if (t->fd >= 0)
        CloseSocket(t->fd);
    t->fd = -1;
    t->connecting = t->close_after_flush = t->broken = BC_FALSE;
    t->qlen = 0;
}

/* Non-blocking connect with TCP_NODELAY; bc_host_poll() sees it finish.
 * Marked fresh so this poll's stale select bits leave it alone. */
static void io_tcp_connect(void *c, bc_tcp ch, uint32_t addr, uint16_t port)
{
    bc_host *h = (bc_host *)c;
    tcpslot *t = &h->tcp[ch];
    struct sockaddr_in a = sin_of(addr, port);
    LONG one = 1;
    tcp_close_now(h, ch);
    t->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (t->fd < 0) {
        if (h->s) bc_sender_on_tcp_failed(h->s, ch, "cannot create a socket");
        return;
    }
    setsockopt(t->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    nonblock(t->fd);
    if (connect(t->fd, (struct sockaddr *)&a, sizeof a) < 0 && Errno() != EINPROGRESS) {
        tcp_close_now(h, ch);
        if (h->s) bc_sender_on_tcp_failed(h->s, ch, "connection failed");
        return;
    }
    t->connecting = BC_TRUE;
    h->tcp_fresh[ch] = BC_TRUE;
}

/* Push the queue out as far as the stack takes it, then close if a
 * flushing close was asked for and the queue ran dry. */
static void flush_tcp(bc_host *h, bc_tcp ch)
{
    tcpslot *t = &h->tcp[ch];
    while (t->fd >= 0 && !t->connecting && t->qlen) {
        LONG n = send(t->fd, t->q, (LONG)t->qlen, 0);
        if (n <= 0)
            break;
        memmove(t->q, t->q + n, t->qlen - (size_t)n);
        t->qlen -= (size_t)n;
    }
    if (t->fd >= 0 && t->close_after_flush && t->qlen == 0)
        tcp_close_now(h, ch);
}

/* Append to the queue (silently dropped past QMAX, or when the queue
 * could not be allocated) and try to flush. */
static void io_tcp_send(void *c, bc_tcp ch, const uint8_t *d, size_t n)
{
    bc_host *h = (bc_host *)c;
    tcpslot *t = &h->tcp[ch];
    if (t->fd < 0 || !t->q || t->broken)
        return;
    if (t->qlen + n > QMAX) {           /* a stream with a hole is worse than none */
        t->broken = BC_TRUE;
        return;
    }
    memcpy(t->q + t->qlen, d, n);
    t->qlen += n;
    flush_tcp(h, ch);
}

static void io_tcp_close(void *c, bc_tcp ch, bc_bool flush)
{
    bc_host *h = (bc_host *)c;
    if (h->tcp[ch].fd < 0)
        return;
    if (flush && h->tcp[ch].qlen) {
        h->tcp[ch].close_after_flush = BC_TRUE;
        flush_tcp(h, ch);
    } else {
        tcp_close_now(h, ch);
    }
}

/* Listening socket on a free port (Google Cast fetches the stream from
 * us); returns the port, 0 on failure. */
static uint16_t io_tcp_listen(void *c)
{
    bc_host *h = (bc_host *)c;
    struct sockaddr_in a = sin_of(INADDR_ANY, 0);
    socklen_t al = sizeof a;
    if (h->listen_fd >= 0) CloseSocket(h->listen_fd);
    h->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (h->listen_fd < 0) return 0;
    if (bind(h->listen_fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(h->listen_fd, 4) < 0 ||
        getsockname(h->listen_fd, (struct sockaddr *)&a, &al) < 0) {
        CloseSocket(h->listen_fd);
        h->listen_fd = -1;
        return 0;
    }
    nonblock(h->listen_fd);
    return a.sin_port;
}

static void io_tcp_unlisten(void *c)
{
    bc_host *h = (bc_host *)c;
    if (h->listen_fd >= 0) CloseSocket(h->listen_fd);
    h->listen_fd = -1;
}

static size_t io_tcp_queued(void *c, bc_tcp ch) { return ((bc_host *)c)->tcp[ch].qlen; }

/* Fresh UDP socket on any free port; returns the port, 0 on failure. */
static uint16_t io_udp_bind(void *c, bc_udp s)
{
    bc_host *h = (bc_host *)c;
    struct sockaddr_in a = sin_of(INADDR_ANY, 0);
    socklen_t al = sizeof a;
    if (h->udp[s] >= 0)
        CloseSocket(h->udp[s]);
    h->udp[s] = socket(AF_INET, SOCK_DGRAM, 0);
    h->udp_fresh[s] = BC_TRUE;
    if (h->udp[s] < 0)
        return 0;
    if (bind(h->udp[s], (struct sockaddr *)&a, sizeof a) < 0 ||
        getsockname(h->udp[s], (struct sockaddr *)&a, &al) < 0) {
        CloseSocket(h->udp[s]);
        h->udp[s] = -1;
        return 0;
    }
    nonblock(h->udp[s]);
    return a.sin_port;
}

/* A slow link (a plipbox) fills the stack's send queue: the non-blocking
 * sendto() then fails with EWOULDBLOCK or ENOBUFS and the packet would vanish.
 * Audio packets get one more try after the socket turns writable (at most
 * 5 ms, well inside the AirPlay buffer); what still fails is counted. One
 * second chance, no more: the beam waits for no one. */
static void io_udp_send(void *c, bc_udp s, const bc_endpoint *to, const uint8_t *d, size_t n)
{
    bc_host *h = (bc_host *)c;
    struct sockaddr_in a = sin_of(to->addr, to->port);
    LONG fd = h->udp[s], e;
    if (fd < 0) return;
    if (sendto(fd, (APTR)d, (LONG)n, 0, (struct sockaddr *)&a, sizeof a) >= 0) return;
    e = Errno();
    if (s == BC_UDP_AUDIO && (e == EWOULDBLOCK || e == ENOBUFS)) {
        fd_set wf;
        struct timeval tv;
        FD_ZERO(&wf);
        FD_SET(fd, &wf);
        tv.tv_secs = 0;
        tv.tv_micro = 5000;
        if (WaitSelect(fd + 1, NULL, &wf, NULL, (struct __timeval *)&tv, NULL) > 0 &&
            sendto(fd, (APTR)d, (LONG)n, 0, (struct sockaddr *)&a, sizeof a) >= 0)
            return;
    }
    h->udp_failed++;
}

unsigned long bc_host_udp_failed(const bc_host *h) { return h->udp_failed; }

static void io_udp_close(void *c, bc_udp s)
{
    bc_host *h = (bc_host *)c;
    if (h->udp[s] >= 0)
        CloseSocket(h->udp[s]);
    h->udp[s] = -1;
}

/* ---- env seam ---- */

/* Microseconds from the E-clock, the timer.device's free-running counter. */
static uint64_t env_now_us(void *c)
{
    bc_host *h = (bc_host *)c;
    struct EClockVal ev;
    uint64_t ticks;
    ReadEClock(&ev);
    ticks = ((uint64_t)ev.ev_hi << 32) | ev.ev_lo;
    /* 64-bit divisions are slow on a 68020 and trap on a 68060, and this
     * runs several times per poll: count whole seconds by subtraction and
     * scale the rest with one 32-bit multiply. The fraction is up to 0.02 %
     * short within a second and exact at each second. Cheap tricks, honest
     * time. */
    if (h->us_scale) {
        uint64_t d = ticks - h->base_ticks;
        int n = 0;
        while (d >= h->efreq && n < 64) { d -= h->efreq; h->base_ticks += h->efreq; h->base_us += 1000000UL; n++; }
        if (d < h->efreq)
            return h->base_us + (((ULONG)d * h->us_scale) >> 12);
    }
    h->base_us = ticks / h->efreq * 1000000UL;      /* first call, or a long gap */
    h->base_ticks = ticks - ticks % h->efreq;
    return h->base_us + (ticks % h->efreq) * 1000000UL / h->efreq;
}

static uint64_t env_ntp_now(void *c)
{
    struct timeval tv;
    (void)c;
    GetSysTime(&tv);
    /* AmigaOS counts from 1978-01-01 (local time); NTP from 1900. The
     * receiver only compares our sync and timing values with each other. */
    return (((uint64_t)tv.tv_secs + 2461449600UL) << 32) |
           (((uint64_t)tv.tv_micro << 32) / 1000000UL);
}

/* RNG output with the E-clock stirred in first. */
static void env_random(void *c, uint8_t *out, size_t len)
{
    bc_host *h = (bc_host *)c;
    struct EClockVal ev;
    ReadEClock(&ev);                     /* a little timing jitter each time */
    bc_rng_mix(&h->rng, (const uint8_t *)&ev, sizeof ev);
    bc_rng_bytes(&h->rng, out, len);
}

/* Info and worse to the Shell; debug lines only with ENV:BoingCast/Debug. */
static void env_log(void *c, bc_log_level lv, const char *text)
{
    bc_host *h = (bc_host *)c;
    if (!Output()) return;              /* started from the Workbench: nowhere to print */
    if (lv <= BC_LOG_INFO || h->debug) {
        if (lv == BC_LOG_ERROR) PutStr("error: ");
        else if (lv == BC_LOG_WARN) PutStr("warning: ");
        PutStr(text);
        PutStr("\n");
    }
}

/* ENV:BoingCast/name first, ENVARC:BoingCast/name when ENV: has none. */
static long env_store_get(void *c, const char *name, uint8_t *buf, size_t cap)
{
    char p[128];
    BPTR f;
    LONG n;
    (void)c;
    sprintf(p, "ENV:BoingCast/%s", name);
    f = Open(p, MODE_OLDFILE);
    if (!f) {
        sprintf(p, "ENVARC:BoingCast/%s", name);
        f = Open(p, MODE_OLDFILE);
    }
    if (!f) {                           /* only a name.new left by a 1.0 test build */
        sprintf(p, "ENVARC:BoingCast/%s.new", name);
        f = Open(p, MODE_OLDFILE);
    }
    if (!f)
        return -1;
    n = Read(f, buf, (LONG)cap);
    Close(f);
    return n < 0 ? -1 : (long)n;
}

/* Write dir/name in place, creating dir when it is not there yet. (A
 * write to name.new and a rename over name was tried for 1.0: on an AmiKit
 * A1200 the old file then stayed in force for reasons not found, so back to
 * the plain way; a name.new left over from that build is removed.) */
static int put_file(const char *dir, const char *name, const uint8_t *d, size_t n)
{
    char p[128], q[132];
    BPTR f, l;
    l = Lock(dir, ACCESS_READ);
    if (l) UnLock(l);
    else if ((l = CreateDir(dir)) != 0) UnLock(l);
    sprintf(p, "%s/%s", dir, name);
    f = Open(p, MODE_NEWFILE);
    if (!f)
        return -1;
    if (Write(f, (APTR)d, (LONG)n) != (LONG)n) { Close(f); return -1; }
    Close(f);
    sprintf(q, "%s/%s.new", dir, name);
    DeleteFile(q);
    return 0;
}

/* Both ENV: (for now) and ENVARC: (for after the next reboot); the
 * ENVARC: write decides the result. */
static int env_store_put(void *c, const char *name, const uint8_t *d, size_t n)
{
    (void)c;
    put_file("ENV:BoingCast", name, d, n);
    return put_file("ENVARC:BoingCast", name, d, n);
}

static void *env_alloc(void *c, size_t n) { (void)c; return AllocVec((ULONG)n, MEMF_ANY | MEMF_CLEAR); }
static void env_free(void *c, void *p) { (void)c; if (p) FreeVec(p); }

/* ---- host ---- */

/* No /dev/urandom on a 68k box, so we scrape what there is into a pool and
 * hash it: the last run's stored seed, the date, where this task and its
 * stack live, how much memory is free, how often exec has switched tasks,
 * and the E-clock read across task switches. */
void bc_host_entropy(bc_host *h, uint8_t *out, size_t len)
{
    struct { uint8_t seed[32]; struct DateStamp ds; APTR task, sp; ULONG chip, fast, idle, disp;
             struct EClockVal ev[24]; ULONG round; } pool;
    uint8_t d[64];
    size_t i, k;
    memset(&pool, 0, sizeof pool);
    env_store_get(h, "seed", pool.seed, sizeof pool.seed);   /* last run's seed, if any */
    DateStamp(&pool.ds);
    pool.task = FindTask(NULL);
    pool.sp = &pool;
    pool.chip = AvailMem(MEMF_CHIP);
    pool.fast = AvailMem(MEMF_FAST);
    for (i = 0; i < len; i += sizeof d) {
        for (k = 0; k < 24; k++) {
            ReadEClock(&pool.ev[k]);
            if (k % 8 == 7) Delay(1);       /* other tasks run: their timing is not ours to know */
        }
        pool.idle = SysBase->IdleCount;
        pool.disp = SysBase->DispCount;
        pool.round++;
        bc_sha512((const uint8_t *)&pool, sizeof pool, d);
        memcpy(out + i, d, len - i < sizeof d ? len - i : sizeof d);
        memcpy(pool.seed, d + 32, 32);      /* the next round builds on this one */
    }
    bc_wipe(&pool, sizeof pool);
    bc_wipe(d, sizeof d);
}

/* Boot sequence: TCP queues, bsdsocket.library V4+, timer.device on the
 * E-clock unit, the Debug switch, crypto kernels and their self-tests, the
 * optional PowerPC, then a ZZ9000 for what the PowerPC left, then seed the
 * RNG and store the next run's seed. */
bc_host *bc_host_open(char *err, size_t errcap)
{
    bc_host *h = (bc_host *)AllocVec(sizeof *h, MEMF_ANY | MEMF_CLEAR);
    uint8_t seed[48];
    struct EClockVal ev;
    int i;
    if (!h) {
        strncpy(err, "out of memory", errcap);
        return NULL;
    }
    for (i = 0; i < BC_TCP_COUNT; i++) {
        h->tcp[i].fd = -1;
        h->tcp[i].q = (uint8_t *)AllocVec(QMAX, MEMF_ANY);
    }
    for (i = 0; i < BC_UDP_COUNT; i++)
        h->udp[i] = -1;
    h->listen_fd = -1;
    SocketBase = OpenLibrary("bsdsocket.library", 4);
    if (!SocketBase) {
        strncpy(err, "no TCP/IP stack running (bsdsocket.library)", errcap);
        bc_host_close(h);
        return NULL;
    }
    h->tport = CreateMsgPort();
    h->treq = h->tport ? (struct timerequest *)CreateIORequest(h->tport, sizeof(struct timerequest)) : NULL;
    if (!h->treq || OpenDevice(TIMERNAME, UNIT_ECLOCK, (struct IORequest *)h->treq, 0)) {
        strncpy(err, "cannot open timer.device", errcap);
        bc_host_close(h);
        return NULL;
    }
    TimerBase = (struct Device *)h->treq->tr_node.io_Device;
    h->efreq = ReadEClock(&ev);
    /* (1000000 << 12) / efreq; only when tick * scale fits 32 bits */
    h->us_scale = h->efreq && h->efreq <= 1000000UL ? 4096000000UL / h->efreq : 0;
    {
        char v[4];
        h->debug = GetVar((STRPTR)"BoingCast/Debug", (STRPTR)v, sizeof v, GVF_GLOBAL_ONLY) >= 0;
    }
    bc_dispatch_set_clock(env_now_us, h);
    if (bc_kernels_select(&h->k, BC_T_COUNT) || bc_hash_selftest()) {
        strncpy(err, "crypto self-test failed", errcap);
        bc_host_close(h);
        return NULL;
    }
    if (bc_ppc_attach(&h->k, env_now_us, h))
        env_log(h, BC_LOG_INFO, bc_ppc_name());
    if (*bc_ppc_note())
        env_log(h, BC_LOG_DEBUG, bc_ppc_note());
    if (bc_zz9k_attach(&h->k, env_now_us, h))
        env_log(h, BC_LOG_INFO, bc_zz9k_name());
    if (*bc_zz9k_note())
        env_log(h, BC_LOG_DEBUG, bc_zz9k_note());
    bc_host_entropy(h, seed, sizeof seed);
    bc_rng_seed(&h->rng, &h->k, seed, sizeof seed);
    bc_rng_bytes(&h->rng, seed, 32);         /* the next run's seed */
    env_store_put(h, "seed", seed, 32);

    h->io.ctx = h;
    h->io.tcp_connect = io_tcp_connect;
    h->io.tcp_send = io_tcp_send;
    h->io.tcp_close = io_tcp_close;
    h->io.udp_bind = io_udp_bind;
    h->io.udp_send = io_udp_send;
    h->io.udp_close = io_udp_close;
    h->io.tcp_listen = io_tcp_listen;
    h->io.tcp_unlisten = io_tcp_unlisten;
    h->io.tcp_queued = io_tcp_queued;
    h->env.ctx = h;
    h->env.now_us = env_now_us;
    h->env.ntp_now = env_ntp_now;
    h->env.random = env_random;
    h->env.log = env_log;
    h->env.store_get = env_store_get;
    h->env.store_put = env_store_put;
    h->env.alloc = env_alloc;
    h->env.free = env_free;
    return h;
}

/* Tear down in reverse: ring port, ZZ9000, PowerPC, sockets and the library,
 * queues, timer.device, port and request. Safe on a half-opened host. */
void bc_host_close(bc_host *h)
{
    int i;
    if (!h)
        return;
    bc_host_publish_ring(h, NULL);
    bc_zz9k_detach(&h->k);
    bc_ppc_detach(&h->k);
    if (SocketBase) {
        if (h->search) bc_host_search_stop(h, h->search);
        for (i = 0; i < BC_TCP_COUNT; i++)
            tcp_close_now(h, (bc_tcp)i);
        for (i = 0; i < BC_UDP_COUNT; i++)
            io_udp_close(h, (bc_udp)i);
        io_tcp_unlisten(h);
        CloseLibrary(SocketBase);
        SocketBase = NULL;
    }
    for (i = 0; i < BC_TCP_COUNT; i++)
        if (h->tcp[i].q) FreeVec(h->tcp[i].q);
    if (TimerBase) {
        CloseDevice((struct IORequest *)h->treq);
        TimerBase = NULL;
    }
    if (h->treq) DeleteIORequest((struct IORequest *)h->treq);
    if (h->tport) DeleteMsgPort(h->tport);
    FreeVec(h);
}

const bc_io *bc_host_io(bc_host *h) { return &h->io; }
const bc_env *bc_host_env(bc_host *h) { return &h->env; }
const bc_kernels *bc_host_kernels(bc_host *h) { return &h->k; }
void bc_host_attach(bc_host *h, bc_sender *s) { h->s = s; }
void bc_host_set_wait_signals(bc_host *h, uint32_t mask) { h->wait_mask = mask; }
uint32_t bc_host_signals(bc_host *h) { uint32_t m = h->got_sigs; h->got_sigs = 0; return m; }

void bc_host_publish_mirror(bc_host *h, bc_ring *ring)
{
    h->mirror = ring;
    if (h->aport) {                       /* switch under the writers' lock */
        ObtainSemaphore(&h->aport->lock);
        h->aport->mirror = ring;
        ReleaseSemaphore(&h->aport->lock);
    }
}

/* While BoingCast writes the ring itself (a file plays), the driver must
 * not: the ring has one writer. Taken under the writers' lock. */
void bc_host_hold_ring(bc_host *h, bc_bool hold)
{
    if (!h->aport) return;
    ObtainSemaphore(&h->aport->lock);
    h->aport->hold = hold ? 1 : 0;
    ReleaseSemaphore(&h->aport->lock);
}

/* Hang the ring out as a public port named BC_AUDIO_PORT_NAME so the AHI
 * driver can find it (no message traffic: PA_IGNORE). Any previous port is
 * withdrawn first. If someone else already owns that name, we back off. */
void bc_host_publish_ring(bc_host *h, bc_ring *ring)
{
    if (h->aport) {                  /* withdraw: no new writer can find it */
        Forbid();
        RemPort(&h->aport->port);
        Permit();
        ObtainSemaphore(&h->aport->lock);   /* wait for a writer in progress */
        ReleaseSemaphore(&h->aport->lock);
        FreeVec(h->aport);
        h->aport = NULL;
    }
    if (!ring)
        return;
    h->aport = (bc_audio_port *)AllocVec(sizeof *h->aport, MEMF_PUBLIC | MEMF_CLEAR);
    if (!h->aport)
        return;
    h->aport->port.mp_Node.ln_Type = NT_MSGPORT;
    h->aport->port.mp_Node.ln_Name = (char *)BC_AUDIO_PORT_NAME;
    h->aport->port.mp_Flags = PA_IGNORE;
    NewList(&h->aport->port.mp_MsgList);
    InitSemaphore(&h->aport->lock);
    h->aport->magic = BC_AUDIO_PORT_MAGIC;
    h->aport->ring = ring;
    h->aport->mirror = h->mirror;
    h->aport->rate = 44100;
    Forbid();
    if (!FindPort((STRPTR)BC_AUDIO_PORT_NAME))
        AddPort(&h->aport->port);
    else {
        Permit();
        FreeVec(h->aport);
        h->aport = NULL;
        return;
    }
    Permit();
}

static bc_endpoint ep_of(const struct sockaddr_in *a)
{
    bc_endpoint e;
    e.addr = a->sin_addr.s_addr;
    e.port = a->sin_port;
    return e;
}

/* Wait for signals, timeout_us at the most; the signals that came. The
 * unit is UNIT_ECLOCK, so the time is in E-clock ticks. */
static ULONG wait_signals(bc_host *h, ULONG sigs, long timeout_us)
{
    ULONG port = 1UL << h->tport->mp_SigBit, got;
    h->treq->tr_node.io_Command = TR_ADDREQUEST;
    h->treq->tr_time.tv_secs = 0;
    h->treq->tr_time.tv_micro = ((ULONG)timeout_us / 1000) * (h->efreq / 1000) + 1;
    SendIO((struct IORequest *)h->treq);
    got = Wait(sigs | port);
    if (!CheckIO((struct IORequest *)h->treq)) AbortIO((struct IORequest *)h->treq);
    WaitIO((struct IORequest *)h->treq);
    SetSignal(0, port);
    return got & sigs;
}

/* The main event: one WaitSelect() over every socket plus Ctrl-C and the
 * owner's signals (100 ms when there is no deadline), then hand the sender
 * new connections, finished connects, data, hangups and datagrams. Sockets
 * opened during this round's callbacks sit it out (see tcp_fresh). */
int bc_host_poll(bc_host *h, long timeout_us)
{
    fd_set rf, wf;
    struct timeval tv;
    ULONG sigs = SIGBREAKF_CTRL_C | h->wait_mask;
    LONG maxfd = -1, r;
    int i;

    FD_ZERO(&rf);
    FD_ZERO(&wf);
    for (i = 0; i < BC_TCP_COUNT; i++)     /* a queue that overflowed: the connection is lost */
        if (h->tcp[i].fd >= 0 && h->tcp[i].broken) {
            tcp_close_now(h, (bc_tcp)i);
            if (h->s) bc_sender_on_tcp_closed(h->s, (bc_tcp)i, "send queue full");
            return 0;
        }
    for (i = 0; i < BC_TCP_COUNT; i++) h->tcp_fresh[i] = BC_FALSE;
    for (i = 0; i < BC_UDP_COUNT; i++) h->udp_fresh[i] = BC_FALSE;
    for (i = 0; i < BC_TCP_COUNT; i++) {
        tcpslot *t = &h->tcp[i];
        if (t->fd < 0) continue;
        FD_SET(t->fd, &rf);
        if (t->connecting || t->qlen) FD_SET(t->fd, &wf);
        if (t->fd > maxfd) maxfd = t->fd;
    }
    for (i = 0; i < BC_UDP_COUNT; i++) {
        if (h->udp[i] < 0) continue;
        FD_SET(h->udp[i], &rf);
        if (h->udp[i] > maxfd) maxfd = h->udp[i];
    }
    if (h->listen_fd >= 0) {
        FD_SET(h->listen_fd, &rf);
        if (h->listen_fd > maxfd) maxfd = h->listen_fd;
    }
    if (h->search) {                    /* only to wake up: bc_host_search_step reads it */
        FD_SET((LONG)h->search->fd, &rf);
        if ((LONG)h->search->fd > maxfd) maxfd = (LONG)h->search->fd;
    }
    if (timeout_us < 0) timeout_us = 100000;
    if (maxfd < 0 && timeout_us < 1000) timeout_us = 1000;   /* our own timer: no spinning on tiny waits */
    tv.tv_secs = (ULONG)(timeout_us / 1000000);
    tv.tv_micro = (ULONG)(timeout_us % 1000000);
    if (maxfd < 0) {
        /* nothing open: our own timer, as WaitSelect without a socket does
         * not come back in WinUAE's bsdsocket emulation */
        sigs = wait_signals(h, sigs, timeout_us);
        r = 0;
    } else {
        r = WaitSelect(maxfd + 1, &rf, &wf, NULL, (struct __timeval *)&tv, &sigs);
    }
    h->got_sigs |= sigs & h->wait_mask;
    if (sigs & SIGBREAKF_CTRL_C)
        return 1;
    if (r <= 0)
        return 0;
    if (h->listen_fd >= 0 && FD_ISSET(h->listen_fd, &rf)) {    /* a receiver connects to us */
        struct sockaddr_in pa, la;
        socklen_t pl = sizeof pa, ll = sizeof la;
        LONG fd = accept(h->listen_fd, (struct sockaddr *)&pa, &pl);
        int k;
        if (fd >= 0) {
            for (k = BC_TCP_HTTP0; k <= BC_TCP_HTTP2 && h->tcp[k].fd >= 0; k++) ;
            if (k > BC_TCP_HTTP2 || !h->tcp[k].q) {
                CloseSocket(fd);
            } else {
                nonblock(fd);
                h->tcp[k].fd = fd;
                h->tcp[k].connecting = h->tcp[k].close_after_flush = BC_FALSE;
                h->tcp[k].qlen = 0;
                h->tcp_fresh[k] = BC_TRUE;
                getsockname(fd, (struct sockaddr *)&la, &ll);
                {
                    bc_endpoint l = ep_of(&la), pe = ep_of(&pa);
                    if (h->s) bc_sender_on_tcp_connected(h->s, (bc_tcp)k, &l, &pe);
                }
            }
        }
    }
    for (i = 0; i < BC_TCP_COUNT; i++) {
        bc_tcp ch = (bc_tcp)i;
        tcpslot *t = &h->tcp[i];
        LONG fd = t->fd;
        if (fd < 0 || h->tcp_fresh[i]) continue;
        if (t->connecting && FD_ISSET(fd, &wf)) {
            LONG e = 0;
            socklen_t el = sizeof e;
            struct sockaddr_in la, pa;
            socklen_t ll = sizeof la, pl = sizeof pa;
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el);
            t->connecting = BC_FALSE;
            if (e) {
                tcp_close_now(h, ch);
                if (h->s) bc_sender_on_tcp_failed(h->s, ch, "connection refused");
                continue;
            }
            getsockname(fd, (struct sockaddr *)&la, &ll);
            getpeername(fd, (struct sockaddr *)&pa, &pl);
            {
                bc_endpoint l = ep_of(&la), pe = ep_of(&pa);
                if (h->s) bc_sender_on_tcp_connected(h->s, ch, &l, &pe);
            }
            flush_tcp(h, ch);
            continue;
        }
        if (FD_ISSET(fd, &wf))
            flush_tcp(h, ch);
        if (t->fd >= 0 && FD_ISSET(fd, &rf)) {
            LONG got = recv(fd, h->rx, RXMAX, 0);
            if (got > 0) {
                if (h->s) bc_sender_on_tcp_data(h->s, ch, h->rx, (size_t)got);
            } else if (got == 0 || Errno() != EWOULDBLOCK) {
                tcp_close_now(h, ch);
                if (h->s) bc_sender_on_tcp_closed(h->s, ch, got == 0 ? NULL : "connection lost");
            }
        }
    }
    for (i = 0; i < BC_UDP_COUNT; i++) {
        bc_udp us = (bc_udp)i;
        if (h->udp[i] < 0 || h->udp_fresh[i] || !FD_ISSET(h->udp[i], &rf)) continue;
        for (;;) {
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            LONG got;
            if (h->udp[us] < 0) break;
            got = recvfrom(h->udp[us], h->rx, RXMAX, 0, (struct sockaddr *)&from, &fl);
            if (got <= 0) break;
            {
                bc_endpoint f = ep_of(&from);
                if (h->s) bc_sender_on_udp(h->s, us, h->rx, (size_t)got, &f);
            }
        }
    }
    return (SetSignal(0, 0) & SIGBREAKF_CTRL_C) ? 1 : 0;
}

/* inet_addr() for a dotted quad, else the stack's resolver; IPv4 only.
 * The resolver blocks the main task (seconds when no name server answers),
 * so it is not asked for what it cannot know: names with a space (receiver
 * names as AirPlay shows them), names in .local (multicast DNS, not the
 * stack's business), and a name it could not resolve in the last five
 * minutes. */
#define NEG_SLOTS 4
static struct { char name[48]; uint64_t at; } neg[NEG_SLOTS];
static int neg_next;

static int name_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a, y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y) return 0;
    }
    return *a == *b;
}

int bc_host_resolve(bc_host *h, const char *name, uint32_t *addr)
{
    struct hostent *he;
    LONG a = inet_addr((STRPTR)name);
    size_t l = strlen(name);
    uint64_t now;
    int i;
    if (a != -1) {
        *addr = (uint32_t)a;
        return 0;
    }
    if (!l || strchr(name, ' ') || (l > 6 && name_eq(name + l - 6, ".local")))
        return -1;
    now = h->env.now_us(h->env.ctx);
    for (i = 0; i < NEG_SLOTS; i++)
        if (neg[i].at && now - neg[i].at < 300000000UL && name_eq(neg[i].name, name))
            return -1;
    he = gethostbyname((STRPTR)name);
    if (!he || he->h_length != 4) {
        strncpy(neg[neg_next].name, name, sizeof neg[0].name - 1);
        neg[neg_next].name[sizeof neg[0].name - 1] = 0;
        neg[neg_next].at = now;
        neg_next = (neg_next + 1) % NEG_SLOTS;
        return -1;
    }
    memcpy(addr, he->h_addr_list[0], 4);
    return 0;
}

void bc_host_print(bc_host *h, const char *text)
{
    (void)h;
    PutStr((STRPTR)text);
    Flush(Output());
}

int bc_host_read_line(bc_host *h, const char *prompt, char *buf, size_t cap)
{
    size_t n;
    bc_host_print(h, prompt);
    if (!FGets(Input(), buf, (ULONG)cap))
        return -1;
    n = strlen(buf);
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = 0;
    return (int)n;
}

/* ---- mDNS sockets: the plumbing bc_mdns_browse.inc expects ---- */

#define SOCK LONG
#define BAD_SOCK (-1)
static LONG sock_udp(void) { return socket(AF_INET, SOCK_DGRAM, 0); }
static void sock_close(LONG fd) { CloseSocket(fd); }
static void sock_reuse(LONG fd)
{
    LONG one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
}
static int sock_bind(LONG fd, uint16_t port)
{
    struct sockaddr_in a = sin_of(INADDR_ANY, port);
    return bind(fd, (struct sockaddr *)&a, sizeof a) < 0 ? -1 : 0;
}
static int sock_join(LONG fd)
{
    struct ip_mreq m;
    UBYTE ttl = 255;
    m.imr_multiaddr.s_addr = 0xE00000FBUL;
    m.imr_interface.s_addr = INADDR_ANY;
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    return setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) < 0 ? -1 : 0;
}
static void sock_sendto(LONG fd, uint32_t addr, uint16_t port, const uint8_t *d, size_t n)
{
    struct sockaddr_in a = sin_of(addr, port);
    sendto(fd, (APTR)d, (LONG)n, 0, (struct sockaddr *)&a, sizeof a);
}
static long sock_recv(LONG fd, uint8_t *buf, size_t cap, long timeout_ms)
{
    fd_set rf;
    struct timeval tv;
    ULONG sigs = 0;
    if (timeout_ms <= 0) return recv(fd, buf, (LONG)cap, 0);
    FD_ZERO(&rf);
    FD_SET(fd, &rf);
    tv.tv_secs = (ULONG)(timeout_ms / 1000);
    tv.tv_micro = (ULONG)((timeout_ms % 1000) * 1000);
    if (WaitSelect(fd + 1, &rf, NULL, NULL, (struct __timeval *)&tv, &sigs) <= 0) return -1;
    return recv(fd, buf, (LONG)cap, 0);
}
static uint32_t now_ms(bc_host *h) { return (uint32_t)(env_now_us(h) / 1000); }

#include "../bc_mdns_browse.inc"
