// Force-included (-include) when libhelix-mp3 is built for the x86-64 host tests: its
// real/assembly.h only knows ARM, RISC-V and Xtensa. Defining _ASSEMBLY_H here makes that
// header a no-op and supplies portable C versions of its primitives (same semantics).
#pragma once
#define _ASSEMBLY_H

typedef long long Word64;

static __inline int MULSHIFT32(int x, int y)
{
    return (int)(((long long)x * (long long)y) >> 32);
}

static __inline int FASTABS(int x)
{
    int sign = x >> (sizeof(int) * 8 - 1);
    x ^= sign;
    x -= sign;
    return x;
}

static __inline int CLZ(int x)
{
    return x ? __builtin_clz((unsigned)x) : 32;
}

static __inline Word64 MADD64(Word64 sum, int a, int b)
{
    return sum + (Word64)a * (Word64)b;
}

static __inline Word64 SHL64(Word64 x, int n)
{
    return (Word64)((unsigned long long)x << n);
}

static __inline Word64 SAR64(Word64 x, int n)
{
    return x >> n;
}
