/* Deterministic V27 reference digest over every CP2 word, including flags.
 * Focus on the fast/wide transition, saturation, direct CPU writes, and
 * both aspect modes. See run.ps1 for the Win32 toolchain arguments. */
#include <stdio.h>
#include <string.h>
#include "r3000a.h"
#include "gte.h"

psxRegisters psxRegs;
static unsigned rng = 17;
static unsigned next_word(void)
{
    rng = 1664525u * rng + 1013904223u;
    return rng;
}

static unsigned digest(unsigned h, psxCP2Regs *r)
{
    unsigned i;
    for (i=0;i<32;i++) {
        h = (h ^ r->CP2D.r[i]) * 16777619u;
        h = (h ^ r->CP2C.r[i]) * 16777619u;
    }
    return h;
}

/* Compare every reused rotation with the three original multiply/add
 * steps, including rounding to binary32 after each step. Force the
 * operand and result rounding even when the host uses x87. */
static int rotation_ok(const psxCP2Regs *r, unsigned v, const struct gte_rotation *dot)
{
    unsigned j;
    int vx=r->CP2D.p[2*v].sw.l, vy=r->CP2D.p[2*v].sw.h, vz=r->CP2D.p[2*v+1].sw.l;
    if (!dot->exact) return 1;
    for (j=0;j<3;j++) {
        int a=r->CP2C.p[3*j/2].sw.l, b=r->CP2C.p[3*j/2].sw.h;
        int c=r->CP2C.p[3*j/2+1].sw.l;
        volatile float x,y,z,sum;
        if (j==1) {
            a=r->CP2C.p[1].sw.h;
            b=r->CP2C.p[2].sw.l;
            c=r->CP2C.p[2].sw.h;
        }
        x=(float)(a*vx);
        y=(float)(b*vy);
        z=(float)(c*vz);
        sum=x+y;
        sum=sum+z;
        if ((double)sum!=(double)(j==0 ? dot->x : j==1 ? dot->y : dot->z)) return 0;
    }
    return 1;
}

static int rotation_limits(void)
{
    static const short input[]={512,-512,513,2048,-2048,2049,32767,-32768};
    static const short matrix[]={-32768,-8193,-8192,8191,8192,32767};
    unsigned i,j,k;
    for (i=0;i<8;i++) for (j=0;j<6;j++) for (k=0;k<9;k++) {
        psxCP2Regs r={0};
        struct gte_rotation dot;
        int small=i<2 || ((i<=4 || i==7) && (j==2 || j==3));
        r.CP2D.p[0].sw.l=input[i];
        if (k&1) r.CP2C.p[k/2].sw.h=matrix[j];
        else r.CP2C.p[k/2].sw.l=matrix[j];
        gteRTPS_with_rotation(&r,&dot);
        if (dot.exact!=small || !rotation_ok(&r,0,&dot)) return 0;
    }
    return 1;
}

/* Exercise both sides of each scaled bound with mixed signs, large
 * products and cancellation. The ordinary path is an integer oracle. */
static int scaled_limits(void)
{
    static const short input[][3]={
        {2047,-1,0}, {2047,-1,1}, {4094,2,0}, {4094,2,2},
        {8188,-4,0}, {8188,-4,4}, {8192,-8184,8}, {8192,-8184,16},
        {-32768,0,0}, {-32752,16,0}, {-32752,16,16},
        {-32768,-32736,32}, {-32768,-32736,64}, {-32768,-32768,-32768}
    };
    static const int eligible[]={1,0,1,0,1,0,1,0,1,1,0,1,0,1};
    unsigned i,j,k;
    for (i=0;i<sizeof(input)/sizeof(input[0]);i++) for (j=0;j<3;j++) {
        psxCP2Regs r={0}, plain;
        struct gte_rotation dot;
        r.CP2D.p[0].sw.l=input[i][0];
        r.CP2D.p[0].sw.h=input[i][1];
        r.CP2D.p[1].sw.l=input[i][2];
        for (k=0;k<4;k++) r.CP2C.r[k]=0x1fffe000u;
        r.CP2C.p[4].sw.l=j==1 ? 8192 : -8192;
        r.CP2C.r[5]=j==2 ? 0x40000000u : 17;
        r.CP2C.r[26]=256;
        plain=r;
        gteRTPS(&plain);
        gteRTPS_with_rotation(&r,&dot);
        if (dot.exact!=(j==0 && eligible[i]) || !rotation_ok(&r,0,&dot) ||
            memcmp(&plain,&r,sizeof(r))) return 0;
    }
    return 1;
}

int main(void)
{
    static const unsigned edge[] = {0,1,0xffffffffu,0x3fffffffu,0x40000000u,
        0xc0000000u,0xbfffffffu,0x7fffffffu,0x80000000u};
    static const short xyz[] = {-32768,-16385,-16384,-16383,-1,0,1,16382,16383,16384,32767};
    unsigned i,j,wide,h=2166136261u;
    if (!rotation_limits() || !scaled_limits()) return 1;
    for (wide=0;wide<2;wide++) {
        gteSetWidescreen(wide);
        for (i=0;i<65536;i++) {
            psxCP2Regs seed,v;
            for (j=0;j<32;j++) {
                seed.CP2D.r[j]=next_word();
                seed.CP2C.r[j]=next_word();
            }
            if (i%4!=0) {
                for (j=0;j<6;j++)
                    seed.CP2D.r[j] = (seed.CP2D.r[j] & 0x7fff7fffu) ^ 0x40004000u;
                for (j=5;j<8;j++)
                    seed.CP2C.r[j] = (int)seed.CP2C.r[j] >> 14;
                if (i%4==1) {
                    seed.CP2D.p[0].sw.l = xyz[i%11];
                    seed.CP2D.p[4].sw.h = xyz[(i/11)%11];
                    seed.CP2C.r[5+i%3] = edge[(i/121)%9];
                }
                if (i%4==2) {
                    for (j=0;j<6;j++) {
                        seed.CP2D.p[j].sw.l >>= 5;
                        seed.CP2D.p[j].sw.h >>= 5;
                        seed.CP2C.r[j] &= 0x0fff0fffu;
                    }
                    seed.CP2C.r[6]=256;
                    seed.CP2C.r[7]=2048;
                    seed.CP2C.r[26]=256;
                }
            }
            if (i%16==0) {
                seed.CP2D.r[12]=0x80008000u;
                seed.CP2D.r[13]=0x80007fffu;
                seed.CP2D.r[14]=0x7fff8000u;
            }
            {
                struct gte_rotation t[3],one;
                psxCP2Regs check=seed;
                gteRTPS_with_rotation(&check,&one);
                if (!rotation_ok(&seed,0,&one)) return 1;
                v=seed; gteRTPS(&v); h=digest(h,&v);
                if (memcmp(&v,&check,sizeof(v))) return 1;
                check=seed;
                gteRTPT_with_rotation(&check,t);
                for (j=0;j<3;j++) if (!rotation_ok(&seed,j,&t[j])) return 1;
                v=seed; gteRTPT(&v); h=digest(h,&v);
                if (memcmp(&v,&check,sizeof(v))) return 1;
            }
            v=seed; gteNCLIP(&v); h=digest(h,&v);
        }
    }
    printf("GTE 393216 operations, full CP2 register digest %08x\n",h);
    if (h != 0x5e4dc7b1u) return 1;

    /* Independently seeded against the unmodified implementation.
     * Exercise both sides of the depth fast path and all SF/LM
     * combinations, including far colors crossing the signed limits. */
    rng=93;
    h=2166136261u;
    for (i=0;i<65536;i++) {
        static const short scale[] = {-32768,-8193,-8192,-8191,-1,0,1,
            1024,1365,8191,8192,8193,32767};
        psxCP2Regs seed,v;
        for (j=0;j<32;j++) {
            seed.CP2D.r[j]=next_word();
            seed.CP2C.r[j]=next_word();
        }
        if (i&1) {
            seed.CP2C.p[29].sw.l=scale[(i/2)%13];
            seed.CP2C.p[30].sw.l=scale[(i/2)%13];
            if (i&2) for (j=16;j<=19;j++) seed.CP2D.p[j].w.l=65535;
        }
        v=seed; gteAVSZ3(&v); h=digest(h,&v);
        v=seed; gteAVSZ4(&v); h=digest(h,&v);
        for (j=0;j<3;j++) {
            int ir=seed.CP2D.p[9+j].sw.l;
            if (i%4==1) seed.CP2C.r[21+j]=ir+xyz[(i/4+j)%11];
            if (i%4==2) seed.CP2C.r[21+j]=ir+scale[(i/4+j)%13];
            if (i%4==3) seed.CP2C.r[21+j]=edge[(i/4+j)%9];
        }
        for (j=0;j<4;j++) {
            psxRegs.code=0x4a000011u | ((j&1)<<19) | ((j&2)<<9);
            v=seed; gteINTPL(&v); h=digest(h,&v);
        }
    }
    printf("Depth and color 393216 operations, full CP2 register digest %08x\n",h);
    return h!=0x207f348cu;
}
