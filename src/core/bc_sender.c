/* bc_sender.c - AirPlay sender state machine (see bc_sender.h).
 *
 * The main part of the production: an Amiga talking HomeKit to a HomePod.
 * Port of airplay2-sender-cpp's RaopSender (which follows pyatv for the
 * RAOP/RTSP model and the HAP pairing sequence). Covered: AirPlay 2 with
 * on-screen PIN pairing, pair-verify with stored credentials and transient
 * pairing (with the 470/403 fallbacks), the encrypted control and event
 * channels, session and stream SETUP, RECORD in the owntone order, the
 * ALAC realtime stream, sync/timing/retransmit packets, volume, feedback
 * keep-alive, now-playing metadata; AirPlay 1 with and without an RTSP
 * digest password. Not yet: MFi auth-setup (AirPort Express 2).
 *
 * Everything is driven from the outside: bytes and timer ticks come in,
 * requests and packets go out, and not a single blocking call in between.
 */
#include <string.h>
#include "bc_sender.h"
#include "bc_tlv8.h"
#include "bc_bplist.h"
#include "bc_cast.h"
#include "../crypto/bc_dispatch.h"
#include "../crypto/bc_aead.h"
#include "../crypto/bc_hash.h"
#include "../crypto/bc_srp.h"
#include "../crypto/bc_crypto_ref.h"
#include "../crypto/bc_md5.h"
#include "../audio/bc_alac.h"

/* The tuning knobs. Times are in microseconds, sizes in bytes. */
#define RATE            44100
#define FRAMES          352
#define BACKLOG         256        /* packets kept for retransmit (power of 2) */
#define PKT_MAX         (12 + BC_ALAC_MAX_BYTES + 16 + 8)
#define RX_MAX          32768
#define ENC_MAX         (RX_MAX + 2048)
#define REQ_MAX         8192
#define EV_MAX          4096
#define PENDING_MAX     16
#define PACER_US        8000UL
#define MAX_PKT_TICK    16         /* catch-up cap per tick, as the C++ sender */
#define HANDSHAKE_US    10000000UL
#define PIN_WAIT_US     180000000UL
/* The session SETUP may wait for a human: a Mac can put up "... wants to
 * AirPlay to this Mac" (the Mac tested here did at every connect), and it
 * stays silent until someone clicks Accept. 10 s is not enough to walk
 * over to it. */
#define SESSION_WAIT_US 30000000UL
#define FEEDBACK_AP1_US 25000000UL
#define FEEDBACK_AP2_US 2000000UL
#define TIMING_GONE_US  15000000UL     /* no timing request for this long: the receiver is gone */
#define LATENCY         (22050 + 44100)   /* RTP timestamp head start, in frames (1.5 s) */

/* Fine-grained position inside pairing and AP2 setup (state is the coarse one). */
enum stage {
    ST_NONE, ST_AUTH_SETUP, ST_PIN_START, ST_SETUP_M2, ST_SETUP_M4, ST_SETUP_M6,
    ST_VERIFY_M2, ST_VERIFY_DONE, ST_AP2_INFO, ST_AP2_SESSION, ST_AP2_RECORD,
    ST_AP2_STREAM, ST_DONE
};

/* Our software CIA: five timers, polled from bc_sender_tick(). */
enum { T_TIMEOUT, T_PIN, T_FEEDBACK, T_SYNC, T_PACER, T_COUNT };

typedef struct timer {
    bc_bool active, repeating;
    uint64_t due, interval;
} timer;

/* A request on the wire still waiting for its answer. */
typedef struct pending {
    char method[16];
    bc_bool http;
    uint32_t cseq;              /* the request's CSeq, to match its answer */
} pending;

/* The whole session in one block of caller-owned memory: no malloc at runtime
 * except the SRP context while pairing. */
struct bc_sender {
    bc_bool cast_on;            /* this session goes to a Google Cast receiver */
    bc_cast cast;
    const bc_io *io;
    const bc_env *env;
    bc_sender_events ev;
    const bc_kernels *k;
    bc_ring *ring;

    char ident_name[64], ident_dev[24], ident_model[24];
    char peer_name[64];
    bc_bool strict;

    bc_state state;
    enum stage stage;
    bc_auth auth;
    bc_bool ap2, tried_transient, waiting_pin;

    bc_bool tcp_up, udp_bound, ctl_enc;
    uint32_t host_addr, local_addr;
    uint16_t host_port, local_ctl_port, local_tim_port;
    uint16_t server_port, control_port, timing_port, event_port;
    uint32_t session_id, active_remote;
    char dacp[20];
    char rtsp_session[64];
    uint32_t cseq;
    uint32_t ctl_send, ctl_recv, ev_send, ev_recv;     /* nonce counters */

    pending pend[PENDING_MAX];
    int pend_head, pend_count;

    timer t[T_COUNT];

    /* stream */
    uint64_t clock_start, frames_sent, start_ts;
    uint64_t pace_due;          /* when the next packet's last frame is due */
    uint32_t pace_rem;          /* its remainder, in 1/44100 us */
    uint16_t seq;
    bc_bool first_audio;
    int volume_tenths;          /* dB * 10 */
    bc_bool volume_pending;

    /* AirPlay 2 state */
    char session_uuid[40];
    uint8_t lt_seed[32], lt_pub[32];
    char pairing_id[40];
    uint8_t acc_id[64], acc_ltpk[32];
    size_t acc_id_len;
    bc_bool have_lt, have_acc_ltpk;
    uint8_t verify_priv[32], verify_pub[32];
    uint8_t shared[64];
    size_t shared_len;
    uint8_t ctl_out[32], ctl_in[32], ev_in[32], ev_out[32], audio_key[32];
    bc_bool have_ctl_keys, have_ev_keys, encrypt_audio;
    uint32_t audio_nonce_lo, audio_nonce_hi;
    uint8_t ps_key[32];
    uint8_t salt[64], srv_b[384];
    size_t salt_len, srv_b_len;
    bc_srp *srp;

    /* buffers */
    uint8_t rx[RX_MAX];
    size_t rx_len;
    uint8_t enc[ENC_MAX];
    size_t enc_len;
    uint8_t ev_enc[EV_MAX], ev_plain[EV_MAX];
    size_t ev_enc_len, ev_plain_len;
    char req[REQ_MAX];
    uint8_t wire[REQ_MAX + 64 * 18];
    uint8_t body[2048];
    uint8_t tlv_tmp[1024], tlv_tmp2[1024];

    int fb_missing;             /* feedback requests without an answer: the receiver went away */
    /* A receiver that sleeps may still answer /feedback (an Apple TV does);
     * but it stops asking for the time: when its timing requests stop, it
     * has gone away too. */
    uint64_t last_timing;       /* when the last timing request came (us) */
    int timing_seen;
    uint8_t backlog[BACKLOG][PKT_MAX];
    uint16_t bl_len[BACKLOG];
    int32_t bl_seq[BACKLOG];
    uint8_t pkt[PKT_MAX + 4];
    uint8_t copy[RX_MAX];       /* response handed to a handler */
    uint32_t frames_tmp[FRAMES];
    unsigned long st_packets, st_resent, st_underruns, st_skipped;
    bc_tone *tone;
    bc_bool fed;                       /* the last packet was full of audio */
    int max_per_tick;

    /* now playing (AirPlay 1 and 2 SET_PARAMETER) */
    char np_title[128], np_artist[128], np_album[128], np_mime[40];
    const uint8_t *np_cover;
    size_t np_cover_len;

    /* RTSP digest (AirPlay 1 pw=true) */
    char password[64], realm[64], nonce[128];
    bc_bool digest_retried;
};

/* ------------------------------------------------------------ helpers: the toolbox */

/* Glue two strings into one log line (truncated at 255 chars); no printf needed. */
static void logf_(bc_sender *s, bc_log_level lv, const char *a, const char *b)
{
    char line[256];
    size_t n = 0;
    if (!s->env->log)
        return;
    while (a && *a && n < sizeof line - 1) line[n++] = *a++;
    while (b && *b && n < sizeof line - 1) line[n++] = *b++;
    line[n] = 0;
    s->env->log(s->env->ctx, lv, line);
}

static uint64_t now_us(bc_sender *s) { return s->env->now_us(s->env->ctx); }

/* 32 fresh random bits from the environment. */
static uint32_t rand32(bc_sender *s)
{
    uint8_t b[4];
    s->env->random(s->env->ctx, b, 4);
    return bc_get_le32(b);
}

/* Timer control: arm fires interval us from now, disarm parks it. */
static void arm(bc_sender *s, int i)
{
    s->t[i].active = BC_TRUE;
    s->t[i].due = now_us(s) + s->t[i].interval;
}

static void disarm(bc_sender *s, int i) { s->t[i].active = BC_FALSE; }

static void stop_timers(bc_sender *s)
{
    int i;
    for (i = 0; i < T_COUNT; i++)
        disarm(s, i);
}

/* Small string builder over a fixed buffer: always NUL-terminated, never
 * overruns, silently truncates. */
typedef struct sb { char *p; size_t cap, len; } sb;

static void sb_s(sb *b, const char *s)
{
    while (*s && b->len + 1 < b->cap) b->p[b->len++] = *s++;
    b->p[b->len] = 0;
}

/* Unsigned decimal, digits collected backwards then flipped. */
static void sb_u(sb *b, uint32_t v)
{
    char t[12];
    int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n--) {
        if (b->len + 1 < b->cap) b->p[b->len++] = t[n];
    }
    b->p[b->len] = 0;
}

/* Dotted quad from a host-order IPv4 address. */
static void sb_ip(sb *b, uint32_t a)
{
    sb_u(b, a >> 24); sb_s(b, ".");
    sb_u(b, (a >> 16) & 255); sb_s(b, ".");
    sb_u(b, (a >> 8) & 255); sb_s(b, ".");
    sb_u(b, a & 255);
}

/* Copy with CR and LF stripped (no header injection), def when src is
 * NULL or empty. */
static void copy_clean(char *dst, size_t cap, const char *src, const char *def)
{
    size_t n = 0;
    if (!src || !*src) src = def;
    while (*src && n + 1 < cap) {
        if (*src != '\r' && *src != '\n') dst[n++] = *src;
        src++;
    }
    dst[n] = 0;
}

/* Random RFC 4122 version 4 UUID, lower or upper case hex, 36 chars + NUL. */
static void uuid_v4(bc_sender *s, char *out, bc_bool upper)
{
    static const char lo[] = "0123456789abcdef", up[] = "0123456789ABCDEF";
    const char *hx = upper ? up : lo;
    uint8_t b[16];
    int i, n = 0;
    s->env->random(s->env->ctx, b, 16);
    b[6] = (uint8_t)((b[6] & 0x0F) | 0x40);
    b[8] = (uint8_t)((b[8] & 0x3F) | 0x80);
    for (i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-';
        out[n++] = hx[b[i] >> 4];
        out[n++] = hx[b[i] & 15];
    }
    out[n] = 0;
}

/* %llX of a random 64-bit value (no leading zeros). */
static void hex64(bc_sender *s, char *out)
{
    static const char hx[] = "0123456789ABCDEF";
    uint8_t b[8];
    char t[17];
    int i, n = 0, start = 0;
    s->env->random(s->env->ctx, b, 8);
    for (i = 7; i >= 0; i--) {
        t[n++] = hx[b[i] >> 4];
        t[n++] = hx[b[i] & 15];
    }
    t[16] = 0;
    while (start < 15 && t[start] == '0') start++;
    strcpy(out, t + start);
}

static void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

/* NTP <-> RTP timestamp (pyatv timing.py). Shifts instead of a 64-bit
 * multiply of the full fraction: 44.1 kHz in fixed point. */
static uint64_t ntp2ts(uint64_t ntp) { return ((ntp >> 16) * RATE) >> 16; }
static uint64_t ts2ntp(uint64_t ts) { return ((ts << 16) / RATE) << 16; }
static uint32_t rtptime(const bc_sender *s) { return (uint32_t)(LATENCY + s->frames_sent); }

/* ------------------------------------------------------------ lifecycle: boot and shutdown */

size_t bc_sender_size(void) { return sizeof(bc_sender); }

/* Clear the block, wire up the seams, set the timer intervals and defaults.
 * The Cast sender lives inside us and gets the same seams. */
bc_sender *bc_sender_init(void *mem, const bc_io *io, const bc_env *env,
                          const bc_sender_events *ev, const bc_kernels *k)
{
    bc_sender *s = (bc_sender *)mem;
    memset(s, 0, sizeof *s);
    s->io = io;
    s->env = env;
    s->ev = *ev;
    s->k = k;
    bc_sender_set_identity(s, NULL);
    s->t[T_TIMEOUT].interval = HANDSHAKE_US;
    s->t[T_PIN].interval = PIN_WAIT_US;
    s->t[T_FEEDBACK].interval = FEEDBACK_AP1_US;
    s->t[T_FEEDBACK].repeating = BC_TRUE;
    s->t[T_SYNC].interval = 1000000UL;
    s->t[T_SYNC].repeating = BC_TRUE;
    s->t[T_PACER].interval = PACER_US;
    s->t[T_PACER].repeating = BC_TRUE;
    s->max_per_tick = MAX_PKT_TICK;
    bc_cast_init(&s->cast, io, env, &s->ev, k);
    return s;
}

/* Who we claim to be; NULL fields fall back to the verified defaults. */
void bc_sender_set_identity(bc_sender *s, const bc_identity *id)
{
    copy_clean(s->ident_name, sizeof s->ident_name, id ? id->name : NULL, "BoingCast");
    copy_clean(s->ident_dev, sizeof s->ident_dev, id ? id->device_id : NULL, "AA:BB:CC:DD:EE:FF");
    copy_clean(s->ident_model, sizeof s->ident_model, id ? id->model : NULL, "iPhone14,3");
}

void bc_sender_set_strict(bc_sender *s, bc_bool strict) { s->strict = strict; }
void bc_sender_attach_ring(bc_sender *s, bc_ring *ring) { s->ring = ring; bc_cast_attach_ring(&s->cast, ring); }
void bc_sender_attach_tone(bc_sender *s, bc_tone *tone) { s->tone = tone; bc_cast_attach_tone(&s->cast, tone); }
/* For Cast, map its 0/1/2 state onto ours: idle, connecting, streaming. */
bc_state bc_sender_state(const bc_sender *s)
{
    if (s->cast_on) {
        int c = bc_cast_state(&s->cast);
        return c == 0 ? BC_ST_IDLE : c == 2 ? BC_ST_STREAMING : BC_ST_CONNECTING;
    }
    return s->state;
}
bc_bool bc_sender_waiting_for_pin(const bc_sender *s) { return s->waiting_pin; }

/* Overwrite the session's secrets (the long-term identity stays: it is
 * the pairing). */
static void wipe_session_keys(bc_sender *s)
{
    bc_wipe(s->verify_priv, sizeof s->verify_priv);
    bc_wipe(s->shared, sizeof s->shared);
    s->shared_len = 0;
    bc_wipe(s->ctl_out, sizeof s->ctl_out);
    bc_wipe(s->ctl_in, sizeof s->ctl_in);
    bc_wipe(s->ev_in, sizeof s->ev_in);
    bc_wipe(s->ev_out, sizeof s->ev_out);
    bc_wipe(s->audio_key, sizeof s->audio_key);
    bc_wipe(s->ps_key, sizeof s->ps_key);
}

/* Wipe and free the SRP context (it holds secrets). */
static void free_srp(bc_sender *s)
{
    if (s->srp) {
        bc_srp_clear(s->srp);
        s->env->free(s->env->ctx, s->srp);
        s->srp = NULL;
    }
}

/* Close the three UDP sockets and the event channel; control stays as is. */
static void release_sockets(bc_sender *s)
{
    if (s->udp_bound) {
        s->io->udp_close(s->io->ctx, BC_UDP_AUDIO);
        s->io->udp_close(s->io->ctx, BC_UDP_CONTROL);
        s->io->udp_close(s->io->ctx, BC_UDP_TIMING);
        s->udp_bound = BC_FALSE;
    }
    s->local_ctl_port = s->local_tim_port = 0;
    s->io->tcp_close(s->io->ctx, BC_TCP_EVENT, BC_FALSE);
}

/* Mark every retransmit slot empty (-1 never matches a 16-bit seq). */
static void clear_backlog(bc_sender *s)
{
    int i;
    for (i = 0; i < BACKLOG; i++)
        s->bl_seq[i] = -1;
}

/* The one exit for errors: log, tear everything down, then tell the owner
 * failed, launched(false) if we never got to streaming, and closed. */
static void fail(bc_sender *s, bc_error e, const char *why)
{
    bc_bool starting = s->state != BC_ST_STREAMING;
    logf_(s, BC_LOG_WARN, "AirPlay error: ", why);
    s->state = BC_ST_IDLE;
    s->waiting_pin = BC_FALSE;
    stop_timers(s);
    s->io->tcp_close(s->io->ctx, BC_TCP_CONTROL, BC_FALSE);
    s->tcp_up = BC_FALSE;
    release_sockets(s);
    free_srp(s);
    wipe_session_keys(s);
    if (s->ev.failed) s->ev.failed(s->ev.ctx, e, why);
    if (starting && s->ev.launched) s->ev.launched(s->ev.ctx, BC_FALSE);
    if (s->ev.closed) s->ev.closed(s->ev.ctx);
}

/* ------------------------------------------------------------ writing: bytes to the wire */

/* Remember a request just sent so its answer can find its way home. */
static void pend_push(bc_sender *s, const char *method, bc_bool http)
{
    int i;
    if (s->pend_count == PENDING_MAX)
        return;                          /* cannot happen in the sequence: never more in flight */
    i = (s->pend_head + s->pend_count) % PENDING_MAX;
    copy_clean(s->pend[i].method, sizeof s->pend[i].method, method, "");
    s->pend[i].http = http;
    s->pend[i].cseq = s->cseq - 1;       /* begin_req numbered it */
    s->pend_count++;
}

/* Send on the control channel. Plain until pairing is done; after that in
 * HAP frames: 2-byte little-endian length (also the AAD), up to 1024 bytes
 * of ChaCha20-Poly1305 ciphertext, 16-byte tag, counter nonce. Frames are
 * batched in s->wire and flushed when it fills up. */
static void write_ctl(bc_sender *s, const uint8_t *data, size_t n)
{
    size_t off = 0, w = 0;
    if (!s->ctl_enc) {
        s->io->tcp_send(s->io->ctx, BC_TCP_CONTROL, data, n);
        return;
    }
    while (off < n) {
        size_t len = n - off > 1024 ? 1024 : n - off;
        uint8_t nonce[12];
        if (w + 2 + len + 16 > sizeof s->wire) {
            s->io->tcp_send(s->io->ctx, BC_TCP_CONTROL, s->wire, w);
            w = 0;
        }
        s->wire[w] = (uint8_t)len;
        s->wire[w + 1] = (uint8_t)(len >> 8);
        bc_nonce_counter(nonce, 0, s->ctl_send++);
        bc_aead_seal(s->k, s->ctl_out, nonce, s->wire + w, 2, data + off, len, s->wire + w + 2);
        w += 2 + len + 16;
        off += len;
    }
    s->io->tcp_send(s->io->ctx, BC_TCP_CONTROL, s->wire, w);
}

/* Request line, CSeq (post-incremented) and User-Agent into s->req. */
static void begin_req(bc_sender *s, sb *b, const char *method, const char *uri,
                      const char *proto)
{
    b->p = s->req; b->cap = sizeof s->req; b->len = 0; s->req[0] = 0;
    sb_s(b, method); sb_s(b, " "); sb_s(b, uri); sb_s(b, " "); sb_s(b, proto); sb_s(b, "\r\n");
    sb_s(b, "CSeq: "); sb_u(b, s->cseq++); sb_s(b, "\r\n");
    sb_s(b, "User-Agent: AirPlay/550.10\r\n");
}

/* Authorization header after a 401 (RFC 2617, user "iTunes"): MD5 of
 * MD5(user:realm:pw), nonce and MD5(method:uri). The cleartext is wiped. */
static void digest_header(bc_sender *s, sb *b, const char *method, const char *u)
{
    char text[400], ha1[33], ha2[33], resp[33];
    sb t;
    if (!s->nonce[0] || !s->password[0])
        return;
    t.p = text; t.cap = sizeof text;
    t.len = 0; text[0] = 0;
    sb_s(&t, "iTunes:"); sb_s(&t, s->realm); sb_s(&t, ":"); sb_s(&t, s->password);
    bc_md5_hex(text, ha1);
    t.len = 0; text[0] = 0;
    sb_s(&t, method); sb_s(&t, ":"); sb_s(&t, u);
    bc_md5_hex(text, ha2);
    t.len = 0; text[0] = 0;
    sb_s(&t, ha1); sb_s(&t, ":"); sb_s(&t, s->nonce); sb_s(&t, ":"); sb_s(&t, ha2);
    bc_md5_hex(text, resp);
    sb_s(b, "Authorization: Digest username=\"iTunes\", realm=\""); sb_s(b, s->realm);
    sb_s(b, "\", nonce=\""); sb_s(b, s->nonce); sb_s(b, "\", uri=\""); sb_s(b, u);
    sb_s(b, "\", response=\""); sb_s(b, resp); sb_s(b, "\"\r\n");
    bc_wipe(text, sizeof text);
}

/* The DACP ids every request carries, plus our name when asked. */
static void common_headers(bc_sender *s, sb *b, bc_bool client_name)
{
    sb_s(b, "DACP-ID: "); sb_s(b, s->dacp); sb_s(b, "\r\n");
    sb_s(b, "Active-Remote: "); sb_u(b, s->active_remote); sb_s(b, "\r\n");
    sb_s(b, "Client-Instance: "); sb_s(b, s->dacp); sb_s(b, "\r\n");
    if (client_name) {
        sb_s(b, "X-Apple-Client-Name: "); sb_s(b, s->ident_name); sb_s(b, "\r\n");
    }
}

/* Finish headers, append the body and send. Bodies that do not fit behind
 * the head in s->req go out as a second write, straight from the caller. */
static void finish_req(bc_sender *s, sb *b, const char *ctype, const uint8_t *body,
                       size_t blen, bc_bool always_length)
{
    if (ctype) { sb_s(b, "Content-Type: "); sb_s(b, ctype); sb_s(b, "\r\n"); }
    if (blen || always_length) { sb_s(b, "Content-Length: "); sb_u(b, (uint32_t)blen); sb_s(b, "\r\n"); }
    sb_s(b, "\r\n");
    if (b->len + blen <= sizeof s->req) {
        if (blen)
            memcpy(s->req + b->len, body, blen);
        write_ctl(s, (const uint8_t *)s->req, b->len + blen);
    } else {                    /* large body (cover art): send it in place, no copy */
        write_ctl(s, (const uint8_t *)s->req, b->len);
        write_ctl(s, body, blen);
    }
}

/* The session URI: rtsp://<our address>/<session id>. */
static void uri(bc_sender *s, char *out, size_t cap)
{
    sb b;
    b.p = out; b.cap = cap; b.len = 0; out[0] = 0;
    sb_s(&b, "rtsp://"); sb_ip(&b, s->local_addr); sb_s(&b, "/"); sb_u(&b, s->session_id);
}

/* RTSP request for the AirPlay 1 path and the in-session messages. The
 * handshake timeout is only armed while we are still setting up. */
static void send_request(bc_sender *s, const char *method, const char *u,
                         const char *ctype, const uint8_t *body, size_t blen,
                         const char *extra)
{
    sb b;
    begin_req(s, &b, method, u, "RTSP/1.0");
    common_headers(s, &b, BC_TRUE);
    digest_header(s, &b, method, u);
    if (extra) sb_s(&b, extra);
    finish_req(s, &b, ctype, body, blen, BC_FALSE);
    pend_push(s, method, BC_FALSE);
    if (s->state == BC_ST_HANDSHAKE || s->state == BC_ST_PAIRING)
        arm(s, T_TIMEOUT);
}

/* AP2 RTSP requests whose replies carry a plist (routed like pairing). */
static void send_ap2(bc_sender *s, const char *method, const char *u,
                     const char *ctype, const uint8_t *body, size_t blen)
{
    sb b;
    begin_req(s, &b, method, u, "RTSP/1.0");
    common_headers(s, &b, BC_TRUE);
    if (strcmp(method, "SETUP") == 0)
        sb_s(&b, "X-Apple-StreamID: 1\r\n");
    finish_req(s, &b, ctype, body, blen, BC_FALSE);
    pend_push(s, method, BC_TRUE);
    arm(s, T_TIMEOUT);
}

/* HTTP POST for pairing (X-Apple-HKP 4 for transient, 3 otherwise). No
 * timeout while a human is typing the PIN. */
static void http_post(bc_sender *s, const char *u, const uint8_t *body, size_t blen)
{
    sb b;
    begin_req(s, &b, "POST", u, "HTTP/1.1");
    sb_s(&b, "Connection: keep-alive\r\n");
    sb_s(&b, s->auth == BC_AUTH_TRANSIENT ? "X-Apple-HKP: 4\r\n" : "X-Apple-HKP: 3\r\n");
    common_headers(s, &b, BC_TRUE);
    finish_req(s, &b, "application/octet-stream", body, blen, BC_TRUE);
    pend_push(s, "POST", BC_TRUE);
    if (!s->waiting_pin)
        arm(s, T_TIMEOUT);
}

/* Session: header, once SETUP gave us one. */
static void session_header(bc_sender *s, sb *b)
{
    if (s->rtsp_session[0]) { sb_s(b, "Session: "); sb_s(b, s->rtsp_session); sb_s(b, "\r\n"); }
}

/* "volume: -12.300000" from tenths of a dB, integer maths only, no FPU. */
static void volume_body(int tenths, char *out)
{
    sb b;
    int a = tenths < 0 ? -tenths : tenths;
    b.p = out; b.cap = 40; b.len = 0; out[0] = 0;
    sb_s(&b, "volume: ");
    if (tenths < 0) sb_s(&b, "-");
    sb_u(&b, (uint32_t)(a / 10)); sb_s(&b, ".");
    sb_u(&b, (uint32_t)(a % 10)); sb_s(&b, "00000");
}

/* SET_PARAMETER text/parameters with the current volume. */
static void send_volume(bc_sender *s)
{
    char u[48], body[40], extra[96];
    sb e;
    uri(s, u, sizeof u);
    volume_body(s->volume_tenths, body);
    e.p = extra; e.cap = sizeof extra; e.len = 0; extra[0] = 0;
    session_header(s, &e);
    send_request(s, "SET_PARAMETER", u, "text/parameters", (const uint8_t *)body,
                 strlen(body), extra);
}

/* One DMAP item: 4-char code, 32-bit big-endian length, payload. */
static size_t dmap(uint8_t *out, const char *code, const uint8_t *payload, size_t n)
{
    memcpy(out, code, 4);
    bc_put_be32(out + 4, (uint32_t)n);
    if (n && payload != out + 8)
        memmove(out + 8, payload, n);
    return 8 + n;
}

/* Now playing, AirPlay style: an mlit container with minm (title), asal
 * (album), asar (artist) as DMAP, then the cover as its own SET_PARAMETER
 * (at most 8 MB). Only while streaming, only if there is something to say. */
static void send_metadata(bc_sender *s)
{
    char u[48], extra[160];
    sb e;
    size_t n = 8;
    if (s->state != BC_ST_STREAMING)
        return;
    if (!s->np_title[0] && !s->np_artist[0] && !s->np_album[0] && !s->np_cover_len)
        return;
    uri(s, u, sizeof u);
    e.p = extra; e.cap = sizeof extra; e.len = 0; extra[0] = 0;
    session_header(s, &e);
    sb_s(&e, "RTP-Info: seq="); sb_u(&e, s->seq); sb_s(&e, ";rtptime="); sb_u(&e, rtptime(s)); sb_s(&e, "\r\n");
    if (s->np_title[0]) n += dmap(s->body + n, "minm", (const uint8_t *)s->np_title, strlen(s->np_title));
    if (s->np_album[0]) n += dmap(s->body + n, "asal", (const uint8_t *)s->np_album, strlen(s->np_album));
    if (s->np_artist[0]) n += dmap(s->body + n, "asar", (const uint8_t *)s->np_artist, strlen(s->np_artist));
    if (n > 8) {
        memcpy(s->body, "mlit", 4);
        bc_put_be32(s->body + 4, (uint32_t)(n - 8));
        send_request(s, "SET_PARAMETER", u, "application/x-dmap-tagged", s->body, n, extra);
    }
    if (s->np_cover_len && s->np_cover_len <= 8UL * 1024 * 1024)
        send_request(s, "SET_PARAMETER", u, s->np_mime[0] ? s->np_mime : "image/jpeg",
                     s->np_cover, s->np_cover_len, extra);
}

/* Store the metadata (cleaned) and resend only when something changed. The
 * cover is compared by pointer and length, not by content. */
void bc_sender_set_now_playing(bc_sender *s, const char *title, const char *artist,
                               const char *album, const uint8_t *cover,
                               size_t cover_len, const char *mime)
{
    char t[128], ar[128], al[128], m[40];
    bc_bool changed;
    copy_clean(t, sizeof t, title, "");
    copy_clean(ar, sizeof ar, artist, "");
    copy_clean(al, sizeof al, album, "");
    copy_clean(m, sizeof m, mime, "");
    bc_cast_set_title(&s->cast, t);
    changed = strcmp(t, s->np_title) || strcmp(ar, s->np_artist) || strcmp(al, s->np_album) ||
              strcmp(m, s->np_mime) || cover != s->np_cover || cover_len != s->np_cover_len;
    strcpy(s->np_title, t); strcpy(s->np_artist, ar); strcpy(s->np_album, al); strcpy(s->np_mime, m);
    s->np_cover = cover;
    s->np_cover_len = cover_len;
    if (changed)
        send_metadata(s);
}

void bc_sender_set_cast_title(bc_sender *s, const char *title) { bc_cast_set_title(&s->cast, title); }

/* ------------------------------------------------------------ public: the owner's controls */

/* Percent to AirPlay dB: 0 is mute (-144 dB), 1..100 map linearly onto
 * -29.7..0 dB in tenths. */
void bc_sender_set_volume(bc_sender *s, int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    s->volume_tenths = pct == 0 ? -1440 : pct * 3 - 300;
    s->volume_pending = BC_TRUE;
    bc_cast_set_volume(&s->cast, pct);
    if (s->state == BC_ST_STREAMING)
        send_volume(s);
}

/* Polite exit: TEARDOWN if a session exists, flush and close, clean up.
 * Fires no events: the owner asked for it. */
void bc_sender_stop(bc_sender *s)
{
    if (s->cast_on) { bc_cast_stop(&s->cast); return; }
    if (s->state == BC_ST_IDLE)
        return;
    stop_timers(s);
    if (s->tcp_up && (s->rtsp_session[0] || s->ap2)) {
        char u[48], extra[96];
        sb e;
        uri(s, u, sizeof u);
        e.p = extra; e.cap = sizeof extra; e.len = 0; extra[0] = 0;
        session_header(s, &e);
        send_request(s, "TEARDOWN", u, NULL, NULL, 0, extra);
        disarm(s, T_TIMEOUT);
    }
    s->state = BC_ST_IDLE;
    s->waiting_pin = BC_FALSE;
    s->io->tcp_close(s->io->ctx, BC_TCP_CONTROL, BC_TRUE);
    s->tcp_up = BC_FALSE;
    release_sockets(s);
    free_srp(s);
    clear_backlog(s);
    wipe_session_keys(s);
    logf_(s, BC_LOG_INFO, "AirPlay session stopped", NULL);
}

static int creds_parse(bc_sender *s, const uint8_t *b, size_t n);

/* Reset every per-session field, roll fresh ids, load stored credentials,
 * bind the UDP trio and start the TCP connect. Cast receivers are handed
 * over to bc_cast.c right away. */
void bc_sender_start(bc_sender *s, const bc_receiver *r)
{
    uint8_t rnd[2];
    uint16_t audio;

    bc_sender_stop(s);
    s->cast_on = r->auth == BC_AUTH_CAST;
    if (s->cast_on) {
        bc_cast_start(&s->cast, r->addr, r->port, r->name);
        return;
    }
    s->host_addr = r->addr;
    s->host_port = r->port;
    copy_clean(s->peer_name, sizeof s->peer_name, r->name, "receiver");
    s->auth = r->auth;
    s->ap2 = r->airplay2;
    s->local_addr = 0;
    s->session_id = rand32(s);
    hex64(s, s->dacp);
    s->active_remote = rand32(s);
    s->env->random(s->env->ctx, rnd, 2);
    s->seq = (uint16_t)(rnd[0] | (rnd[1] << 8));
    s->cseq = 0;
    s->rx_len = s->enc_len = s->ev_enc_len = s->ev_plain_len = 0;
    s->ctl_enc = BC_FALSE;
    s->ctl_send = s->ctl_recv = s->ev_send = s->ev_recv = 0;
    s->pend_head = s->pend_count = 0;
    s->rtsp_session[0] = 0;
    s->server_port = s->control_port = s->timing_port = s->event_port = 0;
    s->frames_sent = 0;
    s->first_audio = BC_TRUE;
    s->st_packets = s->st_resent = s->st_underruns = s->st_skipped = 0;
    s->fed = BC_FALSE;
    clear_backlog(s);
    s->volume_pending = BC_FALSE;
    s->stage = ST_NONE;
    s->waiting_pin = BC_FALSE;
    s->tried_transient = BC_FALSE;
    s->have_lt = s->have_acc_ltpk = s->have_ctl_keys = s->have_ev_keys = BC_FALSE;
    s->encrypt_audio = BC_FALSE;
    s->acc_id_len = 0;
    s->pairing_id[0] = 0;
    copy_clean(s->password, sizeof s->password, r->password, "");
    s->realm[0] = s->nonce[0] = 0;
    s->digest_retried = BC_FALSE;
    if (r->creds && r->creds_len && creds_parse(s, r->creds, r->creds_len))
        logf_(s, BC_LOG_WARN, "stored AirPlay credentials unusable, pairing afresh", NULL);

    s->local_tim_port = s->io->udp_bind(s->io->ctx, BC_UDP_TIMING);
    s->local_ctl_port = s->io->udp_bind(s->io->ctx, BC_UDP_CONTROL);
    audio = s->io->udp_bind(s->io->ctx, BC_UDP_AUDIO);
    s->udp_bound = BC_TRUE;
    if (!s->local_tim_port || !s->local_ctl_port || !audio) {
        release_sockets(s);
        if (s->ev.failed) s->ev.failed(s->ev.ctx, BC_ERR_CONNECT, "Could not bind UDP sockets");
        if (s->ev.launched) s->ev.launched(s->ev.ctx, BC_FALSE);
        return;
    }
    s->state = BC_ST_CONNECTING;
    s->tcp_up = BC_FALSE;
    arm(s, T_TIMEOUT);
    logf_(s, BC_LOG_INFO, "AirPlay connecting to ", s->peer_name);
    s->io->tcp_connect(s->io->ctx, BC_TCP_CONTROL, r->addr, r->port);
}

void bc_sender_submit_pin(bc_sender *s, const char *pin);

/* ------------------------------------------------------------ pairing: HomeKit on a 68k */

static void send_tlv_post(bc_sender *s, const char *u, bc_tlvw *w)
{
    http_post(s, u, w->out, w->len);
}

/* Pair-setup M1: method 0, state 1, plus flags 0x10 for transient pairing. */
static void pair_setup_m1(bc_sender *s)
{
    bc_tlvw w;
    bc_tlv_init(&w, s->tlv_tmp, sizeof s->tlv_tmp);
    bc_tlv_put_byte(&w, BC_TLV_METHOD, 0x00);
    bc_tlv_put_byte(&w, BC_TLV_STATE, 0x01);
    if (s->auth == BC_AUTH_TRANSIENT)
        bc_tlv_put_byte(&w, BC_TLV_FLAGS, 0x10);
    s->stage = ST_SETUP_M2;
    send_tlv_post(s, "/pair-setup", &w);
}

/* Ask the receiver to put a PIN on its screen. */
static void pair_pin_start(bc_sender *s)
{
    s->stage = ST_PIN_START;
    http_post(s, "/pair-pin-start", NULL, 0);
}

/* SRP callback: the big-number maths takes a while on a 68k, so show a
 * progress bar while the CPU grinds. */
static void srp_progress(void *ctx, size_t done, size_t total)
{
    bc_sender *s = (bc_sender *)ctx;
    if (s->ev.progress && total)
        s->ev.progress(s->ev.ctx, (int)(done * 100 / total));
}

/* Pair-setup M3: allocate the SRP context, run the SRP-6a client with the
 * PIN against the salt and B from M2, send our A and proof M1. This is
 * where the cycles go. */
static void pair_setup_m3(bc_sender *s, const char *pin)
{
    uint8_t a[32];
    bc_tlvw w;
    free_srp(s);
    s->srp = (bc_srp *)s->env->alloc(s->env->ctx, sizeof(bc_srp));
    if (!s->srp) { fail(s, BC_ERR_NOMEM, "no memory for pairing"); return; }
    memset(s->srp, 0, sizeof *s->srp);
    s->srp->progress = srp_progress;
    s->srp->pctx = s;
    s->env->random(s->env->ctx, a, 32);
    bc_srp_start(s->srp, s->k, a);
    bc_wipe(a, sizeof a);
    if (bc_srp_process(s->srp, pin, s->salt, s->salt_len, s->srv_b, s->srv_b_len)) {
        fail(s, BC_ERR_PROTOCOL, "pairing rejected the device's parameters");
        return;
    }
    bc_tlv_init(&w, s->tlv_tmp, sizeof s->tlv_tmp);
    bc_tlv_put_byte(&w, BC_TLV_STATE, 0x03);
    bc_tlv_put(&w, BC_TLV_PUBLICKEY, s->srp->A, s->srp->A_len);
    bc_tlv_put(&w, BC_TLV_PROOF, s->srp->M1, 64);
    s->stage = ST_SETUP_M4;
    send_tlv_post(s, "/pair-setup", &w);
}

/* The human typed the PIN: stop the PIN wait, rearm the timeout, go M3. */
void bc_sender_submit_pin(bc_sender *s, const char *pin)
{
    if (!s->waiting_pin || s->state == BC_ST_IDLE)
        return;
    s->waiting_pin = BC_FALSE;
    disarm(s, T_PIN);
    arm(s, T_TIMEOUT);
    pair_setup_m3(s, pin);
}

/* An Error TLV in the reply means game over: fail with e and say so. */
static bc_bool tlv_error(bc_sender *s, const uint8_t *b, size_t n, bc_error e, const char *what)
{
    uint8_t err[4];
    if (bc_tlv_get(b, n, BC_TLV_ERROR, err, sizeof err) >= 0) {
        fail(s, e, what);
        return BC_TRUE;
    }
    return BC_FALSE;
}

/* HKDF-SHA-512 to a 32-byte key; the HAP salt and info strings do the rest. */
static void derive(const char *salt, const char *info, const uint8_t *ikm, size_t n, uint8_t out[32])
{
    bc_hkdf_sha512(salt, info, ikm, n, out, 32);
}

/* Control channel keys, one per direction, from the shared secret. */
static void control_keys(bc_sender *s)
{
    derive("Control-Salt", "Control-Write-Encryption-Key", s->shared, s->shared_len, s->ctl_out);
    derive("Control-Salt", "Control-Read-Encryption-Key", s->shared, s->shared_len, s->ctl_in);
    s->have_ctl_keys = BC_TRUE;
}

static void pair_verify_m1(bc_sender *s);
static void after_auth_ok(bc_sender *s);

/* M2: keep salt and B. Transient goes straight on with the fixed PIN 3939;
 * PIN pairing waits for the human (T_PIN instead of the handshake timer). */
static void handle_m2(bc_sender *s, const uint8_t *b, size_t n)
{
    long sl, pl;
    if (tlv_error(s, b, n, BC_ERR_AUTH_REFUSED, "the device rejected pairing"))
        return;
    sl = bc_tlv_get(b, n, BC_TLV_SALT, s->salt, sizeof s->salt);
    pl = bc_tlv_get(b, n, BC_TLV_PUBLICKEY, s->srv_b, sizeof s->srv_b);
    if (sl < 0 || pl < 0) { fail(s, BC_ERR_PROTOCOL, "pairing setup response was incomplete"); return; }
    s->salt_len = (size_t)sl;
    s->srv_b_len = (size_t)pl;
    if (s->auth == BC_AUTH_TRANSIENT) {
        pair_setup_m3(s, "3939");
    } else {
        s->waiting_pin = BC_TRUE;
        disarm(s, T_TIMEOUT);
        arm(s, T_PIN);
        if (s->ev.pin_wanted) s->ev.pin_wanted(s->ev.ctx);
    }
}

static void pair_setup_m5(bc_sender *s);

/* M4: check the server's proof (strict mode fails, otherwise log and go
 * on, as the C++ sender). Transient ends here: the SRP key K becomes the
 * shared secret. PIN pairing continues with M5. */
static void handle_m4(bc_sender *s, const uint8_t *b, size_t n)
{
    uint8_t proof[64];
    long pl;
    if (tlv_error(s, b, n, BC_ERR_PIN_WRONG, "the pairing PIN was not accepted"))
        return;
    pl = bc_tlv_get(b, n, BC_TLV_PROOF, proof, sizeof proof);
    if (pl != 64 || bc_srp_verify(s->srp, proof)) {
        if (s->strict) {
            fail(s, BC_ERR_CRYPTO, pl == 64 ? "The device's pairing proof did not verify (receiver not authenticated)"
                                            : "The device sent no pairing proof (receiver not authenticated)");
            return;
        }
        logf_(s, BC_LOG_WARN, "AirPlay pairing: server proof mismatch (continuing)", NULL);
    }
    if (s->auth == BC_AUTH_TRANSIENT) {
        memcpy(s->shared, s->srp->K, 64);
        s->shared_len = 64;
        control_keys(s);
        free_srp(s);
        s->stage = ST_DONE;
        after_auth_ok(s);
        return;
    }
    pair_setup_m5(s);
}

/* M5: make (or reuse) our long-term Ed25519 key and pairing id, sign
 * controller-sign-key || id || public key, and send id, key and signature
 * sealed with the PS-Msg05 nonce. */
static void pair_setup_m5(bc_sender *s)
{
    uint8_t x[32], info[32 + 40 + 32], sig[64];
    size_t il, idl;
    bc_tlvw inner, w;
    uint8_t nonce[12];

    if (!s->have_lt) {
        s->env->random(s->env->ctx, s->lt_seed, 32);
        s->have_lt = BC_TRUE;
    }
    bc_ed25519_public(s->lt_pub, s->lt_seed);
    if (!s->pairing_id[0])
        uuid_v4(s, s->pairing_id, BC_FALSE);
    idl = strlen(s->pairing_id);
    derive("Pair-Setup-Encrypt-Salt", "Pair-Setup-Encrypt-Info", s->srp->K, 64, s->ps_key);
    derive("Pair-Setup-Controller-Sign-Salt", "Pair-Setup-Controller-Sign-Info", s->srp->K, 64, x);
    memcpy(info, x, 32);
    memcpy(info + 32, s->pairing_id, idl);
    memcpy(info + 32 + idl, s->lt_pub, 32);
    il = 64 + idl;
    bc_ed25519_sign(sig, s->lt_seed, info, il);

    bc_tlv_init(&inner, s->tlv_tmp2, sizeof s->tlv_tmp2 - 16);
    bc_tlv_put(&inner, BC_TLV_IDENTIFIER, (const uint8_t *)s->pairing_id, idl);
    bc_tlv_put(&inner, BC_TLV_PUBLICKEY, s->lt_pub, 32);
    bc_tlv_put(&inner, BC_TLV_SIGNATURE, sig, 64);
    bc_nonce_label(nonce, "PS-Msg05");
    bc_aead_seal(s->k, s->ps_key, nonce, NULL, 0, inner.out, inner.len, s->body);

    bc_tlv_init(&w, s->tlv_tmp, sizeof s->tlv_tmp);
    bc_tlv_put_byte(&w, BC_TLV_STATE, 0x05);
    bc_tlv_put(&w, BC_TLV_ENCRYPTED, s->body, inner.len + 16);
    s->stage = ST_SETUP_M6;
    send_tlv_post(s, "/pair-setup", &w);
    bc_wipe(x, sizeof x);
}

/* Credentials blob: "BCC1", our seed (32), the device's LTPK (32), the
 * device id (length byte + bytes), our pairing id (length byte + bytes). */
static size_t creds_write(bc_sender *s, uint8_t *b)
{
    size_t n = 0, idl = strlen(s->pairing_id);
    memcpy(b, "BCC1", 4); n = 4;
    memcpy(b + n, s->lt_seed, 32); n += 32;
    memcpy(b + n, s->acc_ltpk, 32); n += 32;
    b[n++] = (uint8_t)s->acc_id_len;
    memcpy(b + n, s->acc_id, s->acc_id_len); n += s->acc_id_len;
    b[n++] = (uint8_t)idl;
    memcpy(b + n, s->pairing_id, idl); n += idl;
    return n;
}

/* The inverse of creds_write(), every length checked; 0 on success. */
static int creds_parse(bc_sender *s, const uint8_t *b, size_t n)
{
    size_t p = 68, al, il;
    if (n < 70 || memcmp(b, "BCC1", 4))
        return -1;
    al = b[p++];
    if (al > sizeof s->acc_id || p + al + 1 > n)
        return -1;
    il = b[p + al];
    if (il >= sizeof s->pairing_id || p + al + 1 + il > n)
        return -1;
    memcpy(s->lt_seed, b + 4, 32);
    memcpy(s->acc_ltpk, b + 36, 32);
    memcpy(s->acc_id, b + p, al);
    s->acc_id_len = al;
    memcpy(s->pairing_id, b + p + al + 1, il);
    s->pairing_id[il] = 0;
    s->have_lt = s->have_acc_ltpk = BC_TRUE;
    return 0;
}

/* M6: decrypt, keep the device id and its long-term public key, hand the
 * owner the credentials blob, then go straight on to pair-verify. */
static void handle_m6(bc_sender *s, const uint8_t *b, size_t n)
{
    long el, il, kl;
    uint8_t nonce[12], blob[BC_CREDS_MAX];
    if (tlv_error(s, b, n, BC_ERR_AUTH_REFUSED, "pairing finalisation failed"))
        return;
    el = bc_tlv_get(b, n, BC_TLV_ENCRYPTED, s->body, sizeof s->body);
    if (el < 16) { fail(s, BC_ERR_PROTOCOL, "pairing M6 response was incomplete"); return; }
    bc_nonce_label(nonce, "PS-Msg06");
    if (bc_aead_open1(s->k, s->ps_key, nonce, NULL, 0, s->body, (size_t)el - 16, s->body)) {
        fail(s, BC_ERR_CRYPTO, "pairing M6 could not be decrypted");
        return;
    }
    il = bc_tlv_get(s->body, (size_t)el - 16, BC_TLV_IDENTIFIER, s->acc_id, sizeof s->acc_id);
    kl = bc_tlv_get(s->body, (size_t)el - 16, BC_TLV_PUBLICKEY, s->acc_ltpk, sizeof s->acc_ltpk);
    if (il < 0 || kl != 32) { fail(s, BC_ERR_PROTOCOL, "pairing M6 was missing device keys"); return; }
    s->acc_id_len = (size_t)il;
    s->have_acc_ltpk = BC_TRUE;
    bc_wipe(s->ps_key, sizeof s->ps_key);
    free_srp(s);
    logf_(s, BC_LOG_INFO, "AirPlay pairing complete, credentials stored", NULL);
    if (s->ev.credentials) s->ev.credentials(s->ev.ctx, blob, creds_write(s, blob));
    bc_wipe(blob, sizeof blob);
    pair_verify_m1(s);
}

/* Pair-verify M1: a fresh X25519 key pair, state 1, our public key. */
static void pair_verify_m1(bc_sender *s)
{
    bc_tlvw w;
    s->env->random(s->env->ctx, s->verify_priv, 32);
    bc_x25519_public(s->verify_pub, s->verify_priv);
    bc_tlv_init(&w, s->tlv_tmp, sizeof s->tlv_tmp);
    bc_tlv_put_byte(&w, BC_TLV_STATE, 0x01);
    bc_tlv_put(&w, BC_TLV_PUBLICKEY, s->verify_pub, 32);
    s->stage = ST_VERIFY_M2;
    send_tlv_post(s, "/pair-verify", &w);
}

/* Pair-verify M2/M3: ECDH, decrypt the device's id and signature, check it
 * against the stored LTPK (strict or log), sign our side and send M3. The
 * control and event keys are derived here; the ephemeral key is wiped. */
static void handle_verify_m2(bc_sender *s, const uint8_t *b, size_t n)
{
    uint8_t spub[32], vkey[32], nonce[12], sig[64], info[32 + 64 + 32];
    long pl, el, il, gl;
    size_t idl;
    bc_tlvw inner, w;

    if (tlv_error(s, b, n, BC_ERR_AUTH_REFUSED, "pair-verify rejected"))
        return;
    pl = bc_tlv_get(b, n, BC_TLV_PUBLICKEY, spub, sizeof spub);
    el = bc_tlv_get(b, n, BC_TLV_ENCRYPTED, s->body, sizeof s->body);
    if (pl != 32 || el < 16) { fail(s, BC_ERR_PROTOCOL, "pair-verify response incomplete"); return; }
    if (bc_x25519_shared(s->shared, s->verify_priv, spub)) {
        fail(s, BC_ERR_CRYPTO, "pair-verify shared-secret derivation failed");
        return;
    }
    s->shared_len = 32;
    derive("Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info", s->shared, 32, vkey);
    bc_nonce_label(nonce, "PV-Msg02");
    if (bc_aead_open1(s->k, vkey, nonce, NULL, 0, s->body, (size_t)el - 16, s->body)) {
        fail(s, BC_ERR_CRYPTO, "pair-verify could not be decrypted");
        return;
    }
    il = bc_tlv_get(s->body, (size_t)el - 16, BC_TLV_IDENTIFIER, s->tlv_tmp2, 64);
    gl = bc_tlv_get(s->body, (size_t)el - 16, BC_TLV_SIGNATURE, sig, sizeof sig);
    if (il < 0 || gl != 64) { fail(s, BC_ERR_PROTOCOL, "pair-verify was missing the device signature"); return; }
    {
        bc_bool ok = BC_FALSE;
        if (s->have_acc_ltpk) {
            memcpy(info, spub, 32);
            memcpy(info + 32, s->tlv_tmp2, (size_t)il);
            memcpy(info + 32 + il, s->verify_pub, 32);
            ok = bc_ed25519_verify(sig, s->acc_ltpk, info, 64 + (size_t)il) == 0;
        }
        if (!ok) {
            if (s->strict) { fail(s, BC_ERR_CRYPTO, "The device's pair-verify signature did not verify (receiver not authenticated)"); return; }
            logf_(s, BC_LOG_WARN, "AirPlay pair-verify signature mismatch (continuing)", NULL);
        }
    }
    idl = strlen(s->pairing_id);
    memcpy(info, s->verify_pub, 32);
    memcpy(info + 32, s->pairing_id, idl);
    memcpy(info + 32 + idl, spub, 32);
    bc_ed25519_sign(sig, s->lt_seed, info, 64 + idl);

    bc_tlv_init(&inner, s->tlv_tmp2, sizeof s->tlv_tmp2 - 16);
    bc_tlv_put(&inner, BC_TLV_IDENTIFIER, (const uint8_t *)s->pairing_id, idl);
    bc_tlv_put(&inner, BC_TLV_SIGNATURE, sig, 64);
    bc_nonce_label(nonce, "PV-Msg03");
    bc_aead_seal(s->k, vkey, nonce, NULL, 0, inner.out, inner.len, s->body);
    bc_tlv_init(&w, s->tlv_tmp, sizeof s->tlv_tmp);
    bc_tlv_put_byte(&w, BC_TLV_STATE, 0x03);
    bc_tlv_put(&w, BC_TLV_ENCRYPTED, s->body, inner.len + 16);

    control_keys(s);
    derive("Events-Salt", "Events-Write-Encryption-Key", s->shared, 32, s->ev_in);
    derive("Events-Salt", "Events-Read-Encryption-Key", s->shared, 32, s->ev_out);
    s->have_ev_keys = BC_TRUE;
    bc_wipe(vkey, sizeof vkey);
    bc_wipe(s->verify_priv, sizeof s->verify_priv);
    s->stage = ST_VERIFY_DONE;
    send_tlv_post(s, "/pair-verify", &w);
}

static void begin_auth(bc_sender *s);
static void send_options(bc_sender *s);
static void ap2_info(bc_sender *s);

/* Auth done: AirPlay 2 switches the control channel to encrypted (counters
 * from 0) and goes to /info; AirPlay 1 starts with OPTIONS. */
static void after_auth_ok(bc_sender *s)
{
    if (s->ap2) {
        if (s->have_ctl_keys) {
            s->ctl_enc = BC_TRUE;
            s->ctl_send = s->ctl_recv = 0;
            s->enc_len = 0;
            logf_(s, BC_LOG_INFO, "AirPlay control channel now ENCRYPTED", NULL);
        }
        s->state = BC_ST_HANDSHAKE;
        ap2_info(s);
    } else {
        s->state = BC_ST_HANDSHAKE;
        send_options(s);
    }
}

/* TCP is up: pick the pairing route for this receiver's auth mode. Stored
 * credentials let PIN receivers skip straight to pair-verify. */
static void begin_auth(bc_sender *s)
{
    s->state = BC_ST_PAIRING;
    switch (s->auth) {
    case BC_AUTH_AUTHSETUP: {
        /* MFiSAP one-shot (AirPort Express 2nd gen), as pyatv: mode byte 1
         * (unencrypted) and a fixed Curve25519 public key; the reply is
         * ignored, then the AirPlay 1 handshake. */
        static const uint8_t pub[33] = {
            0x01,
            0x59, 0x02, 0xed, 0xe9, 0x0d, 0x4e, 0xf2, 0xbd,
            0x4c, 0xb6, 0x8a, 0x63, 0x30, 0x03, 0x82, 0x07,
            0xa9, 0x4d, 0xbd, 0x50, 0xd8, 0xaa, 0x46, 0x5b,
            0x5d, 0x8c, 0x01, 0x2a, 0x0c, 0x7e, 0x1d, 0x4e };
        s->stage = ST_AUTH_SETUP;
        http_post(s, "/auth-setup", pub, sizeof pub);
        return;
    }
    case BC_AUTH_NONE:
    case BC_AUTH_CAST:                  /* never here: bc_cast.c runs those */
        s->state = BC_ST_HANDSHAKE;
        send_options(s);
        return;
    case BC_AUTH_PASSWORD:
        s->state = BC_ST_HANDSHAKE;
        send_options(s);
        return;
    case BC_AUTH_LEGACY:
        fail(s, BC_ERR_AUTH_UNSUPPORTED, "this receiver uses an older AirPlay pairing that is not supported");
        return;
    case BC_AUTH_TRANSIENT:
        uuid_v4(s, s->session_uuid, BC_TRUE);
        pair_setup_m1(s);
        return;
    case BC_AUTH_PIN:
        uuid_v4(s, s->session_uuid, BC_TRUE);
        if (s->have_lt && s->have_acc_ltpk) {
            bc_ed25519_public(s->lt_pub, s->lt_seed);
            pair_verify_m1(s);
            return;
        }
        pair_pin_start(s);
        return;
    }
}

/* ------------------------------------------------------------ AP2 setup: plists and SETUPs */

/* GET /info, the first encrypted request; its answer is not inspected. */
static void ap2_info(bc_sender *s)
{
    s->stage = ST_AP2_INFO;
    send_ap2(s, "GET", "/info", NULL, NULL, 0);
}

/* Session SETUP: a bplist describing us as an iPhone (the values are the
 * recipe that was verified, keep them) with our NTP timing port. */
static void ap2_setup_session(bc_sender *s)
{
    bc_pl_node nodes[20];
    bc_plb b;
    int d;
    size_t n;
    char u[48];

    bc_plb_init(&b, nodes, 20);
    d = bc_plb_dict(&b, -1, NULL);
    bc_plb_str(&b, d, "deviceID", s->ident_dev);
    bc_plb_str(&b, d, "sessionUUID", s->session_uuid);
    bc_plb_int(&b, d, "timingPort", s->local_tim_port);
    bc_plb_str(&b, d, "timingProtocol", "NTP");
    bc_plb_bool(&b, d, "isMultiSelectAirPlay", BC_TRUE);
    bc_plb_bool(&b, d, "groupContainsGroupLeader", BC_FALSE);
    bc_plb_str(&b, d, "macAddress", s->ident_dev);
    bc_plb_str(&b, d, "model", s->ident_model);
    bc_plb_str(&b, d, "name", s->ident_name);
    bc_plb_str(&b, d, "osBuildVersion", "20F66");
    bc_plb_str(&b, d, "osName", "iPhone OS");
    bc_plb_str(&b, d, "osVersion", "16.5");
    bc_plb_bool(&b, d, "senderSupportsRelay", BC_FALSE);
    bc_plb_str(&b, d, "sourceVersion", "690.7.1");
    bc_plb_bool(&b, d, "statsCollectionEnabled", BC_FALSE);
    n = bc_plb_encode(&b, s->body, sizeof s->body);
    {   /* the receiver is about to ask this port for the time */
        char m[48];
        sb t;
        t.p = m; t.cap = sizeof m; t.len = 0; m[0] = 0;
        sb_s(&t, "session SETUP out, NTP timing port "); sb_u(&t, s->local_tim_port);
        logf_(s, BC_LOG_DEBUG, "AirPlay ", m);
    }
    s->stage = ST_AP2_SESSION;
    uri(s, u, sizeof u);
    send_ap2(s, "SETUP", u, "application/x-apple-binary-plist", s->body, n);
    s->t[T_TIMEOUT].due = now_us(s) + SESSION_WAIT_US;
}

/* RECORD comes before the stream SETUP: the owntone order. */
static void ap2_record(bc_sender *s)
{
    char u[48];
    s->stage = ST_AP2_RECORD;
    uri(s, u, sizeof u);
    send_ap2(s, "RECORD", u, NULL, NULL, 0);
}

/* Session SETUP answer: connect the event channel if an eventPort came
 * back, then RECORD. */
static void handle_ap2_session(bc_sender *s, const uint8_t *b, size_t n)
{
    bc_plr r;
    int64_t v;
    if (bc_plr_init(&r, b, n) == 0 && bc_plr_get_int(&r, 0, "eventPort", &v) == 0)
        s->event_port = (uint16_t)v;
    if (s->event_port) {
        s->io->tcp_close(s->io->ctx, BC_TCP_EVENT, BC_FALSE);
        s->io->tcp_connect(s->io->ctx, BC_TCP_EVENT, s->host_addr, s->event_port);
    }
    ap2_record(s);
}

/* Stream SETUP: realtime ALAC (type 0x60, ct 2, 352 frames at 44.1 kHz)
 * with the audio key shk, our control port and the latency window. */
static void ap2_setup_stream(bc_sender *s)
{
    bc_pl_node nodes[20];
    bc_plb b;
    int d, arr, st;
    size_t n;
    char u[48];

    memcpy(s->audio_key, s->shared, 32);       /* first 32 bytes, also for transient */
    s->audio_nonce_lo = s->audio_nonce_hi = 0;
    s->encrypt_audio = BC_TRUE;
    bc_plb_init(&b, nodes, 20);
    d = bc_plb_dict(&b, -1, NULL);
    arr = bc_plb_array(&b, d, "streams");
    st = bc_plb_dict(&b, arr, NULL);
    bc_plb_int(&b, st, "audioFormat", 0x40000);
    bc_plb_str(&b, st, "audioMode", "default");
    bc_plb_int(&b, st, "controlPort", s->local_ctl_port);
    bc_plb_int(&b, st, "ct", 2);
    bc_plb_bool(&b, st, "isMedia", BC_TRUE);
    bc_plb_int(&b, st, "latencyMax", 88200);
    bc_plb_int(&b, st, "latencyMin", 11025);
    bc_plb_data(&b, st, "shk", s->audio_key, 32);
    bc_plb_int(&b, st, "spf", 352);
    bc_plb_int(&b, st, "sr", 44100);
    bc_plb_int(&b, st, "type", 0x60);
    bc_plb_bool(&b, st, "supportsDynamicStreamID", BC_FALSE);
    bc_plb_int(&b, st, "streamConnectionID", (int64_t)s->session_id);
    n = bc_plb_encode(&b, s->body, sizeof s->body);
    s->stage = ST_AP2_STREAM;
    uri(s, u, sizeof u);
    send_ap2(s, "SETUP", u, "application/x-apple-binary-plist", s->body, n);
}

static void start_streaming(bc_sender *s);

/* Stream SETUP answer: streams[0].dataPort is a must, controlPort falls
 * back to it, timing uses it too. Then: music. */
static void handle_ap2_stream(bc_sender *s, const uint8_t *b, size_t n)
{
    bc_plr r;
    int64_t v;
    long arr, s0;
    s->server_port = s->control_port = 0;
    if (bc_plr_init(&r, b, n) == 0) {
        arr = bc_plr_dict_get(&r, 0, "streams");
        if (arr >= 0 && bc_plr_array_count(&r, (uint32_t)arr) > 0) {
            s0 = bc_plr_array_get(&r, (uint32_t)arr, 0);
            if (s0 >= 0) {
                if (bc_plr_get_int(&r, (uint32_t)s0, "dataPort", &v) == 0) s->server_port = (uint16_t)v;
                if (bc_plr_get_int(&r, (uint32_t)s0, "controlPort", &v) == 0) s->control_port = (uint16_t)v;
            }
        }
    }
    if (!s->server_port) {
        /* debug aid: the reply's first bytes, for receivers
         * that answer in a shape we do not know yet */
        static const char dg[] = "0123456789abcdef";
        char hx[2 * 48 + 1];
        size_t i, k = n < 48 ? n : 48;
        for (i = 0; i < k; i++) { hx[2 * i] = dg[b[i] >> 4]; hx[2 * i + 1] = dg[b[i] & 15]; }
        hx[2 * k] = 0;
        logf_(s, BC_LOG_DEBUG, "stream SETUP reply starts ", k ? hx : "(empty)");
        fail(s, BC_ERR_PROTOCOL, "stream SETUP returned no data port");
        return;
    }
    if (!s->control_port) s->control_port = s->server_port;
    s->timing_port = s->server_port;
    start_streaming(s);
}

/* Router for every HTTP-style answer (pairing and the AP2 plist requests),
 * driven by stage. Handles the fallbacks: 470 on transient -> PIN pairing,
 * 403 on pin-start -> transient, once. */
static void on_pairing_response(bc_sender *s, int code, const uint8_t *body, size_t blen)
{
    if (s->state == BC_ST_IDLE || s->state == BC_ST_STREAMING)
        return;
    {   /* the handshake, step by step, for ENV:BoingCast/Debug */
        char m[48];
        sb b;
        b.p = m; b.cap = sizeof m; b.len = 0; m[0] = 0;
        sb_s(&b, "answer "); sb_u(&b, (uint32_t)code);
        sb_s(&b, " at pairStage="); sb_u(&b, (uint32_t)s->stage);
        logf_(s, BC_LOG_DEBUG, "AirPlay ", m);
    }
    if (s->auth == BC_AUTH_AUTHSETUP && !s->ap2 && s->stage == ST_AUTH_SETUP) {
        s->stage = ST_DONE;             /* the reply is ignored (pyatv does the same) */
        after_auth_ok(s);
        return;
    }
    if (s->stage == ST_AP2_RECORD) {
        ap2_setup_stream(s);
        return;
    }
    if (code < 200 || code >= 300) {
        if (code == 470 && s->auth == BC_AUTH_TRANSIENT && s->stage == ST_SETUP_M2) {
            logf_(s, BC_LOG_INFO, s->peer_name, " refused transient pairing (470), falling back to on-screen PIN pairing");
            s->auth = BC_AUTH_PIN;
            uuid_v4(s, s->session_uuid, BC_TRUE);
            pair_pin_start(s);
            return;
        }
        if (code == 403 && s->stage == ST_PIN_START && !s->tried_transient) {
            logf_(s, BC_LOG_INFO, s->peer_name, " refused /pair-pin-start (403), no on-screen PIN (Mac-style); trying transient pairing");
            s->tried_transient = BC_TRUE;
            s->auth = BC_AUTH_TRANSIENT;
            uuid_v4(s, s->session_uuid, BC_TRUE);
            pair_setup_m1(s);
            return;
        }
        if (code == 403)
            fail(s, BC_ERR_AUTH_REFUSED, "the receiver refused pairing (403): allow AirPlay for everyone on the same network");
        else if (code == 470)
            fail(s, BC_ERR_AUTH_REFUSED, "the receiver wants a PIN but showed none (470)");
        else if (s->stage >= ST_AP2_INFO)  /* paired fine; the session itself was turned down */
            fail(s, BC_ERR_SESSION_REFUSED, "if no message showed on the Mac, "
                 "turn its AirPlay Receiver off and on");
        else
            fail(s, BC_ERR_AUTH_REFUSED, "pairing failed");
        return;
    }
    switch (s->stage) {
    case ST_PIN_START: pair_setup_m1(s); break;
    case ST_SETUP_M2: handle_m2(s, body, blen); break;
    case ST_SETUP_M4: handle_m4(s, body, blen); break;
    case ST_SETUP_M6: handle_m6(s, body, blen); break;
    case ST_VERIFY_M2: handle_verify_m2(s, body, blen); break;
    case ST_VERIFY_DONE:
        logf_(s, BC_LOG_INFO, "AirPlay pair-verify complete", NULL);
        s->stage = ST_DONE;
        after_auth_ok(s);
        break;
    case ST_AP2_INFO: ap2_setup_session(s); break;
    case ST_AP2_SESSION: handle_ap2_session(s, body, blen); break;
    case ST_AP2_STREAM: handle_ap2_stream(s, body, blen); break;
    default: break;
    }
}

/* ------------------------------------------------------------ AP1: classic RAOP */

static void send_options(bc_sender *s)
{
    send_request(s, "OPTIONS", "*", NULL, NULL, 0, NULL);
}

/* ANNOUNCE with the SDP: ALAC 44.1 kHz 16 bit stereo, 352 frames per packet,
 * as iTunes does it. Not L16: Apple and shairport-sync take it, but others
 * set an ALAC decoder up from the fmtp line and run it over the raw sound
 * (AirReceiver 1.6.3 for Windows crashed that way). */
static void send_announce(bc_sender *s)
{
    char u[48];
    sb b;
    b.p = (char *)s->body; b.cap = sizeof s->body; b.len = 0; s->body[0] = 0;
    sb_s(&b, "v=0\r\no=iTunes "); sb_u(&b, s->session_id); sb_s(&b, " 0 IN IP4 ");
    sb_ip(&b, s->local_addr); sb_s(&b, "\r\ns=iTunes\r\nc=IN IP4 "); sb_ip(&b, s->host_addr);
    sb_s(&b, "\r\nt=0 0\r\nm=audio 0 RTP/AVP 96\r\na=rtpmap:96 AppleLossless\r\n"
             "a=fmtp:96 352 0 16 40 10 14 2 255 0 0 44100\r\n");
    uri(s, u, sizeof u);
    send_request(s, "ANNOUNCE", u, "application/sdp", s->body, b.len, NULL);
}

/* SETUP with our control and timing ports in the Transport header. */
static void send_setup(bc_sender *s)
{
    char u[48], extra[200];
    sb e;
    e.p = extra; e.cap = sizeof extra; e.len = 0; extra[0] = 0;
    sb_s(&e, "Transport: RTP/AVP/UDP;unicast;interleaved=0-1;mode=record;control_port=");
    sb_u(&e, s->local_ctl_port); sb_s(&e, ";timing_port="); sb_u(&e, s->local_tim_port);
    sb_s(&e, "\r\n");
    uri(s, u, sizeof u);
    send_request(s, "SETUP", u, NULL, NULL, 0, extra);
}

/* RECORD with the first seq and rtptime in RTP-Info. */
static void send_record(bc_sender *s)
{
    char u[48], extra[200];
    sb e;
    e.p = extra; e.cap = sizeof extra; e.len = 0; extra[0] = 0;
    sb_s(&e, "Range: npt=0-\r\nRTP-Info: seq="); sb_u(&e, s->seq);
    sb_s(&e, ";rtptime="); sb_u(&e, rtptime(s)); sb_s(&e, "\r\n");
    session_header(s, &e);
    uri(s, u, sizeof u);
    send_request(s, "RECORD", u, NULL, NULL, 0, extra);
}

/* Header lookup in a response head (case-insensitive key, which must be
 * given in lower case). Value trimmed of blanks and CR. */
static bc_bool header(const char *head, size_t hl, const char *key, char *out, size_t cap)
{
    size_t kl = strlen(key), i = 0;
    while (i < hl) {
        size_t e = i, j;
        while (e < hl && head[e] != '\n') e++;
        if (e - i > kl && head[i + kl] == ':') {
            for (j = 0; j < kl; j++) {
                char c = head[i + j];
                if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
                if (c != key[j]) break;
            }
            if (j == kl) {
                size_t a = i + kl + 1, z = e, n = 0;
                while (a < z && (head[a] == ' ' || head[a] == '\t')) a++;
                while (z > a && (head[z - 1] == '\r' || head[z - 1] == ' ')) z--;
                while (a < z && n + 1 < cap) out[n++] = head[a++];
                out[n] = 0;
                return BC_TRUE;
            }
        }
        i = e + 1;
    }
    return BC_FALSE;
}

/* Leading decimal digits to uint32; ok false on no digits or overflow. */
static uint32_t parse_u(const char *p, bc_bool *ok)
{
    uint32_t v = 0;
    *ok = BC_FALSE;
    if (*p < '0' || *p > '9') return 0;
    while (*p >= '0' && *p <= '9') {
        if (v > 429496728UL) return 0;
        v = v * 10 + (uint32_t)(*p++ - '0');
    }
    *ok = BC_TRUE;
    return v;
}

static void send_announce(bc_sender *s);
static void send_setup(bc_sender *s);
static void send_record(bc_sender *s);

/* Router for RTSP answers on the AP1 path and in-session requests: the
 * feedback bookkeeping, the 401 digest retry (once), refusals, and the
 * OPTIONS -> ANNOUNCE -> SETUP -> RECORD chain. */
static void handle_response(bc_sender *s, const char *method, int code,
                            const char *head, size_t hl)
{
    char v[200];
    if (strcmp(method, "FEEDBACK") == 0) { s->fb_missing = 0; return; }
    if (strcmp(method, "SET_PARAMETER") == 0 || strcmp(method, "TEARDOWN") == 0)
        return;
    if (strcmp(method, "POST") == 0) {           /* AP1 /feedback probe: 200 keeps it running */
        s->fb_missing = 0;
        if (code == 200) { if (!s->t[T_FEEDBACK].active) arm(s, T_FEEDBACK); }
        else disarm(s, T_FEEDBACK);
        return;
    }
    if (code == 401) {
        const char *wa;
        if (!s->password[0]) { fail(s, BC_ERR_AUTH_UNSUPPORTED, "The device requires a password"); return; }
        if (s->digest_retried) { fail(s, BC_ERR_AUTH_REFUSED, "The password was not accepted by the device"); return; }
        s->realm[0] = s->nonce[0] = 0;
        if (header(head, hl, "www-authenticate", v, sizeof v)) {
            const char *keys[2] = { "realm=\"", "nonce=\"" };
            char *dst[2] = { s->realm, s->nonce };
            size_t cap[2] = { sizeof s->realm, sizeof s->nonce };
            int k;
            for (k = 0; k < 2; k++) {
                wa = strstr(v, keys[k]);
                if (wa) {
                    size_t n = 0;
                    wa += strlen(keys[k]);
                    while (*wa && *wa != '"' && n + 1 < cap[k]) dst[k][n++] = *wa++;
                    dst[k][n] = 0;
                }
            }
        }
        if (!s->nonce[0]) { fail(s, BC_ERR_PROTOCOL, "The device password challenge could not be parsed"); return; }
        s->digest_retried = BC_TRUE;
        if (strcmp(method, "OPTIONS") == 0) send_options(s);
        else if (strcmp(method, "ANNOUNCE") == 0) send_announce(s);
        else if (strcmp(method, "SETUP") == 0) send_setup(s);
        else if (strcmp(method, "RECORD") == 0) send_record(s);
        else fail(s, BC_ERR_PROTOCOL, "The device password was required at an unexpected step");
        return;
    }
    if (code >= 200 && code < 300) s->digest_retried = BC_FALSE;    /* a later challenge gets its own try */
    if (code < 200 || code >= 300) {
        if (s->state == BC_ST_STREAMING && (strcmp(method, "RECORD") == 0 || strcmp(method, "FLUSH") == 0))
            return;
        {
            char m[64];
            sb b;
            b.p = m; b.cap = sizeof m; b.len = 0; m[0] = 0;
            sb_s(&b, "Device refused "); sb_s(&b, method); sb_s(&b, " (");
            sb_u(&b, (uint32_t)code); sb_s(&b, ")");
            fail(s, BC_ERR_PROTOCOL, m);
        }
        return;
    }
    if (strcmp(method, "OPTIONS") == 0) {
        send_announce(s);
    } else if (strcmp(method, "ANNOUNCE") == 0) {
        send_setup(s);
    } else if (strcmp(method, "SETUP") == 0) {
        const char *p;
        bc_bool ok;
        s->server_port = s->control_port = s->timing_port = 0;
        if (header(head, hl, "transport", v, sizeof v)) {
            for (p = v; *p; p++) {
                if (strncmp(p, "server_port=", 12) == 0) s->server_port = (uint16_t)parse_u(p + 12, &ok);
                else if (strncmp(p, "control_port=", 13) == 0) s->control_port = (uint16_t)parse_u(p + 13, &ok);
                else if (strncmp(p, "timing_port=", 12) == 0) s->timing_port = (uint16_t)parse_u(p + 12, &ok);
            }
        }
        if (!header(head, hl, "session", s->rtsp_session, sizeof s->rtsp_session) || !s->rtsp_session[0])
            strcpy(s->rtsp_session, "1");
        else {                          /* "id;timeout=60": the id only */
            char *semi = strchr(s->rtsp_session, ';');
            if (semi) *semi = 0;
        }
        if (!s->server_port) { fail(s, BC_ERR_PROTOCOL, "SETUP reply carried no server_port"); return; }
        send_record(s);
    } else if (strcmp(method, "RECORD") == 0) {
        if (s->state != BC_ST_STREAMING)
            start_streaming(s);
    }
}

/* ---------------------------------------------------- streaming: the beam waits for no one */

/* RTP sync packet (0xD4) on the control port: rtptime minus latency, the
 * matching NTP time, current rtptime. 0x90 marks the first one. */
static void send_sync(bc_sender *s, bc_bool first)
{
    uint8_t p[20];
    uint64_t ntp;
    uint32_t now;
    bc_endpoint to;
    if (!s->server_port || !s->control_port)
        return;
    ntp = ts2ntp(s->start_ts + s->frames_sent);
    now = rtptime(s);
    p[0] = first ? 0x90 : 0x80;
    p[1] = 0xD4;
    put_be16(p + 2, 7);
    bc_put_be32(p + 4, now - LATENCY);
    bc_put_be32(p + 8, (uint32_t)(ntp >> 32));
    bc_put_be32(p + 12, (uint32_t)ntp);
    bc_put_be32(p + 16, now);
    to.addr = s->host_addr;
    to.port = s->control_port;
    s->io->udp_send(s->io->ctx, BC_UDP_CONTROL, &to, p, 20);
}

/* Pull FRAMES stereo frames from the ring into dst, padding with silence.
 * dst is long-aligned (the caller's uint32_t buffer) */
static void fill_frames(bc_sender *s, int16_t *dst)
{
    static const union { uint16_t u; uint8_t b[2]; } endian = { 1 };
    uint32_t *tmp = s->frames_tmp;
    uint32_t got, i;
    if (endian.b[0] == 0) {
        /* big-endian: a ring frame (left in the high word) already is the
         * two samples in order, so read straight into the frame buffer */
        got = s->ring ? bc_ring_take(s->ring, (uint32_t *)(void *)dst, FRAMES) : 0;
        if (s->tone && got) bc_tone_run(s->tone, (uint32_t *)(void *)dst, got);
        i = got;
    } else {
        got = s->ring ? bc_ring_take(s->ring, tmp, FRAMES) : 0;
        if (s->tone && got) bc_tone_run(s->tone, tmp, got);
        for (i = 0; i < got; i++) {
            dst[2 * i] = (int16_t)(tmp[i] >> 16);
            dst[2 * i + 1] = (int16_t)(tmp[i] & 0xFFFF);
        }
    }
    /* An underrun is a gap in a running source: count the packet that ran
     * short after a full one, not the silence of a stream nobody feeds. */
    if (got < FRAMES && s->fed)
        s->st_underruns++;
    s->fed = got == FRAMES;
    for (; i < FRAMES; i++)
        dst[2 * i] = dst[2 * i + 1] = 0;
}

/* 0 for either value restores the default. */
void bc_sender_set_pacing(bc_sender *s, unsigned long interval_us, int max_per_tick)
{
    s->t[T_PACER].interval = interval_us ? interval_us : PACER_US;
    s->max_per_tick = max_per_tick > 0 ? max_per_tick : MAX_PKT_TICK;
}

void bc_sender_stats(const bc_sender *s, unsigned long *packets,
                     unsigned long *retransmits, unsigned long *underruns)
{
    if (s->cast_on) {
        bc_cast_stats(&s->cast, packets, underruns);
        *retransmits = 0;
        return;
    }
    *packets = s->st_packets;
    *retransmits = s->st_resent;
    *underruns = s->st_underruns;
}

/* Frames the wall clock says we should have sent minus what we did send
 * (what the pacer skipped after a stall never went out: it counts). */
unsigned long bc_sender_frames_behind(const bc_sender *s)
{
    uint64_t target, sent;
    if (s->cast_on) return bc_cast_frames_behind(&s->cast);
    if (s->state != BC_ST_STREAMING) return 0;
    target = (now_us((bc_sender *)s) - s->clock_start) * RATE / 1000000UL;
    sent = s->frames_sent - (uint64_t)s->st_skipped * FRAMES;
    return target > sent ? (unsigned long)(target - sent) : 0;
}

/* One RTP audio packet: 12-byte header (0xE0 marker on the first), then
 * ALAC, sealed and with tag + 8-byte nonce (AirPlay 2) or as it is
 * (AirPlay 1). This is where the magic happens, 125 times a second. */
static void send_audio_packet(bc_sender *s)
{
    uint32_t fbuf[FRAMES];
    int16_t *frames = (int16_t *)(void *)fbuf;
    /* built in its backlog slot: no copy afterwards for retransmits */
    int slot = s->seq & (BACKLOG - 1);
    uint8_t *p = s->backlog[slot];
    size_t len, pl;
    bc_endpoint to;

    fill_frames(s, frames);
    p[0] = 0x80;
    p[1] = s->first_audio ? 0xE0 : 0x60;
    put_be16(p + 2, s->seq);
    bc_put_be32(p + 4, rtptime(s));
    bc_put_be32(p + 8, s->session_id);
    pl = s->k->alac_pack(p + 12, frames);
    if (s->encrypt_audio) {
        bc_aead_packet ap;
        ap.data = p + 12;
        ap.len = pl;
        ap.aad = p + 4;
        ap.aad_len = 8;
        ap.tag = p + 12 + pl;
        bc_nonce_counter(ap.nonce, s->audio_nonce_hi, s->audio_nonce_lo);
        bc_aead_seal_batch(s->k, s->audio_key, &ap, 1);
        memcpy(p + 12 + pl + 16, ap.nonce + 4, 8);       /* trailing 8-byte nonce */
        if (++s->audio_nonce_lo == 0) s->audio_nonce_hi++;
        len = 12 + pl + 16 + 8;
    } else {
        len = 12 + pl;
    }
    to.addr = s->host_addr;
    to.port = s->server_port;
    s->io->udp_send(s->io->ctx, BC_UDP_AUDIO, &to, p, len);
    s->bl_len[slot] = (uint16_t)len;
    s->bl_seq[slot] = s->seq;
    s->first_audio = BC_FALSE;
    s->st_packets++;
    s->seq = (uint16_t)(s->seq + 1);
    s->frames_sent += FRAMES;
}

static void on_pacer(bc_sender *s)
{
    /* A packet goes out when its last frame is due. The due time advances
     * by 352/44100 s = 7981 us and 37900/44100 per packet, with adds only:
     * no 64-bit multiply or divide per tick (slow on a 68020, a trap on a
     * 68060). Bresenham would be proud. */
    uint64_t now = now_us(s);
    int n = 0;
    /* Far behind (the task was held up for more than half a second): what
     * is that late would reach the receiver after its own play time and
     * only cost a burst. Skip it: the timeline, the sequence and the ring
     * move on as if it had been sent, the receiver fills the gap. */
    if (now > s->pace_due + 500000UL) {
        uint32_t k = 0;
        while (now > s->pace_due + 100000UL) {
            s->pace_due += 7981;
            s->pace_rem += 37900;
            if (s->pace_rem >= 44100) { s->pace_rem -= 44100; s->pace_due++; }
            k++;
        }
        s->seq = (uint16_t)(s->seq + k);
        s->frames_sent += (uint64_t)k * FRAMES;
        if (s->ring) bc_ring_skip(s->ring, k * FRAMES);
        s->st_skipped += k;
    }
    while (now >= s->pace_due && n < s->max_per_tick) {
        send_audio_packet(s);
        s->pace_due += 7981;
        s->pace_rem += 37900;
        if (s->pace_rem >= 44100) { s->pace_rem -= 44100; s->pace_due++; }
        n++;
    }
}

/* Keep-alive and dead-receiver detection, one probe per T_FEEDBACK tick. */
static void send_feedback(bc_sender *s)
{
    if (s->state != BC_ST_STREAMING)
        return;
    /* a receiver that sleeps or was switched off answers no more: after
     * about 10 s (AirPlay 2) or two probes (AirPlay 1) the stream ends */
    if (s->fb_missing >= (s->ap2 ? 5 : 2)) {
        fail(s, BC_ERR_TIMEOUT, "The receiver stopped answering");
        return;
    }
    if (s->timing_seen >= 2 && now_us(s) - s->last_timing > TIMING_GONE_US) {
        fail(s, BC_ERR_TIMEOUT, "The receiver stopped answering (switched off or asleep)");
        return;
    }
    s->fb_missing++;
    if (s->ap2) {
        sb b;
        begin_req(s, &b, "POST", "/feedback", "RTSP/1.0");
        common_headers(s, &b, BC_FALSE);
        finish_req(s, &b, NULL, NULL, 0, BC_TRUE);
        pend_push(s, "FEEDBACK", BC_FALSE);
    } else {
        send_request(s, "POST", "/feedback", NULL, NULL, 0, NULL);
    }
}

/* Curtain up: reset the clock and the pacer, first sync, volume (AP2
 * defaults to 0 dB when none was set), feedback, metadata, launched(true). */
static void start_streaming(bc_sender *s)
{
    s->state = BC_ST_STREAMING;
    s->fb_missing = 0;
    s->timing_seen = 0;
    disarm(s, T_TIMEOUT);
    s->start_ts = ntp2ts(s->env->ntp_now(s->env->ctx));
    s->frames_sent = 0;
    s->first_audio = BC_TRUE;
    s->clock_start = now_us(s);
    s->pace_due = s->clock_start + 7981;
    s->pace_rem = 37900;
    send_sync(s, BC_TRUE);
    arm(s, T_SYNC);
    if (s->ap2 && !s->volume_pending) {
        s->volume_tenths = 0;
        s->volume_pending = BC_TRUE;
    }
    if (s->volume_pending)
        send_volume(s);
    arm(s, T_PACER);
    if (s->ap2) {
        s->t[T_FEEDBACK].interval = FEEDBACK_AP2_US;
        arm(s, T_FEEDBACK);
    } else {
        s->t[T_FEEDBACK].interval = FEEDBACK_AP1_US;
        send_request(s, "POST", "/feedback", NULL, NULL, 0, NULL);
    }
    send_metadata(s);
    logf_(s, BC_LOG_INFO, "AirPlay streaming to ", s->peer_name);
    if (s->ev.launched) s->ev.launched(s->ev.ctx, BC_TRUE);
}

/* ------------------------------------------------------------ input: what the receiver says */

/* Event channel: the receiver sends us RTSP requests in HAP frames. Decrypt
 * the frames, cut out complete requests, log their first line and answer
 * each with an encrypted 200 OK echoing the CSeq. */
static void on_event_data(bc_sender *s, const uint8_t *data, size_t n)
{
    if (s->state == BC_ST_IDLE || !s->have_ev_keys)
        return;
    if (s->ev_enc_len + n > sizeof s->ev_enc) { s->ev_enc_len = 0; return; }
    memcpy(s->ev_enc + s->ev_enc_len, data, n);
    s->ev_enc_len += n;
    while (s->ev_enc_len >= 2) {
        size_t len = (size_t)s->ev_enc[0] | ((size_t)s->ev_enc[1] << 8), need = 2 + len + 16;
        uint8_t nonce[12];
        if (need > sizeof s->ev_enc) { s->ev_enc_len = 0; return; }
        if (s->ev_enc_len < need) break;
        if (s->ev_plain_len + len > sizeof s->ev_plain)
            s->ev_plain_len = 0;        /* an event too long to keep: drop what was gathered */
        if (len > sizeof s->ev_plain) { /* skip this frame, but keep the counter in step */
            s->ev_recv++;
            memmove(s->ev_enc, s->ev_enc + need, s->ev_enc_len - need);
            s->ev_enc_len -= need;
            continue;
        }
        bc_nonce_counter(nonce, 0, s->ev_recv++);
        if (bc_aead_open1(s->k, s->ev_in, nonce, s->ev_enc, 2, s->ev_enc + 2, len,
                          s->ev_plain + s->ev_plain_len)) {
            s->ev_enc_len = 0;
            s->ev_plain_len = 0;
            return;
        }
        s->ev_plain_len += len;
        memmove(s->ev_enc, s->ev_enc + need, s->ev_enc_len - need);
        s->ev_enc_len -= need;
    }
    for (;;) {
        const char *pl = (const char *)s->ev_plain;
        size_t i, he = 0, total;
        char v[32], resp[96];
        uint32_t clen = 0;
        bc_bool ok, have_cseq;
        sb b;
        uint8_t frame[2 + 96 + 16], nonce[12];
        for (i = 0; i + 3 < s->ev_plain_len; i++)
            if (pl[i] == '\r' && pl[i + 1] == '\n' && pl[i + 2] == '\r' && pl[i + 3] == '\n') { he = i; break; }
        if (i + 3 >= s->ev_plain_len) break;
        if (header(pl, he, "content-length", v, sizeof v)) {
            clen = parse_u(v, &ok);
            if (!ok) clen = 0xFFFFFFFFUL;
        }
        total = he + 4 + clen;
        if (clen > sizeof s->ev_plain || total > sizeof s->ev_plain) {
            /* a body that could never fit: drop it now instead of letting it
             * block every event behind it until the buffer overflows */
            s->ev_plain_len = 0;
            break;
        }
        if (s->ev_plain_len < total) break;
        have_cseq = header(pl, he, "cseq", v, sizeof v);
        {                               /* what the receiver tells us (debug log) */
            char first[80];
            size_t k = 0;
            while (k < he && k < sizeof first - 1 && pl[k] != '\r') { first[k] = pl[k]; k++; }
            first[k] = 0;
            logf_(s, BC_LOG_DEBUG, "event from the receiver: ", first);
        }
        memmove(s->ev_plain, s->ev_plain + total, s->ev_plain_len - total);
        s->ev_plain_len -= total;
        b.p = resp; b.cap = sizeof resp; b.len = 0; resp[0] = 0;
        sb_s(&b, "RTSP/1.0 200 OK\r\nServer: AirTunes/550.10\r\n");
        if (have_cseq) { sb_s(&b, "CSeq: "); sb_s(&b, v); sb_s(&b, "\r\n"); }
        sb_s(&b, "\r\n");
        frame[0] = (uint8_t)b.len;
        frame[1] = (uint8_t)(b.len >> 8);
        bc_nonce_counter(nonce, 0, s->ev_send++);
        bc_aead_seal(s->k, s->ev_out, nonce, frame, 2, (const uint8_t *)resp, b.len, frame + 2);
        s->io->tcp_send(s->io->ctx, BC_TCP_EVENT, frame, 2 + b.len + 16);
    }
}

/* Control channel input: decrypt HAP frames if needed, cut the stream into
 * complete answers, match each to its pending request by CSeq, and route
 * it to the pairing/plist or the RTSP handler. */
static void on_control_data(bc_sender *s, const uint8_t *data, size_t n)
{
    if (s->state == BC_ST_IDLE)         /* a late answer after stop(): nothing waits for it */
        return;
    if (!s->ctl_enc) {
        if (s->rx_len + n > sizeof s->rx) { fail(s, BC_ERR_PROTOCOL, "Oversized RTSP response from the receiver"); return; }
        memcpy(s->rx + s->rx_len, data, n);
        s->rx_len += n;
    } else {
        if (s->enc_len + n > sizeof s->enc) { fail(s, BC_ERR_PROTOCOL, "Oversized RTSP response from the receiver"); return; }
        memcpy(s->enc + s->enc_len, data, n);
        s->enc_len += n;
        while (s->enc_len >= 2) {
            size_t len = (size_t)s->enc[0] | ((size_t)s->enc[1] << 8), need = 2 + len + 16;
            uint8_t nonce[12];
            if (s->enc_len < need) break;
            if (s->rx_len + len > sizeof s->rx) { fail(s, BC_ERR_PROTOCOL, "Oversized RTSP response from the receiver"); return; }
            bc_nonce_counter(nonce, 0, s->ctl_recv++);
            if (bc_aead_open1(s->k, s->ctl_in, nonce, s->enc, 2, s->enc + 2, len, s->rx + s->rx_len)) {
                fail(s, BC_ERR_CRYPTO, "encrypted control channel authentication failed");
                return;
            }
            s->rx_len += len;
            memmove(s->enc, s->enc + need, s->enc_len - need);
            s->enc_len -= need;
        }
    }
    for (;;) {
        const char *rx = (const char *)s->rx;
        size_t i, he, total, sl;
        char v[32], method[16];
        uint32_t clen = 0;
        int code;
        bc_bool ok, http;
        for (i = 0; i + 3 < s->rx_len; i++)
            if (rx[i] == '\r' && rx[i + 1] == '\n' && rx[i + 2] == '\r' && rx[i + 3] == '\n') break;
        if (i + 3 >= s->rx_len) return;
        he = i;
        if (header(rx, he, "content-length", v, sizeof v)) {
            clen = parse_u(v, &ok);
            if (!ok) clen = 0;
        }
        /* a body that cannot fit is refused before the sum can wrap (32-bit size_t) */
        if (clen > sizeof s->rx - he - 4) { fail(s, BC_ERR_PROTOCOL, "Oversized RTSP response from the receiver"); return; }
        if (s->rx_len < he + 4 + clen) return;
        total = he + 4 + clen;
        for (sl = 0; sl < he && rx[sl] != '\r' && rx[sl] != '\n'; sl++) ;
        if (sl < 9 || (strncmp(rx, "RTSP/", 5) && strncmp(rx, "HTTP/", 5)) || s->pend_count == 0) {
            memmove(s->rx, s->rx + total, s->rx_len - total);
            s->rx_len -= total;
            continue;
        }
        {
            const char *sp = memchr(rx, ' ', sl);
            code = sp ? (int)parse_u(sp + 1, &ok) : 0;
        }
        /* match the answer by its CSeq: requests the receiver did not answer
         * (an ignored /feedback probe, say) are dropped, so a later answer
         * is not taken for theirs */
        if (header(rx, he, "cseq", v, sizeof v)) {
            uint32_t cs = parse_u(v, &ok);
            int k, found = -1;
            for (k = 0; ok && k < s->pend_count; k++)
                if (s->pend[(s->pend_head + k) % PENDING_MAX].cseq == cs) { found = k; break; }
            if (found < 0) {                 /* an answer to nothing we wait for */
                memmove(s->rx, s->rx + total, s->rx_len - total);
                s->rx_len -= total;
                continue;
            }
            s->pend_head = (s->pend_head + found) % PENDING_MAX;
            s->pend_count -= found;
        }
        strcpy(method, s->pend[s->pend_head].method);
        http = s->pend[s->pend_head].http;
        s->pend_head = (s->pend_head + 1) % PENDING_MAX;
        s->pend_count--;
        /* hand the head and body over; the buffer is shifted afterwards, so
         * copy the body out first (handlers may send and receive again). */
        if (http) {
            memcpy(s->copy, s->rx + he + 4, clen);
            memmove(s->rx, s->rx + total, s->rx_len - total);
            s->rx_len -= total;
            on_pairing_response(s, code, s->copy, clen);
        } else {
            memcpy(s->copy, rx, he);
            memmove(s->rx, s->rx + total, s->rx_len - total);
            s->rx_len -= total;
            handle_response(s, method, code, (const char *)s->copy, he);
        }
        if (s->state == BC_ST_IDLE)
            return;
    }
}

/* Control channel up: learn our own address (for the URI) and start auth. */
void bc_sender_on_tcp_connected(bc_sender *s, bc_tcp ch, const bc_endpoint *local,
                                const bc_endpoint *peer)
{
    if (s->cast_on) { bc_cast_on_tcp_connected(&s->cast, ch, local); return; }
    if (ch != BC_TCP_CONTROL)
        return;
    if (s->state != BC_ST_CONNECTING)
        return;
    s->tcp_up = BC_TRUE;
    s->local_addr = local->addr;
    s->host_addr = peer->addr;
    begin_auth(s);
}

void bc_sender_on_tcp_failed(bc_sender *s, bc_tcp ch, const char *reason)
{
    if (s->cast_on) { bc_cast_on_tcp_failed(&s->cast, ch, reason); return; }
    if (ch != BC_TCP_CONTROL)
        return;
    if (s->state != BC_ST_IDLE)
        fail(s, BC_ERR_CONNECT, reason ? reason : "connection failed");
}

void bc_sender_on_tcp_data(bc_sender *s, bc_tcp ch, const uint8_t *data, size_t len)
{
    if (s->cast_on) bc_cast_on_tcp_data(&s->cast, ch, data, len);
    else if (ch == BC_TCP_CONTROL)
        on_control_data(s, data, len);
    else if (ch == BC_TCP_EVENT)
        on_event_data(s, data, len);
}

/* An error close goes through fail(); a FIN cleans up here and reports
 * failure only if we were still starting. The event channel just logs. */
void bc_sender_on_tcp_closed(bc_sender *s, bc_tcp ch, const char *reason)
{
    bc_bool starting;
    if (s->cast_on) { bc_cast_on_tcp_closed(&s->cast, ch, reason); return; }
    if (ch != BC_TCP_CONTROL) {
        if (s->state == BC_ST_STREAMING || s->state == BC_ST_HANDSHAKE)
            logf_(s, BC_LOG_WARN, "AirPlay 2 event channel closed", reason ? reason : NULL);
        return;
    }
    s->tcp_up = BC_FALSE;
    if (s->state == BC_ST_IDLE)
        return;
    if (reason) { fail(s, BC_ERR_CLOSED, reason); return; }
    starting = s->state != BC_ST_STREAMING;
    s->state = BC_ST_IDLE;
    s->waiting_pin = BC_FALSE;
    stop_timers(s);
    release_sockets(s);
    free_srp(s);
    clear_backlog(s);
    logf_(s, BC_LOG_INFO, "AirPlay connection closed by the device", NULL);
    if (starting && s->ev.failed) s->ev.failed(s->ev.ctx, BC_ERR_CLOSED, "Connection closed by the device");
    if (starting && s->ev.launched) s->ev.launched(s->ev.ctx, BC_FALSE);
    if (s->ev.closed) s->ev.closed(s->ev.ctx);
}

/* UDP input: retransmit requests (0x55) on the control port are served
 * from the backlog as 0xD6 packets; timing requests get an NTP reply
 * (0xD3) with the request's send time echoed back. */
void bc_sender_on_udp(bc_sender *s, bc_udp sock, const uint8_t *dg, size_t n,
                      const bc_endpoint *from)
{
    if (s->state == BC_ST_IDLE || s->cast_on)
        return;
    if (s->state != BC_ST_STREAMING) {     /* who knocks during the handshake */
        char m[48];
        sb b;
        b.p = m; b.cap = sizeof m; b.len = 0; m[0] = 0;
        sb_s(&b, "UDP in during handshake, socket "); sb_u(&b, (uint32_t)sock);
        sb_s(&b, ", "); sb_u(&b, (uint32_t)n); sb_s(&b, " bytes");
        logf_(s, BC_LOG_DEBUG, "AirPlay ", m);
    }
    if (sock == BC_UDP_CONTROL) {
        uint16_t lost, count, i;
        if (n < 8 || (dg[1] & 0x7F) != 0x55)
            return;
        if (from->addr != s->host_addr)     /* only the receiver may ask */
            return;
        lost = (uint16_t)((dg[4] << 8) | dg[5]);
        count = (uint16_t)((dg[6] << 8) | dg[7]);
        /* at most 32 a request (46 KB): more in one go would starve the pacer;
         * a receiver that still misses packets asks again */
        for (i = 0; i < count && i < 32; i++) {
            uint16_t sq = (uint16_t)(lost + i);
            int slot = sq & (BACKLOG - 1);
            if (s->bl_seq[slot] != sq)
                continue;
            s->pkt[0] = 0x80;
            s->pkt[1] = 0xD6;
            put_be16(s->pkt + 2, sq);
            memcpy(s->pkt + 4, s->backlog[slot], s->bl_len[slot]);
            s->io->udp_send(s->io->ctx, BC_UDP_CONTROL, from, s->pkt, 4 + (size_t)s->bl_len[slot]);
            s->st_resent++;
        }
    } else if (sock == BC_UDP_TIMING) {
        uint8_t r[32];
        uint64_t now;
        if (n < 32)
            return;
        {
            uint64_t t = now_us(s);
            if (s->timing_seen && t - s->last_timing > 4000000UL)
                logf_(s, BC_LOG_DEBUG, "timing requests came back after a gap", NULL);
            s->last_timing = t;
            if (s->timing_seen < 1000) s->timing_seen++;
            if (s->timing_seen == 1 || s->timing_seen % 30 == 0)
                logf_(s, BC_LOG_DEBUG, "timing request from the receiver", NULL);
        }
        now = s->env->ntp_now(s->env->ctx);
        r[0] = dg[0];
        r[1] = 0xD3;
        put_be16(r + 2, 7);
        bc_put_be32(r + 4, 0);
        memcpy(r + 8, dg + 24, 8);
        bc_put_be32(r + 16, (uint32_t)(now >> 32));
        bc_put_be32(r + 20, (uint32_t)now);
        bc_put_be32(r + 24, (uint32_t)(now >> 32));
        bc_put_be32(r + 28, (uint32_t)now);
        s->io->udp_send(s->io->ctx, BC_UDP_TIMING, from, r, 32);
    }
}

/* The vertical blank of the sender: fire every due timer in fixed order,
 * stop as soon as one of them ended the session. */
void bc_sender_tick(bc_sender *s)
{
    uint64_t now = now_us(s);
    int i;
    static const int order[T_COUNT] = { T_TIMEOUT, T_PIN, T_FEEDBACK, T_SYNC, T_PACER };
    if (s->cast_on) { bc_cast_tick(&s->cast); return; }
    for (i = 0; i < T_COUNT; i++) {
        timer *t = &s->t[order[i]];
        if (!t->active || t->due > now)
            continue;
        if (t->repeating) t->due = now + t->interval;
        else t->active = BC_FALSE;
        switch (order[i]) {
        case T_TIMEOUT:
            if (!s->waiting_pin && s->state != BC_ST_IDLE && s->state != BC_ST_STREAMING) {
                char m[64];
                sb b;
                b.p = m; b.cap = sizeof m; b.len = 0; m[0] = 0;
                sb_s(&b, "handshake TIMEOUT, state="); sb_u(&b, (uint32_t)s->state);
                sb_s(&b, " pairStage="); sb_u(&b, (uint32_t)s->stage);
                logf_(s, BC_LOG_WARN, "AirPlay ", m);
                if (s->stage == ST_AP2_SESSION)    /* paired fine, then silence: the Mac dialog */
                    fail(s, BC_ERR_TIMEOUT, "The receiver did not start the session "
                         "(a Mac waits for Accept on its screen)");
                else
                    fail(s, BC_ERR_TIMEOUT, "Timed out waiting for the device");
            }
            break;
        case T_PIN:
            if (s->waiting_pin) {
                char m[160];
                sb b;
                b.p = m; b.cap = sizeof m; b.len = 0; m[0] = 0;
                sb_s(&b, "No PIN was entered. Switch "); sb_s(&b, s->peer_name);
                sb_s(&b, " on and make sure its screen shows the AirPlay code, then try again.");
                s->waiting_pin = BC_FALSE;
                fail(s, BC_ERR_TIMEOUT, m);
            }
            break;
        case T_FEEDBACK: send_feedback(s); break;
        case T_SYNC:
            /* also here: an AirPlay 1 receiver that never answered the
             * feedback probe has no feedback timer to notice it is gone */
            if (s->state == BC_ST_STREAMING && s->timing_seen >= 2 && now - s->last_timing > TIMING_GONE_US) {
                fail(s, BC_ERR_TIMEOUT, "The receiver stopped answering (switched off or asleep)");
                break;
            }
            send_sync(s, BC_FALSE);
            break;
        case T_PACER: on_pacer(s); break;
        }
        if (s->state == BC_ST_IDLE)
            return;
    }
}

/* Earliest armed timer, so the host can sleep exactly that long. */
long bc_sender_next_deadline_us(const bc_sender *s)
{
    uint64_t now = s->env->now_us(s->env->ctx), best = 0;
    bc_bool any = BC_FALSE;
    int i;
    if (s->cast_on) return bc_cast_next_deadline_us(&s->cast);
    for (i = 0; i < T_COUNT; i++) {
        if (!s->t[i].active) continue;
        if (!any || s->t[i].due < best) best = s->t[i].due;
        any = BC_TRUE;
    }
    if (!any) return -1;
    return best <= now ? 0 : (long)(best - now);
}
