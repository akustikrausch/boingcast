/* bc_zz9k_lib.h - what the users of zz9k.library share (the ZZ9000AX
 * output in bc_mirror.c, the crypto coprocessor in bc_zz9k.c): the two
 * query calls, their result blocks and the status codes. Layouts and
 * values from the ZZ9000 SDK (MIT): include/zz9k/abi.h, host/include/zz9k/
 * host.h and amiga/fd/zz9k_lib.fd. */
#ifndef BC_ZZ9K_LIB_H
#define BC_ZZ9K_LIB_H

#include <exec/types.h>
#include <exec/libraries.h>
#include "bc_lvo.h"

#define ZX_ST_OK         0L
#define ZX_ST_BUSY       2L
#define ZX_ST_BAD        4L         /* ZZ9K_STATUS_BAD_REQUEST */
#define ZX_ST_TIMEOUT    7L

typedef struct {                    /* ZZ9KCaps */
    ULONG magic;
    UWORD major, minor;
    ULONG caps, rest[12];
} zx_caps;
typedef struct {                    /* ZZ9KServiceInfo */
    ULONG id, version, caps, flags, op_base, op_count, max_inline;
    char name[22];
} zx_service;

BC_LVO1(30, LONG, zx_QueryCaps, struct Library *, zx_caps *, a0);
BC_LVO2(36, LONG, zx_QueryService, struct Library *, ULONG, d0, zx_service *, a0);

#endif
