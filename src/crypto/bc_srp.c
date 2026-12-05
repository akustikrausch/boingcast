/* bc_srp.c - SRP-6a client (see bc_srp.h).
 *
 * Three 3072-bit modexps (g^a, then g^x and S) stand between the pairing
 * password and the music: the boss fight of the whole pairing. Everything is kept in Montgomery
 * form so the selected mont_mul kernel carries the load. */
#include <string.h>
#include "bc_srp.h"
#include "bc_hash.h"
#include "bc_crypto_ref.h"
#include "bc_srp_group.h"
#include "bc_srp_comb.h"

#define NW BC_SRP_NW

/* x * R mod N, via one product with R^2 */
static void to_mont(const bc_kernels *k, uint32_t *out, const uint32_t *x)
{
    k->mont_mul(out, x, bc_srp_R2, bc_srp_N, BC_SRP_M0INV, NW);
}

/* x / R mod N, via one product with plain 1 */
static void from_mont(const bc_kernels *k, uint32_t *out, const uint32_t *x)
{
    static const uint32_t one[NW] = { 1 };
    k->mont_mul(out, x, one, bc_srp_N, BC_SRP_M0INV, NW);
}

/* SHA-512 over two N-length padded numbers (H_nn_pad): each one is
 * left-padded with zeros to 384 bytes. */
static void hash_padded(uint8_t out[64], const uint8_t *a, size_t al,
                        const uint8_t *b, size_t bl)
{
    static const uint8_t zero[384] = { 0 };
    bc_sha512_ctx c;
    bc_sha512_init(&c);
    bc_sha512_update(&c, zero, 384 - al);
    bc_sha512_update(&c, a, al);
    bc_sha512_update(&c, zero, 384 - bl);
    bc_sha512_update(&c, b, bl);
    bc_sha512_final(&c, out);
}

/* 1 in Montgomery form (R mod N) */
static void one_mont(const bc_kernels *k, uint32_t *out)
{
    static const uint32_t one[NW] = { 1 };
    to_mont(k, out, one);
}

/* out_m = base^e through a coprocessor that does whole exponentiations on
 * plain big-endian numbers (base not in Montgomery form). 0 when it did,
 * -1 when there is none or it declined this one: then the 68k does it. */
static int pow_hw(bc_srp *s, uint32_t *out_m, const uint32_t *base, const uint8_t *e,
                  size_t e_len)
{
    const bc_kernels *k = s->k;
    const bc_powmod_hw *hw = k->powmod_hw;
    uint8_t *b = (uint8_t *)s->table, *n = b + 384, *r = n + 384;   /* table: scratch */
    uint32_t x[NW];
    int rc;
    if (!hw)
        return -1;
    bc_bn_to_be(b, base, NW);
    bc_bn_to_be(n, bc_srp_N, NW);
    rc = hw->modpow(hw->ctx, r, b, e, e_len, n, 384);
    if (rc == 0) {
        bc_bn_from_be(x, NW, r, 384);
        to_mont(k, out_m, x);
        if (s->progress)
            s->progress(s->pctx, e_len, e_len);
    }
    bc_wipe(b, 3 * 384);
    bc_wipe(x, sizeof x);
    return rc;
}

/* out_m = g^e, g = 5, e of 32 or 64 bytes: a coprocessor for whole
 * exponentiations, else the comb, or the plain window exponentiation when a
 * stepping coprocessor does those. g_m: room for one number, may be out_m. */
static void pow_g(bc_srp *s, uint32_t *out_m, const uint8_t *e, size_t e_len,
                  const uint32_t *one, uint32_t *g_m)
{
    const bc_kernels *k = s->k;
    static const uint32_t five[NW] = { 5 };
    if (pow_hw(s, out_m, five, e, e_len) == 0)
        return;
    if (!k->modexp_hw) {
        bc_bn_comb_mont(k, out_m, bc_srp_comb[0][0], e, e_len, bc_srp_N,
                        BC_SRP_M0INV, one, NW, s->progress, s->pctx);
        return;
    }
    to_mont(k, g_m, five);
    bc_bn_modexp_mont(k, out_m, g_m, e, e_len, bc_srp_N, BC_SRP_M0INV, one, NW,
                      s->table, s->progress, s->pctx);
}

/* A = g^a mod N, g = 5. Modexp number one; s->progress ticks along. */
void bc_srp_start(bc_srp *s, const bc_kernels *k, const uint8_t secret[32])
{
    uint32_t *g = s->t1, *one = s->t2, *res = s->t3;

    s->k = k;
    memcpy(s->a_be, secret, 32);
    bc_bn_from_be(s->a, 8, secret, 32);
    one_mont(k, one);
    pow_g(s, res, secret, 32, one, g);
    from_mont(k, res, res);
    s->A_len = bc_bn_to_be_natural(s->A, res, NW);
    s->started = BC_TRUE;
    s->processed = BC_FALSE;
}

/* The client side of the exchange: k, u, x, then S = (B - k g^x)^(a + u x)
 * (modexp number two, exponent up to 1025 bits), K = H(S) and the proof
 * M1. Secrets are wiped on the way out. */
int bc_srp_process(bc_srp *s, const char *password, const uint8_t *salt,
                   size_t salt_len, const uint8_t *B, size_t B_len)
{
    const bc_kernels *k = s->k;
    uint8_t h[64], hx[64], buf[384];
    uint32_t kk[NW], u[16], x[16], e[33], ux[32];
    uint32_t *bm = s->t1, *t = s->t2, *one = s->t3;
    uint8_t e_be[132];
    static const uint8_t five = 5;
    bc_sha512_ctx c;
    size_t i, nat;

    if (!s->started || B_len > 384)
        return -1;
    while (B_len && *B == 0) {           /* natural length, as the sender sends it */
        B++;
        B_len--;
    }
    bc_bn_from_be(bm, NW, B, B_len);
    if (bc_bn_cmp(bm, bc_srp_N, NW) >= 0)
        bc_bn_sub(bm, bc_srp_N, NW);
    if (bc_bn_is_zero(bm, NW))
        return -1;

    /* k = H(PAD(N) | PAD(g)), u = H(PAD(A) | PAD(B)) */
    bc_bn_to_be(buf, bc_srp_N, NW);
    hash_padded(h, buf, 384, &five, 1);
    bc_bn_from_be(kk, NW, h, 64);
    hash_padded(h, s->A, s->A_len, B, B_len);
    bc_bn_from_be(u, 16, h, 64);

    /* x = H(salt | H("Pair-Setup:" password)) */
    bc_sha512_init(&c);
    bc_sha512_update(&c, (const uint8_t *)"Pair-Setup:", 11);
    bc_sha512_update(&c, (const uint8_t *)password, strlen(password));
    bc_sha512_final(&c, h);
    bc_sha512_init(&c);
    bc_sha512_update(&c, salt, salt_len);
    bc_sha512_update(&c, h, 64);
    bc_sha512_final(&c, h);
    bc_bn_from_be(x, 16, h, 64);

    /* base = B - k * g^x mod N, all in Montgomery form (a borrow means
     * add N back once) */
    one_mont(k, one);
    pow_g(s, t, h, 64, one, t);                                 /* g^x */
    to_mont(k, kk, kk);
    k->mont_mul(t, kk, t, bc_srp_N, BC_SRP_M0INV, NW);          /* k g^x */
    to_mont(k, bm, bm);
    if (bc_bn_sub(bm, t, NW))
        bc_bn_add(bm, bc_srp_N, NW);

    /* e = a + u * x (up to 1025 bits) */
    bc_bn_mul(ux, u, 16, x, 16);
    {   /* add the 8-limb a into the 32-limb product, with carry */
        uint32_t aa[32];
        for (i = 0; i < 32; i++)
            aa[i] = i < 8 ? s->a[i] : 0;
        for (i = 0; i < 32; i++)
            e[i] = ux[i];
        e[32] = bc_bn_add(e, aa, 32);
    }
    for (i = 0; i < 33; i++)
        bc_put_be32(e_be + 4 * (32 - i), e[i]);

    /* e[32] is 0 or 1: its upper three bytes are never anything else. The
     * coprocessor wants the base plain: kk is free again. */
    if (k->powmod_hw)
        from_mont(k, kk, bm);
    if (!k->powmod_hw || pow_hw(s, t, kk, e_be + 3, sizeof e_be - 3))
        bc_bn_modexp_mont(k, t, bm, e_be + 3, sizeof e_be - 3, bc_srp_N, BC_SRP_M0INV, one,
                          NW, s->table, s->progress, s->pctx);   /* S */
    from_mont(k, t, t);
    nat = bc_bn_to_be_natural(buf, t, NW);
    bc_sha512(buf, nat, s->K);

    /* M1 = H(H(N) ^ H(g) | H(I) | salt | A | B | K) */
    bc_bn_to_be(buf, bc_srp_N, NW);
    bc_sha512(buf, 384, hx);
    bc_sha512(&five, 1, h);
    for (i = 0; i < 64; i++)
        hx[i] ^= h[i];
    bc_sha512((const uint8_t *)"Pair-Setup", 10, h);
    bc_sha512_init(&c);
    bc_sha512_update(&c, hx, 64);
    bc_sha512_update(&c, h, 64);
    bc_sha512_update(&c, salt, salt_len);
    bc_sha512_update(&c, s->A, s->A_len);
    bc_sha512_update(&c, B, B_len);
    bc_sha512_update(&c, s->K, 64);
    bc_sha512_final(&c, s->M1);

    bc_wipe(e, sizeof e);
    bc_wipe(e_be, sizeof e_be);
    bc_wipe(x, sizeof x);
    bc_wipe(ux, sizeof ux);
    bc_wipe(buf, sizeof buf);
    s->processed = BC_TRUE;
    return 0;
}

/* the receiver's turn to prove itself: M2 = H(A | M1 | K), compared in
 * constant time */
int bc_srp_verify(const bc_srp *s, const uint8_t M2[64])
{
    uint8_t h[64];
    bc_sha512_ctx c;
    if (!s->processed)
        return -1;
    bc_sha512_init(&c);
    bc_sha512_update(&c, s->A, s->A_len);
    bc_sha512_update(&c, s->M1, 64);
    bc_sha512_update(&c, s->K, 64);
    bc_sha512_final(&c, h);
    return bc_ct_compare(h, M2, 64) ? -1 : 0;
}

void bc_srp_clear(bc_srp *s)
{
    bc_wipe(s, sizeof *s);
}
