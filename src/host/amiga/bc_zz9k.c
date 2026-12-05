/* bc_zz9k.c - the ARM of a ZZ9000 as a coprocessor (see bc_zz9k.h): the
 * crypto service of zz9k.library, which runs on the card's Cortex-A9.
 *
 * One shared buffer on the card carries every job: the 68k writes the
 * inputs into it over the Zorro bus, one library call has the card do the
 * sum, and the 68k reads the result back. The buffer:
 *
 *   0     the nonce (the firmware reads it at offset 0 of its buffer)
 *   16    the key
 *   48    the additional data, up to ZC_AAD_MAX bytes
 *   112   the input: a packet, X25519's scalar and point, or the modulus
 *         (at 112), base (at 624) and exponent (at 1136) of a modexp
 *   ...   the output, ZC_MAX + 16 bytes (a sealed packet with its tag)
 *
 * Every operation must give known answers first: X25519 and the SRP
 * exponentiation those of bc_zz9k_kat.h, the seal the 68k's own bytes
 * (bc_coproc.c). A call that fails later sets broken, and from then on the
 * 68k does it all again: a card that stopped answering must not hold up
 * every packet. BUSY, the card's word for "core 1 is taken", hands back only
 * the one call. Scalars, exponents and shared secrets are wiped from the
 * card after each use, the key when the coprocessor is let go. */
#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <dos/var.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <string.h>
#include <stdio.h>

#include "bc_zz9k.h"
#include "bc_zz9k_lib.h"
#include "bc_coproc.h"
#include "../../crypto/bc_hash.h"
#include "../../crypto/bc_bignum.h"
#include "../../crypto/bc_srp_group.h"
#include "bc_zz9k_kat.h"

/* the crypto service (ZZ9000 SDK, MIT: include/zz9k/abi.h, crypto.h,
 * amiga/include/zz9k/library_vectors.h) */
#define ZC_CAP_CRYPTO     (1UL << 8)    /* ZZ9K_CAP_CRYPTO */
#define ZC_SVC_CRYPTO     0x0800UL
#define ZC_SVC_X25519     (1UL << 16)   /* ZZ9K_SERVICE_FLAG_CRYPTO_X25519 */
#define ZC_KX_X25519      1UL
#define ZC_ALLOC_WINDOW   1UL           /* ZZ9K_ALLOC_HOST_WINDOW: visible on Zorro II too */
#define ZC_REV_AEAD       9             /* zz9k.library 2.9: ZZ9KCryptoAead */
#define ZC_REV_KX         23            /* zz9k.library 2.23: ZZ9KCryptoKeyExchange */
#define ZC_SVC_MODPOW     (1UL << 22)   /* ZZ9K_SERVICE_FLAG_CRYPTO_MODPOW */
#define ZC_REV_MODPOW     45            /* zz9k.library 2.45: ZZ9KCryptoModPow */
#define ZC_POW_MAX        512UL         /* modulus and exponent bytes the card takes */

#define ZC_NONCE    0
#define ZC_KEY      16
#define ZC_AAD      48
#define ZC_AAD_MAX  64
#define ZC_SRC      (ZC_AAD + ZC_AAD_MAX)
#define ZC_MAX      2048UL              /* bigger packets stay on the 68k */
#define ZC_DST      (ZC_SRC + ZC_MAX)
#define ZC_SIZE     (ZC_DST + ZC_MAX + 16)

typedef struct {                        /* ZZ9KSharedBuffer */
    ULONG handle;
    volatile void *data;
    ULONG length;
} zc_shared;
typedef struct {                        /* ZZ9KCryptoAeadDesc */
    ULONG src_handle, src_offset, src_length, dst_handle, dst_offset;
    ULONG aad_handle, aad_offset, aad_length, key_handle, key_offset;
    ULONG nonce_handle, flags;
} zc_aead;
typedef struct {                        /* ZZ9KCryptoKxDesc */
    ULONG scalar_handle, scalar_offset, point_handle, point_offset;
    ULONG dst_handle, dst_offset, algorithm, flags;
} zc_kx;
typedef struct {                        /* ZZ9KCryptoModPowDesc */
    ULONG base_handle, base_offset, exp_handle, exp_offset, exp_length;
    ULONG mod_handle, mod_offset, mod_length, dst_handle, dst_offset, flags;
} zc_modpow;
typedef struct {                        /* ZZ9KCryptoResult */
    ULONG bytes_written, algorithm, flags;
} zc_result;

BC_LVO4(72, LONG, zc_AllocShared, struct Library *, ULONG, d0, ULONG, d1, ULONG, d2, zc_shared *, a0);
BC_LVO1(78, LONG, zc_FreeShared, struct Library *, ULONG, d0);
BC_LVO2(192, LONG, zc_Aead, struct Library *, const zc_aead *, a0, zc_result *, a1);
BC_LVO2(288, LONG, zc_Kx, struct Library *, const zc_kx *, a0, zc_result *, a1);
BC_LVO2(390, LONG, zc_ModPow, struct Library *, const zc_modpow *, a0, zc_result *, a1);

static struct Library *lib;
static zc_shared sb;
static UBYTE *buf;                      /* sb.data, as the 68k addresses it */
static bc_bool held, curve_on, broken;
static bc_curve_hw chw;
static bc_aead_hw ahw;
static bc_powmod_hw phw;
static char name[56], note[160];

/* the 68k's data cache and the card: push what was written, drop what
 * the card is about to overwrite */
static void sync(ULONG off, ULONG len)
{
    CacheClearE(buf + off, len, CACRF_ClearD);
}

static bc_bool lib_has(UWORD rev)
{
    return lib->lib_Version > 2 || lib->lib_Revision >= rev;
}

static void wipe(ULONG off, ULONG len)
{
    memset(buf + off, 0, len);
    sync(off, len);
}

/* X25519 on the card; point NULL is the base point. The firmware refuses
 * an all-zero result (a low-order peer key) with BAD_REQUEST: that is
 * handed on as the zero the C code gives, for bc_x25519_shared to turn
 * down. */
static int hw_x25519(void *ctx, uint8_t out[32], const uint8_t scalar[32], const uint8_t *point)
{
    zc_kx d;
    zc_result r;
    LONG st;
    (void)ctx;
    if (broken)
        return -1;
    memcpy(buf + ZC_SRC, scalar, 32);
    if (point) {
        memcpy(buf + ZC_SRC + 32, point, 32);
    } else {
        memset(buf + ZC_SRC + 32, 0, 32);
        buf[ZC_SRC + 32] = 9;
    }
    sync(ZC_SRC, 64);
    sync(ZC_DST, 32);
    memset(&d, 0, sizeof d);
    d.scalar_handle = d.point_handle = d.dst_handle = sb.handle;
    d.scalar_offset = ZC_SRC;
    d.point_offset = ZC_SRC + 32;
    d.dst_offset = ZC_DST;
    d.algorithm = ZC_KX_X25519;
    st = zc_Kx(lib, &d, &r);
    wipe(ZC_SRC, 32);
    if (st == ZX_ST_BAD) {
        memset(out, 0, 32);
        return 0;
    }
    if (st != ZX_ST_OK) {
        broken = BC_TRUE;
        return -1;
    }
    memcpy(out, buf + ZC_DST, 32);
    wipe(ZC_DST, 32);
    return 0;
}

/* one packet sealed on the card: in from data, back into data and tag */
static int hw_seal(void *ctx, const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                   size_t aad_len, uint8_t *data, size_t len, uint8_t tag[16])
{
    zc_aead d;
    zc_result r;
    (void)ctx;
    if (broken || len > ZC_MAX || aad_len > ZC_AAD_MAX)
        return -1;
    memcpy(buf + ZC_NONCE, nonce, 12);
    memcpy(buf + ZC_KEY, key, 32);
    if (aad_len)
        memcpy(buf + ZC_AAD, aad, aad_len);
    memcpy(buf + ZC_SRC, data, len);
    sync(0, ZC_SRC + len);
    sync(ZC_DST, len + 16);
    memset(&d, 0, sizeof d);
    d.src_handle = d.dst_handle = d.key_handle = d.nonce_handle = sb.handle;
    d.src_offset = ZC_SRC;
    d.src_length = len;
    d.dst_offset = ZC_DST;
    if (aad_len) {
        d.aad_handle = sb.handle;
        d.aad_offset = ZC_AAD;
        d.aad_length = aad_len;
    }
    d.key_offset = ZC_KEY;
    if (zc_Aead(lib, &d, &r) != ZX_ST_OK || r.bytes_written != len + 16) {
        broken = BC_TRUE;
        return -1;
    }
    memcpy(data, buf + ZC_DST, len);
    memcpy(tag, buf + ZC_DST + len, 16);
    return 0;
}

/* out = base^e mod m on the card's core 1 (about 0.3 s for SRP's 1025-bit
 * exponent). BUSY means core 1 is taken for now (an ARM app, say): the 68k
 * does this one and the card stays in use. */
static int hw_pow(void *ctx, uint8_t *out, const uint8_t *base, const uint8_t *e, size_t e_len,
                  const uint8_t *m, size_t mod_len)
{
    zc_modpow d;
    zc_result r;
    LONG st;
    (void)ctx;
    if (broken || mod_len == 0 || mod_len > ZC_POW_MAX || e_len == 0 || e_len > ZC_POW_MAX)
        return -1;
    memcpy(buf + ZC_SRC, m, mod_len);
    memcpy(buf + ZC_SRC + ZC_POW_MAX, base, mod_len);
    memcpy(buf + ZC_SRC + 2 * ZC_POW_MAX, e, e_len);
    sync(ZC_SRC, 2 * ZC_POW_MAX + e_len);
    sync(ZC_DST, mod_len);
    memset(&d, 0, sizeof d);
    d.mod_handle = d.base_handle = d.exp_handle = d.dst_handle = sb.handle;
    d.mod_offset = ZC_SRC;
    d.mod_length = mod_len;
    d.base_offset = ZC_SRC + ZC_POW_MAX;
    d.exp_offset = ZC_SRC + 2 * ZC_POW_MAX;
    d.exp_length = e_len;
    d.dst_offset = ZC_DST;
    st = zc_ModPow(lib, &d, &r);
    wipe(ZC_SRC + ZC_POW_MAX, ZC_POW_MAX + e_len);      /* base and exponent */
    if (st == ZX_ST_BUSY)
        return -1;
    if (st != ZX_ST_OK || r.bytes_written != mod_len) {
        broken = BC_TRUE;
        return -1;
    }
    memcpy(out, buf + ZC_DST, mod_len);
    wipe(ZC_DST, mod_len);
    return 0;
}

/* a public key and a shared secret, timed; 0 when both match
 * bc_zz9k_kat.h, else a bit for each that did not */
static int trial_x25519(uint64_t *us, uint64_t (*now_us)(void *), void *ctx)
{
    uint8_t a[32], b[32], x[32];
    uint64_t t0;
    int i, bad = 0;
    for (i = 0; i < 32; i++) {
        a[i] = (uint8_t)(i * 7 + 1);
        b[i] = (uint8_t)(i * 13 + 5);
    }
    a[0] &= 248; a[31] &= 127; a[31] |= 64;
    b[0] &= 248; b[31] &= 127; b[31] |= 64;
    t0 = now_us ? now_us(ctx) : 0;
    if (hw_x25519(NULL, x, a, NULL) || memcmp(x, zkat_x_pub, 32)) bad |= 1;
    if (hw_x25519(NULL, x, b, zkat_x_pub) || memcmp(x, zkat_x_shared, 32)) bad |= 2;
    *us = now_us ? now_us(ctx) - t0 : 0;
    return bad;
}

/* 5^e mod N in the SRP group, timed; 0 when it matches bc_zz9k_kat.h */
static int trial_pow(uint64_t *us, uint64_t (*now_us)(void *), void *ctx)
{
    uint8_t n[384], g[384], e[32], r[384];
    uint64_t t0;
    int i, bad;
    bc_bn_to_be(n, bc_srp_N, BC_SRP_NW);
    memset(g, 0, sizeof g);
    g[383] = 5;
    for (i = 0; i < 32; i++)
        e[i] = (uint8_t)(i * 29 + 5);
    t0 = now_us ? now_us(ctx) : 0;
    bad = hw_pow(NULL, r, g, e, sizeof e, n, sizeof n) || memcmp(r, zkat_pow32, sizeof r);
    *us = now_us ? now_us(ctx) - t0 : 0;
    return bad;
}

/* Unhook only what is ours, wipe and free the buffer, close the library.
 * Also the cleanup path of a failed attach. */
void bc_zz9k_detach(bc_kernels *k)
{
    if (k && k->aead_hw == &ahw)
        k->aead_hw = NULL;
    if (k && k->powmod_hw == &phw)
        k->powmod_hw = NULL;
    if (curve_on) {
        bc_hash_set_curve_hw(NULL);
        curve_on = BC_FALSE;
    }
    if (held) {
        wipe(0, ZC_SIZE);
        zc_FreeShared(lib, sb.handle);
        held = BC_FALSE;
        buf = NULL;
    }
    if (lib) {
        CloseLibrary(lib);
        lib = NULL;
    }
    name[0] = 0;
}

const char *bc_zz9k_name(void) { return name; }
const char *bc_zz9k_note(void) { return note; }

/* Ask the card what it offers, take only what nobody has yet, sit the
 * exams, then hook in what passed: X25519 and the SRP exponentiations
 * always (any 68k is far slower at them), the seal only when it wins the
 * race. */
bc_bool bc_zz9k_attach(bc_kernels *k, uint64_t (*now_us)(void *), void *ctx)
{
    zx_caps caps;
    zx_service svc;
    uint64_t tx = 0, tp = 0, a68 = 0, azz = 0;
    bc_bool curve, seal, pw, raced = BC_FALSE;
    char v[4], *n;
    int bad;

    note[0] = 0;
    if (GetVar((STRPTR)"BoingCast/NoZZ9000", (STRPTR)v, sizeof v, GVF_GLOBAL_ONLY) >= 0)
        return BC_FALSE;
    curve = bc_hash_curve_hw() == NULL;
    seal = k->aead_hw == NULL;
    pw = k->modexp_hw == NULL && k->powmod_hw == NULL;
    if (!curve && !seal && !pw)
        return BC_FALSE;                        /* the PowerPC has it all */
    lib = OpenLibrary((STRPTR)"zz9k.library", 2);
    if (!lib)
        return BC_FALSE;
    memset(&caps, 0, sizeof caps);
    memset(&svc, 0, sizeof svc);
    if (zx_QueryCaps(lib, &caps) || !(caps.caps & ZC_CAP_CRYPTO) ||
        zx_QueryService(lib, ZC_SVC_CRYPTO, &svc)) {
        strcpy(note, "ZZ9000: no crypto service on the card");
        goto fail;
    }
    curve = curve && lib_has(ZC_REV_KX) && (svc.flags & ZC_SVC_X25519);
    seal = seal && lib_has(ZC_REV_AEAD);
    pw = pw && lib_has(ZC_REV_MODPOW) && (svc.flags & ZC_SVC_MODPOW);
    if (!curve && !seal && !pw) {
        strcpy(note, "ZZ9000: zz9k.library or the firmware too old, not used");
        goto fail;
    }
    if (zc_AllocShared(lib, ZC_SIZE, 16, ZC_ALLOC_WINDOW, &sb) != ZX_ST_OK || !sb.data || sb.length < ZC_SIZE) {
        strcpy(note, "ZZ9000: no shared memory on the card, not used");
        goto fail;
    }
    held = BC_TRUE;
    buf = (UBYTE *)sb.data;
    broken = BC_FALSE;

    if (curve) {
        bad = trial_x25519(&tx, now_us, ctx);
        if (bad || broken) {
            sprintf(note, "ZZ9000: wrong result on the test input (X25519, %d), not used", bad);
            goto fail;
        }
    }
    if (pw) {
        bad = trial_pow(&tp, now_us, ctx);
        if (bad || broken) {
            strcpy(note, "ZZ9000: wrong result on the test input (SRP exponentiation), not used");
            goto fail;
        }
    }
    if (seal) {
        ahw.ctx = NULL;
        ahw.name = "ZZ9000";
        ahw.seal = hw_seal;
        if (bc_coproc_trial_aead(k, &ahw, &a68, &azz, now_us, ctx) || broken) {
            strcpy(note, "ZZ9000: wrong result on the test input (ChaCha20-Poly1305), not used");
            goto fail;
        }
        /* the stream only when the trip over the bus still pays off */
        raced = BC_TRUE;
        seal = now_us && azz < a68;
    }
    n = note + sprintf(note, "ZZ9000:");
    if (curve)
        n += sprintf(n, " X25519 test %lu us;", (unsigned long)tx);
    if (pw)
        n += sprintf(n, " SRP test %lu us;", (unsigned long)tp);
    if (raced)
        sprintf(n, " 8 packets 68k %lu us, ZZ9000 %lu us", (unsigned long)a68, (unsigned long)azz);
    if (!curve && !seal && !pw)
        goto fail;
    if (seal)
        k->aead_hw = &ahw;
    if (curve) {
        chw.ctx = NULL;
        chw.name = "ZZ9000";
        chw.x25519 = hw_x25519;
        chw.ed_public = NULL;
        chw.ed_sign = NULL;
        chw.ed_verify = NULL;
        bc_hash_set_curve_hw(&chw);
        curve_on = BC_TRUE;
    }
    if (pw) {
        phw.ctx = NULL;
        phw.name = "ZZ9000";
        phw.modpow = hw_pow;
        k->powmod_hw = &phw;
    }
    n = name + sprintf(name, "ZZ9000 (");
    if (curve)
        n += sprintf(n, "X25519, ");
    if (seal)
        n += sprintf(n, "ChaCha20-Poly1305, ");
    if (pw)
        n += sprintf(n, "SRP, ");
    strcpy(n - 2, ")");
    return BC_TRUE;
fail:
    bc_zz9k_detach(k);
    return BC_FALSE;
}
