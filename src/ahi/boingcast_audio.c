/* boingcast_audio.c - the AHI driver "boingcast.audio" (DEVS:AHI/).
 *
 * A sound card that is not there: AHI thinks it is talking to hardware,
 * while the mix really ends up on a network speaker across the room.
 *
 * Written from the AHI 4 driver documentation (ahi_sub.doc). AHI mixes
 * (AHISF_MIXING|AHISF_TIMING, stereo); a slave process calls the player and
 * mixer hooks on absolute E-clock deadlines and hands the frames to
 * BoingCast through the "BoingCast.audio" port (bc_audio_port.h). Without a
 * running stream the mix goes nowhere, so programs keep their timing.
 *
 * Modes: 0x0B0C0001 "BoingCast: 44.1 kHz 16 bit stereo" and 0x0B0C0002
 * "BoingCast: 22 kHz 16 bit stereo" (AHI mixes at half the rate, the driver
 * doubles each frame; AirPlay always gets 44.1 kHz).
 *
 * Built without the C startup code: the first function must return -1 when
 * someone tries to run the file. A library, not a program; no double-click
 * party tricks. GCC emits the inline functions of the NDK headers where
 * they stand, so under GCC that code comes before the headers, in
 * assembler (and the Makefile keeps the order with -fno-toplevel-reorder). */
#ifdef __GNUC__
__asm__(".text\n\t.globl _bc_audio_nostart\n_bc_audio_nostart:\n\tmoveq #-1,d0\n\trts\n");
#endif
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/libraries.h>
#include <exec/resident.h>
#include <exec/execbase.h>
#include <exec/semaphores.h>
#include <exec/tasks.h>
#include <devices/timer.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <utility/tagitem.h>
#include <utility/hooks.h>
#include <devices/ahi.h>
#include <libraries/ahi_sub.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/timer.h>

#include "bc_audio_port.h"
#include "../host/amiga/bc_lvo.h"

#define LIBNAME   "boingcast.audio"
#define LIBVER    4
#define LIBREV    2
#define VSTRING   "boingcast.audio 4.2 (2.12.2026)\r\n"   /* AHI opens drivers of version 2 and up */
#define MODE_44   0x0B0C0001UL
#define MODE_22   0x0B0C0002UL

/* --- first code in the file (vbcc): refuse to run, politely --- */
#ifndef __GNUC__
LONG bc_audio_nostart(void);
LONG bc_audio_nostart(void) { return -1; }
#endif

struct ExecBase *SysBase;
struct DosLibrary *DOSBase;
struct Device *TimerBase;

/* the library base: the standard Library header plus our own SegList */
typedef struct BCBase {
    struct Library lib;
    BPTR seg;
} BCBase;

/* One per AHIAudioCtrl (ahiac_DriverData). */
typedef struct drv {
    struct AHIAudioCtrlDrv *ac;
    struct Process *volatile slave;
    struct Task *master;
    BYTE master_sig;
    volatile BYTE enable_sig;         /* the slave's; -1 while it has none */
    volatile WORD disable_count;      /* AHIsub_Disable nesting */
    ULONG seen, stale;                /* another writer's progress, while it holds the ring */
    volatile BOOL quit;
    WORD *mixbuf;
    ULONG mixbuf_size;
    BOOL double_rate;
    ULONG out[2048];                  /* packed frames for the ring */
} drv;


/* GetTagData() without opening utility.library: walks the list, follows
 * TAG_MORE / TAG_SKIP / TAG_IGNORE, returns def when the tag is absent. */
static ULONG tag_data(struct TagItem *t, ULONG tag, ULONG def)
{
    while (t) {
        switch (t->ti_Tag) {
        case TAG_DONE: return def;
        case TAG_IGNORE: t++; continue;
        case TAG_MORE: t = (struct TagItem *)t->ti_Data; continue;
        case TAG_SKIP: t += t->ti_Data + 1; continue;
        default:
            if (t->ti_Tag == tag) return t->ti_Data;
            t++;
        }
    }
    return def;
}

/* Call a hook: a0 = hook, a2 = object, a1 = message (as CallHookPkt does,
 * without needing utility.library). */
typedef ULONG (*hook_entry)(BC_ASM(a0, struct Hook *h), BC_ASM(a2, APTR obj), BC_ASM(a1, APTR msg));
static ULONG call_hook(struct Hook *h, APTR obj, APTR msg)
{
    return ((hook_entry)h->h_Entry)(h, obj, msg);
}

/* Hand one mixed buffer to BoingCast. Find the port under Forbid(), take
 * its semaphore shared, claim the single-writer slot (or sit this pass
 * out), then write: 44.1 kHz goes straight in, 22 kHz is doubled through
 * d->out first. Every frame that does not fit is counted as dropped. No
 * port, no stream: the mix just evaporates. */
static void feed(drv *d, ULONG samples)
{
    struct MsgPort *p;
    bc_audio_port *ap = NULL;
    WORD *src = d->mixbuf;
    ULONG i, n = 0;

    Forbid();
    p = FindPort((STRPTR)BC_AUDIO_PORT_NAME);
    if (p && ((bc_audio_port *)p)->magic == BC_AUDIO_PORT_MAGIC) {
        ap = (bc_audio_port *)p;
        ObtainSemaphoreShared(&ap->lock);
    }
    Permit();
    if (!ap)
        return;
    {   /* one writer for the ring: claim it, or leave this pass out */
        struct Task *me = FindTask(NULL);
        BOOL mine;
        Forbid();
        if (!ap->writer && !ap->hold) ap->writer = me;
        mine = ap->writer == me && !ap->hold;
        if (!mine && !ap->hold) {
            /* the writer counts every pass in frames_in or frames_dropped:
             * one that has not moved them in 100 of our passes (a second or
             * more) is stuck or gone without letting go, and we take over */
            ULONG total = ap->frames_in + ap->frames_dropped;
            if (total != d->seen) { d->seen = total; d->stale = 0; }
            else if (++d->stale >= 100) { ap->writer = me; mine = TRUE; d->stale = 0; }
        }
        Permit();
        if (!mine) { ReleaseSemaphore(&ap->lock); return; }
    }
    if (!d->double_rate) {
        /* a 16-bit stereo mix buffer already is one big-endian long per
         * frame, left in the high word: straight into the ring, zero
         * conversion, thank you Motorola */
        ULONG w = bc_ring_write(ap->ring, (const uint32_t *)src, samples);
        if (ap->mirror) bc_ring_write(ap->mirror, (const uint32_t *)src, samples);
        ap->frames_in += w;
        ap->frames_dropped += samples - w;
        ReleaseSemaphore(&ap->lock);
        return;
    }
    for (i = 0; i < samples; i++) {
        ULONG f = ((ULONG)(UWORD)src[2 * i] << 16) | (UWORD)src[2 * i + 1];
        d->out[n++] = f;
        d->out[n++] = f;                /* 22 kHz mode: each frame twice */
        if (n >= 2046) {
            ULONG w = bc_ring_write(ap->ring, d->out, n);
            if (ap->mirror) bc_ring_write(ap->mirror, d->out, n);
            ap->frames_in += w;
            ap->frames_dropped += n - w;
            n = 0;
        }
    }
    if (n) {
        ULONG w = bc_ring_write(ap->ring, d->out, n);
        if (ap->mirror) bc_ring_write(ap->mirror, d->out, n);
        ap->frames_in += w;
        ap->frames_dropped += n - w;
    }
    ReleaseSemaphore(&ap->lock);
}

/* give the ring up when this writer ends, so the next one can claim it */
static void unclaim(void)
{
    struct MsgPort *p;
    Forbid();
    p = FindPort((STRPTR)BC_AUDIO_PORT_NAME);
    if (p && ((bc_audio_port *)p)->magic == BC_AUDIO_PORT_MAGIC &&
        ((bc_audio_port *)p)->writer == FindTask(NULL))
        ((bc_audio_port *)p)->writer = NULL;
    Permit();
}

/* The slave process, the heartbeat of the driver. Opens timer.device on
 * UNIT_WAITECLOCK, then loops: honour AHIsub_Disable, call the player hook,
 * call the mixer hook, feed the ring, sleep until the next absolute E-clock
 * deadline. Absolute deadlines mean no drift creeps in, pass after pass.
 * Tells the master (by signal) when it has started and when it is gone. */
static void slave(void)
{
    drv *d;
    struct MsgPort *tp;
    struct timerequest *tr;
    struct EClockVal due;
    ULONG efreq, acc = 0;
    int late = 0;                     /* passes in a row that ran behind */
    /* Start() hands the drv over in tc_UserData, set right after creation */
    while ((d = (drv *)FindTask(NULL)->tc_UserData) == NULL) Delay(1);
    tp = CreateMsgPort();
    tr = tp ? (struct timerequest *)CreateIORequest(tp, sizeof *tr) : NULL;

    if (!tr || OpenDevice((STRPTR)TIMERNAME, UNIT_WAITECLOCK, (struct IORequest *)tr, 0)) {
        if (tr) DeleteIORequest((struct IORequest *)tr);
        if (tp) DeleteMsgPort(tp);
        Forbid();                                   /* no switch until we are gone */
        d->slave = NULL;
        Signal(d->master, 1UL << d->master_sig);
        return;
    }
    TimerBase = (struct Device *)tr->tr_node.io_Device;
    efreq = ReadEClock(&due);
    d->enable_sig = AllocSignal(-1);
    Signal(d->master, 1UL << d->master_sig);       /* started */

    while (!d->quit) {
        struct AHIAudioCtrlDrv *ac = d->ac;
        ULONG samples, ticks, freq;
        struct EClockVal nowv;

        /* AHIsub_Disable: no pass until the matching Enable */
        while (d->disable_count > 0 && !d->quit) {
            if (d->enable_sig >= 0) Wait(1UL << d->enable_sig);
            else Delay(1);
        }
        if (d->quit) break;
        call_hook(ac->ahiac_PlayerFunc, ac, NULL);
        samples = ac->ahiac_BuffSamples;
        if (samples * 4 > d->mixbuf_size)
            samples = d->mixbuf_size / 4;
        call_hook(ac->ahiac_MixerFunc, ac, d->mixbuf);
        if (ac->ahiac_BuffType == AHIST_S16S)        /* the only format we claim (no HiFi) */
            feed(d, samples);

        /* next absolute deadline: samples / mix frequency later (the
         * remainder is carried, so the driver does not run a little fast and
         * slowly fill the ring; 32-bit maths for the usual sizes) */
        freq = ac->ahiac_MixFreq ? ac->ahiac_MixFreq : 44100;
        if (samples <= 4096 && efreq <= 1000000UL) {
            ULONG total = samples * efreq + acc;
            ticks = total / freq;
            acc = total % freq;
        } else {
            ticks = (samples / freq) * efreq + ((samples % freq) * (efreq / 64) / freq) * 64;
            acc = 0;
        }
        if (!ticks) ticks = efreq / 50;
        {   /* the E-clock is 64 bits in two longs: add and compare by hand */
            ULONG lo = due.ev_lo + ticks, dh, dl;
            if (lo < due.ev_lo) due.ev_hi++;
            due.ev_lo = lo;
            ReadEClock(&nowv);
            dl = nowv.ev_lo - due.ev_lo;                    /* now - due */
            dh = nowv.ev_hi - due.ev_hi - (nowv.ev_lo < due.ev_lo ? 1 : 0);
            /* dh all ones: the deadline lies ahead, the usual case. Else it is
             * past: up to two periods late the next pass follows at once and
             * catches up; beyond that (a stall, or a machine that cannot mix
             * in real time) start again one period from now. This process
             * runs at priority 10, so it must never loop without sleeping. */
            if (dh != 0xFFFFFFFFUL) {
                if (dh || dl > 2 * ticks || ++late > 4) {
                    due = nowv;
                    lo = due.ev_lo + ticks;
                    if (lo < due.ev_lo) due.ev_hi++;
                    due.ev_lo = lo;
                    acc = 0;
                    late = 0;
                }
            } else late = 0;
        }
        tr->tr_node.io_Command = TR_ADDREQUEST;
        tr->tr_time.tv_secs = due.ev_hi;            /* UNIT_WAITECLOCK: E-clock value */
        tr->tr_time.tv_micro = due.ev_lo;
        if (DoIO((struct IORequest *)tr)) Delay(1);     /* never a loop without a pause */
    }
    unclaim();
    CloseDevice((struct IORequest *)tr);
    DeleteIORequest((struct IORequest *)tr);
    DeleteMsgPort(tp);
    Forbid();                                       /* no switch until we are gone */
    if (d->enable_sig >= 0) FreeSignal(d->enable_sig);
    d->enable_sig = -1;
    d->slave = NULL;
    if (d->master_sig >= 0)          /* Stop() may run without a signal: it polls then */
        Signal(d->master, 1UL << d->master_sig);
}

/* ---- AHIsub functions ---- */

/* AHIsub_AllocAudio: one drv per AHIAudioCtrl, mode picks 44.1 or 22 kHz.
 * Answers AHISF_MIXING | AHISF_TIMING | AHISF_KNOWSTEREO. */
static ULONG AllocAudio(BC_ASM(a1, struct TagItem *tags), BC_ASM(a2, struct AHIAudioCtrlDrv *ac),
                        BC_ASM(a6, BCBase *base))
{
    drv *d;
    ULONG id = tag_data(tags, AHIDB_AudioID, MODE_44);
    (void)base;
    d = (drv *)AllocVec(sizeof *d, MEMF_PUBLIC | MEMF_CLEAR);
    if (!d) return AHISF_ERROR;
    d->ac = ac;
    d->double_rate = id == MODE_22;
    d->enable_sig = -1;
    ac->ahiac_DriverData = d;
    ac->ahiac_MixFreq = d->double_rate ? 22050 : 44100;
    return AHISF_MIXING | AHISF_TIMING | AHISF_KNOWSTEREO;
}

static void Stop(BC_ASM(d0, ULONG flags), BC_ASM(a2, struct AHIAudioCtrlDrv *ac), BC_ASM(a6, BCBase *base));

/* AHIsub_FreeAudio: stop the slave if it still runs, then free the drv. */
static void FreeAudio(BC_ASM(a2, struct AHIAudioCtrlDrv *ac), BC_ASM(a6, BCBase *base))
{
    drv *d = (drv *)ac->ahiac_DriverData;
    if (!d) return;
    Stop(AHISF_PLAY | AHISF_RECORD, ac, base);
    FreeVec(d);
    ac->ahiac_DriverData = NULL;
}

/* AHIsub_Disable/Enable: bc_ahi_regs.s saves all registers around these.
 * They only count and wake the slave, never block (may come from any task
 * or from inside the slave's own hooks). */
void bc_ahisub_disable(void);
void bc_ahisub_enable(void);
void bc_disable_c(BC_ASM(a2, struct AHIAudioCtrlDrv *ac));
void bc_enable_c(BC_ASM(a2, struct AHIAudioCtrlDrv *ac));

void bc_disable_c(BC_ASM(a2, struct AHIAudioCtrlDrv *ac))
{
    drv *d = (drv *)ac->ahiac_DriverData;
    if (!d) return;
    Disable();                        /* the count is changed from several tasks */
    d->disable_count++;
    Enable();
}

void bc_enable_c(BC_ASM(a2, struct AHIAudioCtrlDrv *ac))
{
    drv *d = (drv *)ac->ahiac_DriverData;
    struct Process *p;
    BOOL wake = FALSE;
    if (!d) return;
    Disable();                        /* the slave cannot end between the look and the signal */
    if (d->disable_count > 0 && --d->disable_count == 0) wake = TRUE;
    p = d->slave;
    if (wake && p && d->enable_sig >= 0) Signal(&p->pr_Task, 1UL << d->enable_sig);
    Enable();
}

/* AHIsub_Start: playback only. Allocate the mix buffer, launch the slave
 * at priority 10, hand it the drv through tc_UserData and wait until it
 * reports in (it has its timer, or it gave up). */
static ULONG Start(BC_ASM(d0, ULONG flags), BC_ASM(a2, struct AHIAudioCtrlDrv *ac), BC_ASM(a6, BCBase *base))
{
    drv *d = (drv *)ac->ahiac_DriverData;
    (void)base;
    if (!(flags & AHISF_PLAY))
        return AHIE_UNKNOWN;          /* no recording */
    if (!d || d->slave)
        return AHIE_OK;
    d->mixbuf_size = ac->ahiac_BuffSize;
    d->mixbuf = (WORD *)AllocVec(d->mixbuf_size + 16, MEMF_PUBLIC | MEMF_CLEAR);
    if (!d->mixbuf) return AHIE_NOMEM;
    d->master = FindTask(NULL);
    d->master_sig = AllocSignal(-1);
    if (d->master_sig < 0) {
        FreeVec(d->mixbuf);
        d->mixbuf = NULL;
        return AHIE_NOMEM;
    }
    d->quit = FALSE;
    Forbid();
    d->slave = CreateNewProcTags(NP_Entry, (ULONG)slave, NP_Name, (ULONG)"BoingCast AHI",
                                 NP_Priority, 10, NP_StackSize, 16384, TAG_DONE);
    if (d->slave) d->slave->pr_Task.tc_UserData = d;      /* the slave waits for this */
    Permit();
    if (d->slave)
        Wait(1UL << d->master_sig);   /* until it has its timer */
    FreeSignal(d->master_sig);
    d->master_sig = -1;
    if (!d->slave) {
        FreeVec(d->mixbuf);
        d->mixbuf = NULL;
        return AHIE_UNKNOWN;
    }
    return AHIE_OK;
}

static void Update(BC_ASM(d0, ULONG flags), BC_ASM(a2, struct AHIAudioCtrlDrv *ac))
{
    (void)flags; (void)ac;            /* the slave reads the hooks every pass */
}

/* AHIsub_Stop: set quit, kick a slave that sleeps in AHIsub_Disable, and
 * wait until it has left the building; then free the mix buffer. */
static void Stop(BC_ASM(d0, ULONG flags), BC_ASM(a2, struct AHIAudioCtrlDrv *ac), BC_ASM(a6, BCBase *base))
{
    drv *d = (drv *)ac->ahiac_DriverData;
    (void)base;
    if (!d || !(flags & AHISF_PLAY) || !d->slave)
        return;
    if (FindTask(NULL) == &d->slave->pr_Task) {     /* from a hook: it cannot wait for itself */
        d->quit = TRUE;
        return;
    }
    d->master = FindTask(NULL);
    d->master_sig = AllocSignal(-1);
    d->quit = TRUE;
    Forbid();                         /* wake a slave that waits for AHIsub_Enable */
    if (d->slave && d->enable_sig >= 0) Signal(&d->slave->pr_Task, 1UL << d->enable_sig);
    Permit();
    if (d->master_sig >= 0) {
        while (d->slave)
            Wait(1UL << d->master_sig);
        FreeSignal(d->master_sig);
        d->master_sig = -1;
    } else {
        while (d->slave) Delay(1);
    }
    FreeVec(d->mixbuf);
    d->mixbuf = NULL;
}

static ULONG Unknown(void) { return AHIS_UNKNOWN; }

/* AHIsub_GetAttr: the driver's business card. One fixed
 * frequency per mode, 16 bit, one output, no recording. */
static LONG GetAttr(BC_ASM(d0, ULONG attr), BC_ASM(d1, LONG arg), BC_ASM(d2, LONG def),
                    BC_ASM(a1, struct TagItem *tags), BC_ASM(a2, struct AHIAudioCtrlDrv *ac))
{
    ULONG id = tag_data(tags, AHIDB_AudioID, MODE_44);
    LONG freq = id == MODE_22 ? 22050 : 44100;
    (void)ac;
    switch (attr) {
    case AHIDB_Bits: return 16;
    case AHIDB_Frequencies: return 1;
    case AHIDB_Frequency: return freq;
    case AHIDB_Index: return 0;
    case AHIDB_Author: return (LONG)"Andreas Wendorf (Akustikrausch)";
    case AHIDB_Copyright: return (LONG)"\xa9 2026 Andreas Wendorf (Akustikrausch), Apache-2.0";
    case AHIDB_Version: return (LONG)VSTRING;
    case AHIDB_Annotation: return (LONG)"Sends the sound to an AirPlay receiver\n"
                                        "through the BoingCast commodity.";
    case AHIDB_Record: return FALSE;
    case AHIDB_FullDuplex: return FALSE;
    case AHIDB_Realtime: return TRUE;
    case AHIDB_Inputs: return 0;
    case AHIDB_Outputs: return 1;
    case AHIDB_Output: return (LONG)"BoingCast";
    default: (void)arg; return def;
    }
}

static ULONG HardwareControl(void) { return 0; }

/* ---- library plumbing: the classic exec library dance ---- */

static BPTR LibExpunge(BC_ASM(a6, BCBase *base));

static struct Library *LibOpen(BC_ASM(a6, BCBase *base))
{
    base->lib.lib_OpenCnt++;
    base->lib.lib_Flags &= ~LIBF_DELEXP;
    return &base->lib;
}

static BPTR LibClose(BC_ASM(a6, BCBase *base))
{
    if (--base->lib.lib_OpenCnt == 0 && (base->lib.lib_Flags & LIBF_DELEXP))
        return LibExpunge(base);
    return 0;
}

/* Expunge: delayed while anyone has us open, else unlink, close dos and
 * free the base (negative plus positive size); hands back the SegList. */
static BPTR LibExpunge(BC_ASM(a6, BCBase *base))
{
    BPTR seg;
    if (base->lib.lib_OpenCnt) {
        base->lib.lib_Flags |= LIBF_DELEXP;
        return 0;
    }
    seg = base->seg;
    Remove(&base->lib.lib_Node);
    if (DOSBase) CloseLibrary((struct Library *)DOSBase);
    FreeMem((UBYTE *)base - base->lib.lib_NegSize, base->lib.lib_NegSize + base->lib.lib_PosSize);
    return seg;
}

static ULONG Reserved(void) { return 0; }

/* RTF_AUTOINIT init: fill in the Library node and open dos.library V37. */
static struct Library *Init(BC_ASM(d0, BCBase *base), BC_ASM(a0, BPTR seg), BC_ASM(a6, struct ExecBase *sb))
{
    SysBase = sb;
    base->seg = seg;
    base->lib.lib_Node.ln_Type = NT_LIBRARY;
    base->lib.lib_Node.ln_Name = (char *)LIBNAME;
    base->lib.lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
    base->lib.lib_Version = LIBVER;
    base->lib.lib_Revision = LIBREV;
    base->lib.lib_IdString = (APTR)VSTRING;
    DOSBase = (struct DosLibrary *)OpenLibrary((STRPTR)"dos.library", 37);
    if (!DOSBase) {
        FreeMem((UBYTE *)base - base->lib.lib_NegSize, base->lib.lib_NegSize + base->lib.lib_PosSize);
        return NULL;
    }
    return &base->lib;
}

/* the jump table, in AHIsub order; -1 ends it */
static const APTR functions[] = {
    (APTR)LibOpen, (APTR)LibClose, (APTR)LibExpunge, (APTR)Reserved,
    (APTR)AllocAudio, (APTR)FreeAudio, (APTR)bc_ahisub_disable, (APTR)bc_ahisub_enable,
    (APTR)Start, (APTR)Update, (APTR)Stop,
    (APTR)Unknown, (APTR)Unknown, (APTR)Unknown, (APTR)Unknown,   /* SetVol, SetFreq, SetSound, SetEffect */
    (APTR)Unknown, (APTR)Unknown,                                 /* LoadSound, UnloadSound */
    (APTR)GetAttr, (APTR)HardwareControl,
    (APTR)-1
};

static const ULONG init_table[4] = {
    sizeof(BCBase), (ULONG)functions, 0, (ULONG)Init
};

static const char idstring[] = VSTRING;

/* the RomTag: how exec recognises this file as a library when it loads it */
const struct Resident romtag = {
    RTC_MATCHWORD, (struct Resident *)&romtag, (APTR)(&romtag + 1),
    RTF_AUTOINIT, LIBVER, NT_LIBRARY, 0,
    (char *)LIBNAME, (char *)idstring, (APTR)init_table
};
