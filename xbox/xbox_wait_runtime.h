/* Included by the PCSX Lightrec plugin. No new device reads on misses.
 * One emulation thread. Never carry recognition across scheduler exits. */
#ifndef XBOX_WAIT_RUNTIME_H
#define XBOX_WAIT_RUNTIME_H
#include "xbox_wait.h"

static struct {
    unsigned phase, site, cycle, status, next, timer, ra, streak;
} xw;
static int xw_normal_clock;

static __inline void xw_reset(void)
{
    xw.phase = xw.streak = 0;
}

/* Track the actual hardware callbacks too. A command write, different
 * index, RAM substitution, changed code, pending event or extra work
 * cancels the candidate. Reuse the final read only for IRQ bits == 0. */
static unsigned xw_store_op;
static void xw_write8(unsigned op, unsigned mem, unsigned val)
{
    if (mem!=XW_INDEX || val!=1 || xp_run_mode!=2) { xw_reset(); return; }
    if (xw.phase!=4 || xw_store_op!=op) { xw_reset(); xw.site=0; }
    xw_store_op=op;
    xw.phase=5;
}
static void xw_read8(unsigned op, unsigned addr, unsigned val)
{
    unsigned site=xp_poll_site, at=site&0x7ffffu;
    unsigned now=psxRegs.cycle, next=psxRegs.next_interupt, n;
    const unsigned *p;
    if (xw.phase!=5 || (site>>29)!=XW_CD || addr!=XW_IRQ || (val&7) ||
        xp_run_mode!=2 || !xw_normal_clock || block_stepping || ram_disabled ||
        g_pgxp_mode>PGXP_GEOMETRY || use_lightrec_interpreter) {
        xw_reset(); return;
    }
    if (xw.site==site && xw.next==next && xw.status==val && now-xw.cycle==6)
        ++xw.streak;
    else xw.streak=0;
    xw.phase=4; xw.site=site; xw.cycle=now; xw.next=next; xw.status=val;
    if (xw.streak<2) return;
    xw_reset();
    if (!at || at+5>XW_RAM/4 || next<=now || next-now>=1000000u || has_interrupt()) return;
    p=(const unsigned *)psxRegs.ptrs.psxM+(at-1);
    if (p[0]!=xw_store_op || p[1]!=op || !xw_cd(p)) return;
    n=(next-now)/6;
    if (n<4) return;
    n=n>259 ? 256 : n-3;
    psxRegs.cycle+=n*6;
    XP_INC(wait_batches);
    XP_ADD(wait_cycles,n*6);
    XP_ADD(cd_loops,n);
}
static void xw_read(struct lightrec_state *state, unsigned op, unsigned addr, unsigned *value)
{
    unsigned site=xp_poll_site, kind=site>>29;
    unsigned now=psxRegs.cycle, next=psxRegs.next_interupt, n, period;
    const unsigned *gpr;
    if (!kind || addr!=XW_STATUS) {
        if (xw.phase && xw.site>>29==XW_SDK && addr==XW_TIMER &&
            op==XW_I(35,5,2,0) && now-xw.cycle==9 && next==xw.next) {
            if (xw.phase==1) { xw.timer=*value; xw.phase=2; return; }
            if (xw.phase==2 && xw.timer==*value) { xw.phase=3; return; }
        }
        xw_reset();
        return;
    }
    if (xp_run_mode!=2 || !xw_normal_clock || block_stepping || ram_disabled ||
        g_pgxp_mode>PGXP_GEOMETRY || use_lightrec_interpreter) {
        xw_reset();
        return;
    }
    gpr=lightrec_get_registers(state)->gpr;
    if (kind==XW_SDK && (!xw_ram(gpr[31],24) ||
        ((const unsigned *)psxRegs.ptrs.psxM)[((gpr[31]&0x1fffffu)>>2)+4]!=XW_I(5,2,0,-7))) {
        xw_reset();
        return;
    }
    period=kind==XW_SDK ? 41u : kind;
    if (xw.phase==(kind==XW_SDK ? 3u : 1u) && xw.site==site && now-xw.cycle==period &&
        *value==xw.status && xw.next==next && gpr[31]==xw.ra)
        ++xw.streak;
    else
        xw.streak=0;
    xw.site=site; xw.cycle=now; xw.status=*value; xw.next=next; xw.ra=gpr[31]; xw.phase=1;
    if (xw.streak<2) return;
    xw_reset();
    n=xw_count(now,next,psxRegs.gpuIdleAfter,period);
    if (!n || has_interrupt()) return;
    if (kind==XW_SDK) {
        if (!xw_vsync((const unsigned *)psxRegs.ptrs.psxM,site,gpr)) return;
        XP_ADD(vsync_loops,n);
    } else {
        unsigned at=site&0x7ffffu;
        const unsigned *p=(const unsigned *)psxRegs.ptrs.psxM+at;
        if (at+period>XW_RAM/4 || p[0]!=op || xw_spin(p,period)!=period) return;
        XP_ADD(gpu_loops,n);
    }
    psxRegs.cycle+=n*period;
    *value=psxHwRead32(addr);
    XP_INC(wait_batches);
    XP_ADD(wait_cycles,n*period);
}
#endif
