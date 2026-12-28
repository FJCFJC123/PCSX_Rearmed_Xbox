/* Run the actual recorder against a deterministic compiler clock. */
#include <assert.h>
#define PSX_PROFILE
#define XP_JIT_TRACE
#define XP_HOST_TEST
#define XP_BUILD fixture
#define XP_BOOT
#include "../../xbox/xbox_profile.c"

static void start(const char *name, const char *disc, int pal)
{
    destination = name;
    xp_init(disc, pal, 0, 0, 0, 1, 1, 2, 0, 64);
    xp_boundary();
    assert(xp_recording && !attempt_count && !xp_done);
}
static void compile(unsigned pc, unsigned hash, int replaced)
{
    xp_jit_input(11, hash, replaced, !replaced);
    XP_BEGIN(compile);
    sim_us += 110;
    XP_JIT_MARK(realize); sim_us += 220;
    XP_JIT_MARK(buffer); sim_us += 30;
    XP_JIT_MARK(emit); sim_us += 120;
    XP_JIT_MARK(finish); sim_us += 20;
    xp_compile_done(pc, 96, replaced, 0);
}
int main(void)
{
    unsigned i;
    start("jit.csv", "GAME00001", 0);
    XP_BEGIN(lightrec);
    sim_us += 200;
    XP_JIT_MARK(emit); /* setup outside a block must not leak time */
    XP_JIT_COUNT(prepares); XP_JIT_COUNT(first_pass);
    compile(0x80001234, 0xdeadbeef, 0);
    XP_JIT_COUNT(retag);
    compile(0x80001234, 0xdeadbeef, 1);
    sim_us += 300;
    XP_END(lightrec);
    XP_INC(resyncs);
    xp_boundary();
    assert(frames[0].time[XP_compile] == 1000 && frames[0].time[XP_lightrec] == 500);
    assert(frames[0].time[XP_jit_realize] == 440 && frames[0].events.blocks == 2);
    assert(frames[0].events.recompiled == 1 && frames[0].events.code_bytes == 192);
    XP_JIT_COUNT(stale); XP_JIT_COUNT(covered);
    compile(0x80001234, 0xbabe, 0);
    XP_BEGIN(limiter); sim_us += 5000; XP_END(limiter);
    XP_INC(audio_drops);
    xp_boundary();
    xp_jit_input(9, 0, 0, 0);
    XP_BEGIN(compile); sim_us += 400;
    XP_JIT_MARK(realize); sim_us += 10;
    XP_JIT_MARK(buffer); XP_JIT_COUNT(alloc_retry); sim_us += 200;
    xp_compile_done(0, 0, 0, 1);
    xp_boundary();
    assert(!opened);
    for (i = 3; i < XP_CAPACITY; ++i) { sim_us += 16667; xp_boundary(); }
    assert(opened == 1 && xp_done == 600 && !xp_recording && !xp_error);

    /* A single field spans many writes. Extra attempts still update totals. */
    start("jit_many.csv", "TESTPAL", 1);
    for (i = 0; i < JIT_CAPACITY+3; ++i) compile(0x1000+4*i, i, 0);
    xp_boundary();
    assert(frames[0].events.jit_omitted == 3 && frames[0].events.blocks == JIT_CAPACITY+3);
    compile(0x2000, 0xabcd, 1);
    xp_boundary(); xp_finish();
    assert(opened == 2 && !xp_error && frames[1].events.jit_omitted == 1);

    start("jit_reset.csv", "GAME00002", 0);
    sim_us += 100; xp_boundary();
    compile(0x1111, 8, 0); /* incomplete final row */
    xp_finish();
    assert(opened == 3 && !xp_error && xp_done == 1);
    start("jit_again.csv", "GAME00003", 0);
    compile(0xfeed0000, 0xffffffff, 0);
    sim_us += 1; xp_button(1); xp_boundary();
    assert(opened == 4 && !xp_recording && !xp_error);
    printf("JIT tracing passed. Frame and attempt buffers %u bytes\n",
           (unsigned)(sizeof(frames)+sizeof(attempts)));
    return 0;
}
