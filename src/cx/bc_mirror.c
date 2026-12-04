/* bc_mirror.c - mirror mode: play the mix BoingCast streams also on the
 * Amiga's own sound, at the same time as the receiver (or at once). The
 * stream goes out over the air and comes home to the local card too.
 *
 * boingcast.audio writes every mixed frame into a second ring when one is
 * published (bc_audio_port.mirror): BoingCast's AHI driver is the gateway,
 * and this file plays the copy on one of three outputs:
 *
 *   - an ahi.device unit the user set to a card (Paula, Prelude, Toccata,
 *     AmiGUS through its AHI driver ...): two linked CMD_WRITE requests of
 *     50 ms each;
 *   - an AmiGUS card directly, through amigus.library: the PCM part's
 *     playback FIFO (2048 frames), filled from its watermark interrupt. The
 *     FIFO fill is known to the frame, so the delay is too, and nothing of
 *     AHI's own buffering comes in between. The library calls and the
 *     interrupt feeding follow ProTracker 4.1 (src/sys/amigus41.asm);
 *     the PCM register layout is the one the AmiGUS AHI driver uses;
 *   - a ZZ9000AX directly, through zz9k.library: a ring in the card's
 *     memory that the card converts to its 48 kHz output, fed by a helper
 *     process on the card's own output clock (see the ZZ9000AX part).
 *
 * The delay: in step, the local sound waits as long as the receiver
 * buffers (the sender's 1.5 s); at once, as little as the output needs.
 * The user's fine tuning (bc_mirror_set_offset, -500..+1000 ms) is added
 * to that and takes effect at once: silence is put in, or frames are
 * skipped. The local card's crystal and the E-clock drift apart by a few
 * ppm: when the ring's fill leaves its window around the target, one frame
 * per block is dropped or repeated, so the card's clock stays the master of
 * the local output. All that bookkeeping lives in bc_mirror_core.c; this
 * file is just the metal. */
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <utility/hooks.h>
#include <devices/ahi.h>
#include <devices/timer.h>
#include <libraries/configvars.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <string.h>

#include "bc_mirror.h"
#include "bc_offload.h"
#include "../audio/bc_mirror_core.h"
#include "../host/amiga/bc_lvo.h"

#define RATE        44100UL
#define CHUNK       2205UL          /* AHI: frames per request, 50 ms */
#define RING        (1UL << 18)     /* about 6 s */

/* AmiGUS PCM part (registers relative to agus_PcmBase): the register map */
#define AG_INT_CONTROL   0x00       /* write: bit 15 set (1) or clear (0) the given flags */
#define AG_INT_ENABLE    0x02
#define AG_PLAY_FORMAT   0x04
#define AG_PLAY_RATE     0x06
#define AG_PLAY_RESET    0x08       /* strobe */
#define AG_PLAY_WTMK     0x0A       /* in words */
#define AG_PLAY_WRITE    0x0C       /* long: one stereo 16-bit frame */
#define AG_PLAY_USAGE    0x10       /* words in the FIFO */
#define AG_F_EMPTY       0x0001
#define AG_F_FULL        0x0002
#define AG_F_WTMK        0x0004
#define AG_F_SET         0x8000
#define AG_FMT_S16       0x0003     /* stereo, 16 bit, big-endian, signed */
#define AG_RATE_44100    0x0006
#define AG_RATE_INTERP   0x4000
#define AG_RATE_ON       0x8000
#define AG_FIFO_WORDS    4096UL
#define AG_FIFO_FRAMES   2048UL
#define AG_WTMK_WORDS    2048UL     /* interrupt at half full: 23 ms of room */
#define AG_FLAG_PCM      0x0001
#define AG_BUSY          0x0100     /* error: in use (| the busy parts) */

/* bare-metal register pokes (expect a bc_mirror *m in scope) */
#define AG_R16(o)    (*(volatile UWORD *)(m->pcm + (o)))
#define AG_W16(o, v) (*(volatile UWORD *)(m->pcm + (o)) = (UWORD)(v))
#define AG_W32(o, v) (*(volatile ULONG *)(m->pcm + (o)) = (ULONG)(v))

struct AmiGUSCard {                 /* the start of amigus.library's struct AmiGUS */
    APTR pcm_base, wavetable_base, codec_base;
};

/* amigus.library calls: straight jsr through the LVO table, no proto
 * headers needed (bc_lvo.h) */
BC_LVO1(30, APTR, ag_FindCard, struct Library *, APTR, a0);
BC_LVO3(36, ULONG, ag_ReserveCard, struct Library *, APTR, a0, LONG, d0, APTR, d1);
BC_LVO3NR(42, ag_FreeCard, struct Library *, APTR, a0, LONG, d0, APTR, d1);
BC_LVO5(48, ULONG, ag_InstallInterrupt, struct Library *, APTR, a0, LONG, d0, APTR, d1, APTR, d2, APTR, d3);
BC_LVO3NR(54, ag_RemoveInterrupt, struct Library *, APTR, a0, LONG, d0, APTR, d1);

/* ahi.device as a library (its device base is the library base) */
BC_LVO1(42, struct AHIAudioCtrl *, ll_AllocAudio, struct Library *, struct TagItem *, a1);
BC_LVO1NR(48, ll_FreeAudio, struct Library *, struct AHIAudioCtrl *, a2);
BC_LVO2(60, ULONG, ll_ControlAudio, struct Library *, struct AHIAudioCtrl *, a2, struct TagItem *, a1);
BC_LVO5NR(66, ll_SetVol, struct Library *, ULONG, d0, LONG, d1, LONG, d2, struct AHIAudioCtrl *, a2, ULONG, d3);
BC_LVO4NR(72, ll_SetFreq, struct Library *, ULONG, d0, ULONG, d1, struct AHIAudioCtrl *, a2, ULONG, d2);
BC_LVO6NR(78, ll_SetSound, struct Library *, ULONG, d0, ULONG, d1, ULONG, d2, LONG, d3, struct AHIAudioCtrl *, a2,
          ULONG, d4);
BC_LVO4(90, ULONG, ll_LoadSound, struct Library *, ULONG, d0, ULONG, d1, APTR, a0, struct AHIAudioCtrl *, a2);

/* ZZ9000AX: the audio fabric's direct-ring lease (ZZ9000 SDK, MIT:
 * include/zz9k/abi.h and audio.h; the firmware's docs/audio-fabric.md) */
#define ZX_MNT           0x6d6eL    /* the ZZ9000's expansion ids: MNT Research, */
#define ZX_Z3            4L         /* the Zorro III board */
#define ZX_Z2            3L         /* and the Zorro II one */
#define ZX_CAP_FABRIC    (1UL << 27)    /* ZZ9K_CAP_AUDIO_FABRIC */
#define ZX_SVC_AUDIO     0x0500UL
#define ZX_SVC_RATE      (1UL << 23)    /* ZZ9K_SERVICE_FLAG_AUDIO_FABRIC_RATE */
#define ZX_OP_ACQUIRE    0x0513
#define ZX_OP_RELEASE    0x0514
#define ZX_ST_BUSY       2L
#define ZX_ST_BAD        4L         /* ZZ9K_STATUS_BAD_REQUEST */
#define ZX_ST_TIMEOUT    7L
#define ZX_FL_RATE       1UL        /* acquire: a source rate is given */
#define ZX_FL_BE         2UL        /* and the samples are big-endian */
#define ZX_CT_LE         2UL        /* grant: source rate, stereo S16LE */
#define ZX_CT_BE         4UL        /* the same, S16BE */
#define ZX_GEOMETRY      3840UL     /* grant: bytes of a 20 ms card period */
#define ZX_CTL_SIZE      128UL      /* control block: producer line, card line */
#define ZX_ID_STREAM     3UL        /* meter identity: an SDK stream */
#define ZX_GAIN          128UL      /* unity */
#define ZX_TICKS         250UL      /* mailbox timeout (ZZ9K_DEFAULT_TIMEOUT_TICKS) */
#define ZX_FRAMES        (RATE / 50)        /* one 20 ms period at 44.1 kHz */
#define ZX_QUEUE         (11 * ZX_FRAMES)   /* kept between the core and the card's DAC */
#define ZX_WAKE_US       10000UL

typedef struct {                    /* ZZ9KMailboxEntry, the request and the reply */
    ULONG id;
    UWORD op, status, flags, len;
    ULONG cookie;
    ULONG p[12];                    /* the payload: big-endian words, as the 68k has them */
} zx_entry;
typedef struct {                    /* ZZ9KCaps */
    ULONG magic;
    UWORD major, minor;
    ULONG caps, rest[12];
} zx_caps;
typedef struct {                    /* ZZ9KServiceInfo */
    ULONG id, version, caps, flags, op_base, op_count, max_inline;
    char name[22];
} zx_service;

BC_LVO1(30, LONG, zx_QueryCaps, struct Library *, zx_caps *, a0);
BC_LVO2(36, LONG, zx_QueryService, struct Library *, ULONG, d0, zx_service *, a0);
BC_LVO3(48, LONG, zx_Call, struct Library *, zx_entry *, a0, zx_entry *, a1, ULONG, d0);
BC_LVO3(72, struct ConfigDev *, zx_FindConfigDev, struct Library *, struct ConfigDev *, a0, LONG, d0, LONG, d1);

struct bc_mirror {
    int kind;                       /* BC_MIRROR_AMIGUS, BC_MIRROR_ZZ9000, BC_MIRROR_MODE or an AHI unit (0-3) */
    bc_mirror_core c;               /* ring, delay, drift (src/audio/bc_mirror_core.c) */
    uint32_t *store;
    /* AHI */
    struct MsgPort *port;
    struct AHIRequest *req[2];
    struct AHIRequest *link;
    bc_bool busy[2], device_open;
    int unit;
    /* an AHI mode through ahi.device's own interface: two sounds of CHUNK
     * frames, the one that is not playing refilled when the other starts */
    ULONG mode;
    struct Library *ahib;
    struct AHIAudioCtrl *actrl;
    struct Hook hook;
    struct AHISampleInfo si[2];
    volatile int next;              /* the sound the hook sees starting next */
    bc_bool playing_ll;
    /* AHI drivers note the task that allocates the audio and signal it from
     * Start and Stop (the pattern of AHI's own example drivers), so one
     * helper does all of it and lives as long as the mode plays. The
     * ZZ9000AX has a helper of its own too (zx_task). */
    struct Task *lltask;
    bc_bool helper;                 /* a helper owns the output */
    bc_bool ll_done;                /* main task: its done call has run */
    volatile bc_bool ll_gone;       /* helper: everything is closed again */
    LONG open_rc;                   /* OpenDevice's answer, from the helper */
    bc_bool opening, closing, failed;   /* opening: the helper is still setting up */
    WORD *buf[2];
    uint32_t tmp[CHUNK];
    /* AmiGUS */
    struct Library *ag_lib;
    APTR ag_card;
    volatile UBYTE *pcm;
    bc_bool reserved, irq_on;
    volatile bc_bool playing;
    uint32_t agtmp[AG_FIFO_FRAMES];
    /* ZZ9000AX (all of it belongs to the helper) */
    struct Library *zx_lib;
    volatile UBYTE *zx_board;
    ULONG zx_board_size;
    struct MsgPort *zx_port;
    struct timerequest *zx_tr;
    bc_bool zx_timer, zx_held, zx_swap;
    ULONG zx_slot, zx_gen, zx_cap, zx_off, zx_seq, zx_beat;
    volatile ULONG *zx_ring, *zx_pline, *zx_fline;
    unsigned long long zx_write, zx_used;   /* ring bytes written, and taken by the card */
    const char *zx_err;             /* why the helper gave up */
};

static char mirror_err[48];
static int ll_live;                 /* helpers that own an output right now */
static const char ag_owner[] = "BoingCast";

const char *bc_mirror_error(void) { return mirror_err; }

/* ------------------------------------------------------------ AHI */

/* one 50 ms block from the core into request i, unpacked to interleaved
 * 16-bit words, and off it goes linked behind the other request */
static void ahi_send(bc_mirror *m, int i)
{
    struct AHIRequest *r = m->req[i];
    ULONG k;
    bc_mirror_core_take(&m->c, m->tmp, CHUNK);
    for (k = 0; k < CHUNK; k++) {
        m->buf[i][2 * k] = (WORD)(m->tmp[k] >> 16);
        m->buf[i][2 * k + 1] = (WORD)(m->tmp[k] & 0xFFFF);
    }
    r->ahir_Std.io_Message.mn_Node.ln_Pri = 0;
    r->ahir_Std.io_Command = CMD_WRITE;
    r->ahir_Std.io_Data = m->buf[i];
    r->ahir_Std.io_Length = CHUNK * 4;
    r->ahir_Std.io_Offset = 0;
    r->ahir_Type = AHIST_S16S;
    r->ahir_Frequency = RATE;
    r->ahir_Volume = 0x10000;
    r->ahir_Position = 0x8000;
    r->ahir_Link = m->link;           /* gapless: queued behind the other one */
    SendIO((struct IORequest *)r);
    m->link = r;
    m->busy[i] = BC_TRUE;
}

/* OpenDevice runs in a helper process (bc_offload): the unit's driver may
 * put up a requester in there (an AmiGUS that ProTracker holds), and the
 * stream must not wait for that click. */
static void ahi_open_work(void *arg)
{
    bc_mirror *m = (bc_mirror *)arg;
    m->open_rc = OpenDevice((STRPTR)AHINAME, (ULONG)m->unit, (struct IORequest *)m->req[0], 0);
}

/* The mode: ahi.device without a unit, then an audio control of our own
 * (this loads the mode's driver, which may put up a requester: in the
 * helper that stops nothing else). */
static void ll_setup(bc_mirror *m)
{
    m->open_rc = OpenDevice((STRPTR)AHINAME, AHI_NO_UNIT, (struct IORequest *)m->req[0], 0);
    if (m->open_rc) return;
    m->device_open = BC_TRUE;
    m->ahib = (struct Library *)m->req[0]->ahir_Std.io_Device;
    {
        struct TagItem t[7];
        t[0].ti_Tag = AHIA_AudioID; t[0].ti_Data = m->mode;
        t[1].ti_Tag = AHIA_MixFreq; t[1].ti_Data = RATE;
        t[2].ti_Tag = AHIA_Channels; t[2].ti_Data = 1;
        t[3].ti_Tag = AHIA_Sounds; t[3].ti_Data = 2;
        t[4].ti_Tag = AHIA_SoundFunc; t[4].ti_Data = (ULONG)&m->hook;
        t[5].ti_Tag = AHIA_UserData; t[5].ti_Data = (ULONG)m;
        t[6].ti_Tag = TAG_DONE;
        m->actrl = ll_AllocAudio(m->ahib, t);
    }
    if (!m->actrl) { m->open_rc = -1; return; }
    {
        int i;
        for (i = 0; i < 2; i++) {
            m->si[i].ahisi_Type = AHIST_S16S;
            m->si[i].ahisi_Address = m->buf[i];
            m->si[i].ahisi_Length = CHUNK;
            if (ll_LoadSound(m->ahib, (ULONG)i, AHIST_DYNAMICSAMPLE, &m->si[i], m->actrl)) { m->open_rc = -2; return; }
        }
    }
}

/* AHI calls this as each sound starts: the other one is refilled from the
 * core (a block of CHUNK frames, in the ring's layout, which on a big-endian
 * CPU is the interleaved 16-bit stereo AHI wants) and queued behind it.
 * It may run in an interrupt: the core takes no locks, the buffers are ours. */
static ULONG ll_sound(BC_ASM(a0, struct Hook *h), BC_ASM(a2, struct AHIAudioCtrl *ac),
                      BC_ASM(a1, struct AHISoundMessage *sm))
{
    bc_mirror *m = (bc_mirror *)h->h_Data;
    int o = 1 - m->next;
    (void)sm;
    bc_mirror_core_take(&m->c, (uint32_t *)(void *)m->buf[o], CHUNK);
    ll_SetSound(m->ahib, 0, (ULONG)o, 0, 0, ac, 0);
    m->next = o;
    return 0;
}

/* silence in both, then play: the hook keeps it going from here */
static void ll_start(bc_mirror *m)
{
    struct TagItem t[2];
    memset(m->buf[0], 0, CHUNK * 4);
    memset(m->buf[1], 0, CHUNK * 4);
    m->next = 0;
    ll_SetFreq(m->ahib, 0, RATE, m->actrl, AHISF_IMM);
    ll_SetVol(m->ahib, 0, 0x10000L, 0x8000L, m->actrl, AHISF_IMM);
    ll_SetSound(m->ahib, 0, 0, 0, 0, m->actrl, AHISF_IMM);
    t[0].ti_Tag = AHIC_Play; t[0].ti_Data = TRUE;
    t[1].ti_Tag = TAG_DONE;
    ll_ControlAudio(m->ahib, m->actrl, t);
    m->playing_ll = BC_TRUE;
}

/* stop (no hook after this), free the audio, close the device: by the task
 * that set it up */
static void ll_stop(bc_mirror *m)
{
    if (m->actrl) {
        struct TagItem t[2];
        t[0].ti_Tag = AHIC_Play; t[0].ti_Data = FALSE;
        t[1].ti_Tag = TAG_DONE;
        if (m->playing_ll) ll_ControlAudio(m->ahib, m->actrl, t);
        ll_FreeAudio(m->ahib, m->actrl);
        m->actrl = NULL;
        m->playing_ll = BC_FALSE;
    }
    if (m->device_open) {
        CloseDevice((struct IORequest *)m->req[0]);
        m->device_open = BC_FALSE;
    }
}

/* the helper for a mode: set up, play until the mirror is closed (Ctrl-C
 * from bc_mirror_close, which sets closing first), take it all down */
static void ll_task(void *arg)
{
    bc_mirror *m = (bc_mirror *)arg;
    /* ll_live was counted up by bc_mirror_open; down in ahi_open_done */
    Forbid();
    m->lltask = FindTask(NULL);
    Permit();
    if (!m->closing) ll_setup(m);
    if (m->open_rc == 0 && m->actrl && !m->closing) {
        ll_start(m);
        m->opening = BC_FALSE;              /* from here a close waits for us */
        while (!m->closing) Wait(SIGBREAKF_CTRL_C);
    }
    ll_stop(m);
    m->ll_gone = BC_TRUE;
}

static void ahi_free(bc_mirror *m);

/* back on the main task: clone request 1, or note why it failed; a mirror
 * closed in the meantime is freed here */
static void ahi_open_done(void *arg)
{
    bc_mirror *m = (bc_mirror *)arg;
    m->opening = BC_FALSE;
    if (m->kind == BC_MIRROR_MODE) {            /* the helper has ended, or (no helper) set it up here */
        if (m->helper && !m->ll_done) ll_live--;
        m->ll_done = BC_TRUE;
        if (m->open_rc != 0) {
            strcpy(mirror_err, m->open_rc == -1 ? "AHI mode not available" : m->open_rc == -2 ?
                   "AHI mode: out of memory" : "ahi.device not available");
            m->failed = BC_TRUE;
        }
        if (m->closing) ahi_free(m);
        return;
    }
    if (m->open_rc == 0) {
        m->device_open = BC_TRUE;
        m->req[1] = (struct AHIRequest *)AllocVec(sizeof(struct AHIRequest), MEMF_PUBLIC);
        if (m->req[1]) CopyMem(m->req[0], m->req[1], sizeof(struct AHIRequest));
        else { strcpy(mirror_err, "out of memory"); m->failed = BC_TRUE; }
    } else {
        strcpy(mirror_err, "AHI unit not available");
        m->failed = BC_TRUE;
    }
    if (m->closing) ahi_free(m);
}

/* two buffers, a port and request 0; ahi.device is then opened on the unit
 * in the background (above). On failure ahi_close tidies whatever got built. */
static bc_bool ahi_open(bc_mirror *m, int unit)
{
    m->buf[0] = (WORD *)AllocVec(CHUNK * 4, MEMF_PUBLIC | MEMF_CLEAR);
    m->buf[1] = (WORD *)AllocVec(CHUNK * 4, MEMF_PUBLIC | MEMF_CLEAR);
    m->port = CreateMsgPort();
    if (!m->buf[0] || !m->buf[1] || !m->port) return BC_FALSE;
    m->req[0] = (struct AHIRequest *)CreateIORequest(m->port, sizeof(struct AHIRequest));
    if (!m->req[0]) return BC_FALSE;
    m->req[0]->ahir_Version = 4;
    m->unit = unit;
    m->hook.h_Entry = (HOOKFUNC)ll_sound;
    m->hook.h_Data = m;
    m->opening = BC_TRUE;
    if (m->kind == BC_MIRROR_MODE) {
        m->helper = BC_TRUE;
        if (bc_offload_run(ll_task, ahi_open_done, m)) { ll_live++; return BC_TRUE; }
        m->helper = BC_FALSE;                   /* no helper: all of it on this task */
        m->opening = BC_FALSE;
        ll_setup(m);
        if (m->open_rc == 0) ll_start(m);
        ahi_open_done(m);
        return !m->failed;
    }
    if (bc_offload_run(ahi_open_work, ahi_open_done, m)) return BC_TRUE;
    m->opening = BC_FALSE;                      /* no helper: open it here after all */
    ahi_open_work(m);
    ahi_open_done(m);
    return !m->failed;
}

/* the double-buffer ping-pong: both idle, start both once the ring holds
 * the target; otherwise refill each request that came back */
static void ahi_poll(bc_mirror *m)
{
    int i;
    if (!m->device_open || !m->req[1]) return;  /* still opening, or it failed */
    if (!m->busy[0] && !m->busy[1]) {
        m->link = NULL;
        if (bc_ring_fill(&m->c.ring) < m->c.target) return;
        ahi_send(m, 0);
        ahi_send(m, 1);
        return;
    }
    for (i = 0; i < 2; i++)
        if (m->busy[i] && CheckIO((struct IORequest *)m->req[i])) {
            WaitIO((struct IORequest *)m->req[i]);
            m->busy[i] = BC_FALSE;
            if (m->link == m->req[i]) m->link = NULL;
            if (m->c.started) ahi_send(m, i);   /* ran dry: let both play out, wait again */
        }
}

/* abort what is still in flight, then free in reverse order */
static void ahi_close(bc_mirror *m)
{
    int i;
    if (m->kind == BC_MIRROR_MODE) ll_stop(m);  /* without a helper; with one it is done already */
    for (i = 0; i < 2; i++)
        if (m->req[i] && m->busy[i]) {
            AbortIO((struct IORequest *)m->req[i]);
            WaitIO((struct IORequest *)m->req[i]);
        }
    if (m->device_open) CloseDevice((struct IORequest *)m->req[0]);
    if (m->req[1]) FreeVec(m->req[1]);
    if (m->req[0]) DeleteIORequest((struct IORequest *)m->req[0]);
    if (m->port) DeleteMsgPort(m->port);
    if (m->buf[0]) FreeVec(m->buf[0]);
    if (m->buf[1]) FreeVec(m->buf[1]);
}

/* ------------------------------------------------------------ AmiGUS */

/* top the FIFO up from the ring (interrupt, or the task at the start):
 * the room left in frames, minus a small safety margin of 4 */
static void ag_fill(bc_mirror *m)
{
    LONG room = ((LONG)AG_FIFO_WORDS - (LONG)AG_R16(AG_PLAY_USAGE)) / 2 - 4;
    ULONG k;
    if (room <= 0) return;
    if (room > (LONG)AG_FIFO_FRAMES) room = (LONG)AG_FIFO_FRAMES;
    bc_mirror_core_take(&m->c, m->agtmp, (ULONG)room);
    for (k = 0; k < (ULONG)room; k++)
        AG_W32(AG_PLAY_WRITE, m->agtmp[k]);
}

/* The interrupt handler, on the card's beat: FIFO empty or below the
 * watermark means refill, then acknowledge. Returns 1 when it handled
 * one of those, 0 when neither flag was up. */
/* The handler's data is this slot, not the mirror itself: ag_close empties
 * it before the mirror is freed, so a handler that outlives its removal
 * (another program on the card, a RemoveInterrupt that did not take)
 * finds nothing to touch instead of freed memory. */
typedef struct { bc_mirror *volatile m; } ag_slot_t;
static ag_slot_t ag_slot;

static LONG ag_irq(BC_ASM(a0, APTR data))
{
    bc_mirror *m = ((ag_slot_t *)data)->m;
    UWORD st;
    if (!m) return 0;                                /* closed: not ours any more */
    st = AG_R16(AG_INT_CONTROL) & AG_R16(AG_INT_ENABLE);
    if (!(st & (AG_F_EMPTY | AG_F_WTMK)))
        return 0;
    if (m->playing)
        ag_fill(m);
    AG_W16(AG_INT_CONTROL, AG_F_EMPTY | AG_F_WTMK);      /* clear what was handled */
    return 1;
}

/* playback off, interrupts masked and cleared, FIFO reset: a quiet card */
static void ag_stop_hw(bc_mirror *m)
{
    AG_W16(AG_PLAY_RATE, 0);
    AG_W16(AG_INT_ENABLE, AG_F_EMPTY | AG_F_FULL | AG_F_WTMK);   /* mask */
    AG_W16(AG_INT_CONTROL, AG_F_EMPTY | AG_F_FULL | AG_F_WTMK);  /* clear */
    AG_W16(AG_PLAY_RESET, 0);
}

/* reserve the PCM part and start it: it plays silence until the ring holds
 * the delay, so the card's clock runs all the time */
static bc_bool ag_open(bc_mirror *m)
{
    ULONG e;
    m->ag_lib = OpenLibrary((STRPTR)"amigus.library", 1);
    if (!m->ag_lib) { strcpy(mirror_err, "no amigus.library"); return BC_FALSE; }
    m->ag_card = ag_FindCard(m->ag_lib, NULL);
    if (!m->ag_card) { strcpy(mirror_err, "no AmiGUS card"); return BC_FALSE; }
    m->pcm = (volatile UBYTE *)((struct AmiGUSCard *)m->ag_card)->pcm_base;
    Forbid();
    e = ag_ReserveCard(m->ag_lib, m->ag_card, AG_FLAG_PCM, (APTR)ag_owner);
    Permit();
    if (e) {
        strcpy(mirror_err, (e & 0xFF00) == AG_BUSY ? "AmiGUS in use (AHI?)" : "AmiGUS not available");
        return BC_FALSE;
    }
    m->reserved = BC_TRUE;
    ag_stop_hw(m);
    AG_W16(AG_PLAY_WTMK, AG_WTMK_WORDS);
    ag_slot.m = m;
    if (ag_InstallInterrupt(m->ag_lib, m->ag_card, AG_FLAG_PCM, (APTR)ag_owner, (APTR)ag_irq, &ag_slot)) {
        ag_slot.m = NULL;
        strcpy(mirror_err, "AmiGUS interrupt not available");
        return BC_FALSE;
    }
    m->irq_on = BC_TRUE;
    ag_fill(m);                                       /* the first FIFO full (silence) */
    m->playing = BC_TRUE;
    AG_W16(AG_INT_ENABLE, AG_F_SET | AG_F_EMPTY | AG_F_WTMK);
    AG_W16(AG_PLAY_FORMAT, AG_FMT_S16);
    AG_W16(AG_PLAY_RATE, AG_RATE_44100 | AG_RATE_INTERP | AG_RATE_ON);
    return BC_TRUE;
}

/* stop the card, unhook the interrupt, hand the PCM part back */
static void ag_close(bc_mirror *m)
{
    if (m->reserved) {
        /* quiet the card before the handler lets go of m, in one go: an
         * interrupt in between would find no owner, stay asserted and
         * never let the task run again */
        Disable();
        m->playing = BC_FALSE;
        ag_stop_hw(m);
        if (ag_slot.m == m) ag_slot.m = NULL;
        Enable();
        if (m->irq_on) ag_RemoveInterrupt(m->ag_lib, m->ag_card, AG_FLAG_PCM, (APTR)ag_owner);
        ag_FreeCard(m->ag_lib, m->ag_card, AG_FLAG_PCM, (APTR)ag_owner);
    }
    if (m->ag_lib) CloseLibrary(m->ag_lib);
}

/* ------------------------------------------------------------ ZZ9000AX */

/* The ZZ9000AX through zz9k.library, as the card's AHI driver plays it: a
 * direct-ring lease of the card's audio fabric. The card takes 44.1 kHz
 * stereo 16-bit samples from a ring in its own memory, converts them to its
 * 48 kHz output and mixes them with whatever else plays there. Writing
 * the samples and the write cursor costs no mailbox call; the cursor is
 * also the lease's heartbeat (the card ends a lease that stays quiet for
 * 2 s). There is no interrupt for it: a helper process at priority 10
 * wakes every 10 ms and writes whole 20 ms periods.
 *
 * The card gives credit for the ring only when its DAC has played a
 * period (audio_fabric_lease.c, fabric_ring_source_retire), so the credit
 * is the card's clock, and what is written but not yet credited is exactly
 * what the card still holds. The helper keeps that at ZX_QUEUE frames:
 * the local sound is that far behind the core (about 0.2 s), and the card
 * always has more than its own fill-ahead (six periods) staged, which it
 * also needs before it starts the lease. */

/* the board: Zorro III, else Zorro II (expansion.library, as the SDK does) */
static struct ConfigDev *zx_card(void)
{
    struct Library *ex = OpenLibrary((STRPTR)"expansion.library", 0);
    struct ConfigDev *cd = NULL;
    if (ex) {
        cd = zx_FindConfigDev(ex, NULL, ZX_MNT, ZX_Z3);
        if (!cd) cd = zx_FindConfigDev(ex, NULL, ZX_MNT, ZX_Z2);
        CloseLibrary(ex);
    }
    return cd;
}

bc_bool bc_mirror_zz9000_present(void)
{
    struct Library *lib;
    zx_caps caps;
    bc_bool yes;
    if (!zx_card()) return BC_FALSE;
    lib = OpenLibrary((STRPTR)"zz9k.library", 2);
    if (!lib) return BC_FALSE;
    memset(&caps, 0, sizeof caps);
    yes = zx_QueryCaps(lib, &caps) == 0 && (caps.caps & ZX_CAP_FABRIC) != 0;
    CloseLibrary(lib);
    return yes;
}

static void zx_request(zx_entry *rq, UWORD op)
{
    memset(rq, 0, sizeof *rq);
    rq->op = op;
    rq->flags = 1;                  /* ZZ9K_ENTRY_INLINE_PAYLOAD */
    rq->len = sizeof rq->p;
}

/* The producer line under its seqlock: odd while it changes, the next even
 * value once the write cursor (after the samples it covers), a new
 * heartbeat and the flags (0: playing) are in. */
static void zx_publish(bc_mirror *m)
{
    volatile ULONG *pl = m->zx_pline;
    ULONG next = (m->zx_seq + 2) & ~1UL;
    pl[0] = next | 1;
    pl[1] = m->zx_gen;
    pl[2] = (ULONG)(m->zx_write >> 32);
    pl[3] = (ULONG)m->zx_write;
    pl[4] = ++m->zx_beat;
    pl[5] = 0;
    pl[0] = next;
    m->zx_seq = next;
    CacheClearE((APTR)pl, 64, CACRF_ClearD);
}

/* The card's line: how far it has taken the ring. FALSE when the lease is
 * gone (another generation, a fault status, a cursor out of reach). A line
 * caught while the card writes it is read again; torn every time, the old
 * credit stays. */
static bc_bool zx_credit(bc_mirror *m)
{
    volatile ULONG *fl = m->zx_fline;
    int i;
    for (i = 0; i < 8; i++) {
        ULONG seq, gen, hi, lo, st;
        unsigned long long used;
        CacheClearE((APTR)fl, 64, CACRF_ClearD);
        seq = fl[0]; gen = fl[1]; hi = fl[2]; lo = fl[3]; st = fl[4];
        if (seq != fl[0] || (seq & 1)) continue;
        used = (unsigned long long)hi << 32 | lo;
        if (gen != m->zx_gen || st || used > m->zx_write || m->zx_write - used > m->zx_cap) return BC_FALSE;
        m->zx_used = used;
        return BC_TRUE;
    }
    return BC_TRUE;
}

/* A grant is taken only when it is the lease asked for and both of its
 * ranges lie inside the board; then the first publication makes it live. */
static bc_bool zx_grant(bc_mirror *m, const ULONG *g, ULONG flags)
{
    ULONG ring = g[2], cap = g[3], ctl = g[4], size = m->zx_board_size;
    m->zx_slot = g[0];
    m->zx_gen = g[1];
    m->zx_held = BC_TRUE;
    m->zx_swap = !(flags & ZX_FL_BE);
    if (!m->zx_gen || g[7] != (m->zx_swap ? ZX_CT_LE : ZX_CT_BE) || g[11] != RATE || g[5] != ZX_GEOMETRY ||
        cap < ZX_QUEUE * 4 || cap % ZX_GEOMETRY || (ring & 3) || (ctl & 63) ||
        ring > size || cap > size - ring || ctl > size || ZX_CTL_SIZE > size - ctl ||
        (ctl < ring + cap && ring < ctl + ZX_CTL_SIZE))
        return BC_FALSE;
    m->zx_cap = cap;
    m->zx_ring = (volatile ULONG *)(m->zx_board + ring);
    m->zx_pline = (volatile ULONG *)(m->zx_board + ctl);
    m->zx_fline = (volatile ULONG *)(m->zx_board + ctl + 64);
    zx_publish(m);
    return BC_TRUE;
}

/* Hand the lease back. A refusal changes nothing: without a heartbeat the
 * card ends it within 2 s. */
static void zx_release(bc_mirror *m)
{
    zx_entry rq, rp;
    if (!m->zx_held) return;
    m->zx_held = BC_FALSE;
    zx_request(&rq, ZX_OP_RELEASE);
    rq.p[0] = m->zx_slot;
    rq.p[1] = m->zx_gen;
    zx_Call(m->zx_lib, &rq, &rp, ZX_TICKS);
}

/* Slot 1, then slot 2 (the AHI driver or a player may have one). Big-endian
 * samples first; firmware before that refuses the flag, and then this side
 * swaps the bytes. */
static const char *zx_acquire(bc_mirror *m)
{
    zx_entry rq, rp;
    ULONG slot, flags = ZX_FL_RATE | ZX_FL_BE;
    bc_bool busy = BC_FALSE;
    for (slot = 1; slot <= 2; slot++) {
        LONG st;
        for (;;) {
            zx_request(&rq, ZX_OP_ACQUIRE);
            rq.p[0] = slot;
            rq.p[1] = ZX_ID_STREAM;
            rq.p[2] = ZX_GAIN;
            rq.p[3] = flags;
            rq.p[4] = RATE;
            st = zx_Call(m->zx_lib, &rq, &rp, ZX_TICKS);
            if (st != ZX_ST_BAD || !(flags & ZX_FL_BE)) break;
            flags = ZX_FL_RATE;
        }
        if (st == ZX_ST_TIMEOUT) return "ZZ9000AX does not answer";
        if (st == ZX_ST_BUSY) busy = BC_TRUE;
        if (st) continue;
        if (zx_grant(m, rp.p, flags)) return NULL;
        zx_release(m);
    }
    return busy ? "ZZ9000AX in use" : "ZZ9000AX not available";
}

/* the library, the board, a firmware with source-rate leases and the
 * output clock, the helper's timer, then the lease */
static const char *zx_setup(bc_mirror *m)
{
    struct ConfigDev *cd;
    zx_caps caps;
    zx_service svc;
    m->zx_lib = OpenLibrary((STRPTR)"zz9k.library", 2);
    if (!m->zx_lib) return "no zz9k.library";
    cd = zx_card();
    if (!cd) return "no ZZ9000 card";
    m->zx_board = (volatile UBYTE *)cd->cd_BoardAddr;
    m->zx_board_size = cd->cd_BoardSize;
    memset(&caps, 0, sizeof caps);
    memset(&svc, 0, sizeof svc);
    if (zx_QueryCaps(m->zx_lib, &caps) || !(caps.caps & ZX_CAP_FABRIC) ||
        zx_QueryService(m->zx_lib, ZX_SVC_AUDIO, &svc) || !(svc.flags & ZX_SVC_RATE))
        return "ZZ9000AX firmware too old";
    m->zx_port = CreateMsgPort();
    if (m->zx_port) m->zx_tr = (struct timerequest *)CreateIORequest(m->zx_port, sizeof(struct timerequest));
    if (!m->zx_tr) return "out of memory";
    if (OpenDevice((STRPTR)TIMERNAME, UNIT_MICROHZ, (struct IORequest *)m->zx_tr, 0)) return "no timer.device";
    m->zx_timer = BC_TRUE;
    return zx_acquire(m);
}

/* one period from the core into the ring, wrapping at its end */
static void zx_put(bc_mirror *m)
{
    volatile ULONG *d = m->zx_ring + (m->zx_off >> 2);
    ULONG first = (m->zx_cap - m->zx_off) >> 2, k;
    bc_mirror_core_take(&m->c, m->tmp, ZX_FRAMES);
    if (m->zx_swap)
        for (k = 0; k < ZX_FRAMES; k++)
            m->tmp[k] = ((m->tmp[k] & 0x00FF00FFUL) << 8) | ((m->tmp[k] >> 8) & 0x00FF00FFUL);
    if (first > ZX_FRAMES) first = ZX_FRAMES;
    for (k = 0; k < first; k++) d[k] = m->tmp[k];
    for (; k < ZX_FRAMES; k++) m->zx_ring[k - first] = m->tmp[k];
    CacheClearE((APTR)d, first * 4, CACRF_ClearD);
    if (first < ZX_FRAMES) CacheClearE((APTR)m->zx_ring, (ZX_FRAMES - first) * 4, CACRF_ClearD);
    m->zx_off = (m->zx_off + ZX_FRAMES * 4) % m->zx_cap;
    m->zx_write += ZX_FRAMES * 4;
}

/* Top the card up to ZX_QUEUE frames, whole periods only. A helper held up
 * past what the card has staged leaves it silent for a moment; the core's
 * drift correction then takes the local sound back into step, as it does
 * after a late AmiGUS interrupt. */
static void zx_feed(bc_mirror *m)
{
    while ((ULONG)(m->zx_write - m->zx_used) + ZX_FRAMES * 4 <= ZX_QUEUE * 4)
        zx_put(m);
}

/* the loop: credit, periods, heartbeat, then sleep 10 ms; until the
 * mirror is closed (Ctrl-C) or the lease is gone */
static const char *zx_play(bc_mirror *m)
{
    ULONG sig = 1UL << m->zx_port->mp_SigBit;
    while (!m->closing) {
        if (!zx_credit(m)) return "ZZ9000AX lease lost";
        zx_feed(m);
        zx_publish(m);
        m->zx_tr->tr_node.io_Command = TR_ADDREQUEST;
        m->zx_tr->tr_time.tv_secs = 0;
        m->zx_tr->tr_time.tv_micro = ZX_WAKE_US;
        SendIO((struct IORequest *)m->zx_tr);
        Wait(sig | SIGBREAKF_CTRL_C);
        if (!CheckIO((struct IORequest *)m->zx_tr)) AbortIO((struct IORequest *)m->zx_tr);
        WaitIO((struct IORequest *)m->zx_tr);
    }
    return NULL;
}

/* lease back, timer and library closed: by the helper that opened them.
 * The Ctrl-C of the close goes first, so that the release's mailbox wait
 * does not take it for a cancel. */
static void zx_teardown(bc_mirror *m)
{
    SetSignal(0, SIGBREAKF_CTRL_C);
    zx_release(m);
    if (m->zx_timer) CloseDevice((struct IORequest *)m->zx_tr);
    if (m->zx_tr) DeleteIORequest((struct IORequest *)m->zx_tr);
    if (m->zx_port) DeleteMsgPort(m->zx_port);
    if (m->zx_lib) CloseLibrary(m->zx_lib);
    m->zx_timer = BC_FALSE;
    m->zx_tr = NULL;
    m->zx_port = NULL;
    m->zx_lib = NULL;
}

/* The helper, at priority 10 so that it wakes on time while the main task
 * encrypts. A close (closing, then Ctrl-C) ends it; it says why it gave up
 * in zx_err. */
static void zx_task(void *arg)
{
    bc_mirror *m = (bc_mirror *)arg;
    const char *err = NULL;
    Forbid();
    m->lltask = FindTask(NULL);
    Permit();
    SetTaskPri(m->lltask, 10);
    if (!m->closing) err = zx_setup(m);
    if (!err && !m->closing) {
        m->opening = BC_FALSE;              /* from here a close waits for us */
        err = zx_play(m);
    }
    zx_teardown(m);
    m->zx_err = err;
    m->ll_gone = BC_TRUE;
}

static void zx_free(bc_mirror *m)
{
    if (m->store) FreeVec(m->store);
    FreeVec(m);
}

/* back on the main task: the helper has ended. A mirror closed in the
 * meantime is freed here; otherwise its reason, if any, is reported. */
static void zx_done(void *arg)
{
    bc_mirror *m = (bc_mirror *)arg;
    ll_live--;
    m->ll_done = BC_TRUE;
    m->opening = BC_FALSE;
    if (m->closing) {
        zx_free(m);
        return;
    }
    if (m->zx_err) {
        strcpy(mirror_err, m->zx_err);
        m->failed = BC_TRUE;
    }
}

static bc_bool zx_open(bc_mirror *m)
{
    m->opening = BC_TRUE;
    m->helper = BC_TRUE;
    if (bc_offload_run(zx_task, zx_done, m)) { ll_live++; return BC_TRUE; }
    m->helper = BC_FALSE;
    m->opening = BC_FALSE;
    strcpy(mirror_err, "no helper process");
    return BC_FALSE;
}

/* ------------------------------------------------------------ common */

/* allocate the ring (about 6 s), set the core up with what the chosen
 * output buffers downstream, then bring the hardware up */
bc_mirror *bc_mirror_open(int output, ULONG mode, bc_bool sync, int offset_ms)
{
    bc_mirror *m = (bc_mirror *)AllocVec(sizeof *m, MEMF_PUBLIC | MEMF_CLEAR);
    bc_bool ok;
    mirror_err[0] = 0;
    if (!m) { strcpy(mirror_err, "out of memory"); return NULL; }
    m->store = (uint32_t *)AllocVec(RING * 4, MEMF_PUBLIC | MEMF_CLEAR);
    if (!m->store) { strcpy(mirror_err, "out of memory"); FreeVec(m); return NULL; }
    m->kind = output;
    m->mode = mode;
    if (m->kind == BC_MIRROR_AMIGUS)   /* the FIFO holds between the watermark and full */
        bc_mirror_core_init(&m->c, m->store, RING, sync, offset_ms,
                            (AG_FIFO_FRAMES + AG_WTMK_WORDS / 2) / 2, 512);
    else if (m->kind == BC_MIRROR_ZZ9000)   /* the queue on the card, half a period taken on average */
        bc_mirror_core_init(&m->c, m->store, RING, sync, offset_ms, ZX_QUEUE - ZX_FRAMES / 2, 2 * ZX_FRAMES);
    else if (m->kind == BC_MIRROR_MODE)  /* one sound playing, one queued, and AHI's mixing buffer */
        bc_mirror_core_init(&m->c, m->store, RING, sync, offset_ms, CHUNK * 2, CHUNK);
    else                               /* one request playing, one queued */
        bc_mirror_core_init(&m->c, m->store, RING, sync, offset_ms, CHUNK * 3 / 2, CHUNK);
    ok = m->kind == BC_MIRROR_AMIGUS ? ag_open(m) : m->kind == BC_MIRROR_ZZ9000 ? zx_open(m) : ahi_open(m, output);
    if (!ok) {
        if (!mirror_err[0]) strcpy(mirror_err, "out of memory");
        bc_mirror_close(m);
        return NULL;
    }
    return m;
}

void bc_mirror_set_offset(bc_mirror *m, int offset_ms)
{
    if (!m) return;
    if (m->kind >= BC_MIRROR_AMIGUS) Disable();     /* an interrupt, AHI's hook or the ZZ9000AX helper takes from the same core */
    bc_mirror_core_set_offset(&m->c, offset_ms);
    if (m->kind >= BC_MIRROR_AMIGUS) Enable();
}

bc_ring *bc_mirror_ring(bc_mirror *m) { return &m->c.ring; }

ULONG bc_mirror_signal(bc_mirror *m)
{
    return m && m->kind < BC_MIRROR_AMIGUS ? 1UL << m->port->mp_SigBit : 0;
}

void bc_mirror_poll(bc_mirror *m)
{
    if (m && m->kind < BC_MIRROR_AMIGUS) ahi_poll(m);   /* the others run on their own */
}

void bc_mirror_stats(const bc_mirror *m, ULONG *dropped, ULONG *repeated, ULONG *underruns)
{
    *dropped = m->c.dropped;
    *repeated = m->c.repeated;
    *underruns = m->c.underruns;
}

/* the AHI side and the mirror itself, gone */
static void ahi_free(bc_mirror *m)
{
    ahi_close(m);
    if (m->store) FreeVec(m->store);
    FreeVec(m);
}

bc_bool bc_mirror_failed(const bc_mirror *m) { return m && m->failed; }

bc_bool bc_mirror_busy(void) { return ll_live > 0; }

void bc_mirror_close(bc_mirror *m)
{
    if (!m) return;
    if (m->helper && !m->ll_done) {
        /* the helper takes it down and its done call frees it. Once it
         * plays we wait for that (a moment), so that the output is free
         * again for whoever opens it next; while it still sets up (a
         * driver's requester may be open) we do not. */
        bc_bool wait;
        Forbid();
        m->closing = BC_TRUE;
        wait = !m->opening;
        if (!m->ll_gone && m->lltask) Signal(m->lltask, SIGBREAKF_CTRL_C);
        Permit();
        if (wait) while (!m->ll_gone) Delay(1);
        return;
    }
    if (m->kind == BC_MIRROR_ZZ9000) {          /* no helper ever ran, or it is done */
        zx_free(m);
        return;
    }
    if (m->kind != BC_MIRROR_AMIGUS) {
        if (m->opening) m->closing = BC_TRUE;   /* the helper is still in OpenDevice: freed when it is back */
        else ahi_free(m);
        return;
    }
    ag_close(m);
    if (m->store) FreeVec(m->store);
    FreeVec(m);
}
