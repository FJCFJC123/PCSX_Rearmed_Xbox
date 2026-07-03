#ifndef XBOX_LIGHTNING_COMPAT_H
#define XBOX_LIGHTNING_COMPAT_H
/*
 * Force-included (cl /FI) ahead of GNU Lightning's sources when building the
 * Original Xbox (Pentium III, x86-32) target with MSVC / Team Resurgent RXDK.
 *
 * Responsibilities:
 *   1. Select Lightning's x86-32 backend (MSVC doesn't define __i386__).
 *   2. Provide MSVC-safe replacements for the GCC bit builtins, using a
 *      SOFTWARE popcount because the Pentium III has no POPCNT instruction.
 */

/* 1. Arch selection ------------------------------------------------------- */
#if defined(_M_IX86) && !defined(__i386__)
#  define __i386__ 1
#endif

/* GCC __attribute__((...)) -> nothing on MSVC (packed/pure/const/visibility). */
#ifndef __attribute__
#  define __attribute__(x)
#endif

/* GCC's restrict spelling -> MSVC's (dfsound spu.c interpolation params). */
#ifndef __restrict__
#  define __restrict__ __restrict
#endif

/* C11 alignas: the RXDK C compiler doesn't accept the keyword (cdrom.c uses it
 * for a cache-aligned sector buffer). Map to MSVC __declspec(align). C only --
 * in C++ alignas is a real keyword, leave it alone. */
#if !defined(__cplusplus)
#  ifndef alignas
#    define alignas(x) __declspec(align(x))
#  endif
#endif

/* GCC endianness macros (Original Xbox / x86 is little-endian). */
#ifndef __ORDER_LITTLE_ENDIAN__
#  define __ORDER_LITTLE_ENDIAN__ 1234
#endif
#ifndef __ORDER_BIG_ENDIAN__
#  define __ORDER_BIG_ENDIAN__    4321
#endif
#ifndef __BYTE_ORDER__
#  define __BYTE_ORDER__          __ORDER_LITTLE_ENDIAN__
#endif

/* 2. GCC bit builtins ----------------------------------------------------- */
#include <intrin.h>

static __inline int xbox_clz32(unsigned int x)
{
    unsigned long i;
    if (_BitScanReverse(&i, x)) return 31 - (int)i;
    return 32;
}
static __inline int xbox_ctz32(unsigned int x)
{
    unsigned long i;
    if (_BitScanForward(&i, x)) return (int)i;
    return 32;
}
static __inline int xbox_pop32(unsigned int x)
{
    /* SWAR popcount -- no POPCNT instruction on the PIII. */
    x = x - ((x >> 1) & 0x55555555u);
    x = (x & 0x33333333u) + ((x >> 2) & 0x33333333u);
    x = (x + (x >> 4)) & 0x0f0f0f0fu;
    return (int)((x * 0x01010101u) >> 24);
}
static __inline int xbox_clz64(unsigned __int64 x)
{
    unsigned int hi = (unsigned int)(x >> 32);
    return hi ? xbox_clz32(hi) : 32 + xbox_clz32((unsigned int)x);
}
static __inline int xbox_ctz64(unsigned __int64 x)
{
    unsigned int lo = (unsigned int)x;
    return lo ? xbox_ctz32(lo) : 32 + xbox_ctz32((unsigned int)(x >> 32));
}
static __inline int xbox_pop64(unsigned __int64 x)
{
    return xbox_pop32((unsigned int)x) + xbox_pop32((unsigned int)(x >> 32));
}
static __inline int xbox_ffs32(unsigned int x)
{
    unsigned long i;
    if (_BitScanForward(&i, x)) return (int)i + 1;   /* 1-indexed, 0 if none */
    return 0;
}
static __inline int xbox_ffs64(unsigned __int64 x)
{
    unsigned int lo = (unsigned int)x;
    if (lo) return xbox_ffs32(lo);
    { unsigned int hi = (unsigned int)(x >> 32); return hi ? xbox_ffs32(hi) + 32 : 0; }
}

#define __builtin_clz(x)        xbox_clz32((unsigned int)(x))
#define __builtin_clzl(x)       xbox_clz32((unsigned int)(x))
#define __builtin_clzll(x)      xbox_clz64((unsigned __int64)(x))
#define __builtin_ctz(x)        xbox_ctz32((unsigned int)(x))
#define __builtin_ctzl(x)       xbox_ctz32((unsigned int)(x))
#define __builtin_ctzll(x)      xbox_ctz64((unsigned __int64)(x))
#define __builtin_popcount(x)   xbox_pop32((unsigned int)(x))
#define __builtin_popcountl(x)  xbox_pop32((unsigned int)(x))
#define __builtin_popcountll(x) xbox_pop64((unsigned __int64)(x))
#define __builtin_ffs(x)        xbox_ffs32((unsigned int)(x))
#define __builtin_ffsl(x)       xbox_ffs32((unsigned int)(x))
#define __builtin_ffsll(x)      xbox_ffs64((unsigned __int64)(x))

/* GCC overflow builtins -> MSVC. The upstream GTE (gte.c mac123add/mac123sub_s12)
 * calls __builtin_(add|sub)_overflow directly on s64; MSVC has no such builtin,
 * so detect signed 64-bit overflow by sign comparison. */
static __inline int xbox_add_overflow_s64(long long a, long long b, long long *r)
{
    long long s = (long long)((unsigned long long)a + (unsigned long long)b);
    *r = s;
    return (int)(((a ^ s) & (b ^ s)) < 0);
}
static __inline int xbox_sub_overflow_s64(long long a, long long b, long long *r)
{
    long long s = (long long)((unsigned long long)a - (unsigned long long)b);
    *r = s;
    return (int)(((a ^ b) & (a ^ s)) < 0);
}
#define __builtin_add_overflow(a, b, r) xbox_add_overflow_s64((long long)(a), (long long)(b), (r))
#define __builtin_sub_overflow(a, b, r) xbox_sub_overflow_s64((long long)(a), (long long)(b), (r))

#endif /* XBOX_LIGHTNING_COMPAT_H */
