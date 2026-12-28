/* Exercise the recognizer, including rejection cases and the real CSV writer. */
#include <assert.h>
#define PSX_PROFILE
#define XP_DRIVER2_WAIT
#define XP_HOST_TEST
#define XP_BUILD d2_test
#define XP_BOOT
#include "../../xbox/xbox_profile.c"

static unsigned regs[32];
static unsigned sample(unsigned t, unsigned room, int blocked)
{
    return d2_wait_step(&xp_d2_wait, 0x1f801814, 0x8c500000, 42, t, t+room, regs, blocked);
}
static void timer(unsigned t, unsigned value)
{
    assert(!d2_wait_step(&xp_d2_wait, 0x1f801110, 0x8ca20000, value, t, t+1000, NULL, 0));
}
static void train(unsigned t)
{
    unsigned i;
    d2_wait_init(&xp_d2_wait, "SLUS01161", 0);
    for (i=0; i<2; ++i, t+=41) {
        assert(!sample(t, 1000, 0));
        timer(t+9, i);
        timer(t+9, i);
    }
}
int main(void)
{
    unsigned i;
    regs[2]=0x1f801814; regs[4]=0xffffffffu; regs[5]=0x1f801110; regs[31]=0x5c118;
    d2_wait_init(&xp_d2_wait, NULL, 0); assert(!xp_d2_wait.enabled);
    d2_wait_init(&xp_d2_wait, "SLUS01161X", 0); assert(!xp_d2_wait.enabled);
    d2_wait_init(&xp_d2_wait, "SLUS01162", 0); assert(!xp_d2_wait.enabled);
    d2_wait_init(&xp_d2_wait, "SLUS0116", 0); assert(!xp_d2_wait.enabled);
    for (i=0; i<4; ++i) {
        xp_init("SLUS01161", i==0, i==1, i==2, i==3, 1, 1, 2, 0, 128);
        assert(!xp_d2_wait.enabled);
    }
    train(10); assert(!sample(91, 1000, 0));
    train(10); assert(!sample(93, 1000, 0));
    train(10); assert(!sample(92, 1000, 1));
    train(10); assert(!sample(92, 163, 0));
    train(10); assert(!sample(92, 1000000, 0));
    train(0xffffff80u); assert(!sample(0xffffffd2u, 1000, 0));
    train(10); regs[4]=0; assert(!sample(92, 1000, 0)); regs[4]=0xffffffffu;
    train(10); regs[31]=0x5c138; assert(!sample(92, 1000, 0));
    regs[31]=0x5c118; train(10); regs[31]=0x5c3ac; assert(!sample(92, 1000, 0));
    train(10); timer(60, 1); assert(!sample(92, 1000, 0));
    train(10); assert(!sample(92, 120, 0)); timer(101, 1); timer(101, 2);
    assert(!sample(133, 1000, 0));
    train(10); assert(!sample(92, 120, 0)); timer(101, 1); assert(!sample(133, 1000, 0));
    train(10); assert(!d2_wait_step(&xp_d2_wait,0x1f801814,0x8c500000,43,92,1092,regs,0));
    train(10); assert(sample(92, 164, 0)==1); assert(!sample(133, 1000, 0));
    train(10); assert(sample(92, 900000, 0)==256);
    for (i=1;i<30000;++i) {
        unsigned n;
        train(10); n=sample(92, i, 0);
        assert(n<=256 && (!n || 41*(n+3)<=i));
    }
    destination="wait.csv";
    xp_init("SLUS01161", 0, 0, 0, 0, 1, 1, 2, 0, 128);
    assert(xp_d2_wait.enabled && !xp_d2_wait.phase);
    xp_boundary();
    for(i=0;i<600;++i) {
        XP_INC(lr_calls);
        XP_INC(wait_batches);
        XP_ADD(wait_loops, 100);
        sim_us+=16667;
        xp_boundary();
    }
    assert(!xp_error && xp_done==600 && !xp_recording);
    xp_init("SCUS94467", 0, 0, 0, 0, 1, 1, 2, 0, 128);
    assert(!xp_d2_wait.enabled);
    printf("Driver 2 wait tests passed. Buffer size %u bytes\n", (unsigned)sizeof(frames));
    return 0;
}
