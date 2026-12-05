/* bc_hash.c - HMAC/HKDF-SHA512 and curve wrappers. SHA-512 itself is
 * bc_sha512.c; the curves come from orlp/ed25519 (zlib), vendored under
 * third_party/ed25519, whose sha512 API is routed to bc_sha512.c.
 *
 * The pairing toolbox: key derivation plus the elliptic curve moves. Each
 * curve call first knocks on the coprocessor's door and only falls back to
 * the 68k when nobody answers. Greetz to orlp for the curve code. */
#include <string.h>
#include "bc_hash.h"
#include "bc_crypto_ref.h"
#include "../../third_party/ed25519/src/ed25519.h"
#include "../../third_party/ed25519/src/x25519_raw.h"
#include "bc_curve25519.h"

/* On the 68k the same curve code runs on the field of bc_fe25519.h, with
 * its assembler kernels; elsewhere orlp's own stays in charge. */
#ifdef BC_AMIGA
#define x25519_scalarmult bc32_x25519_scalarmult
#define x25519_base bc32_x25519_base
#define ed25519_create_keypair bc32_ed25519_create_keypair
#define ed25519_sign bc32_ed25519_sign
#define ed25519_verify bc32_ed25519_verify
#endif


/* HMAC-SHA512 (RFC 2104): keys over the 128-byte block size are hashed
 * first, then inner pad 0x36, outer pad 0x5c. Every temp gets wiped. */
void bc_hmac_sha512(const uint8_t *key, size_t key_len,
                    const uint8_t *m, size_t len, uint8_t out[64])
{
    uint8_t k[128], pad[128], inner[64];
    bc_sha512_ctx c;
    int i;

    memset(k, 0, sizeof k);
    if (key_len > 128)
        bc_sha512(key, key_len, k);
    else if (key_len)
        memcpy(k, key, key_len);
    for (i = 0; i < 128; i++) pad[i] = (uint8_t)(k[i] ^ 0x36);
    bc_sha512_init(&c);
    bc_sha512_update(&c, pad, 128);
    bc_sha512_update(&c, m, len);
    bc_sha512_final(&c, inner);
    for (i = 0; i < 128; i++) pad[i] = (uint8_t)(k[i] ^ 0x5c);
    bc_sha512_init(&c);
    bc_sha512_update(&c, pad, 128);
    bc_sha512_update(&c, inner, 64);
    bc_sha512_final(&c, out);
    bc_wipe(k, sizeof k);
    bc_wipe(pad, sizeof pad);
    bc_wipe(inner, sizeof inner);
}

/* HKDF-SHA512 (RFC 5869): extract PRK = HMAC(salt, ikm), then expand
 * T(1), T(2), ... until out_len bytes are out. */
void bc_hkdf_sha512(const char *salt, const char *info,
                    const uint8_t *ikm, size_t ikm_len,
                    uint8_t *out, size_t out_len)
{
    uint8_t prk[64], t[64 + 256 + 1], block[64];
    size_t info_len = strlen(info), done = 0, tlen = 0;
    uint8_t n = 1;

    if (info_len > 256) {               /* t has room for 256: refuse, never overrun */
        memset(out, 0, out_len);
        return;
    }
    bc_hmac_sha512((const uint8_t *)salt, strlen(salt), ikm, ikm_len, prk);
    while (done < out_len) {
        size_t take;
        /* T(n) = HMAC(PRK, T(n-1) | info | n); info is short (<= 256, t is
         * sized for exactly that) */
        if (tlen)
            memcpy(t, block, 64);
        memcpy(t + tlen, info, info_len);
        t[tlen + info_len] = n++;
        bc_hmac_sha512(prk, 64, t, tlen + info_len + 1, block);
        tlen = 64;
        take = out_len - done < 64 ? out_len - done : 64;
        memcpy(out + done, block, take);
        done += take;
    }
    bc_wipe(prk, sizeof prk);
    bc_wipe(t, sizeof t);
    bc_wipe(block, sizeof block);
}

/* the curve coprocessor, or NULL for the plain C path */
static const bc_curve_hw *curve_hw;

void bc_hash_set_curve_hw(const bc_curve_hw *hw) { curve_hw = hw; }
const bc_curve_hw *bc_hash_curve_hw(void) { return curve_hw; }

/* clamp the scalar (RFC 7748), then scalar times base point */
void bc_x25519_public(uint8_t pub[32], uint8_t priv[32])
{
    priv[0] &= 248;
    priv[31] &= 127;
    priv[31] |= 64;
    if (curve_hw && curve_hw->x25519(curve_hw->ctx, pub, priv, NULL) == 0)
        return;
    x25519_base(pub, priv);
}

/* shared secret; an all-zero result means a low-order peer key: refuse it */
int bc_x25519_shared(uint8_t out[32], const uint8_t priv[32], const uint8_t peer[32])
{
    uint8_t acc = 0;
    int i;
    if (!curve_hw || curve_hw->x25519(curve_hw->ctx, out, priv, peer) != 0)
        x25519_scalarmult(out, priv, peer);
    for (i = 0; i < 32; i++)
        acc |= out[i];
    return acc ? 0 : -1;
}

/* the public key for a seed: coprocessor first, else expand it in C */
void bc_ed25519_public(uint8_t pub[32], const uint8_t seed[32])
{
    uint8_t priv[64];
    if (curve_hw && curve_hw->ed_public && curve_hw->ed_public(curve_hw->ctx, pub, seed) == 0)
        return;
    ed25519_create_keypair(pub, priv, seed);
    bc_wipe(priv, sizeof priv);
}

/* sign with the seed: coprocessor first, else expand the key pair in C,
 * sign, and wipe the expanded private half */
void bc_ed25519_sign(uint8_t sig[64], const uint8_t seed[32],
                     const uint8_t *m, size_t len)
{
    uint8_t pub[32], priv[64];
    if (curve_hw && curve_hw->ed_sign && curve_hw->ed_sign(curve_hw->ctx, sig, seed, m, len) == 0)
        return;
    ed25519_create_keypair(pub, priv, seed);
    ed25519_sign(sig, m, len, pub, priv);
    bc_wipe(priv, sizeof priv);
}

/* the coprocessor answers 0 (good), 1 (bad) or -1 (could not run); only
 * the last one sends us down the C path */
int bc_ed25519_verify(const uint8_t sig[64], const uint8_t pub[32],
                      const uint8_t *m, size_t len)
{
    if (curve_hw && curve_hw->ed_verify) {
        int r = curve_hw->ed_verify(curve_hw->ctx, sig, pub, m, len);
        if (r >= 0)
            return r == 0 ? 0 : -1;
    }
    return ed25519_verify(sig, m, len, pub) ? 0 : -1;
}

#include "bc_selftest_curves.h"

/* Known-answer test of SHA-512, X25519 and Ed25519, run once at start: a
 * miscompiled build (seen with vbcc -O2 on the 68k) must not produce keys.
 * Trust, but verify: the compiler too. */
int bc_hash_selftest(void)
{
    uint8_t out[64], priv[32];
    bc_sha512((const uint8_t *)"abc", 3, out);
    if (memcmp(out, st_sha_abc, 64)) return -1;
    memcpy(priv, st_ed_seed, 32);
    bc_x25519_public(out, priv);
    if (memcmp(out, st_x_pub, 32)) return -2;
    bc_ed25519_public(out, st_ed_seed);
    if (memcmp(out, st_ed_pub, 32)) return -3;
    return 0;
}
