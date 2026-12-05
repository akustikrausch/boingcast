/* bc_hash.h - SHA-512, HMAC-SHA512, HKDF-SHA512 (RFC 6234, 2104, 5869),
 * and the curve operations AirPlay pairing needs (X25519, Ed25519).
 *
 * Everything the pairing handshake asks of us before the first sample may
 * flow. */
#ifndef BC_HASH_H
#define BC_HASH_H

#include "../core/bc_types.h"

typedef struct bc_sha512 {
    uint32_t st[16];            /* eight 64-bit words as (hi, lo) pairs */
    uint32_t len_lo, len_hi;    /* message length in bytes */
    size_t used;
    uint8_t buf[128];
} bc_sha512_ctx;

void bc_sha512_init(bc_sha512_ctx *c);
void bc_sha512_update(bc_sha512_ctx *c, const uint8_t *m, size_t len);
void bc_sha512_final(bc_sha512_ctx *c, uint8_t out[64]);
void bc_sha512(const uint8_t *m, size_t len, uint8_t out[64]);

void bc_hmac_sha512(const uint8_t *key, size_t key_len,
                    const uint8_t *m, size_t len, uint8_t out[64]);

/* HKDF-SHA512 with text salt and info, as the pairing uses it. */
void bc_hkdf_sha512(const char *salt, const char *info,
                    const uint8_t *ikm, size_t ikm_len,
                    uint8_t *out, size_t out_len);

/* X25519: priv is clamped in place. Returns 0, or -1 for an all-zero shared
 * secret (low-order peer key). */
void bc_x25519_public(uint8_t pub[32], uint8_t priv[32]);
int bc_x25519_shared(uint8_t out[32], const uint8_t priv[32], const uint8_t peer[32]);

/* Ed25519 from a 32-byte seed (the stored long-term secret). */
void bc_ed25519_public(uint8_t pub[32], const uint8_t seed[32]);
void bc_ed25519_sign(uint8_t sig[64], const uint8_t seed[32],
                     const uint8_t *m, size_t len);
/* 0 if the signature verifies. */
int bc_ed25519_verify(const uint8_t sig[64], const uint8_t pub[32],
                      const uint8_t *m, size_t len);

/* A coprocessor for the curve operations (a PowerPC under WarpOS, or the
 * ARM of a ZZ9000 for X25519 alone). Each returns 0 when done, -1 when it
 * could not run (the C code then does it); ed_verify returns 1 for a
 * signature that does not verify. The ed_ ones may be NULL: then the C
 * code does them. name is one word, for the About window. */
typedef struct bc_curve_hw {
    void *ctx;
    const char *name;
    int (*x25519)(void *ctx, uint8_t out[32], const uint8_t scalar[32],
                  const uint8_t *point);                  /* NULL: base point */
    int (*ed_public)(void *ctx, uint8_t pub[32], const uint8_t seed[32]);
    int (*ed_sign)(void *ctx, uint8_t sig[64], const uint8_t seed[32],
                   const uint8_t *m, size_t len);
    int (*ed_verify)(void *ctx, const uint8_t sig[64], const uint8_t pub[32],
                     const uint8_t *m, size_t len);
} bc_curve_hw;
/* NULL switches back to the C code. */
void bc_hash_set_curve_hw(const bc_curve_hw *hw);
const bc_curve_hw *bc_hash_curve_hw(void);

/* 0 if SHA-512, X25519 and Ed25519 give the known answers. */
int bc_hash_selftest(void);

#endif
