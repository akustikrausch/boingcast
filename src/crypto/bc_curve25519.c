/* bc_curve25519.c - orlp's curve code once more, on the 68k field.
 *
 * Same steps, different wheels: ge.c, keypair.c, sign.c, verify.c and
 * x25519_raw.c of third_party/ed25519 are compiled here with the field of
 * bc_fe25519.h instead of fe.c. Only the names change (bc32_ in front, so
 * that both versions can be linked and compared) and the constants, which
 * ge.c takes from bc_curve25519_data.h when BC_FE32 is set.
 *
 * Compiled like the other orlp files (vbcc -O0, see the Makefile); the time
 * goes into the kernels, not here. */
#include "bc_curve25519.h"
#include "bc_fe25519.h"
#include <string.h>                     /* for x25519_raw.c, here first: libnix's declares select() */
#define select bc32_ge_select           /* so ge.c's own select() goes by another name */

#define BC_FE32
#define FE_H                             /* keeps fe.h with its ten limbs out */
typedef uint32_t fe[8];

#define fe_0 bc_fe_0
#define fe_1 bc_fe_1
#define fe_copy bc_fe_copy
#define fe_cmov bc_fe_cmov
#define fe_cswap bc_fe_cswap
#define fe_frombytes bc_fe_frombytes
#define fe_tobytes bc_fe_tobytes
#define fe_isnegative bc_fe_isnegative
#define fe_isnonzero bc_fe_isnonzero
#define fe_neg bc_fe_neg
#define fe_sq2 bc_fe_sq2
#define fe_invert bc_fe_invert
#define fe_pow22523 bc_fe_pow22523
#define fe_mul(h, f, g) bc_fe_k.mul(h, f, g)
#define fe_sq(h, f) bc_fe_k.sq(h, f)
#define fe_mul121666(h, f) bc_fe_k.mul121666(h, f)
#define fe_add(h, f, g) bc_fe_k.add(h, f, g)
#define fe_sub(h, f, g) bc_fe_k.sub(h, f, g)

#define ge_add bc32_ge_add
#define ge_sub bc32_ge_sub
#define ge_madd bc32_ge_madd
#define ge_msub bc32_ge_msub
#define ge_double_scalarmult_vartime bc32_ge_double_scalarmult_vartime
#define ge_frombytes_negate_vartime bc32_ge_frombytes_negate_vartime
#define ge_scalarmult_base bc32_ge_scalarmult_base
#define ge_p1p1_to_p2 bc32_ge_p1p1_to_p2
#define ge_p1p1_to_p3 bc32_ge_p1p1_to_p3
#define ge_p2_0 bc32_ge_p2_0
#define ge_p2_dbl bc32_ge_p2_dbl
#define ge_p3_0 bc32_ge_p3_0
#define ge_p3_dbl bc32_ge_p3_dbl
#define ge_p3_to_cached bc32_ge_p3_to_cached
#define ge_p3_to_p2 bc32_ge_p3_to_p2
#define ge_p3_tobytes bc32_ge_p3_tobytes
#define ge_tobytes bc32_ge_tobytes

#define ed25519_create_keypair bc32_ed25519_create_keypair
#define ed25519_sign bc32_ed25519_sign
#define ed25519_verify bc32_ed25519_verify
#define x25519_scalarmult bc32_x25519_scalarmult
#define x25519_base bc32_x25519_base

#include "../../third_party/ed25519/src/ge.c"
#include "../../third_party/ed25519/src/keypair.c"
#include "../../third_party/ed25519/src/sign.c"
#include "../../third_party/ed25519/src/verify.c"
#include "../../third_party/ed25519/src/x25519_raw.c"
