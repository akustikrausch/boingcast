/* bc_coproc.c - the race of a coprocessor's stream seal against the 68k
 * kernels (see bc_coproc.h). */
#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <string.h>

#include "bc_coproc.h"
#include "../../crypto/bc_aead.h"

int bc_coproc_trial_aead(bc_kernels *k, const bc_aead_hw *hw, uint64_t *t68, uint64_t *thw,
                         uint64_t (*now_us)(void *), void *ctx)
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
        k->aead_hw = r ? hw : NULL;
        t0 = now_us ? now_us(ctx) : 0;
        for (i = 0; i < ROUNDS; i++) {
            memset(&p, 0, sizeof p);
            p.data = d; p.len = LEN; p.aad = aad; p.aad_len = sizeof aad; p.tag = d + LEN;
            bc_nonce_counter(p.nonce, 0, (uint32_t)i);
            bc_aead_seal_batch(k, key, &p, 1);
        }
        t0 = now_us ? now_us(ctx) - t0 : 0;
        if (r) *thw = t0; else *t68 = t0;
    }
    k->aead_hw = NULL;
    same = memcmp(b, b + LEN + 16, LEN + 16) == 0;
    FreeVec(b);
    return same ? 0 : -1;
}
