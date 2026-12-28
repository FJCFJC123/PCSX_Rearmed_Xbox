/* Single-threaded Lightrec only. Decode the code the JIT is compiling,
 * never infer a load site from the current dispatch PC or the game ID. */
#ifndef XBOX_WAIT_H
#define XBOX_WAIT_H

#define XW_STATUS 0x1f801814u
#define XW_TIMER  0x1f801110u
#define XW_RAM    0x200000u
#define XW_CD     1u
#define XW_INDEX  0x1f801800u
#define XW_IRQ    0x1f801803u
#define XW_SDK    7u
#define XW_RS(i) (((i)>>21)&31u)
#define XW_RT(i) (((i)>>16)&31u)
#define XW_RD(i) (((i)>>11)&31u)
#define XW_LW 0x8c000000u
#define XW_I(op,rs,rt,imm) (((unsigned)(op)<<26)|((rs)<<21)|((rt)<<16)|((imm)&65535u))
#define XW_R(rs,rt,rd,fn) (((rs)<<21)|((rt)<<16)|((rd)<<11)|(fn))

/* lw; nop; [xor with invariant]; and with invariant; beqz back; nop.
 * No stores, counter increments, delay-slot work or loop-carried operands.
 * Only the temporary results may be overwritten. */
static __inline unsigned xw_spin(const unsigned *p, unsigned len)
{
    unsigned base, load, tmp, mask, dst, test, ref=0, i=2;
    if (len<5 || (p[0]&0xfc00ffffu)!=XW_LW || p[1]) return 0;
    base=XW_RS(p[0]); tmp=load=XW_RT(p[0]);
    if (!base || !load || base==load) return 0;
    if ((p[i]&0xfc0007ffu)==0x26) {
        ref=XW_RS(p[i]); tmp=XW_RD(p[i]);
        if (len<6 || XW_RT(p[i])!=load || !tmp || tmp==base ||
            !ref || ref==tmp || ref==load) return 0;
        ++i;
    }
    mask=XW_RT(p[i]); dst=XW_RD(p[i]);
    if (!mask || mask==load || mask==tmp || mask==dst || !dst || dst==base ||
        (ref && dst==ref) || p[i]!=XW_R(tmp,mask,dst,0x24)) return 0;
    test=i+1;
    if (p[test]!=XW_I(4,dst,0,0u-test-1) || p[test+1]) return 0;
    return test+2;
}

/* The special wrapper can reconstruct the original LW (offset zero)
 * exactly from bits 19..28. Bits 0..18 identify the RAM word, and 29..31
 * select a possible loop. Use ordinary I/O for ambiguous optimized slots. */
static __inline unsigned xw_site(unsigned pc, const unsigned *p, unsigned len, unsigned op)
{
    unsigned kind;
    if (!len || (pc&3) || (pc&0x1fffffffu)>=XW_RAM || p[0]!=op ||
        (op&0xfc00ffffu)!=XW_LW) return 0;
    kind=xw_spin(p,len);
    if (!kind && op==XW_I(35,2,16,0)) kind=XW_SDK;
    if (!kind) return 0;
    return (kind<<29)|((op&0x03ff0000u)<<3)|((pc&0x1fffffu)>>2);
}
/* Only the index-select store is repeatable. IRQ status is stable
 * until an event. Do not generalize this to command, response or FIFO
 * accesses. All input registers must survive the six-op loop. */
static __inline int xw_cd(const unsigned *p)
{
    unsigned addr=XW_RS(p[0]), bank=XW_RT(p[0]), base=XW_RS(p[1]);
    unsigned load=XW_RT(p[1]), test=XW_RT(p[3]);
    if (!addr || !base || !bank || !load || !test || base==addr ||
        load==addr || load==bank || load==base ||
        test==addr || test==bank || test==base) return 0;
    return p[0]==XW_I(40,addr,bank,0) && p[1]==XW_I(36,base,load,0) &&
        !p[2] && p[3]==XW_I(12,load,test,7) && p[4]==XW_I(4,test,0,-5) && !p[5];
}
static __inline unsigned xw_op(unsigned site)
{
    return ((site>>29)==XW_CD ? XW_I(36,0,0,0) : XW_LW) | ((site>>3)&0x03ff0000u);
}

static __inline int xw_ram(unsigned addr, unsigned size)
{
    return !(addr&3) && (addr>>29==0 || addr>>29==4 || addr>>29==5)
        && (addr&0x1fffffffu)<=XW_RAM-size;
}
static __inline unsigned xw_addr(unsigned hi, unsigned lo)
{
    return (hi<<16)+(short)lo;
}
static __inline int xw_data(unsigned addr, unsigned sp)
{
    return xw_ram(addr,4) && ((addr&0x1fffffu)-sp+128u)>=256u;
}

/* Recognize a VSync(-1) query whose return path ignores GPU line parity
 * and elapsed timer values. Validate the live callee, epilogue, caller,
 * timer pointers and counter comparison. The caller must branch straight
 * back to the call. In particular, SDK timeout loops that increment RAM
 * between calls cannot pass. Addresses and thresholds are game data. */
static __inline int xw_vsync(const unsigned *ram, unsigned site, const unsigned *r)
{
    const unsigned *p, *c, *e;
    unsigned ra=r[31], entry, end, sp=r[29]&0x1fffffu, ref, vb, gpu, timer, last;
    unsigned v, baseline, limit;
    if (r[4]!=~0u || r[5]!=XW_TIMER || r[2]!=XW_STATUS ||
        ra<8 || !xw_ram(ra-8,32) || !xw_ram(r[29],64) || sp<128 ||
        sp>XW_RAM-128) return 0;
    if ((ra&0x1fffffu)<8 || ram[(sp+32)/4]!=ra) return 0;
    c=ram+((ra&0x1fffffu)-8)/4;
    if ((c[0]>>26)!=3 || c[1]!=XW_I(9,0,4,-1) ||
        (c[2]>>16)!=(XW_I(35,28,3,0)>>16) || c[3] ||
        c[6]!=XW_I(5,2,0,-7) || c[7]) return 0;
    entry=((ra-4)&0xf0000000u)|((c[0]&0x03ffffffu)<<2);
    if (!xw_ram(entry,112) || ((entry&0x1fffffu)+32)!=((site&0x7ffffu)<<2)) return 0;
    p=ram+((entry&0x1fffffu)>>2);
    /* Two global pointers, then a private stack frame saving ra,s1,s0. */
    if ((p[0]>>16)!=(XW_I(15,0,2,0)>>16) || (p[1]>>16)!=(XW_I(35,2,2,0)>>16) ||
        (p[2]>>16)!=(XW_I(15,0,5,0)>>16) || (p[3]>>16)!=(XW_I(35,5,5,0)>>16) ||
        p[4]!=XW_I(9,29,29,-40) || p[5]!=XW_I(43,29,31,32) ||
        p[6]!=XW_I(43,29,17,28) || p[7]!=XW_I(43,29,16,24)) return 0;
    /* Exactly two agreeing timer reads. The negative argument takes the
     * counter-return path, bypassing any work for nonnegative arguments. */
    if (p[8]!=XW_I(35,2,16,0) || p[9]!=XW_I(35,5,2,0) || p[10] ||
        p[11]!=XW_I(43,29,2,16) || p[12]!=XW_I(35,29,3,16) ||
        p[13]!=p[9] || p[14] || p[15]!=XW_I(5,3,2,-7) || p[16] ||
        p[17]!=XW_I(35,29,2,16) || (p[18]>>16)!=(XW_I(15,0,3,0)>>16) ||
        (p[19]>>16)!=(XW_I(35,3,3,0)>>16) || p[20] ||
        p[21]!=XW_R(2,3,2,0x23) || (p[22]>>16)!=(XW_I(1,4,1,0)>>16) ||
        p[23]!=XW_I(12,2,17,65535) || (p[24]>>16)!=(XW_I(15,0,2,0)>>16) ||
        (p[25]>>16)!=(XW_I(35,2,2,0)>>16) || (p[26]>>26)!=2 || p[27]) return 0;
    end=((entry+108)&0xf0000000u)|((p[26]&0x03ffffffu)<<2);
    if (!xw_ram(end,20)) return 0;
    if (!xw_data(entry,sp) || !xw_data(entry+108,sp) || !xw_data(end,sp) ||
        !xw_data(end+16,sp) || !xw_data(ra-8,sp) || !xw_data(ra+20,sp)) return 0;
    e=ram+((end&0x1fffffu)>>2);
    if (e[0]!=XW_I(35,29,31,32) || e[1]!=XW_I(35,29,17,28) ||
        e[2]!=XW_I(35,29,16,24) || e[3]!=XW_R(31,0,0,8) ||
        e[4]!=XW_I(9,29,29,40)) return 0;
    gpu=xw_addr(p[0],p[1]); timer=xw_addr(p[2],p[3]);
    last=xw_addr(p[18],p[19]); vb=xw_addr(p[24],p[25]); ref=r[28]+(short)c[2];
    if (!xw_data(gpu,sp) || !xw_data(timer,sp) || !xw_data(last,sp) ||
        !xw_data(vb,sp) || !xw_data(ref,sp) ||
        ram[(gpu&0x1fffffu)>>2]!=XW_STATUS || ram[(timer&0x1fffffu)>>2]!=XW_TIMER) return 0;
    v=ram[(vb&0x1fffffu)>>2]; baseline=ram[(ref&0x1fffffu)>>2];
    if (c[4]==XW_R(2,3,2,0x23) && (c[5]>>16)==(XW_I(11,2,2,0)>>16)) {
        limit=(unsigned)(short)c[5];
        return limit>0 && limit<32768 && v-baseline<limit;
    }
    if ((c[4]>>16)==(XW_I(9,3,3,0)>>16) && c[5]==XW_R(2,3,2,0x2a)) {
        limit=(unsigned)(short)c[4];
        return limit>0 && limit<32768 && (int)v<(int)(baseline+limit);
    }
    return 0;
}

/* Leave three whole iterations before the first relevant boundary. The
 * line flag may change at a 2048-cycle boundary. Busy clears after idle.
 * Refuse wrapped, expired and implausible scheduler distances. */
static __inline unsigned xw_count(unsigned cycle, unsigned next, unsigned idle, unsigned period)
{
    unsigned n, room=next-cycle;
    if (!period || next<=cycle || room>=1000000u) return 0;
    if (period!=41) {
        unsigned edge=2048u-(cycle&2047u);
        if (room>edge) room=edge;
        if (idle-cycle<room) room=idle-cycle;
    }
    n=room/period;
    if (n<4) return 0;
    return n>259 ? 256 : n-3;
}
#endif
