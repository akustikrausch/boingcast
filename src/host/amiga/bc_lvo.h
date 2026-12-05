/* bc_lvo.h - register arguments and library calls, said the way GCC
 * (m68k-amigaos-gcc 16) and vbcc each want to hear it.
 *
 * BC_ASM(a0, struct Hook *h) declares a parameter that arrives in a
 * register: hooks, interrupt handlers, library entry points.
 *
 * BC_LVO<n>(offset, return type, name, base type, type1, reg1, ...) makes
 * name(base, arg1, ...): a jsr through the base's jump table with the
 * arguments in their registers, for libraries without proto headers in the
 * NDK (amigus.library, zz9k.library, powerpc.library, openurl.library) and
 * for calls on a base that is not a global (ahi.device as a library).
 * BC_LVO<n>NR is the same without a result. GCC gets the NDK's own
 * inline/macros.h, so the scratch registers are handled as the system
 * headers handle them; vbcc gets its inline assembler stubs. */
#ifndef BC_LVO_H
#define BC_LVO_H

#ifdef __VBCC__

#define BC_ASM(r, decl) __reg(#r) decl
#define BC_JSR(off) = "\tjsr\t-" #off "(a6)"

#define BC_LVO0(off, rt, name, bt) \
    static rt name(__reg("a6") bt b) BC_JSR(off)
#define BC_LVO1(off, rt, name, bt, t1, r1) \
    static rt name(__reg("a6") bt b, __reg(#r1) t1 v1) BC_JSR(off)
#define BC_LVO2(off, rt, name, bt, t1, r1, t2, r2) \
    static rt name(__reg("a6") bt b, __reg(#r1) t1 v1, __reg(#r2) t2 v2) BC_JSR(off)
#define BC_LVO3(off, rt, name, bt, t1, r1, t2, r2, t3, r3) \
    static rt name(__reg("a6") bt b, __reg(#r1) t1 v1, __reg(#r2) t2 v2, __reg(#r3) t3 v3) BC_JSR(off)
#define BC_LVO4(off, rt, name, bt, t1, r1, t2, r2, t3, r3, t4, r4) \
    static rt name(__reg("a6") bt b, __reg(#r1) t1 v1, __reg(#r2) t2 v2, __reg(#r3) t3 v3, \
                   __reg(#r4) t4 v4) BC_JSR(off)
#define BC_LVO5(off, rt, name, bt, t1, r1, t2, r2, t3, r3, t4, r4, t5, r5) \
    static rt name(__reg("a6") bt b, __reg(#r1) t1 v1, __reg(#r2) t2 v2, __reg(#r3) t3 v3, \
                   __reg(#r4) t4 v4, __reg(#r5) t5 v5) BC_JSR(off)
#define BC_LVO1NR(off, name, bt, t1, r1) BC_LVO1(off, void, name, bt, t1, r1)
#define BC_LVO3NR(off, name, bt, t1, r1, t2, r2, t3, r3) BC_LVO3(off, void, name, bt, t1, r1, t2, r2, t3, r3)
#define BC_LVO4NR(off, name, bt, t1, r1, t2, r2, t3, r3, t4, r4) \
    BC_LVO4(off, void, name, bt, t1, r1, t2, r2, t3, r3, t4, r4)
#define BC_LVO5NR(off, name, bt, t1, r1, t2, r2, t3, r3, t4, r4, t5, r5) \
    BC_LVO5(off, void, name, bt, t1, r1, t2, r2, t3, r3, t4, r4, t5, r5)
#define BC_LVO6NR(off, name, bt, t1, r1, t2, r2, t3, r3, t4, r4, t5, r5, t6, r6) \
    static void name(__reg("a6") bt b, __reg(#r1) t1 v1, __reg(#r2) t2 v2, __reg(#r3) t3 v3, \
                     __reg(#r4) t4 v4, __reg(#r5) t5 v5, __reg(#r6) t6 v6) BC_JSR(off)

#else /* GCC */

#include <inline/macros.h>

#define BC_ASM(r, decl) decl __asm(#r)

#define BC_LVO0(off, rt, name, bt) \
    static inline rt name(bt b) { return LP0(off, rt, name, bt, b); }
#define BC_LVO1(off, rt, name, bt, t1, r1) \
    static inline rt name(bt b, t1 v1) { return LP1(off, rt, name, t1, v1, r1, bt, b); }
#define BC_LVO2(off, rt, name, bt, t1, r1, t2, r2) \
    static inline rt name(bt b, t1 v1, t2 v2) { return LP2(off, rt, name, t1, v1, r1, t2, v2, r2, bt, b); }
#define BC_LVO3(off, rt, name, bt, t1, r1, t2, r2, t3, r3) \
    static inline rt name(bt b, t1 v1, t2 v2, t3 v3) \
    { return LP3(off, rt, name, t1, v1, r1, t2, v2, r2, t3, v3, r3, bt, b); }
#define BC_LVO4(off, rt, name, bt, t1, r1, t2, r2, t3, r3, t4, r4) \
    static inline rt name(bt b, t1 v1, t2 v2, t3 v3, t4 v4) \
    { return LP4(off, rt, name, t1, v1, r1, t2, v2, r2, t3, v3, r3, t4, v4, r4, bt, b); }
#define BC_LVO5(off, rt, name, bt, t1, r1, t2, r2, t3, r3, t4, r4, t5, r5) \
    static inline rt name(bt b, t1 v1, t2 v2, t3 v3, t4 v4, t5 v5) \
    { return LP5(off, rt, name, t1, v1, r1, t2, v2, r2, t3, v3, r3, t4, v4, r4, t5, v5, r5, bt, b); }
#define BC_LVO1NR(off, name, bt, t1, r1) \
    static inline void name(bt b, t1 v1) { LP1NR(off, name, t1, v1, r1, bt, b); }
#define BC_LVO3NR(off, name, bt, t1, r1, t2, r2, t3, r3) \
    static inline void name(bt b, t1 v1, t2 v2, t3 v3) \
    { LP3NR(off, name, t1, v1, r1, t2, v2, r2, t3, v3, r3, bt, b); }
#define BC_LVO4NR(off, name, bt, t1, r1, t2, r2, t3, r3, t4, r4) \
    static inline void name(bt b, t1 v1, t2 v2, t3 v3, t4 v4) \
    { LP4NR(off, name, t1, v1, r1, t2, v2, r2, t3, v3, r3, t4, v4, r4, bt, b); }
#define BC_LVO5NR(off, name, bt, t1, r1, t2, r2, t3, r3, t4, r4, t5, r5) \
    static inline void name(bt b, t1 v1, t2 v2, t3 v3, t4 v4, t5 v5) \
    { LP5NR(off, name, t1, v1, r1, t2, v2, r2, t3, v3, r3, t4, v4, r4, t5, v5, r5, bt, b); }
#define BC_LVO6NR(off, name, bt, t1, r1, t2, r2, t3, r3, t4, r4, t5, r5, t6, r6) \
    static inline void name(bt b, t1 v1, t2 v2, t3 v3, t4 v4, t5 v5, t6 v6) \
    { LP6NR(off, name, t1, v1, r1, t2, v2, r2, t3, v3, r3, t4, v4, r4, t5, v5, r5, t6, v6, r6, bt, b); }

#endif

#endif
