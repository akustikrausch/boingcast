/* bc_dispatch.h - CPU targets and the table of hot kernels.
 *
 * The hot loops of the streamer, behind function pointers so each machine
 * gets the code that suits its silicon. Every kernel has a C reference and
 * may have variants per target. At start bc_kernels_select() runs each
 * candidate on a known vector, drops wrong ones, times the rest and keeps
 * the fastest.
 */
#ifndef BC_DISPATCH_H
#define BC_DISPATCH_H

#include "../core/bc_types.h"

typedef enum bc_target {
    BC_T_C,          /* portable C reference */
    BC_T_020,        /* 68020/030: 64-bit mulu.l, loops sized for 256-byte caches */
    BC_T_040,        /* 68040: 64-bit mulu.l, unrolled */
    BC_T_060,        /* 68060 with FPU: FPU or mulu.w, two-pipe scheduling */
    BC_T_060NOFPU,   /* 68EC060/LC060: mulu.w only */
    BC_T_EMU68,      /* PiStorm: JIT-friendly code */
    BC_T_080,        /* Vampire 68080: extra registers, AMMX */
    BC_T_COUNT
} bc_target;

/* A coprocessor for bc_bn_modexp_mont (a PowerPC under WarpOS, the
 * accelerator card finally earning its keep): table()
 * fills table[i] = base^i for i < 16, run() takes n exponent bytes into
 * acc (four squarings and one product per nibble, as the C loop). */
typedef struct bc_modexp_hw {
    void *ctx;
    const char *name;
    void (*table)(void *ctx, uint32_t *table, const uint32_t *base_m, const uint32_t *one_m,
                  const uint32_t *m, uint32_t m0inv, size_t nw);
    void (*run)(void *ctx, uint32_t *acc, const uint32_t *table, const uint8_t *e, size_t n,
                const uint32_t *m, uint32_t m0inv, size_t nw);
} bc_modexp_hw;

/* A coprocessor for whole modular exponentiations on plain big-endian
 * numbers (the ARM of a ZZ9000): out = base^e mod m, with base and out mod_len
 * bytes. 0 when done, -1 when it could not run this time (busy, failed):
 * then the 68k does that one. name is for the About window. */
typedef struct bc_powmod_hw {
    void *ctx;
    const char *name;
    int (*modpow)(void *ctx, uint8_t *out, const uint8_t *base, const uint8_t *e, size_t e_len,
                  const uint8_t *m, size_t mod_len);
} bc_powmod_hw;

/* A coprocessor for whole ChaCha20-Poly1305 seals (a PowerPC under
 * WarpOS, or the ARM of a ZZ9000): data is encrypted in place, the tag
 * written; 0 when done, -1 when it could not run (the 68k kernels then do
 * it). name is one word, for the About window. */
typedef struct bc_aead_hw {
    void *ctx;
    const char *name;
    int (*seal)(void *ctx, const uint8_t key[32], const uint8_t nonce[12],
                const uint8_t *aad, size_t aad_len, uint8_t *data, size_t len, uint8_t tag[16]);
} bc_aead_hw;

/* the kernel table: one pointer per hot loop, filled by bc_kernels_select */
typedef struct bc_kernels {
    /* n 64-byte ChaCha20 keystream blocks from key, 12-byte nonce, counter. */
    void (*chacha20_blocks)(uint8_t *out, const uint32_t key[8],
                            const uint8_t nonce[12], uint32_t counter, size_t n);
    /* Poly1305 over n full 16-byte blocks; state h[5], r[5] in radix 2^26.
     * hibit is 1 << 24 for full blocks, 0 for the padded last one. */
    void (*poly1305_blocks)(uint32_t h[5], const uint32_t r[5],
                            const uint8_t *m, size_t n, uint32_t hibit);
    /* Montgomery product for the SRP bignum: out = a*b/R mod m, nw words. */
    void (*mont_mul)(uint32_t *out, const uint32_t *a, const uint32_t *b,
                     const uint32_t *m, uint32_t m0inv, size_t nw);
    /* The same for a square, out = a*a/R mod m: NULL when mont_mul(a, a) is
     * the faster way. */
    void (*mont_sqr)(uint32_t *out, const uint32_t *a,
                     const uint32_t *m, uint32_t m0inv, size_t nw);
    /* 352 stereo frames into an uncompressed ALAC frame; returns bytes. */
    size_t (*alac_pack)(uint8_t *out, const int16_t *frames);
    /* per kernel, for the log: ChaCha20, Poly1305, mont_mul, alac_pack, the
     * curve field (bc_fe_k in bc_fe25519.h), mont_sqr */
    bc_target chosen[6];
    /* NULL, or the coprocessor the host found faster than mont_mul. */
    const bc_modexp_hw *modexp_hw;
    /* NULL, or the coprocessor that does SRP's exponentiations whole. */
    const bc_powmod_hw *powmod_hw;
    /* NULL, or the coprocessor for audio-sized seals, when faster. */
    const bc_aead_hw *aead_hw;
} bc_kernels;

/* Clock for timing the candidates (microseconds). Without one every race
 * is a tie and the first correct candidate in the list wins, which is the
 * C reference unless a target is forced; both hosts set a clock. */
void bc_dispatch_set_clock(uint64_t (*now_us)(void *ctx), void *ctx);

/* CPU from AttnFlags and resources on the Amiga; BC_T_C on the PC. */
bc_target bc_cpu_detect(void);

/* Fill k with the fastest correct variant of each kernel for this machine.
 * force != BC_T_COUNT pins a target (tooltype TARGET=). Returns 0, or -1 if
 * even the C reference fails its vector. */
int bc_kernels_select(bc_kernels *k, bc_target force);

#endif
