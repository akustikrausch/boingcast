/* bc_cx.c - BoingCast as a commodity, the resident that lives quietly in
 * the background until you call it: broker (Exchange: show, hide, enable,
 * disable, quit), hotkey, and the ARexx port BOINGCAST for the scripters.
 * One main loop juggles commodity messages, ARexx, the GUI, the mirror and
 * the engine without ever blocking on any of them.
 *
 * ARexx commands (result in RESULT when OPTIONS RESULTS is on):
 *   LIST                  receivers found on the network, one per line
 *   CONNECT <name|addr>   pair if needed and start streaming
 *   PLAY <file.wav>       stream a WAV (44.1 kHz, 16 bit) to the receiver
 *   PIN <code>            the code an Apple TV shows
 *   STOP                  stop streaming
 *   VOLUME <0..100>       volume; without a number: the current one
 *   STATUS                idle / connecting to X / streaming to X ...
 *   INFO                  everything at once, one key=value per line
 *   TITLE <text>          what the TV shows at the next Google Cast connection
 *   MIRROR ON|OFF         also play on this Amiga; without argument: the state
 *   VERSION               the version number
 *   SHOW                  open the main window
 *   SETTINGS              open the settings window
 *   ABOUT [1-4]           open the About window (at a page)
 *   HELP [node]           open the manual (at a node)
 *   UITEST PIN|PAIRING|ERROR|ADDRESS|CLOSE   open a requester with sample data (look tests)
 *   QUIT                  end BoingCast
 * The frontend (bc_gui.c): title-bar button (tooltype BUTTON=NO hides it),
 * popup, requesters, Tools menu item, About window. The engine and its
 * buffers exist only while a receiver is connected. */
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/ports.h>
#include <dos/dos.h>
#include <libraries/commodities.h>
#include <rexx/storage.h>
#include <rexx/rxslib.h>
#include <intuition/intuition.h>
#include <workbench/startup.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/commodities.h>
#include <proto/rexxsyslib.h>
#include <proto/intuition.h>
#include <proto/icon.h>
#include <clib/alib_protos.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "../engine/bc_engine.h"
#include "../audio/bc_tone.h"
#include "bc_cx.h"
#include "bc_gui.h"
#include "bc_mirror.h"
#include "bc_offload.h"
#include "bc_hippo.h"
#include "../core/bc_title.h"
#include "../crypto/bc_dispatch.h"
#include "../crypto/bc_hash.h"
#include "../host/amiga/bc_zz9k.h"
#include "../crypto/bc_zzcrypto.h"
#include "bc_strings.h"
#include "../bc_version.h"

struct Library *CxBase;
struct Library *IconBase;
struct RxsLib *RexxSysBase;
struct IntuitionBase *IntuitionBase;

#define SEARCH_EVERY_US 60000000UL     /* main window open and idle: look again */
#define EVT_POPKEY 1
#define PORT_NAME "BOINGCAST"

#define MAX_MANUAL 8

/* A receiver added by hand, for networks where mDNS stays silent. kind:
 * 0 PIN, 1 transient, 2 none, 4 Google Cast, anything else password (see
 * merge_manual()). */
typedef struct manual {
    char name[64], addr[64];
    int port, kind;
} manual;

/* Everything the commodity knows, in one static block. */
typedef struct cx {
    bc_host *h;
    bc_engine *eng;
    bc_gui *gui;
    manual man[MAX_MANUAL];
    int nman;
    char how[48], connected[64], hotkey[40], playing[160];
    char title[BC_TITLE_MAX];           /* ARexx TITLE, Latin-1 */
    char pending_play[256];             /* a dropped file, played once streaming */
    bc_engine_state shown;
    int volume;
    unsigned long last_update;
    int local_unit;             /* settings: mirror output (BC_MIRROR_...), -1 = none */
    ULONG local_mode;           /* with BC_MIRROR_MODE: the AHI audio mode */
    bc_bool local_sync, mirror_on;
    bc_bool mirror_failed;      /* the output would not open: not again until something changes */
    bc_settings set;            /* the settings window's values */
    CxObj *hk;                  /* the hotkey */
    char window[40];            /* saved main window geometry */
    bc_mirror *mirror;
    struct MsgPort *cxport, *rexx;
    CxObj *broker;
    bc_bool enabled, quit, want_pin;
    uint64_t volume_save_at;            /* the volume goes to disk once the slider rests */
    int bass, treble;                   /* dB, for the receiver */
    uint64_t tone_save_at;
    bc_ring sink;                       /* "always": a ring for the driver when no engine has one */
    uint32_t sink_store[1];
    bc_bool sink_up, mirror_sync;
    bc_bool pin_shown, bar_shown;       /* the code requester / the progress bar was opened */
    char status[160], last_error[200];
    uint64_t searched;                  /* when the last search began (us) */
    bc_search *srch;                    /* a search in steps, or NULL */
    char search_for[64];                /* connect to this one when it ends */
    bc_mdns_receiver rs[16];
    int nrs;
    bc_bool paired[16];         /* a stored pairing per rs[], read when the list changes */
    bc_bool paired_dirty;
    char result[1024];
} cx;

/* Engine error code to the catalog string that explains it. */
static int error_msg(bc_error e)
{
    switch (e) {
    case BC_ERR_NOMEM: return MSG_ERR_NOMEM;
    case BC_ERR_NO_SOCKETS: return MSG_ERR_NO_SOCKETS;
    case BC_ERR_CONNECT: return MSG_ERR_CONNECT;
    case BC_ERR_CLOSED: return MSG_ERR_CLOSED;
    case BC_ERR_TIMEOUT: return MSG_ERR_TIMEOUT;
    case BC_ERR_AUTH_REFUSED: return MSG_ERR_AUTH_REFUSED;
    case BC_ERR_SESSION_REFUSED: return MSG_ERR_SESSION_REFUSED;
    case BC_ERR_PIN_WRONG: return MSG_ERR_PIN_WRONG;
    case BC_ERR_AUTH_UNSUPPORTED: return MSG_ERR_AUTH_UNSUPPORTED;
    case BC_ERR_CRYPTO: return MSG_ERR_CRYPTO;
    case BC_ERR_NET_TOO_SLOW: return MSG_ERR_NET_TOO_SLOW;
    case BC_ERR_CPU_TOO_SLOW: return MSG_ERR_CPU_TOO_SLOW;
    default: return MSG_ERR_PROTOCOL;
    }
}

/* ---- engine callbacks: route PIN requests, pairing progress and failures
 * to the GUI (or, without one, to the ARexx side). Network-ish failures
 * (timeout, connect, closed, a turned-down session) get a Retry button. */
static void on_pin(void *c)
{
    cx *x = (cx *)c;
    if (x->gui) { bc_gui_ask_pin(x->gui, x->connected); x->pin_shown = BC_TRUE; }
    else x->want_pin = BC_TRUE;
}
static void on_progress(void *c, int pct)
{
    cx *x = (cx *)c;
    if (x->gui) { bc_gui_pairing(x->gui, x->connected, pct); x->bar_shown = BC_TRUE; }
}
static void on_failed(void *c, bc_error e, const char *d)
{
    cx *x = (cx *)c;
    strncpy(x->last_error, d ? d : "", sizeof x->last_error - 1);
    if (x->gui) {
        bc_gui_pairing(x->gui, NULL, -1);
        if (e == BC_ERR_TIMEOUT || e == BC_ERR_CONNECT || e == BC_ERR_CLOSED || e == BC_ERR_SESSION_REFUSED)
            bc_gui_error_retry(x->gui, error_msg(e), d);
        else
            bc_gui_error(x->gui, error_msg(e), d);
    }
}

/* Manual receivers: ENVARC:BoingCast/receivers, "name\taddr\tport\tkind" lines.
 * At most MAX_MANUAL; lines without all four fields are skipped. */
static void load_manual(cx *x)
{
    const bc_env *env = bc_host_env(x->h);
    static uint8_t buf[2048];
    long n = env->store_get(env->ctx, "receivers", buf, sizeof buf - 1);
    char *p, *line;
    x->nman = 0;
    if (n <= 0) return;
    buf[n] = 0;
    for (line = (char *)buf; line && *line && x->nman < MAX_MANUAL; line = p) {
        char *f[4];
        int k = 0;
        p = strchr(line, '\n');
        if (p) *p++ = 0;
        f[0] = line;
        while (k < 3 && f[k] && (f[k + 1] = strchr(f[k], '\t')) != NULL) { *f[k + 1]++ = 0; k++; }
        if (k == 3) {
            manual *m = &x->man[x->nman++];
            strncpy(m->name, f[0], sizeof m->name - 1);
            strncpy(m->addr, f[1], sizeof m->addr - 1);
            m->port = atoi(f[2]);
            m->kind = atoi(f[3]);
        }
    }
}

/* One setting is one small file in the store; load_setting() strips the
 * trailing newline a hand edit may have left. */
static void save_setting(cx *x, const char *name, const char *value)
{
    const bc_env *env = bc_host_env(x->h);
    env->store_put(env->ctx, name, (const uint8_t *)value, strlen(value));
}

static int load_setting(cx *x, const char *name, char *out, size_t cap)
{
    const bc_env *env = bc_host_env(x->h);
    long n = env->store_get(env->ctx, name, (uint8_t *)out, cap - 1);
    if (n <= 0) { out[0] = 0; return -1; }
    out[n] = 0;
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = 0;
    return 0;
}

/* the stored pairing for a receiver: ENV(ARC):BoingCast/creds-a.b.c.d */
static void creds_name(char *out, const char *dir, uint32_t ip)
{
    sprintf(out, "%s/creds-%lu.%lu.%lu.%lu", dir, (unsigned long)(ip >> 24), (unsigned long)((ip >> 16) & 255),
            (unsigned long)((ip >> 8) & 255), (unsigned long)(ip & 255));
}

/* Only ENVARC: is asked: a Lock() is enough, the file is not read. */
static bc_bool has_creds(uint32_t ip)
{
    char p[80];
    BPTR l;
    if (!ip) return BC_FALSE;
    creds_name(p, "ENVARC:BoingCast", ip);
    l = Lock((STRPTR)p, ACCESS_READ);
    if (l) { UnLock(l); return BC_TRUE; }
    return BC_FALSE;
}

/* Unpair one receiver: delete its file in ENV: and ENVARC:. */
static void forget_creds(uint32_t ip)
{
    char p[80];
    creds_name(p, "ENV:BoingCast", ip);
    DeleteFile((STRPTR)p);
    creds_name(p, "ENVARC:BoingCast", ip);
    DeleteFile((STRPTR)p);
}

/* Unpair everything: every creds-#? in ENV: and ENVARC: (up to 16 per
 * directory per call). */
static void forget_all_creds(void)
{
    static const char *dirs[2] = { "ENV:BoingCast/creds-#?", "ENVARC:BoingCast/creds-#?" };
    int i;
    for (i = 0; i < 2; i++) {
        struct AnchorPath *ap = (struct AnchorPath *)AllocVec(sizeof *ap + 256, MEMF_CLEAR);
        LONG e;
        static char found[16][300];
        int n = 0, k;
        if (!ap) return;
        ap->ap_Strlen = 256;
        /* the names first, then delete: not under the scan's feet */
        for (e = MatchFirst((STRPTR)dirs[i], ap); e == 0 && n < 16; e = MatchNext(ap)) {
            strncpy(found[n], (const char *)ap->ap_Buf, sizeof found[n] - 1);
            found[n][sizeof found[n] - 1] = 0;
            n++;
        }
        MatchEnd(ap);
        FreeVec(ap);
        for (k = 0; k < n; k++) DeleteFile((STRPTR)found[k]);
    }
}

/* which receivers have a stored pairing: only when the list or a pairing
 * changes, not on every GUI update (that would touch the disk each second) */
static void refresh_paired(cx *x)
{
    int i;
    for (i = 0; i < x->nrs && i < 16; i++) x->paired[i] = has_creds(x->rs[i].ip);
}

/* Write the manual list back in load_manual()'s format. */
static void save_manual(cx *x)
{
    const bc_env *env = bc_host_env(x->h);
    static char buf[2048];
    size_t n = 0;
    int i;
    for (i = 0; i < x->nman && n + 160 < sizeof buf; i++)
        n += (size_t)sprintf(buf + n, "%s\t%s\t%d\t%d\n", x->man[i].name, x->man[i].addr, x->man[i].port, x->man[i].kind);
    env->store_put(env->ctx, "receivers", (const uint8_t *)buf, n);
}

/* Add the manual receivers to the list (those not found by mDNS, matched
 * by name), skipping any whose address will not resolve. */
static void merge_manual(cx *x)
{
    int i, j;
    for (i = 0; i < x->nman && x->nrs < 16; i++) {
        bc_mdns_receiver *r;
        uint32_t ip;
        for (j = 0; j < x->nrs; j++)
            if (!strcmp(x->rs[j].name, x->man[i].name)) break;
        if (j < x->nrs || bc_host_resolve(x->h, x->man[i].addr, &ip)) continue;
        r = &x->rs[x->nrs++];
        memset(r, 0, sizeof *r);
        strncpy(r->name, x->man[i].name, sizeof r->name - 1);
        strcpy(r->model, "manual");
        r->ip = ip;
        r->raop_port = (uint16_t)x->man[i].port;
        r->airplay2 = x->man[i].kind <= 1;
        r->auth = x->man[i].kind == 0 ? BC_AUTH_PIN : x->man[i].kind == 1 ? BC_AUTH_TRANSIENT :
                  x->man[i].kind == 2 ? BC_AUTH_NONE : x->man[i].kind == 4 ? BC_AUTH_CAST : BC_AUTH_PASSWORD;
        if (r->auth == BC_AUTH_CAST) r->cast_port = (uint16_t)x->man[i].port;
    }
}

/* ASCII case-insensitive compare: ARexx users SHOUT, receivers do not. */
static int ieq(const char *a, const char *b)
{
    while (*a && *b) {
        char p = *a++, q = *b++;
        if (p >= 'a' && p <= 'z') p = (char)(p - 32);
        if (q >= 'a' && q <= 'z') q = (char)(q - 32);
        if (p != q) return 0;
    }
    return *a == *b;
}

static void gui_info(cx *x);

/* The engine and its buffers are only built when needed (see the header):
 * bring it up on demand, with the remembered volume. */
static bc_bool engine_up(cx *x)
{
    bc_engine_events ev;
    if (x->eng) return BC_TRUE;
    memset(&ev, 0, sizeof ev);
    ev.ctx = x;
    ev.pin_wanted = on_pin;
    ev.progress = on_progress;
    ev.failed = on_failed;
    x->eng = bc_engine_open(x->h, &ev);
    if (x->eng) x->sink_up = BC_FALSE;  /* the engine hangs out its own ring now */
    if (x->eng && x->volume >= 0) bc_engine_set_volume(x->eng, x->volume);
    if (x->eng) bc_engine_set_tone(x->eng, x->bass, x->treble);
    return x->eng != NULL;
}

/* Unhook the mirror ring from the driver first, then close the output. */
static void mirror_down(cx *x)
{
    if (x->mirror) {
        bc_host_publish_mirror(x->h, NULL);
        bc_mirror_close(x->mirror);
        x->mirror = NULL;
    }
}

/* the mirror runs while streaming and switched on; an output that failed
 * to open is not retried until the wish goes away and comes back */
static void mirror_check(cx *x)
{
    bc_bool streaming = x->eng && bc_engine_state_of(x->eng) == BC_ENG_STREAMING;
    bc_bool want = x->mirror_on && x->local_unit >= 0 && (streaming || x->set.local_always);
    bc_bool sync = x->local_sync && streaming;  /* in step with a receiver only when there is one */
    /* without an engine nobody hangs a ring out for the AHI driver: one that
     * holds a single frame does, and the driver's copy goes to the mirror */
    if (want && !x->eng && !x->sink_up) {
        bc_ring_init(&x->sink, x->sink_store, 1);
        bc_host_publish_ring(x->h, &x->sink);
        x->sink_up = BC_TRUE;
    } else if (x->sink_up && (!want || x->eng)) {
        if (!x->eng) bc_host_publish_ring(x->h, NULL);
        x->sink_up = BC_FALSE;
    }
    if (x->mirror && bc_mirror_failed(x->mirror)) {   /* the output would not open */
        mirror_down(x);
        x->mirror_failed = BC_TRUE;
    }
    if (x->mirror && x->mirror_sync != sync) mirror_down(x);    /* the delay changes with the stream */
    if (want && !x->mirror && !x->mirror_failed && !(x->local_unit == BC_MIRROR_MODE && bc_mirror_busy())) {
        x->mirror = bc_mirror_open(x->local_unit, x->local_mode, sync, x->set.local_offset);
        x->mirror_sync = sync;
        if (x->mirror) bc_host_publish_mirror(x->h, bc_mirror_ring(x->mirror));
        else x->mirror_failed = BC_TRUE;
    } else if (!want && x->mirror) {
        mirror_down(x);
    }
    if (!want) x->mirror_failed = BC_FALSE;
}

/* Mirror first, then the engine: give the memory back while idle. */
static void engine_down(cx *x)
{
    mirror_down(x);
    if (x->eng) {
        bc_engine_close(x->eng);
        x->eng = NULL;
    }
}

/* What the TV shows with Google Cast: the file about to be played, the
 * TITLE a script set, or HippoPlayer's module (see bc_engine_set_title). */
static void title_update(cx *x)
{
    char t[BC_TITLE_MAX];
    if (!x->eng) return;
    if (x->set.titles == 0) { bc_engine_set_title(x->eng, NULL); return; }
    if (x->pending_play[0]) bc_title_from_path(t, sizeof t, x->pending_play);
    else bc_title_clean(t, sizeof t, x->title[0] ? x->title : bc_hippo_name());
    bc_engine_set_title(x->eng, t);
}

/* ---- the receiver search. GUI searches run in steps from the main loop
 * (search_start, search_poll), LIST and CONNECT over ARexx wait for theirs. */

/* A search filled x->rs with n receivers: add the manual ones. An engine
 * left over from a closed session goes, and gives its memory back. */
static void search_done(cx *x, int n)
{
    x->nrs = n;
    merge_manual(x);
    x->paired_dirty = BC_TRUE;
    if (x->eng && bc_engine_state_of(x->eng) == BC_ENG_IDLE) engine_down(x);
}

/* The blocking form. -1 when the network cannot be searched. */
static int search_now(cx *x)
{
    char how[48];
    int n = bc_browse(x->h, NULL, x->rs, 16, how, sizeof how);
    if (n < 0) return -1;               /* the old list stays */
    strcpy(x->how, how);
    search_done(x, n);
    return 0;
}

/* Forget a running search and the connect that waits for it; the list
 * stays as it was. */
static void search_cancel(cx *x)
{
    bc_search_end(x->srch);
    x->srch = NULL;
    x->search_for[0] = 0;
}

/* Begin a search, unless one runs already or something plays. */
static void search_start(cx *x)
{
    if (x->srch || (x->eng && bc_engine_state_of(x->eng) != BC_ENG_IDLE)) return;
    x->searched = bc_host_env(x->h)->now_us(bc_host_env(x->h)->ctx);   /* also on failure: no retry storm */
    x->srch = bc_search_start(x->h, NULL);
}

/* LOOK_WAIT searches on the spot for a name that is not in the list (ARexx
 * wants its answer), LOOK_LATER starts a search and connects when it ends,
 * LOOK_NO has searched already. */
enum { LOOK_NO, LOOK_WAIT, LOOK_LATER };
static int do_connect(cx *x, const char *who, int look);

/* The search is over: the new list, and the connect that waited for it. */
static void search_finish(cx *x)
{
    char who[sizeof x->search_for];
    int n = bc_search_result(x->srch, x->rs, 16, x->how, sizeof x->how);
    strcpy(who, x->search_for);
    search_cancel(x);
    search_done(x, n);
    gui_info(x);
    if (who[0]) {
        do_connect(x, who, LOOK_NO);
        gui_info(x);
    }
}

/* One step from the main loop, which never waits. */
static void search_poll(cx *x)
{
    if (!x->srch) return;
    if (x->eng && bc_engine_state_of(x->eng) != BC_ENG_IDLE) search_cancel(x);   /* something plays now */
    else if (!bc_search_step(x->srch, 0)) search_finish(x);
}

/* LIST: search (or wait for the search that runs), names one per line into
 * x->result. */
static int do_list(cx *x)
{
    size_t n = 0;
    int i;
    if (x->eng && bc_engine_state_of(x->eng) != BC_ENG_IDLE) {
        /* something plays: a search would stop the stream for two seconds,
         * so the list is the one we have */
    } else if (x->srch) {
        while (bc_search_step(x->srch, 100)) ;
        search_finish(x);
    } else {
        x->searched = bc_host_env(x->h)->now_us(bc_host_env(x->h)->ctx);
        if (search_now(x)) return 20;
    }
    x->result[0] = 0;
    for (i = 0; i < x->nrs; i++) {
        size_t l = strlen(x->rs[i].name);
        if (n + l + 2 >= sizeof x->result) break;
        if (n) x->result[n++] = '\n';
        memcpy(x->result + n, x->rs[i].name, l);
        n += l;
        x->result[n] = 0;
    }
    return 0;
}

/* CONNECT: find who by name in the list, else search (see look) and look
 * again, else treat it as an address (of a listed receiver, or a bare one:
 * then AirPlay 2 transient on port 7000 and added to the list). Remembered
 * as "last" for autoconnect. 10 when nothing matches. */
static int do_connect(cx *x, const char *who, int look)
{
    bc_receiver r;
    char want[BC_MDNS_LABEL_MAX];
    int i;
    memset(&r, 0, sizeof r);
    /* the list spells names in Latin-1; a name in UTF-8 (saved by an older
     * version, or from an ARexx script) is brought to the same spelling */
    strncpy(want, who, sizeof want - 1);
    want[sizeof want - 1] = 0;
    bc_mdns_utf8_to_latin1(want);
    who = want;
    for (i = 0; i < x->nrs; i++)
        if (ieq(x->rs[i].name, who)) break;
    if (i == x->nrs && look == LOOK_LATER) {
        search_start(x);
        if (x->srch) {
            strncpy(x->search_for, who, sizeof x->search_for - 1);
            x->search_for[sizeof x->search_for - 1] = 0;
            return 0;
        }
    }
    search_cancel(x);                   /* from here on it is one connect, and no search */
    if (i == x->nrs && look == LOOK_WAIT) {
        search_now(x);
        for (i = 0; i < x->nrs; i++)
            if (ieq(x->rs[i].name, who)) break;
    }
    if (i == x->nrs) {                  /* an address of a receiver already listed? */
        uint32_t ip;
        if (bc_host_resolve(x->h, who, &ip) == 0)
            for (i = 0; i < x->nrs; i++)
                if (x->rs[i].ip == ip) break;
    }
    r.name = who;
    if (i < x->nrs && x->rs[i].ip) {
        r.addr = x->rs[i].ip;
        r.port = bc_mdns_receiver_port(&x->rs[i]);
        r.auth = x->rs[i].auth;
        r.airplay2 = x->rs[i].airplay2 && x->rs[i].auth != BC_AUTH_PASSWORD;
    } else if (bc_host_resolve(x->h, who, &r.addr) == 0) {
        r.port = 7000;
        r.auth = BC_AUTH_TRANSIENT;
        r.airplay2 = BC_TRUE;
        if (x->nrs < 16) {              /* list it, so the popup shows what is playing */
            bc_mdns_receiver *e = &x->rs[x->nrs];
            memset(e, 0, sizeof *e);
            strncpy(e->name, who, sizeof e->name - 1);
            strcpy(e->model, "address");
            e->ip = r.addr;
            e->raop_port = 7000;
            e->airplay2 = BC_TRUE;
            e->auth = BC_AUTH_TRANSIENT;
            i = x->nrs++;
        }
    } else {
        strcpy(x->last_error, "no such receiver");
        return 10;
    }
    if (!engine_up(x)) return 20;
    x->last_error[0] = 0;
    strncpy(x->connected, who, sizeof x->connected - 1);
    if (i < x->nrs) strncpy(x->connected, x->rs[i].name, sizeof x->connected - 1);
    save_setting(x, "last", x->connected);
    /* the answer comes long before the receiver is told to load the stream */
    if (r.auth == BC_AUTH_CAST && x->set.titles == 2 && !x->title[0] && !x->pending_play[0])
        bc_hippo_ask(bc_host_env(x->h)->now_us(bc_host_env(x->h)->ctx));
    title_update(x);
    bc_engine_connect(x->eng, &r);
    return 0;
}

/* One ARexx command. Returns the rc; x->result holds a result string.
 * Verb first, then the rest as one argument (one pair of quotes stripped). */
static void settings_text(const bc_settings *st, char *out);

/* Bass and treble: heard with the receiver's delay, saved once they rest. */
static void set_tone(cx *x, int bass, int treble)
{
    x->bass = bass < BC_TONE_BASS_MIN ? BC_TONE_BASS_MIN : bass > BC_TONE_BASS_MAX ? BC_TONE_BASS_MAX : bass;
    x->treble = treble < BC_TONE_TREBLE_MIN ? BC_TONE_TREBLE_MIN :
                treble > BC_TONE_TREBLE_MAX ? BC_TONE_TREBLE_MAX : treble;
    if (x->eng) bc_engine_set_tone(x->eng, x->bass, x->treble);
    x->tone_save_at = bc_host_env(x->h)->now_us(bc_host_env(x->h)->ctx) + 700000UL;
}

static int command(cx *x, char *line)
{
    char *arg;
    bc_bool quoted = BC_FALSE;
    x->result[0] = 0;
    while (*line == ' ') line++;
    arg = line;
    while (*arg && *arg != ' ') arg++;
    if (*arg) *arg++ = 0;
    while (*arg == ' ') arg++;
    if (*arg == '"') {                  /* strip one pair of quotes */
        char *e = strrchr(++arg, '"');
        if (e) *e = 0;
        quoted = BC_TRUE;
    }
    if (ieq(line, "UITEST")) {          /* open a requester with sample data (look tests) */
        if (!x->gui) return 10;
        if (ieq(arg, "PIN")) bc_gui_ask_pin(x->gui, "Living Room");
        else if (ieq(arg, "PAIRING")) bc_gui_pairing(x->gui, "Living Room", 40);
        else if (ieq(arg, "ERROR")) bc_gui_error(x->gui, error_msg(BC_ERR_NET_TOO_SLOW), "Only 62 of 181 KB/s got through.");
        else if (ieq(arg, "ADDRESS")) bc_gui_address(x->gui);
        else if (ieq(arg, "CLOSE")) bc_gui_close_windows(x->gui);
        else return 10;
        return 0;
    }
    if (ieq(line, "SETTINGS")) {        /* the settings window */
        if (!x->gui) return 10;
        gui_info(x);
        bc_gui_settings(x->gui);
        return 0;
    }
    if (ieq(line, "SHOW")) {            /* open the main window */
        if (!x->gui) return 10;
        gui_info(x);
        bc_gui_popup(x->gui);
        return 0;
    }
    if (ieq(line, "ABOUT")) {           /* ABOUT [1-4]: the About window at a page */
        if (!x->gui) return 10;
        gui_info(x);
        bc_gui_about(x->gui, *arg >= '1' && *arg <= '4' ? *arg - '1' : -1);
        return 0;
    }
    if (ieq(line, "LIST")) return do_list(x);
    if (ieq(line, "CONNECT")) return *arg ? do_connect(x, arg, LOOK_WAIT) : 10;
    if (ieq(line, "PLAY")) {
        const char *err = NULL;
        if (!x->eng || bc_engine_state_of(x->eng) == BC_ENG_IDLE) { strcpy(x->result, "not connected"); return 10; }
        if (bc_engine_play_wav(x->eng, arg, &err)) { strncpy(x->result, err, sizeof x->result - 1); return 10; }
        return 0;
    }
    if (ieq(line, "PIN")) {
        if (!x->eng || !*arg || bc_engine_state_of(x->eng) != BC_ENG_WAIT_PIN) return 10;
        bc_engine_submit_pin(x->eng, arg);
        return 0;
    }
    if (ieq(line, "TITLE")) {           /* TITLE <text>; TITLE "" clears it; TITLE alone returns it */
        if (*arg || quoted) {
            bc_title_clean(x->title, sizeof x->title, arg);
            title_update(x);
        }
        strcpy(x->result, x->title);
        return 0;
    }
    if (ieq(line, "STOP")) {
        x->search_for[0] = 0;
        if (x->eng) bc_engine_stop(x->eng);
        engine_down(x);
        return 0;
    }
    if (ieq(line, "VOLUME")) {
        if (!*arg) {
            sprintf(x->result, "%d", x->eng ? bc_engine_volume(x->eng) : (x->volume >= 0 ? x->volume : 100));
            return 0;
        }
        {   /* idle too: kept for the next stream, like the slider */
            int v = atoi(arg);
            char t[8];
            if (v < 0 || v > 100) return 10;
            x->volume = v;
            if (x->eng) bc_engine_set_volume(x->eng, v);
            sprintf(t, "%d", v);
            save_setting(x, "volume", t);
            gui_info(x);
        }
        return 0;
    }
    if (ieq(line, "BASS") || ieq(line, "TREBLE")) {     /* dB; alone: return it */
        bc_bool b = ieq(line, "BASS");
        if (*arg) {
            int v = atoi(arg);
            if (b ? v < BC_TONE_BASS_MIN || v > BC_TONE_BASS_MAX : v < BC_TONE_TREBLE_MIN || v > BC_TONE_TREBLE_MAX)
                return 10;
            set_tone(x, b ? v : x->bass, b ? x->treble : v);
            gui_info(x);
        }
        sprintf(x->result, "%d", b ? x->bass : x->treble);
        return 0;
    }
    if (ieq(line, "SOUND")) {           /* the sound window */
        if (!x->gui) return 10;
        gui_info(x);
        bc_gui_sound(x->gui);
        return 0;
    }
    if (ieq(line, "STATUS")) {
        if (x->eng) bc_engine_status(x->eng, x->result, sizeof x->result);
        else strcpy(x->result, "idle");
        if (x->last_error[0] && strlen(x->result) + strlen(x->last_error) + 3 < sizeof x->result) {
            strcat(x->result, ": ");
            strcat(x->result, x->last_error);
        }
        return 0;
    }
    if (ieq(line, "VERSION")) {         /* "1.1.0 (9.12.2026, 3ba4f46)": which build runs */
        sprintf(x->result, "%s (%s, %s)", BC_VERSION, BC_DATE, BC_COMMIT);
        return 0;
    }
    if (ieq(line, "HELP")) {            /* HELP [node]: the manual */
        if (!x->gui) return 10;
        bc_gui_help(x->gui, arg);
        return 0;
    }
    if (ieq(line, "MIRROR")) {          /* MIRROR ON|OFF: also play on this Amiga; MIRROR DELAY [ms] */
        if (!strncmp(arg, "DELAY", 5) || !strncmp(arg, "delay", 5)) {
            const char *v = arg + 5;
            while (*v == ' ') v++;
            if (*v) {
                int ms = atoi(v);
                if (ms < BC_MIRROR_OFFSET_MIN || ms > BC_MIRROR_OFFSET_MAX) return 10;
                x->set.local_offset = ms;
                bc_mirror_set_offset(x->mirror, ms);
                {
                    char text[320];
                    settings_text(&x->set, text);
                    save_setting(x, "settings", text);
                }
                gui_info(x);
            }
            sprintf(x->result, "%d", x->set.local_offset);
            return 0;
        }
        if (!strncmp(arg, "WHEN", 4) || !strncmp(arg, "when", 4)) {     /* MIRROR WHEN ALWAYS|STREAMING */
            const char *v = arg + 4;
            while (*v == ' ') v++;
            if (*v) {
                if (*v != 'A' && *v != 'a' && *v != 'S' && *v != 's') return 10;
                x->set.local_always = *v == 'A' || *v == 'a';
                {
                    char text[320];
                    settings_text(&x->set, text);
                    save_setting(x, "settings", text);
                }
                mirror_check(x);
                gui_info(x);
            }
            strcpy(x->result, x->set.local_always ? "always" : "streaming");
            return 0;
        }
        if (*arg) {
            if (x->local_unit < 0 || (!ieq(arg, "ON") && !ieq(arg, "OFF"))) return 10;
            x->mirror_on = ieq(arg, "ON");
            save_setting(x, "mirror", x->mirror_on ? "1" : "0");
            mirror_check(x);
        }
        strcpy(x->result, x->local_unit < 0 ? "none" : x->mirror_on ? "on" : "off");
        return 0;
    }
    if (ieq(line, "INFO")) {            /* for scripts: one key=value per line */
        static const char *const sn[] = { "idle", "connecting", "pairing", "code", "streaming", "failed" };
        unsigned long pk = 0, rt = 0, ur = 0;
        int st = x->eng ? (int)bc_engine_state_of(x->eng) : 0;
        char play[160], mstate[96];
        unsigned long md = 0, mr = 0, mu = 0;
        play[0] = 0;
        /* playing (with its drift counters), failed (and why), or off */
        if (x->mirror) {
            bc_mirror_stats(x->mirror, &md, &mr, &mu);
            if (bc_mirror_waiting(x->mirror)[0])
                sprintf(mstate, "waiting: %.40s", bc_mirror_waiting(x->mirror));
            else
                sprintf(mstate, "playing dropped=%lu repeated=%lu underruns=%lu", md, mr, mu);
        } else if (x->mirror_failed)
            sprintf(mstate, "failed: %.40s", bc_mirror_error());
        else
            strcpy(mstate, "off");
        if (x->eng) {
            bc_engine_stats(x->eng, &pk, &rt, &ur);
            bc_engine_status(x->eng, play, sizeof play);
            if (strncmp(play, "playing ", 8)) play[0] = 0;
        }
        sprintf(x->result,
                "version=%s\nstate=%s\nreceiver=%.63s\nvolume=%d\nbass=%d\ntreble=%d\nmirror=%s\nmirror_when=%s\nmirror_delay=%d\nmirror_state=%s\nreceivers=%d\n"
                "packets=%lu\nretransmits=%lu\nunderruns=%lu\nnotsent=%lu\nplaying=%.150s\nerror=%.200s",
                BC_VERSION, sn[st < 0 || st > 5 ? 0 : st], x->connected,
                x->eng ? bc_engine_volume(x->eng) : (x->volume >= 0 ? x->volume : 100),
                x->bass, x->treble,
                x->local_unit < 0 ? "none" : x->mirror_on ? "on" : "off", x->set.local_always ? "always" : "streaming",
                x->set.local_offset, mstate, x->nrs,
                (unsigned long)pk, (unsigned long)rt, (unsigned long)ur,
                (unsigned long)(x->eng ? bc_engine_send_failures(x->eng) : 0),
                play[0] ? play + 8 : "", x->last_error);
        return 0;
    }
    if (ieq(line, "QUIT")) { x->quit = BC_TRUE; return 0; }
    return 10;
}

/* Drain the ARexx port: run each command, hand back rc in Result1 and,
 * when the caller asked for it (OPTIONS RESULTS), the result string. */
static void handle_rexx(cx *x)
{
    struct RexxMsg *rm;
    while ((rm = (struct RexxMsg *)GetMsg(x->rexx)) != NULL) {
        char line[512];
        int rc = 20;
        if (IsRexxMsg(rm) && rm->rm_Args[0]) {
            strncpy(line, (const char *)rm->rm_Args[0], sizeof line - 1);
            line[sizeof line - 1] = 0;
            rc = command(x, line);
            gui_info(x);                /* a script may have changed what the windows show */
        }
        rm->rm_Result1 = rc;
        rm->rm_Result2 = 0;
        if (rc == 0 && (rm->rm_Action & RXFF_RESULT) && x->result[0])
            rm->rm_Result2 = (LONG)CreateArgstring((STRPTR)x->result, (ULONG)strlen(x->result));
        ReplyMsg((struct Message *)rm);
    }
}

/* Gather everything the windows show into one bc_gui_info and push it to
 * the GUI: state, list, pairings, mirror mode, statistics, the kernel line
 * for the About page and what is playing. */
static void gui_info(cx *x)
{
    bc_gui_info in;
    static char kern[96];
    int i;
    if (!x->gui) return;
    memset(&in, 0, sizeof in);
    in.state = x->eng ? bc_engine_state_of(x->eng) : BC_ENG_IDLE;
    in.receiver = x->connected[0] ? x->connected : NULL;
    in.error = x->last_error[0] ? x->last_error : NULL;
    in.volume = x->eng ? bc_engine_volume(x->eng) : (x->volume >= 0 ? x->volume : 100);
    in.list = x->rs;
    in.count = x->nrs;
    in.active = -1;
    if (in.state != BC_ENG_IDLE)
        for (i = 0; i < x->nrs; i++) if (!strcmp(x->rs[i].name, x->connected)) in.active = i;
    in.searching = x->srch != NULL;
    in.how = x->how;
    in.mirror = x->local_unit < 0 ? -1 : x->mirror_on ? 1 : 0;
    {   /* "In step, +120 ms", or why the output did not open */
        static char mode[64];
        if (x->mirror_failed && bc_mirror_error()[0])
            sprintf(mode, "%.40s", bc_mirror_error());
        else if (x->mirror && bc_mirror_waiting(x->mirror)[0])
            sprintf(mode, "%.40s", bc_mirror_waiting(x->mirror));
        else if (x->set.local_offset)
            sprintf(mode, "%.30s, %+d ms", bc_str(x->local_sync ? MSG_IN_SYNC : MSG_DIRECT), x->set.local_offset);
        else
            strcpy(mode, bc_str(x->local_sync ? MSG_IN_SYNC : MSG_DIRECT));
        in.mirror_mode = mode;
    }
    in.hotkey = x->hotkey;
    if (x->paired_dirty) { refresh_paired(x); x->paired_dirty = BC_FALSE; }
    for (i = 0; i < x->nrs && i < BC_GUI_MAX; i++) in.paired[i] = x->paired[i];
    in.settings = &x->set;
    in.bass = x->bass;
    in.titles = x->set.titles;
    in.treble = x->treble;
    in.window = x->window[0] ? x->window : NULL;
    if (x->eng) {
        bc_engine_stats(x->eng, &in.packets, &in.retransmits, &in.underruns);
        in.not_sent = bc_engine_send_failures(x->eng);
    }
    {
        static const char *tn[] = { "C", "68020/030", "68040", "68060", "68060-noFPU", "Emu68", "68080" };
        const bc_kernels *k = bc_host_kernels(x->h);
        /* all but the last must stay one word each (the About page splits there) */
        int zz = bc_zz9k_use();
        const char *aead = (zz & BC_ZZ_USE_AEAD) ? "ZZ9000" : "PowerPC";
        char curves[24];
        /* the ZZ9000 has X25519 only: Ed25519 stays on the 68k */
        if (zz & BC_ZZ_USE_X25519) sprintf(curves, "ZZ9000+%s", tn[k->chosen[4]]);
        else strcpy(curves, bc_hash_curve_hw() ? "PowerPC" : tn[k->chosen[4]]);
        sprintf(kern, "chacha=%s poly=%s curves=%s mont=%s", k->aead_hw ? aead : tn[k->chosen[0]],
                k->aead_hw ? aead : tn[k->chosen[1]], curves,
                k->powmod_hw ? k->powmod_hw->name : k->modexp_hw ? k->modexp_hw->name : tn[k->chosen[2]]);
        in.kernels = kern;
    }
    {
        static char st[160];
        if (x->eng) bc_engine_status(x->eng, st, sizeof st);
        in.playing = x->eng && !strncmp(st, "playing ", 8) ? st : NULL;
        in.proto = !x->eng ? NULL : strstr(st, "Google Cast") ? "Google Cast" :
                   strstr(st, "AirPlay 1") ? "AirPlay 1" : "AirPlay 2";
    }
    x->shown = in.state;
    bc_gui_update(x->gui, &in);
}

/* settings: "key=value" lines in ENVARC:BoingCast/settings */
static void settings_text(const bc_settings *st, char *out)
{
    sprintf(out, "autoconnect=%d\nbutton=%d\nappicon=%d\nhotkey=%s\nlocalunit=%d\nlocalsync=%d\nlocaloffset=%d\n"
            "localmode=%lu\nlocalname=%.39s\nlocalalways=%d\ntitles=%d\n",
            st->autoconnect ? 1 : 0, st->button ? 1 : 0, st->appicon ? 1 : 0, st->hotkey, st->local_unit,
            st->local_sync ? 1 : 0, st->local_offset, (unsigned long)st->local_mode, st->local_mode_name,
            st->local_always ? 1 : 0, st->titles);
}

/* Keep the mirror delay inside BC_MIRROR_OFFSET_MIN..MAX. */
static int clamp_offset(int ms)
{
    return ms < BC_MIRROR_OFFSET_MIN ? BC_MIRROR_OFFSET_MIN : ms > BC_MIRROR_OFFSET_MAX ? BC_MIRROR_OFFSET_MAX : ms;
}

/* Read settings_text()'s format back; unknown keys are ignored. */
static void settings_parse(bc_settings *st, char *text)
{
    char *line, *p;
    for (line = text; line && *line; line = p) {
        char *eq;
        p = strchr(line, '\n');
        if (p) *p++ = 0;
        eq = strchr(line, '=');
        if (!eq) continue;
        *eq++ = 0;
        if (!strcmp(line, "autoconnect")) st->autoconnect = atoi(eq) != 0;
        else if (!strcmp(line, "button")) st->button = atoi(eq) != 0;
        else if (!strcmp(line, "appicon")) st->appicon = atoi(eq) != 0;
        else if (!strcmp(line, "hotkey") && *eq) { strncpy(st->hotkey, eq, sizeof st->hotkey - 1); st->hotkey[sizeof st->hotkey - 1] = 0; }
        else if (!strcmp(line, "localunit")) st->local_unit = atoi(eq) >= 0 && atoi(eq) <= BC_MIRROR_ZZ9000 ? atoi(eq) : -1;
        else if (!strcmp(line, "localmode")) st->local_mode = (ULONG)strtoul(eq, NULL, 10);
        else if (!strcmp(line, "localname")) { strncpy(st->local_mode_name, eq, sizeof st->local_mode_name - 1); st->local_mode_name[sizeof st->local_mode_name - 1] = 0; }
        else if (!strcmp(line, "localoffset")) st->local_offset = clamp_offset(atoi(eq));
        else if (!strcmp(line, "localsync")) st->local_sync = atoi(eq) != 0;
        else if (!strcmp(line, "localalways")) st->local_always = atoi(eq) != 0;
        else if (!strcmp(line, "titles")) st->titles = atoi(eq) >= 0 && atoi(eq) <= 2 ? atoi(eq) : 1;
    }
}

/* Swap the hotkey filter for a new one; a bad description changes nothing. */
static void set_hotkey(cx *x, const char *key)
{
    CxObj *hk;
    if (!key[0]) return;
    hk = HotKey((STRPTR)key, x->cxport, EVT_POPKEY);
    if (!hk) return;                    /* not a valid key description: keep the old one */
    if (x->hk) DeleteCxObjAll(x->hk);   /* the filter with its sender and translator */
    x->hk = hk;
    AttachCxObj(x->broker, hk);
    strncpy(x->hotkey, key, sizeof x->hotkey - 1);
    x->hotkey[sizeof x->hotkey - 1] = 0;
}

/* Use (save = false) or Save from the settings window: touch only what
 * changed. A new mirror unit or sync mode reopens the mirror; otherwise
 * just the delay moves. */
static void apply_settings(cx *x, const bc_settings *st, bc_bool save)
{
    bc_settings old = x->set;
    x->set = *st;
    if (x->gui) {
        if (st->button != old.button) bc_gui_set_button(x->gui, st->button);
        if (st->appicon != old.appicon) bc_gui_appicon(x->gui, st->appicon);
    }
    if (strcmp(st->hotkey, x->hotkey)) set_hotkey(x, st->hotkey);
    strcpy(x->set.hotkey, x->hotkey);
    if (st->local_unit != x->local_unit || st->local_sync != x->local_sync || st->local_mode != x->local_mode ||
        st->local_always != old.local_always) {
        mirror_down(x);
        x->local_unit = st->local_unit;
        x->local_mode = st->local_mode;
        x->local_sync = st->local_sync;
        x->mirror_failed = BC_FALSE;
        mirror_check(x);
    } else {
        bc_mirror_set_offset(x->mirror, st->local_offset);
    }
    if (save) {
        char text[320];
        settings_text(&x->set, text);
        save_setting(x, "settings", text);
    }
}

/* The switchboard: one GUI action at a time, then refresh the windows. */
static void gui_action(cx *x, const bc_gui_action *a)
{
    /* a slider that moves comes here many times a second: nothing for it
     * may touch the disk */
    if (a->act != BC_ACT_VOLUME && a->act != BC_ACT_MIRROR_DELAY && a->act != BC_ACT_TONE) x->paired_dirty = BC_TRUE;
    switch (a->act) {
    case BC_ACT_CONNECT:
        if (a->index >= 0 && a->index < x->nrs) {
            if (x->eng && bc_engine_state_of(x->eng) != BC_ENG_IDLE) bc_engine_stop(x->eng);
            do_connect(x, x->rs[a->index].name, LOOK_NO);
        }
        break;
    case BC_ACT_STOP:
    case BC_ACT_CANCEL_PAIRING:
        x->search_for[0] = 0;
        x->pending_play[0] = 0;
        if (x->eng) bc_engine_stop(x->eng);
        engine_down(x);
        if (x->gui) bc_gui_pairing(x->gui, NULL, -1);
        break;
    case BC_ACT_SEARCH:
        search_start(x);
        break;
    case BC_ACT_VOLUME:
        x->volume = a->value;
        if (x->eng) bc_engine_set_volume(x->eng, a->value);
        x->volume_save_at = bc_host_env(x->h)->now_us(bc_host_env(x->h)->ctx) + 700000UL;
        break;
    case BC_ACT_PIN:
        if (x->eng && bc_engine_state_of(x->eng) == BC_ENG_WAIT_PIN) bc_engine_submit_pin(x->eng, a->text);
        break;
    case BC_ACT_ADD_RECEIVER:
        if (a->text[0] && a->addr[0] && x->nman < MAX_MANUAL) {
            manual *m = &x->man[x->nman++];
            strncpy(m->name, a->text, sizeof m->name - 1);
            strncpy(m->addr, a->addr, sizeof m->addr - 1);
            m->port = a->port > 0 ? a->port : 7000;
            m->kind = a->kind;
            save_manual(x);
            merge_manual(x);
        }
        break;
    case BC_ACT_MIRROR_DELAY:           /* the slider moves: heard at once, kept with Use/Save */
        bc_mirror_set_offset(x->mirror, clamp_offset(a->value));
        break;
    case BC_ACT_MIRROR:
        x->mirror_failed = BC_FALSE;
        x->mirror_on = a->value != 0;
        save_setting(x, "mirror", x->mirror_on ? "1" : "0");
        mirror_check(x);
        break;
    case BC_ACT_PLAY: {                 /* a file dropped on the AppIcon */
        const char *err = NULL;
        if (x->eng && bc_engine_state_of(x->eng) == BC_ENG_STREAMING) {
            if (bc_engine_play_wav(x->eng, a->path, &err)) bc_gui_error(x->gui, MSG_ERR_FILE, err);
        } else {
            char last[64];
            strncpy(x->pending_play, a->path, sizeof x->pending_play - 1);
            if ((!x->eng || bc_engine_state_of(x->eng) == BC_ENG_IDLE) &&
                load_setting(x, "last", last, sizeof last) == 0)
                do_connect(x, last, LOOK_LATER);    /* to the last receiver, then play */
            else if (!x->eng || bc_engine_state_of(x->eng) == BC_ENG_IDLE)
                bc_gui_popup(x->gui);           /* pick one; it plays once connected */
        }
        break;
    }
    case BC_ACT_QUIT:
        x->quit = BC_TRUE;
        break;
    case BC_ACT_REMOVE:                 /* a receiver added by hand */
        if (a->index >= 0 && a->index < x->nrs) {
            int i, j;
            for (i = 0; i < x->nman; i++)
                if (!strcmp(x->man[i].name, x->rs[a->index].name)) {
                    for (j = i + 1; j < x->nman; j++) x->man[j - 1] = x->man[j];
                    x->nman--;
                    save_manual(x);
                    break;
                }
            for (j = a->index + 1; j < x->nrs; j++) x->rs[j - 1] = x->rs[j];
            x->nrs--;
        }
        break;
    case BC_ACT_FORGET:
        if (a->index >= 0 && a->index < x->nrs) forget_creds(x->rs[a->index].ip);
        break;
    case BC_ACT_FORGET_ALL:
        forget_all_creds();
        break;
    case BC_ACT_TITLES:
        x->set.titles = a->value < 0 || a->value > 2 ? 1 : a->value;
        title_update(x);
        {
            char text[320];
            settings_text(&x->set, text);
            save_setting(x, "settings", text);
        }
        break;
    case BC_ACT_TONE:
        set_tone(x, a->value, a->index);
        break;
    case BC_ACT_SETTINGS:
        apply_settings(x, &a->settings, a->value != 0);
        break;
    case BC_ACT_SAVE_WINDOW:
        strncpy(x->window, a->text, sizeof x->window - 1);
        save_setting(x, "window", x->window);
        break;
    case BC_ACT_RETRY:
        if (x->connected[0]) {
            if (x->eng && bc_engine_state_of(x->eng) != BC_ENG_IDLE) bc_engine_stop(x->eng);
            do_connect(x, x->connected, LOOK_LATER);
        }
        break;
    default:
        break;
    }
    gui_info(x);
}

/* Hotkey or Exchange "Show": the main window, or without a GUI a plain
 * EasyRequest with the status and a Stop button. */
static void show(cx *x)
{
    if (x->gui) { gui_info(x); bc_gui_popup(x->gui); return; }
    {
    struct EasyStruct es;
    char text[400];
    LONG b;
    if (x->eng) bc_engine_status(x->eng, x->status, sizeof x->status);
    else strcpy(x->status, "idle");
    sprintf(text, "BoingCast: %s%s%s\n\nARexx port BOINGCAST: LIST, CONNECT, PLAY,\nSTOP, VOLUME, STATUS, QUIT",
            x->status, x->last_error[0] ? "\n" : "", x->last_error);
    es.es_StructSize = sizeof es;
    es.es_Flags = 0;
    es.es_Title = (STRPTR)"BoingCast";
    es.es_TextFormat = (STRPTR)"%s";    /* a receiver's name may hold a % */
    es.es_GadgetFormat = (STRPTR)(x->eng ? "OK|Stop" : "OK");
    {
        ULONG args[1];
        args[0] = (ULONG)text;
        b = EasyRequestArgs(NULL, &es, NULL, args);
    }
    if (b == 0 && x->eng) {
        bc_engine_stop(x->eng);
        engine_down(x);
    }
    }
}

/* Drain the broker port: the hotkey and Exchange's commands. Disable also
 * ends a running stream. */
static void handle_cx(cx *x)
{
    CxMsg *m;
    while ((m = (CxMsg *)GetMsg(x->cxport)) != NULL) {
        ULONG type = CxMsgType(m), id = (ULONG)CxMsgID(m);
        ReplyMsg((struct Message *)m);
        if (type == CXM_IEVENT && id == EVT_POPKEY) {
            show(x);
        } else if (type == CXM_COMMAND) {
            switch (id) {
            case CXCMD_DISABLE: ActivateCxObj(x->broker, 0); x->enabled = BC_FALSE;
                search_cancel(x);
                x->pending_play[0] = 0;
                if (x->eng) { bc_engine_stop(x->eng); engine_down(x); }
                gui_info(x);
                break;
            case CXCMD_ENABLE: ActivateCxObj(x->broker, 1); x->enabled = BC_TRUE; break;
            case CXCMD_KILL: x->quit = BC_TRUE; break;
            case CXCMD_APPEAR: case CXCMD_UNIQUE: show(x); break;
            case CXCMD_DISAPPEAR: if (x->gui) bc_gui_hide(x->gui); break;
            default: break;
            }
        }
    }
}

/* The commodity's whole life: open the libraries, register the broker and
 * the hotkey, claim the ARexx port, open the host, read tooltypes and saved
 * settings, open the GUI, maybe autoconnect, then the main loop (20 ms
 * slices while the engine runs, 500 ms while idle) until QUIT, Kill or
 * Ctrl-C, and tidy up in reverse. */
/* Send one ARexx command to a running BoingCast and wait for the answer,
 * up to ten seconds; the result (if any) into out. TRUE only when it ran
 * there (rc 0).
 *
 * Not sent to BOINGCAST directly: a host checks with IsRexxMsg(), and on
 * AmigaOS 3.2 that only passes for messages from an ARexx program (a plain
 * RexxMsg from us is answered with rc 20 and not run). So the command goes
 * as a one-line program to ARexx itself (the REXX port of RexxMast), which
 * runs it the way rx does. No RexxMast: no answer, and the new start just
 * shows the running one's window.
 *
 * One that hangs (a requester of its own, say) may still answer later: then
 * the message and its port are left behind, set to ignore, so that the late
 * reply touches nothing of ours. */
static bc_bool ask_running(const char *cmd, char *out, size_t cap)
{
    struct MsgPort *reply, *p;
    struct RexxMsg *m;
    bc_bool ok = BC_FALSE, sent = BC_FALSE;
    char prog[160];
    if (out && cap) out[0] = 0;
    Forbid();
    p = FindPort((STRPTR)PORT_NAME);
    Permit();
    if (!p) return BC_FALSE;                    /* none runs: nothing to ask */
    sprintf(prog, "options results; address %s '%s'; if rc ~= 0 then exit rc;"
                  " if symbol('RESULT') = 'VAR' then return result; return ''", PORT_NAME, cmd);
    reply = CreateMsgPort();
    m = reply ? CreateRexxMsg(reply, NULL, NULL) : NULL;
    if (m) {
        m->rm_Args[0] = (STRPTR)CreateArgstring((STRPTR)prog, (ULONG)strlen(prog));
        m->rm_Action = RXCOMM | RXFF_STRING | RXFF_RESULT;
        if (m->rm_Args[0]) {
            Forbid();
            p = FindPort((STRPTR)"REXX");
            if (p) { PutMsg(p, (struct Message *)m); sent = BC_TRUE; }
            Permit();
            if (sent) {
                int t;
                for (t = 0; t < 500 && !GetMsg(reply); t++) Delay(1);
                if (t == 500) {                 /* no answer: abandon, do not free */
                    Forbid();
                    if (!GetMsg(reply)) {
                        reply->mp_Flags = PA_IGNORE;
                        Permit();
                        return BC_FALSE;
                    }
                    Permit();
                }
                ok = m->rm_Result1 == 0;
                if (ok && m->rm_Result2) {
                    if (out && cap) { strncpy(out, (const char *)m->rm_Result2, cap - 1); out[cap - 1] = 0; }
                    DeleteArgstring((UBYTE *)m->rm_Result2);
                }
            }
            DeleteArgstring((UBYTE *)m->rm_Args[0]);
        }
        DeleteRexxMsg(m);
    }
    if (reply) DeleteMsgPort(reply);
    return ok;
}

/* Started while another BoingCast runs: the same build only shows its
 * window (the commodity's own way, below). A different build, as after an
 * update, takes over: the old one is told to quit, and we wait until it is
 * gone, up to ten seconds. */
static void replace_older(void)
{
    char v[96], mine[96];
    int i;
    sprintf(mine, "%s (%s, %s)", BC_VERSION, BC_DATE, BC_COMMIT);
    if (!ask_running("VERSION", v, sizeof v) || !strcmp(v, mine)) return;
    ask_running("QUIT", NULL, 0);
    for (i = 0; i < 200; i++) {                 /* its port goes last thing before it ends */
        Delay(3);
        Forbid();
        if (!FindPort((STRPTR)PORT_NAME)) { Permit(); Delay(25); return; }
        Permit();
    }
}

int bc_cx_run(int argc, char **argv)
{
    static cx x;
    struct NewBroker nb;
    LONG cxerr = 0;
    char err[128];
    STRPTR *tt;
    CxObj *hk;
    LONG pri;
    const char *popkey;
    int rc = 0;
    BOOL keep_rexx = FALSE;
    struct DiskObject *own = NULL;
    bc_bool own_tt = BC_FALSE;

    memset(&x, 0, sizeof x);
    CxBase = OpenLibrary("commodities.library", 37);
    IconBase = OpenLibrary("icon.library", 37);
    RexxSysBase = (struct RxsLib *)OpenLibrary("rexxsyslib.library", 36);
    IntuitionBase = (struct IntuitionBase *)OpenLibrary("intuition.library", 37);
    if (!CxBase || !IconBase || !RexxSysBase || !IntuitionBase) { rc = 20; goto out; }

    if (argc == 1 && argv && argv[0]) {     /* the Shell, no arguments (the installer starts it so): the icon */
        char n[120];
        strcpy(n, "PROGDIR:");
        AddPart((STRPTR)n, FilePart((STRPTR)argv[0]), sizeof n);
        own = GetDiskObject((STRPTR)n);
    }
    own_tt = own && own->do_ToolTypes;
    tt = own_tt ? (STRPTR *)own->do_ToolTypes : (STRPTR *)ArgArrayInit(argc, (CONST_STRPTR *)argv);
    pri = ArgInt((CONST_STRPTR *)tt, (STRPTR)"CX_PRIORITY", 0);
    popkey = (const char *)ArgString((CONST_STRPTR *)tt, (STRPTR)"CX_POPKEY", (STRPTR)"ctrl alt b");
    strncpy(x.hotkey, popkey, sizeof x.hotkey - 1);
    x.volume = -1;
    bc_locale_open((const char *)ArgString((CONST_STRPTR *)tt, (STRPTR)"LANGUAGE", NULL));
    replace_older();

    x.cxport = CreateMsgPort();
    if (!x.cxport) { rc = 20; goto out_ports; }
    nb.nb_Version = NB_VERSION;
    nb.nb_Name = (STRPTR)"BoingCast";
    nb.nb_Title = (STRPTR)"BoingCast";
    nb.nb_Descr = (STRPTR)bc_str(MSG_CX_DESCR);
    nb.nb_Unique = NBU_UNIQUE | NBU_NOTIFY;
    nb.nb_Flags = COF_SHOW_HIDE;
    nb.nb_Pri = (BYTE)pri;
    nb.nb_Port = x.cxport;
    nb.nb_ReservedChannel = 0;
    x.broker = CxBroker(&nb, &cxerr);
    if (!x.broker) {                    /* CBERR_DUP: already running, it was told (NOTIFY) */
        if (cxerr != CBERR_DUP && Output()) Printf((STRPTR)"BoingCast: commodity error %ld\n", cxerr);
        rc = cxerr == CBERR_DUP ? 5 : 20;
        goto out_ports;                 /* the port and the catalog go too */
    }
    hk = HotKey((STRPTR)popkey, x.cxport, EVT_POPKEY);
    if (hk) AttachCxObj(x.broker, hk);
    x.hk = hk;
    ActivateCxObj(x.broker, 1);
    x.enabled = BC_TRUE;

    Forbid();
    if (!FindPort((STRPTR)PORT_NAME)) {
        x.rexx = CreateMsgPort();
        if (x.rexx) {
            x.rexx->mp_Node.ln_Name = (char *)PORT_NAME;
            x.rexx->mp_Node.ln_Pri = 0;
            AddPort(x.rexx);
        }
    }
    Permit();

    x.h = bc_host_open(err, sizeof err);
    if (!x.h) {
        struct EasyStruct es;
        es.es_StructSize = sizeof es;
        es.es_Flags = 0;
        es.es_Title = (STRPTR)"BoingCast";
        es.es_TextFormat = (STRPTR)"%s";
        es.es_GadgetFormat = (STRPTR)"OK";
        EasyRequest(NULL, &es, NULL, (APTR)err);
        rc = 20;
        goto out_ports;
    }
    load_manual(&x);
    {
        char v[16];
        if (load_setting(&x, "volume", v, sizeof v) == 0) x.volume = atoi(v);
        if (load_setting(&x, "tone", v, sizeof v) == 0) {       /* "bass treble" */
            char *sp = strchr(v, ' ');
            set_tone(&x, atoi(v), sp ? atoi(sp) : 0);
            x.tone_save_at = 0;
        }
        if (load_setting(&x, "mirror", v, sizeof v) == 0) x.mirror_on = v[0] == '1';
    }
    {   /* the settings: tooltypes first (LOCALUNIT=0..3|AMIGUS|ZZ9000AX, LOCALDELAY=SYNC|DIRECT, LOCALOFFSET=ms,
         * BUTTON, APPICON, TITLE=NO|HIPPO, RECEIVER=LAST, CX_POPKEY), then what was saved */
        const char *u = (const char *)ArgString((CONST_STRPTR *)tt, (STRPTR)"LOCALUNIT", (STRPTR)"");
        const char *d = (const char *)ArgString((CONST_STRPTR *)tt, (STRPTR)"LOCALDELAY", (STRPTR)"SYNC");
        const char *b = (const char *)ArgString((CONST_STRPTR *)tt, (STRPTR)"BUTTON", (STRPTR)"YES");
        const char *ai = (const char *)ArgString((CONST_STRPTR *)tt, (STRPTR)"APPICON", (STRPTR)"NO");
        const char *rcv0 = (const char *)ArgString((CONST_STRPTR *)tt, (STRPTR)"RECEIVER", (STRPTR)"");
        const char *ti = (const char *)ArgString((CONST_STRPTR *)tt, (STRPTR)"TITLE", (STRPTR)"YES");
        char text[320];
        const char *off = (const char *)ArgString((CONST_STRPTR *)tt, (STRPTR)"LOCALOFFSET", (STRPTR)"0");
        x.set.titles = ti[0] == 'N' || ti[0] == 'n' ? 0 : ieq(ti, "HIPPO") ? 2 : 1;   /* HIPPO: see bc_hippo.c */
        {
            const char *wh = (const char *)ArgString((CONST_STRPTR *)tt, (STRPTR)"LOCALWHEN", (STRPTR)"ALWAYS");
            x.set.local_always = !(wh[0] == 'S' || wh[0] == 's');
        }
        x.set.local_unit = (u[0] >= '0' && u[0] <= '3' && !u[1]) ? u[0] - '0' : ieq(u, "AMIGUS") ? BC_MIRROR_AMIGUS :
                           ieq(u, "ZZ9000AX") ? BC_MIRROR_ZZ9000 : -1;
        if ((u[0] == '0' && (u[1] == 'x' || u[1] == 'X')) || u[0] == '$') {    /* an AHI mode id, hex */
            x.set.local_mode = (ULONG)strtoul(u + (u[0] == '$' ? 1 : 2), NULL, 16);
            x.set.local_unit = x.set.local_mode ? BC_MIRROR_MODE : -1;
        }
        x.set.local_offset = clamp_offset(atoi(off));
        x.set.local_sync = !(d[0] == 'D' || d[0] == 'd');
        x.set.button = !(b[0] == 'N' || b[0] == 'n');
        x.set.appicon = ai[0] == 'Y' || ai[0] == 'y';
        x.set.autoconnect = ieq(rcv0, "LAST");      /* the default; a saved setting overrides it */
        strncpy(x.set.hotkey, x.hotkey, sizeof x.set.hotkey - 1);
        if (load_setting(&x, "settings", text, sizeof text) == 0) settings_parse(&x.set, text);
        load_setting(&x, "window", x.window, sizeof x.window);
        x.local_unit = x.set.local_unit;
        x.local_mode = x.set.local_mode;
        x.local_sync = x.set.local_sync;
        if (strcmp(x.set.hotkey, x.hotkey)) set_hotkey(&x, x.set.hotkey);
        strcpy(x.set.hotkey, x.hotkey);
    }
    bc_offload_init();                  /* before anything that may need a helper */
    x.gui = bc_gui_open(x.set.button);
    if (x.gui && x.set.appicon) bc_gui_appicon(x.gui, BC_TRUE);
    gui_info(&x);
    {   /* tooltype RECEIVER=name connects at start; the setting: the last one */
        const char *rcv = (const char *)ArgString((CONST_STRPTR *)tt, (STRPTR)"RECEIVER", (STRPTR)"");
        char last[64];
        if (rcv[0] && !ieq(rcv, "LAST"))            /* a named receiver wins */
            do_connect(&x, rcv, LOOK_LATER);
        else if (x.set.autoconnect && load_setting(&x, "last", last, sizeof last) == 0)
            do_connect(&x, last, LOOK_LATER);
        gui_info(&x);
    }

    while (!x.quit) {
        static unsigned tick;
        bc_gui_action ga;
        bc_host_set_wait_signals(x.h, (1UL << x.cxport->mp_SigBit) |
                                 (x.rexx ? (1UL << x.rexx->mp_SigBit) : 0) |
                                 (x.gui ? bc_gui_signals(x.gui) : 0) |
                                 bc_mirror_signal(x.mirror) | bc_offload_signal() | bc_hippo_signal());
        if (x.eng) {
            if (bc_engine_poll(x.eng, 20000)) break;
        } else if (bc_host_poll(x.h, x.srch ? 100000 : 500000)) {
            break;
        }
        bc_host_signals(x.h);
        handle_cx(&x);
        if (x.rexx) handle_rexx(&x);
        while (x.gui && bc_gui_handle(x.gui, &ga))
            gui_action(&x, &ga);
        bc_offload_poll();              /* helpers that came back (AHI opens, unit names) */
        mirror_check(&x);
        bc_mirror_poll(x.mirror);
        /* the list stays fresh while someone looks at it: a search every
         * 60 s, only when idle */
        if (bc_gui_main_open(x.gui) && (!x.eng || bc_engine_state_of(x.eng) == BC_ENG_IDLE) &&
            bc_host_env(x.h)->now_us(bc_host_env(x.h)->ctx) - x.searched >= SEARCH_EVERY_US) {
            search_start(&x);
            gui_info(&x);
        }
        search_poll(&x);
        if (bc_hippo_poll(bc_host_env(x.h)->now_us(bc_host_env(x.h)->ctx))) title_update(&x);
        {   /* both close when their moment is over, whoever ended it: the
             * code may come, or the session end, over ARexx */
            bc_engine_state st = x.eng ? bc_engine_state_of(x.eng) : BC_ENG_IDLE;
            if (x.pin_shown && st != BC_ENG_WAIT_PIN) {
                x.pin_shown = BC_FALSE;
                bc_gui_close_pin(x.gui);
            }
            if (x.bar_shown && (st == BC_ENG_IDLE || st == BC_ENG_STREAMING || st == BC_ENG_FAILED)) {
                x.bar_shown = BC_FALSE;
                bc_gui_pairing(x.gui, NULL, -1);
            }
        }
        if (x.gui && x.eng && bc_engine_state_of(x.eng) != x.shown) {
            x.paired_dirty = BC_TRUE;   /* a new pairing may have been stored */
            gui_info(&x);
        }
        if (x.pending_play[0] && x.eng && bc_engine_state_of(x.eng) == BC_ENG_STREAMING) {
            const char *err = NULL;
            if (bc_engine_play_wav(x.eng, x.pending_play, &err) && x.gui)
                bc_gui_error(x.gui, MSG_ERR_FILE, err);
            x.pending_play[0] = 0;
            title_update(&x);
        }
        if (x.gui && x.eng && ++tick % 10 == 0) {   /* file playback: the time moves (checked every ~200 ms) */
            char st[160];
            bc_engine_status(x.eng, st, sizeof st);
            if (!strncmp(st, "playing ", 8) ? strcmp(st, x.playing) != 0 : x.playing[0] != 0) {
                strcpy(x.playing, !strncmp(st, "playing ", 8) ? st : "");
                gui_info(&x);
            }
        }
        if (x.want_pin) {                 /* no GUI here: the code comes in over ARexx */
            x.want_pin = BC_FALSE;
            strcpy(x.last_error, "the receiver shows a code: send PIN <code> over ARexx");
        }
        if (x.eng && bc_engine_state_of(x.eng) == BC_ENG_FAILED) {
            x.pending_play[0] = 0;      /* not for some later connection */
            bc_engine_stop(x.eng);
            engine_down(&x);
        } else if (x.eng && bc_engine_state_of(x.eng) == BC_ENG_IDLE) {
            engine_down(&x);            /* the receiver ended it: no engine, no 20 ms polling */
            gui_info(&x);
        }
        if (x.volume_save_at && bc_host_env(x.h)->now_us(bc_host_env(x.h)->ctx) >= x.volume_save_at) {
            char v[8];
            x.volume_save_at = 0;
            sprintf(v, "%d", x.volume);
            save_setting(&x, "volume", v);
        }
        if (x.tone_save_at && bc_host_env(x.h)->now_us(bc_host_env(x.h)->ctx) >= x.tone_save_at) {
            char v[24];
            x.tone_save_at = 0;
            sprintf(v, "%d %d", x.bass, x.treble);
            save_setting(&x, "tone", v);
        }
    }
    search_cancel(&x);
    engine_down(&x);
    keep_rexx = !bc_hippo_exit();       /* a message still out needs the library's strings */
    bc_offload_exit();                  /* a helper may still sit in a driver requester */
    if (x.gui) bc_gui_close(x.gui);
    bc_host_close(x.h);
out_ports:
    bc_locale_close();                  /* safe when it never opened */
    if (x.rexx) {
        struct Message *m;
        RemPort(x.rexx);
        while ((m = GetMsg(x.rexx)) != NULL) {
            ((struct RexxMsg *)m)->rm_Result1 = 20;
            ReplyMsg(m);
        }
        DeleteMsgPort(x.rexx);
    }
    if (x.broker) DeleteCxObjAll(x.broker);
    if (x.cxport) {
        struct Message *m;
        while ((m = GetMsg(x.cxport)) != NULL) ReplyMsg(m);
        DeleteMsgPort(x.cxport);
    }
out_args:
    if (!own_tt) ArgArrayDone();
    if (own) FreeDiskObject(own);
out:
    if (IntuitionBase) CloseLibrary((struct Library *)IntuitionBase);
    if (RexxSysBase && !keep_rexx) CloseLibrary((struct Library *)RexxSysBase);
    if (IconBase) CloseLibrary(IconBase);
    if (CxBase) CloseLibrary(CxBase);
    return rc;
}
