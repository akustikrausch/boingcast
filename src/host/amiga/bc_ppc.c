/* bc_ppc.c - 68k side of the WarpOS coprocessor (see bc_ppc.h): the
 * mission control that sends the big sums over to the PowerPC and checks
 * every answer that comes back before trusting it.
 *
 * The PowerPC code (src/crypto/ppc/bc_ppc_main.c with orlp's ed25519) lives
 * in BoingCast.ppc next to the program and is read only when
 * powerpc.library opens: BoingCast stays one 68k program that starts on
 * every Amiga. The block is copied into memory from AllocVec32(),
 * relocated, and run with RunPPC(); RunPPC() does the cache work for the
 * data, and for the freshly written code the PowerPC instruction cache is
 * invalidated once through the library's own SetCache().
 *
 * Before it is used, every operation must give the known answers of
 * bc_ppc_kat.h; the 68k computes nothing for that, so a PowerPC system
 * does not start slower. The PowerPC beats any 68k at these (their 68k
 * code is plain C, Ed25519 even unoptimised), so it is not timed against
 * it; the time it took goes to the debug log. */
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <dos/dos.h>
#include <dos/var.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <string.h>
#include <stdio.h>

#include "bc_ppc.h"
#include "../../crypto/bc_bignum.h"
#include "../../crypto/bc_hash.h"
#include "../../crypto/bc_aead.h"
#include "../../crypto/bc_srp_group.h"
#include "../../crypto/ppc/bc_ppc_blob.h"
#include "bc_ppc_kat.h"
#include "bc_lvo.h"

/* From the WarpOS 4/5 developer includes (powerpc/powerpc.h). */
struct PPCArgs {
    APTR  PP_Code;
    LONG  PP_Offset;
    ULONG PP_Flags;
    APTR  PP_Stack;
    ULONG PP_StackSize;
    ULONG PP_Regs[15];
    DOUBLE PP_FRegs[8];
};
#define PPREG_D0 0              /* r3 */
#define PPREG_D1 1              /* r4 */
#define LVO_PPC_SetCache (-510)
#define CACHE_ICACHEINV  10
#define CPUF_603  (1UL << 4)
#define CPUF_603E (1UL << 8)
#define CPUF_604  (1UL << 12)
#define CPUF_604E (1UL << 16)
#define CPUF_620  (1UL << 20)

static struct Library *PowerPCBase;

/* Library calls: base in a6, args in registers, one jsr (bc_lvo.h). */
BC_LVO1(30, LONG, ppc_RunPPC, struct Library *, struct PPCArgs *, a0);
BC_LVO0(42, ULONG, ppc_GetCPU, struct Library *);
BC_LVO2(54, APTR, ppc_AllocVec32, struct Library *, ULONG, d0, ULONG, d1);
BC_LVO1NR(60, ppc_FreeVec32, struct Library *, APTR, a1);

/* Shared with bc_ppc_main.c (see there for the ops). */
struct bc_ppc_job {
    ULONG op;
    ULONG a[7];
};

static APTR code;
static bc_modexp_hw mhw;
static bc_curve_hw chw;
static bc_aead_hw ahw;
static bc_bool curve_on;
static char name[48], note[120];
static bc_bool failed;

/* One round trip: pack op and up to seven arguments into a job, pass its
 * address in r3, RunPPC() and return what the PowerPC left in r3 (0 when
 * RunPPC() itself failed). */
static ULONG run(ULONG op, ULONG a0, ULONG a1, ULONG a2, ULONG a3, ULONG a4, ULONG a5, ULONG a6)
{
    struct bc_ppc_job j;
    struct PPCArgs a;
    j.op = op;
    j.a[0] = a0; j.a[1] = a1; j.a[2] = a2; j.a[3] = a3; j.a[4] = a4; j.a[5] = a5; j.a[6] = a6;
    memset(&a, 0, sizeof a);
    a.PP_Code = code;
    a.PP_Regs[PPREG_D0] = (ULONG)&j;
    if (ppc_RunPPC(PowerPCBase, &a) != 0)
        return 0;
    return a.PP_Regs[PPREG_D0];
}

/* ---- the hw hooks the 68k kernels call: one op number each, 1 means
 * success. A modexp step that fails sets failed for the trial to see. */
static void hw_table(void *ctx, uint32_t *table, const uint32_t *base_m, const uint32_t *one_m,
                     const uint32_t *m, uint32_t m0inv, size_t nw)
{
    (void)ctx;
    if (run(1, (ULONG)table, (ULONG)base_m, (ULONG)one_m, (ULONG)m, m0inv, nw, 0) != 1)
        failed = BC_TRUE;
}

static void hw_run(void *ctx, uint32_t *acc, const uint32_t *table, const uint8_t *e, size_t n,
                   const uint32_t *m, uint32_t m0inv, size_t nw)
{
    (void)ctx;
    if (run(2, (ULONG)acc, (ULONG)table, (ULONG)e, n, (ULONG)m, m0inv, nw) != 1)
        failed = BC_TRUE;
}

static int hw_x25519(void *ctx, uint8_t out[32], const uint8_t scalar[32], const uint8_t *point)
{
    (void)ctx;
    return run(4, (ULONG)out, (ULONG)scalar, (ULONG)point, 0, 0, 0, 0) == 1 ? 0 : -1;
}

static int hw_ed_public(void *ctx, uint8_t pub[32], const uint8_t seed[32])
{
    (void)ctx;
    return run(5, (ULONG)pub, (ULONG)seed, 0, 0, 0, 0, 0) == 1 ? 0 : -1;
}

static int hw_ed_sign(void *ctx, uint8_t sig[64], const uint8_t seed[32], const uint8_t *m, size_t len)
{
    (void)ctx;
    return run(6, (ULONG)sig, (ULONG)seed, (ULONG)m, len, 0, 0, 0) == 1 ? 0 : -1;
}

/* 0 = signature good, 1 = signature bad, -1 = the trip failed. */
static int hw_ed_verify(void *ctx, const uint8_t sig[64], const uint8_t pub[32], const uint8_t *m, size_t len)
{
    ULONG r;
    (void)ctx;
    r = run(7, (ULONG)sig, (ULONG)pub, (ULONG)m, len, 0, 0, 0);
    return r == 1 ? 0 : r == 2 ? 1 : -1;
}

static int hw_seal(void *ctx, const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                   size_t aad_len, uint8_t *data, size_t len, uint8_t tag[16])
{
    (void)ctx;
    return run(8, (ULONG)key, (ULONG)nonce, (ULONG)aad, aad_len, (ULONG)data, len, (ULONG)tag) == 1 ? 0 : -1;
}

/* GetCPU() flags to a model name for the credits line. */
static const char *cpu_name(ULONG f)
{
    if (f & CPUF_604E) return "604e";
    if (f & CPUF_604) return "604";
    if (f & CPUF_603E) return "603e";
    if (f & CPUF_603) return "603";
    if (f & CPUF_620) return "620";
    return "";
}

/* Unhook only what is ours, free the code, close the library. Also the
 * cleanup path of a failed attach. */
void bc_ppc_detach(bc_kernels *k)
{
    if (k && k->modexp_hw == &mhw)
        k->modexp_hw = NULL;
    if (k && k->aead_hw == &ahw)
        k->aead_hw = NULL;
    if (curve_on) {
        bc_hash_set_curve_hw(NULL);
        curve_on = BC_FALSE;
    }
    if (code) {
        ppc_FreeVec32(PowerPCBase, code);
        code = NULL;
    }
    if (PowerPCBase) {
        CloseLibrary(PowerPCBase);
        PowerPCBase = NULL;
    }
    name[0] = 0;
}

const char *bc_ppc_name(void) { return name; }
const char *bc_ppc_note(void) { return note; }

static ULONG be32(const UBYTE *p)
{
    return (ULONG)p[0] << 24 | (ULONG)p[1] << 16 | (ULONG)p[2] << 8 | p[3];
}

/* Read BoingCast.ppc, place it into PowerPC-ready memory. Layout: a 16-byte
 * header (magic, ABI, code length, relocation count, all big-endian), the
 * code, then nrel pairs of 32-bit relocation words. Sanity limits: at most
 * 1 MB of code, a multiple of 4, at most 65536 relocations. */
static bc_bool load_code(void)
{
    BPTR f = Open((STRPTR)"PROGDIR:BoingCast.ppc", MODE_OLDFILE);
    UBYTE hdr[16], *file = NULL;
    ULONG len, nrel, size;
    bc_bool ok = BC_FALSE;

    if (!f) {
        strcpy(note, "PowerPC: WarpOS found, but no BoingCast.ppc next to the program");
        return BC_FALSE;
    }
    if (Read(f, hdr, 16) != 16 || be32(hdr) != BC_PPC_MAGIC || be32(hdr + 4) != BC_PPC_ABI) {
        strcpy(note, "PowerPC: BoingCast.ppc does not belong to this version");
        goto out;
    }
    len = be32(hdr + 8);
    nrel = be32(hdr + 12);
    if (len == 0 || len > 1024UL * 1024 || (len & 3) || nrel > 65536UL) {
        strcpy(note, "PowerPC: BoingCast.ppc is damaged");
        goto out;
    }
    size = len + nrel * 8;
    file = AllocVec(size, MEMF_ANY);
    code = ppc_AllocVec32(PowerPCBase, len, MEMF_PUBLIC);
    if (!file || !code) {
        strcpy(note, "PowerPC: out of memory");
        goto out;
    }
    if ((ULONG)Read(f, file, size) != size) {
        strcpy(note, "PowerPC: BoingCast.ppc is damaged");
        goto out;
    }
    bc_ppc_place(code, file, len, (const uint32_t (*)[2])(file + len), nrel);
    CacheClearU();
    ok = BC_TRUE;
out:
    if (file)
        FreeVec(file);
    Close(f);
    return ok;
}

/* One exponentiation with a 16-byte exponent on the SRP group, timed. */
static uint64_t trial_modexp(bc_kernels *k, uint32_t *out, uint32_t *table,
                             uint64_t (*now_us)(void *), void *ctx)
{
    static const uint32_t one[BC_SRP_NW] = { 1 };
    uint32_t base[BC_SRP_NW];
    uint8_t e[16];
    uint64_t t0;
    size_t i;
    for (i = 0; i < BC_SRP_NW; i++)
        base[i] = (uint32_t)(0x9e3779b9UL * (i + 3));
    base[BC_SRP_NW - 1] &= 0x7fffffffUL;
    for (i = 0; i < sizeof e; i++)
        e[i] = (uint8_t)(i * 29 + 5);
    k->modexp_hw = &mhw;
    t0 = now_us ? now_us(ctx) : 0;
    bc_bn_modexp_mont(k, out, base, e, sizeof e, bc_srp_N, BC_SRP_M0INV, one, BC_SRP_NW, table, NULL, NULL);
    k->modexp_hw = NULL;
    return now_us ? now_us(ctx) - t0 : 0;
}

/* A public key of each kind, a signature, its check and the check of a
 * spoilt one, through the coprocessor; 0 when all match bc_ppc_kat.h. */
static int trial_curve(uint64_t *us, uint64_t (*now_us)(void *), void *ctx)
{
    uint8_t seed[32], priv[32], msg[100], x[32], pub[32], sig[64];
    uint64_t t0;
    int i, bad = 0;
    for (i = 0; i < 32; i++) seed[i] = (uint8_t)(i * 7 + 1);
    for (i = 0; i < (int)sizeof msg; i++) msg[i] = (uint8_t)(i * 3);
    memcpy(priv, seed, 32);
    t0 = now_us ? now_us(ctx) : 0;
    priv[0] &= 248; priv[31] &= 127; priv[31] |= 64;
    if (hw_x25519(NULL, x, priv, NULL) || memcmp(x, kat_x_pub, 32)) bad |= 1;
    if (hw_ed_public(NULL, pub, seed) || memcmp(pub, kat_ed_pub, 32)) bad |= 2;
    if (hw_ed_sign(NULL, sig, seed, msg, sizeof msg) || memcmp(sig, kat_ed_sig, 64)) bad |= 4;
    if (hw_ed_verify(NULL, kat_ed_sig, kat_ed_pub, msg, sizeof msg) != 0) bad |= 8;
    sig[0] ^= 1;
    if (hw_ed_verify(NULL, sig, kat_ed_pub, msg, sizeof msg) != 1) bad |= 16;
    *us = now_us ? now_us(ctx) - t0 : 0;
    return bad;
}

/* Eight audio-sized seals the 68k way and the coprocessor way: the time of
 * each (the trip to the PowerPC and back is part of it), and whether both
 * gave the same bytes. Returns -1 when they differ or memory is short. */
static int trial_aead(bc_kernels *k, uint64_t *t68, uint64_t *tppc, uint64_t (*now_us)(void *), void *ctx)
{
    enum { LEN = 1408, ROUNDS = 8 };
    uint8_t *b = AllocVec(2 * (LEN + 16), MEMF_PUBLIC);
    uint8_t key[32], aad[8];
    bc_aead_packet p;
    uint64_t t0;
    int i, r, same;
    if (!b)
        return -1;
    for (i = 0; i < 32; i++) key[i] = (uint8_t)(i * 9 + 2);
    for (i = 0; i < 8; i++) aad[i] = (uint8_t)(0x80 + i);
    for (r = 0; r < 2; r++) {
        uint8_t *d = b + r * (LEN + 16);
        for (i = 0; i < LEN; i++) d[i] = (uint8_t)(i * 11);
        k->aead_hw = r ? &ahw : NULL;
        t0 = now_us ? now_us(ctx) : 0;
        for (i = 0; i < ROUNDS; i++) {
            memset(&p, 0, sizeof p);
            p.data = d; p.len = LEN; p.aad = aad; p.aad_len = sizeof aad; p.tag = d + LEN;
            bc_nonce_counter(p.nonce, 0, (uint32_t)i);
            bc_aead_seal_batch(k, key, &p, 1);
        }
        t0 = now_us ? now_us(ctx) - t0 : 0;
        if (r) *tppc = t0; else *t68 = t0;
    }
    k->aead_hw = NULL;
    same = memcmp(b, b + LEN + 16, LEN + 16) == 0;
    FreeVec(b);
    return same ? 0 : -1;
}

/* Lift-off sequence: honour NoPPC, stay clear of a PowerUp-only system,
 * open WarpOS, load the code, flush the instruction cache, say hello (op 3
 * must answer 'Boin'), sit the known-answer exam for SRP and the curves,
 * compare the AEAD with the 68k's, and only then hook it all in. */
bc_bool bc_ppc_attach(bc_kernels *k, uint64_t (*now_us)(void *), void *ctx)
{
    struct PPCArgs a;
    uint32_t *table = NULL, rppc[BC_SRP_NW];
    uint64_t tppc, uppc, a68 = 0, appc = 0;
    int bad;
    char v[4];

    note[0] = 0;
    if (GetVar((STRPTR)"BoingCast/NoPPC", (STRPTR)v, sizeof v, GVF_GLOBAL_ONLY) >= 0)
        return BC_FALSE;
    {   /* PowerUp (ppc.library) running and WarpOS not yet: opening it
         * would only bring up WarpOS's requester about the two kernels,
         * unless the user set powerpc/Terminator to make WarpOS take over. */
        bc_bool pup, wos;
        Forbid();
        pup = FindName(&SysBase->LibList, (STRPTR)"ppc.library") != NULL;
        wos = FindName(&SysBase->LibList, (STRPTR)"powerpc.library") != NULL;
        Permit();
        if (pup && !wos && GetVar((STRPTR)"powerpc/Terminator", (STRPTR)v, sizeof v, 0) < 0) {
            strcpy(note, "PowerPC: PowerUp (ppc.library) is running, WarpOS not used");
            return BC_FALSE;
        }
    }
    PowerPCBase = OpenLibrary((STRPTR)"powerpc.library", 14);
    if (!PowerPCBase)
        return BC_FALSE;
    if (!load_code())
        goto fail;
    memset(&a, 0, sizeof a);                  /* SetCache(base, ICACHEINV, 0, 0) */
    a.PP_Code = PowerPCBase;
    a.PP_Offset = LVO_PPC_SetCache;
    a.PP_Regs[PPREG_D0] = (ULONG)PowerPCBase;
    a.PP_Regs[PPREG_D1] = CACHE_ICACHEINV;
    if (ppc_RunPPC(PowerPCBase, &a) != 0 || run(3, 0, 0, 0, 0, 0, 0, 0) != 0x426f696eUL) {
        strcpy(note, "PowerPC: the code does not run");
        goto fail;
    }

    table = AllocVec(16 * BC_SRP_NW * 4, MEMF_PUBLIC | MEMF_CLEAR);
    if (!table) {
        strcpy(note, "PowerPC: out of memory");
        goto fail;
    }
    mhw.ctx = NULL;
    mhw.table = hw_table;
    mhw.run = hw_run;
    chw.ctx = NULL;
    chw.x25519 = hw_x25519;
    chw.ed_public = hw_ed_public;
    chw.ed_sign = hw_ed_sign;
    chw.ed_verify = hw_ed_verify;
    failed = BC_FALSE;
    tppc = trial_modexp(k, rppc, table, now_us, ctx);
    FreeVec(table);
    bad = trial_curve(&uppc, now_us, ctx);
    if (failed || memcmp(rppc, kat_modexp, sizeof rppc) || bad) {
        sprintf(note, "PowerPC: wrong result on the test input (%s%d), not used",
                failed || memcmp(rppc, kat_modexp, sizeof rppc) ? "SRP, " : "", bad);
        goto fail;
    }
    ahw.ctx = NULL;
    ahw.seal = hw_seal;
    if (trial_aead(k, &a68, &appc, now_us, ctx)) {
        strcpy(note, "PowerPC: wrong result on the test input (ChaCha20-Poly1305), not used");
        goto fail;
    }
    sprintf(note, "PowerPC: SRP test %lu us, curve test %lu us; 8 packets 68k %lu us, PowerPC %lu us",
            (unsigned long)tppc, (unsigned long)uppc, (unsigned long)a68, (unsigned long)appc);
    /* the stream only when the trip there and back still pays off */
    if (now_us && appc < a68)
        k->aead_hw = &ahw;
    k->modexp_hw = &mhw;
    bc_hash_set_curve_hw(&chw);
    curve_on = BC_TRUE;
    sprintf(name, "PowerPC %s (WarpOS %u.%u)", cpu_name(ppc_GetCPU(PowerPCBase)),
            (unsigned)PowerPCBase->lib_Version, (unsigned)PowerPCBase->lib_Revision);
    mhw.name = name;
    return BC_TRUE;
fail:
    bc_ppc_detach(k);
    return BC_FALSE;
}
