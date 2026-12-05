/* bc_coproc.h - what the coprocessors (the PowerPC in bc_ppc.c, the ARM of
 * a ZZ9000 in bc_zz9k.c) share: the race of a stream seal against the 68k
 * kernels. */
#ifndef BC_COPROC_H
#define BC_COPROC_H

#include "../../crypto/bc_dispatch.h"

/* Eight audio-sized seals the 68k way and through hw: the time of each in
 * t68 and thw (the trip to the coprocessor and back is part of it), and
 * whether both gave the same bytes. Returns -1 when they differ or memory
 * is short. Leaves k->aead_hw NULL. */
int bc_coproc_trial_aead(bc_kernels *k, const bc_aead_hw *hw, uint64_t *t68, uint64_t *thw,
                         uint64_t (*now_us)(void *), void *ctx);

#endif
