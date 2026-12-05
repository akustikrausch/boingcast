/* test_srp.c - the heavy lifting of pairing: Montgomery multiply (3072 bits,
 * 96 words) and the SRP-6a client against Python. The 68020 asm variant gets
 * the same treatment on the Amiga. */
#include <stdlib.h>
#include "bc_test.h"
#include "../src/crypto/bc_srp.h"
#include "../src/crypto/bc_srp_group.h"
#include "../src/crypto/bc_srp_comb.h"
#include "vectors_srp.h"

#define N(a) (int)(sizeof(a) / sizeof((a)[0]))

/* counts progress callbacks, so we know the long exponentiation reports in */
static size_t calls;
static void progress(void *ctx, size_t done, size_t total)
{
    (void)ctx; (void)total;
    if (done) calls++;
}

#ifdef BC_AMIGA
void bc_mont_mul_020(uint32_t *, const uint32_t *, const uint32_t *, const uint32_t *, uint32_t, size_t);
void bc_mont_mulc_020(uint32_t *, const uint32_t *, const uint32_t *, const uint32_t *, uint32_t, size_t);
void bc_mont_mulc_060(uint32_t *, const uint32_t *, const uint32_t *, const uint32_t *, uint32_t, size_t);
void bc_mont_sqr_020(uint32_t *, const uint32_t *, const uint32_t *, uint32_t, size_t);
void bc_mont_sqr_060(uint32_t *, const uint32_t *, const uint32_t *, uint32_t, size_t);
#endif

typedef void (*mulf)(uint32_t *, const uint32_t *, const uint32_t *, const uint32_t *, uint32_t, size_t);
typedef void (*sqrf)(uint32_t *, const uint32_t *, const uint32_t *, uint32_t, size_t);

static uint32_t seed = 88172645UL;
static uint32_t rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

/* numbers below m: 0, 1, m - 1, m - 2, then random ones, some with limbs of
 * only zeros and ones */
static void below(uint32_t *x, const uint32_t *m, size_t nw, int n)
{
    size_t i;
    for (i = 0; i < nw; i++) {
        uint32_t r = rnd();
        x[i] = n == 0 || n == 1 ? 0 : n < 4 ? m[i] : n % 3 ? r : (r & 64) ? 0xFFFFFFFFUL : 0;
    }
    if (n == 1) x[0] = 1;
    if (n == 2 || n == 3) x[0] -= (uint32_t)(n - 1);      /* m is odd and big enough */
    while (n > 3 && bc_bn_cmp(x, m, nw) >= 0)
        bc_bn_sub(x, m, nw);
}

/* Both kernels against bc_mont_mul_c: other sizes with a random modulus
 * (top limb all ones, so that the last subtraction has work), and the SRP
 * one; every way of aliasing; also a first factor above m. */
static int mont_cross(mulf f, sqrf g, int rounds)
{
    static const size_t sizes[] = { 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 33, 96, 96 };
    static uint32_t m[96], a[96], b[96], w[96], h[96];
    size_t i, nw;
    int z, n, ok = 1;
    for (z = 0; z < N(sizes); z++) {
        uint32_t inv = 1;
        nw = sizes[z];
        if (z == N(sizes) - 1) memcpy(m, bc_srp_N, sizeof m);
        else {
            for (i = 0; i < nw; i++) m[i] = rnd();
            m[0] |= 5;
            if (z & 1) m[nw - 1] = 0xFFFFFFFFUL;
        }
        for (n = 0; n < 5; n++) inv *= 2 - m[0] * inv;    /* 1/m[0] mod 2^32 */
        inv = 0 - inv;
        for (n = 0; n < rounds; n++) {
            below(a, m, nw, n);
            below(b, m, nw, n < 4 ? 5 - n : n + 1);
#define SAME if (memcmp(h, w, nw * 4)) ok = 0
            if (f) {
                bc_mont_mul_c(w, a, b, m, inv, nw);
                f(h, a, b, m, inv, nw); SAME;
                memcpy(h, a, nw * 4); f(h, h, b, m, inv, nw); SAME;
                memcpy(h, b, nw * 4); f(h, a, h, m, inv, nw); SAME;
            }
            bc_mont_mul_c(w, a, a, m, inv, nw);
            if (f) {
                memcpy(h, a, nw * 4); f(h, h, h, m, inv, nw); SAME;
            }
            if (g) {
                g(h, a, m, inv, nw); SAME;
                memcpy(h, a, nw * 4); g(h, h, m, inv, nw); SAME;
            }
            if (f) {
                for (i = 0; i < nw; i++) a[i] = 0xFFFFFFFFUL;
                bc_mont_mul_c(w, a, b, m, inv, nw);
                f(h, a, b, m, inv, nw); SAME;
            }
#undef SAME
        }
    }
    return ok;
}

/* the comb against the plain exponentiation, both lengths: exponents 0, all
 * ones, random ones */
static int comb_ok(const bc_kernels *k, int from, int to)
{
    static uint32_t g[96], one[96], r1[96], r2[96], table[16 * 96];
    static const uint32_t five[96] = { 5 }, plain1[96] = { 1 };
    uint8_t e[64];
    int n, i, ok = 1;
    k->mont_mul(g, five, bc_srp_R2, bc_srp_N, BC_SRP_M0INV, 96);
    k->mont_mul(one, plain1, bc_srp_R2, bc_srp_N, BC_SRP_M0INV, 96);
    for (n = from; n < to; n++) {
        size_t len = (n & 1) ? 64 : 32;
        for (i = 0; i < 64; i++) e[i] = n < 2 ? 0 : n < 4 ? 0xFF : (uint8_t)rnd();
        bc_bn_modexp_mont(k, r1, g, e, len, bc_srp_N, BC_SRP_M0INV, one, 96, table, NULL, NULL);
        bc_bn_comb_mont(k, r2, bc_srp_comb[0][0], e, len, bc_srp_N, BC_SRP_M0INV, one, 96, NULL, NULL);
        if (memcmp(r1, r2, sizeof r1)) ok = 0;
    }
    return ok;
}

/* one Montgomery multiply against the vectors, also with out aliasing a */
static int mont_variant_ok(void (*f)(uint32_t *, const uint32_t *, const uint32_t *, const uint32_t *, uint32_t, size_t))
{
    static uint32_t out[96], alias[96];
    int i, ok = 1;
    for (i = 0; i < N(mm_cases); i++) {
        f(out, mm_cases[i].x, mm_cases[i].y, bc_srp_N, BC_SRP_M0INV, 96);
        if (memcmp(out, mm_cases[i].z, sizeof out)) ok = 0;
        memcpy(alias, mm_cases[i].x, sizeof alias);              /* out == a */
        f(alias, alias, mm_cases[i].y, bc_srp_N, BC_SRP_M0INV, 96);
        if (memcmp(alias, mm_cases[i].z, sizeof alias)) ok = 0;
    }
    return ok;
}

/* a coprocessor in name only: the window exponentiation, so that the path
 * around the comb stays tested */
static const bc_kernels *hwk;
static int hw_runs;
static void hw_table(void *ctx, uint32_t *t, const uint32_t *base_m, const uint32_t *one_m,
                     const uint32_t *m, uint32_t m0inv, size_t nw)
{
    int i;
    (void)ctx;
    memcpy(t, one_m, nw * 4);
    for (i = 1; i < 16; i++)
        hwk->mont_mul(t + i * nw, t + (i - 1) * nw, base_m, m, m0inv, nw);
}
static void hw_run(void *ctx, uint32_t *acc, const uint32_t *t, const uint8_t *e, size_t n,
                   const uint32_t *m, uint32_t m0inv, size_t nw)
{
    size_t i;
    (void)ctx;
    hw_runs++;
    for (i = 0; i < 2 * n; i++) {
        unsigned nib = (i & 1) ? e[i / 2] & 15u : e[i / 2] >> 4;
        int s;
        for (s = 0; s < 4; s++)
            hwk->mont_mul(acc, acc, acc, m, m0inv, nw);
        hwk->mont_mul(acc, acc, t + nib * nw, m, m0inv, nw);
    }
}

/* a whole-exponentiation coprocessor in name only, on plain big-endian
 * numbers as the ZZ9000 takes them; pow_decline turns every call down, so the
 * 68k has to take over */
static uint8_t sr_n_be[384];
static int pow_calls, pow_decline;
static int hw_pow(void *ctx, uint8_t *out, const uint8_t *base, const uint8_t *e, size_t e_len,
                  const uint8_t *m, size_t mod_len)
{
    static uint32_t b[96], one[96], r[96], t[16 * 96];
    (void)ctx;
    pow_calls++;
    if (pow_decline || mod_len != 384 || memcmp(m, sr_n_be, 384))
        return -1;
    bc_bn_from_be(b, 96, base, 384);
    hwk->mont_mul(b, b, bc_srp_R2, bc_srp_N, BC_SRP_M0INV, 96);
    memset(one, 0, sizeof one);
    one[0] = 1;
    hwk->mont_mul(one, one, bc_srp_R2, bc_srp_N, BC_SRP_M0INV, 96);
    bc_bn_modexp_mont(hwk, r, b, e, e_len, bc_srp_N, BC_SRP_M0INV, one, 96, t, NULL, NULL);
    memset(one, 0, sizeof one);
    one[0] = 1;
    hwk->mont_mul(r, r, one, bc_srp_N, BC_SRP_M0INV, 96);
    bc_bn_to_be(out, r, 96);
    return 0;
}

/* whole pairings with one kernel table, against Python */
static void srp_cases(bc_srp *s, const bc_kernels *k, int from, int to)
{
    int i;
    for (i = from; i < to; i++) {
        memset(s, 0, sizeof *s);
        s->progress = progress;
        bc_srp_start(s, k, sr_cases[i].a);
        BC_CHECK(s->A_len == (size_t)sr_cases[i].A_len &&
                 memcmp(s->A, sr_cases[i].A, s->A_len) == 0);
        BC_CHECK(bc_srp_process(s, sr_cases[i].pw, sr_cases[i].salt, 16,
                                sr_cases[i].B, (size_t)sr_cases[i].B_len) == 0);
        BC_CHECK_MEM(s->K, sr_cases[i].K, 64);
        BC_CHECK_MEM(s->M1, sr_cases[i].M1, 64);
        BC_CHECK(bc_srp_verify(s, sr_cases[i].M2) == 0);
    }
}

int main(void)
{
    static bc_kernels k;
    static uint32_t out[96];
    bc_srp *s = (bc_srp *)malloc(sizeof *s);
    int i, ok;

    BC_CHECK(bc_kernels_select(&k, BC_T_COUNT) == 0);
    BC_CHECK(s != NULL);
    if (!s)
        return bc_test_done();
    for (ok = 1, i = 0; i < N(mm_cases); i++) {
        k.mont_mul(out, mm_cases[i].x, mm_cases[i].y, bc_srp_N, BC_SRP_M0INV, 96);
        if (memcmp(out, mm_cases[i].z, sizeof out)) ok = 0;
    }
    BC_CHECK(ok);
    BC_CHECK(mont_variant_ok(bc_mont_mul_c));
    BC_CHECK(mont_variant_ok(bc_mont_mul_n));
#ifdef BC_AMIGA
    BC_CHECK(mont_variant_ok(bc_mont_mulc_060));
    BC_CHECK(mont_cross(bc_mont_mulc_060, bc_mont_sqr_060, 8));
    if (bc_cpu_detect() != BC_T_060 && bc_cpu_detect() != BC_T_060NOFPU) {   /* 64-bit mulu.l */
        BC_CHECK(mont_variant_ok(bc_mont_mul_020));
        BC_CHECK(mont_variant_ok(bc_mont_mulc_020));
        BC_CHECK(mont_cross(bc_mont_mul_020, NULL, 6));
        BC_CHECK(mont_cross(bc_mont_mulc_020, bc_mont_sqr_020, 12));
    }
#endif
    BC_CHECK(mont_cross(bc_mont_mul_n, bc_mont_sqr_c, 6));
    /* No clock here, so k is the C reference (a minute per pairing on a
     * 68030): on the Amiga it does one, the assembler the rest. */
    k.mont_sqr = NULL;
#ifdef BC_AMIGA
    srp_cases(s, &k, 0, 1);
    k.mont_mul = bc_mont_mulc_060;
    k.mont_sqr = bc_mont_sqr_060;
    BC_CHECK(comb_ok(&k, 0, 2));
    srp_cases(s, &k, 0, 1);
    if (bc_cpu_detect() != BC_T_060 && bc_cpu_detect() != BC_T_060NOFPU) {
        k.mont_mul = bc_mont_mulc_020;
        k.mont_sqr = bc_mont_sqr_020;
    }
    BC_CHECK(comb_ok(&k, 2, 8));
    srp_cases(s, &k, 0, N(sr_cases));
#else
    BC_CHECK(comb_ok(&k, 0, 6));
    srp_cases(s, &k, 0, N(sr_cases));
    k.mont_sqr = bc_mont_sqr_c;
    BC_CHECK(comb_ok(&k, 0, 8));
    srp_cases(s, &k, 0, N(sr_cases));
#endif
    BC_CHECK(calls > 0);
    {   /* the first case again, with the exponentiations elsewhere */
        bc_kernels k2 = k;
        static bc_modexp_hw hw;
        hw.table = hw_table;
        hw.run = hw_run;
        hwk = &k;
        k2.modexp_hw = &hw;
        memset(s, 0, sizeof *s);
        bc_srp_start(s, &k2, sr_cases[0].a);
        BC_CHECK(s->A_len == (size_t)sr_cases[0].A_len && memcmp(s->A, sr_cases[0].A, s->A_len) == 0);
        BC_CHECK(bc_srp_process(s, sr_cases[0].pw, sr_cases[0].salt, 16,
                                sr_cases[0].B, (size_t)sr_cases[0].B_len) == 0);
        BC_CHECK_MEM(s->M1, sr_cases[0].M1, 64);
        BC_CHECK(hw_runs > 0);
    }
    {   /* the first case again, the exponentiations whole and elsewhere, then
         * with that coprocessor declining every call */
        bc_kernels k2 = k;
        static bc_powmod_hw pw;
        pw.modpow = hw_pow;
        hwk = &k;
        bc_bn_to_be(sr_n_be, bc_srp_N, 96);
        k2.powmod_hw = &pw;
        for (pow_decline = 0; pow_decline < 2; pow_decline++) {
            pow_calls = 0;
            memset(s, 0, sizeof *s);
            bc_srp_start(s, &k2, sr_cases[0].a);
            BC_CHECK(s->A_len == (size_t)sr_cases[0].A_len && memcmp(s->A, sr_cases[0].A, s->A_len) == 0);
            BC_CHECK(bc_srp_process(s, sr_cases[0].pw, sr_cases[0].salt, 16,
                                    sr_cases[0].B, (size_t)sr_cases[0].B_len) == 0);
            BC_CHECK_MEM(s->K, sr_cases[0].K, 64);
            BC_CHECK_MEM(s->M1, sr_cases[0].M1, 64);
            BC_CHECK(pow_calls == 3);           /* g^a, g^x and S */
        }
    }
    {   /* B = 0 and B = N are refused */
        static uint8_t z[384];
        BC_CHECK(bc_srp_process(s, "3939", sr_cases[0].salt, 16, z, 384) == -1);
        bc_bn_to_be(z, bc_srp_N, 96);
        BC_CHECK(bc_srp_process(s, "3939", sr_cases[0].salt, 16, z, 384) == -1);
    }
    bc_srp_clear(s);
    free(s);
    return bc_test_done();
}
