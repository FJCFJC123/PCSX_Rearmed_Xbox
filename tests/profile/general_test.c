/* Synthetic loops, including code relocated to multiple guest RAM aliases. */
#include <assert.h>
#include <string.h>
#define PSX_PROFILE
#define XP_BOOT
#define XP_JIT_TRACE
#define XP_COMBINED
#define XP_GENERAL
#define XP_HOST_TEST
#define XP_BUILD general
#include "../../xbox/xbox_profile.c"
#include "xbox_wait.h"

unsigned xp_poll_site;
static unsigned ram[XW_RAM/4];
static struct lightrec_registers { unsigned gpr[34]; } regs;
static struct {
    unsigned cycle, next_interupt, gpuIdleAfter;
    struct { unsigned *psxM; } ptrs;
} psxRegs;
enum {PGXP_GEOMETRY=1};
static int block_stepping, ram_disabled, g_pgxp_mode, use_lightrec_interpreter;
static int irq, rereads;
static int has_interrupt(void) { return irq; }
static struct lightrec_registers *lightrec_get_registers(struct lightrec_state *s) { (void)s; return &regs; }
static unsigned psxHwRead32(unsigned addr) { assert(addr==XW_STATUS); ++rereads; return 123; }
#include "xbox_wait_runtime.h"

static void gpu_read(unsigned site, unsigned cycle)
{
    unsigned value=123;
    xp_poll_site=site;
    psxRegs.cycle=cycle;
    xw_read(NULL,xw_op(site),XW_STATUS,&value);
}
static void triplet(unsigned site)
{
    xw_reset();
    gpu_read(site,100); gpu_read(site,106); gpu_read(site,112);
}

/* Lightrec groups both timer reads at the same cycle in this sequence. */
static void timer_pair(unsigned second)
{
    unsigned first=81;
    xp_poll_site=0;
    psxRegs.cycle+=9;
    xw_read(NULL,XW_I(35,5,2,0),XW_TIMER,&first);
    xw_read(NULL,XW_I(35,5,2,0),XW_TIMER,&second);
}

static void query(unsigned alias)
{
    unsigned *c=ram+0x400, *p=ram+0x800, *e=ram+0xc00;
    unsigned *r=regs.gpr, site;
    r[31]=alias+0x1008; r[29]=alias+0x6000; r[28]=alias+0x4000;
    r[4]=~0u; r[5]=XW_TIMER; r[2]=XW_STATUS;
    ram[0x6020/4]=r[31]; ram[0x4000/4]=XW_STATUS; ram[0x4004/4]=XW_TIMER;
    c[0]=(3u<<26)|0x800; c[1]=XW_I(9,0,4,-1); c[2]=XW_I(35,28,3,16);
    c[4]=XW_R(2,3,2,0x23); c[5]=XW_I(11,2,2,4); c[6]=XW_I(5,2,0,-7);
    p[0]=XW_I(15,0,2,0); p[1]=XW_I(35,2,2,0x4000);
    p[2]=XW_I(15,0,5,0); p[3]=XW_I(35,5,5,0x4004);
    p[4]=XW_I(9,29,29,-40); p[5]=XW_I(43,29,31,32); p[6]=XW_I(43,29,17,28);
    p[7]=XW_I(43,29,16,24); p[8]=XW_I(35,2,16,0); p[9]=XW_I(35,5,2,0);
    p[11]=XW_I(43,29,2,16); p[12]=XW_I(35,29,3,16); p[13]=p[9];
    p[15]=XW_I(5,3,2,-7); p[17]=XW_I(35,29,2,16); p[18]=XW_I(15,0,3,0);
    p[19]=XW_I(35,3,3,0x4008); p[21]=XW_R(2,3,2,0x23); p[22]=XW_I(1,4,1,5);
    p[23]=XW_I(12,2,17,65535); p[24]=p[0]; p[25]=XW_I(35,2,2,0x400c);
    p[26]=(2u<<26)|0xc00; e[0]=XW_I(35,29,31,32); e[1]=XW_I(35,29,17,28);
    e[2]=XW_I(35,29,16,24); e[3]=XW_R(31,0,0,8); e[4]=XW_I(9,29,29,40);
    site=xw_site(alias+0x2020,p+8,8,p[8]);
    assert(xw_vsync(ram,site,r));
    {
        int before=rereads;
        xw_reset();
        gpu_read(site,100); timer_pair(82);
        gpu_read(site,141); timer_pair(81);
        gpu_read(site,182);
        assert(rereads==before);
        timer_pair(81); gpu_read(site,223);
        assert(rereads==before+1 && psxRegs.cycle==223+40*41);
        gpu_read(site,100); timer_pair(81);
        gpu_read(site,141); timer_pair(81);
        c[7]=XW_I(9,3,3,1);
        gpu_read(site,182); c[7]=0;
        assert(rereads==before+1);
    }
    c[4]=XW_I(9,3,3,3); c[5]=XW_R(2,3,2,0x2a);
    assert(xw_vsync(ram,site,r));
    c[7]=XW_I(43,28,2,16); assert(!xw_vsync(ram,site,r)); c[7]=0;
    ram[0x400c/4]=4; assert(!xw_vsync(ram,site,r)); ram[0x400c/4]=0;
    r[28]=0x1f801000; assert(!xw_vsync(ram,site,r)); r[28]=alias+0x4000;
    r[4]=0; assert(!xw_vsync(ram,site,r)); r[4]=~0u;
    p[19]=XW_I(35,3,3,0x6010); assert(!xw_vsync(ram,site,r));
    p[19]=XW_I(35,3,3,0x4008); e[4]=0; assert(!xw_vsync(ram,site,r));
}

int main(void)
{
    unsigned *p=ram+100, s;
    psxRegs.ptrs.psxM=ram; psxRegs.next_interupt=2000;
    p[0]=XW_I(35,5,7,0); p[2]=XW_R(3,7,8,0x26); p[3]=XW_R(8,4,9,0x24);
    p[4]=XW_I(4,9,0,-5);
    s=xw_site(400,p,6,p[0]);
    assert(s>>29==6 && xw_op(s)==p[0] && !xw_spin(p,5));
    assert(!xw_site(400,p,6,p[0]+1));
    assert(!xw_site(0x1f801814,p,6,p[0]));
    p[3]=XW_R(8,9,9,0x24); assert(!xw_spin(p,6)); p[3]=XW_R(8,4,9,0x24);
    p[5]=XW_I(43,5,7,0); assert(!xw_spin(p,6)); p[5]=0;
    assert(!xw_count(30,29,0,6) && !xw_count(0xfffffff0u,50,0,6));
    assert(!xw_count(2040,2300,0,6) && !xw_count(100,500,110,6));
    assert(xw_count(100,500,220,6)==17 && xw_count(100,100000,0,41)==256);
    xw_normal_clock=1;
    xp_run_mode=0; triplet(s); xp_run_mode=1; triplet(s); xp_run_mode=2;
    irq=1; triplet(s); irq=0; block_stepping=1; triplet(s); block_stepping=0;
    g_pgxp_mode=2; triplet(s); g_pgxp_mode=1; ram_disabled=1; triplet(s); ram_disabled=0;
    xw_normal_clock=0; triplet(s); xw_normal_clock=1;
    xw_reset(); gpu_read(s,100); gpu_read(s,106);
    psxRegs.next_interupt=1800; gpu_read(s,112); psxRegs.next_interupt=2000;
    xw_reset(); gpu_read(s,100); gpu_read(s,106);
    p[5]=XW_I(9,3,3,1); gpu_read(s,112); p[5]=0;
    assert(!rereads);
    xp_cpu_percent=150;
    xp_init("GENERIC",0,0,0,0,1,1,2,0,128);
    assert(strstr(metadata,",general150,GENERIC,") && !xp_vblank_count());
    xp_cpu_percent=100;
    xp_init("GENERIC",0,0,0,0,1,1,2,0,128);
    assert(strstr(metadata,",general,GENERIC,") && !xp_vblank_count());
    destination="general.csv"; xp_boundary();
    assert(xp_vblank_count()==1);
    triplet(s);
    assert(rereads==1 && psxRegs.cycle==112+256*6);
    assert(xp_events.wait_cycles==1536 && xp_events.wait_batches==1);
    xp_events.fast_reads=3;
    for (unsigned j=0;j<3;++j) {
        ++xp_events.hw_reads;
        xp_sample_read(400,0,p[0],XW_STATUS,32,123,100+6*j,2000);
    }
    sim_us+=500; xp_boundary(); xp_finish();
    assert(xp_vblank_count()==2);
    p[2]=XW_R(7,4,2,0x24); p[3]=XW_I(4,2,0,-4); p[4]=0;
    assert(xw_spin(p,5)==5);
    query(0); query(0x80000000u); query(0xa0000000u);
    /* A six-instruction CD index and IRQ poll. Keep real stores,
     * refuse a status change, and reject stores to any other port. */
    {
        unsigned *c=ram+300, site, n;
        c[0]=XW_I(40,4,6,0); c[1]=XW_I(36,5,2,0);
        c[2]=0; c[3]=XW_I(12,2,3,7); c[4]=XW_I(4,3,0,-5); c[5]=0;
        assert(xw_cd(c));
        site=(XW_CD<<29)|((c[1]&0x03ff0000u)<<3)|301;
        assert(xw_op(site)==c[1]);
        for (n=0;n<8;n++) {
            unsigned k;
            xw_reset();
            for (k=0;k<3;k++) {
                unsigned final_read=k==2;
                psxRegs.cycle=100+k*6;
                xp_poll_site=site;
                xw_write8(c[0],XW_INDEX+(n==1 && final_read),n==2 && final_read ? 0:1);
                if (final_read && n==3) c[5]=XW_I(9,5,5,1);
                if (final_read && n==4) psxRegs.next_interupt=121;
                if (final_read && n==5) irq=1;
                if (final_read && n==6) xp_run_mode=1;
                xw_read8(c[1],XW_IRQ,n==7 && final_read ? 225:224);
                c[5]=0; psxRegs.next_interupt=2000; irq=0; xp_run_mode=2;
            }
            assert(psxRegs.cycle==(n ? 112u:112u+256*6));
        }
        c[0]=XW_I(40,2,6,0); assert(!xw_cd(c));
    }
    puts("General wait checks passed.");
    return 0;
}
