/* Exercise the real bounded recorder and decoder with no RXDK dependency. */
#include <assert.h>
#define PSX_PROFILE
#define XP_JIT_TRACE
#define XP_COMBINED
#define XP_HOST_TEST
#define XP_BUILD oldv10_
#define XP_BOOT
#include "../../xbox/xbox_profile.c"

static void begin_file(const char *name, unsigned small)
{
    xp_small_pool = small;
    destination = name;
    xp_init("TEST10", 0, 0, 0, 0, 1, 1, 2, 0, 64);
    xp_boundary();
    assert(xp_recording && xp_sample_at == 1 && !attempt_count && !tags_used);
}
static void block(unsigned n, int prior)
{
    unsigned i;
    xp_jit_input(8, 0x3030, 1, 0);
    XP_BEGIN(compile);
    for (i = 0; i < n; ++i) xp_pool_size(i);
    sim_us += 120;
    XP_JIT_MARK(realize); sim_us += 40;
    xp_compile_done(0x4000, 128, prior, 0);
}
static void sample(unsigned count)
{
    unsigned i;
    for (i = 0; i < count; ++i)
        if (++xp_events.hw_reads >= xp_sample_at)
            xp_sample_read(0x4000, 0x5008, 0x8ca20000, 0x1f801110,
                           32, 77, 0xfffffff0u+41*i, 500000);
}
int main(void)
{
    unsigned i;
    for (i = 0; i < 2; ++i) {
        begin_file(i ? "multi256.csv" : "multi1024.csv", i);
        XP_JIT_COUNT(retag);
        xp_tag(0x4000,0x3030,1,0x1234,0x2000,1,1,0);
        xp_tag(0x4000,0x3030,2,0x5678,0x2010,1,0,0);
        block(1,0);
        XP_JIT_COUNT(retag);
        xp_tag(0x4000,0x3030,3,0x9876,0x1f801110,2,1,1);
        sample(100000);
        xp_boundary();
        assert(!xp_error && xp_done == 1 && !reads[1].later);
        block(4,1); sample(3);
        xp_boundary();
        xp_finish();
        assert(!xp_recording && !xp_error && xp_done == 2);
    }
    begin_file("multi_over.csv", 1);
    for (i = 0; i < TAG_CAPACITY+2; ++i)
        xp_tag(0x4000,0x3030,i,0x5678,0x2010,1,0,0);
    for (i = 0; i < JIT_CAPACITY+1; ++i) block(2,0);
    sample(12);
    xp_boundary();
    assert(frames[0].events.tag_omitted == 2 && frames[0].events.jit_omitted == 1);
    xp_finish();
    begin_file("multi_restart.csv", 0);
    xp_jit_input(8, 0, 0, 0);
    XP_BEGIN(compile); sim_us += 70;
    xp_compile_done(0x4000, 0, 0, 1);
    xp_button(1); xp_boundary();
    assert(!xp_recording && !xp_error && xp_done == 1);
    printf("Combined recorder buffers %u bytes\n", (unsigned)(sizeof(frames)+sizeof(attempts)
        +sizeof(tags)+sizeof(reads)+sizeof(scratch)));
    return 0;
}
