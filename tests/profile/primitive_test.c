/* Check the packed cell shortcut against all pairwise signed distances. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "primitive_under_test.h"

static int sign11(unsigned x)
{
    return (int)(x & 1023) - (int)(x & 1024);
}

static int edge(unsigned a, unsigned b)
{
    return abs(sign11(a)-sign11(b))>1023 ||
           abs(sign11(a>>16)-sign11(b>>16))>511;
}

static void check(unsigned a, unsigned b, unsigned c)
{
    assert(prim_too_big_3(a,b,c)==(edge(a,b)||edge(b,c)||edge(c,a)));
}

int main(void)
{
    unsigned i,j,r=0x23456789;
    for(i=0;i<2048;i++) {
        assert(sext11(i | 0xfffff800)==sign11(i));
        for(j=0;j<2048;j++) {
            check(i,j,i);
            check(i<<16,i<<16,j<<16);
        }
    }
    for(i=0;i<1000000;i++) {
        unsigned a,b;
        a=r=r*1664525u+1013904223u;
        b=r=r*1664525u+1013904223u;
        r=r*1664525u+1013904223u;
        check(a,b,r);
    }
    puts("Signed X/Y extents and one million packed triangles passed");
    return 0;
}
