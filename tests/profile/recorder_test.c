/* Drive the actual Xbox capture state machine with deterministic clocks. */
#include <assert.h>
#define PSX_PROFILE
#define XP_HOST_TEST
#define XP_BUILD fixture
#define XP_BOOT
#include "../../xbox/xbox_profile.c"

static void start(void)
{
    xp_init("SIM_00001", 0, 0, 0, 0, 1, 0, 0, 0, 64);
    xp_boundary();
    assert(xp_recording && !xp_done);
}

int main(void)
{
    unsigned i;
    destination = "fixture.csv";
    start();
    for (i = 0; i < 600; i++) {
        XP_INC(lr_calls);
        XP_BEGIN(lightrec); sim_us += 6500;
        XP_BEGIN(gp0); sim_us += 1500;
        XP_BEGIN(texture); sim_us += 1000; XP_END(texture);
        XP_END(gp0);
        if (i % 50 == 0) {
            XP_BEGIN(compile); sim_us += 12000;
            xp_compile_done(0x80012340, 100, i > 0, 0);
        }
        XP_END(lightrec);
        XP_BEGIN(spu); sim_us += 1500; XP_END(spu);
        if (i % 2 == 1) {
            XP_INC(flips);
            XP_BEGIN(display); sim_us += 500;
            XP_BEGIN(present); sim_us += 500; XP_END(present);
            XP_END(display);
        } else sim_us += 1000;
        XP_BEGIN(limiter); sim_us += 4800; XP_END(limiter);
        sim_us += 367;
        assert(!opened);
        xp_boundary();
    }
    assert(opened == 1 && !xp_error && !xp_recording && xp_done == 600);
    assert(frames[0].time[XP_lightrec] == 6500 && frames[0].time[XP_gp0] == 1500);
    assert(frames[0].max_compile_us == 12000 && !frames[1].max_compile_us);
    assert(frames[1].time[XP_display] == 500 && frames[1].time[XP_present] == 500);
    assert(frames[599].events.flips == 1 && frames[598].events.flips == 0);
    assert(xp_lr_avg == 6500 && xp_jit_avg == 0);

    destination = "short.csv";
    xp_button(1); xp_boundary(); xp_button(1);
    XP_BEGIN(lightrec); sim_us += 200; xp_boundary();
    assert(xp_recording && xp_done == 1);
    sim_us += 80; XP_END(lightrec);
    xp_button(0); xp_button(1); sim_us += 50; xp_boundary();
    assert(!xp_recording && xp_done == 2 && opened == 2);
    assert(frames[0].time[XP_lightrec] == 200 && frames[1].time[XP_lightrec] == 80);
    assert(frames[1].time[XP_other] == 50);

    destination = "reset.csv";
    start(); sim_us += 333; xp_boundary(); sim_us += 777; xp_finish();
    assert(opened == 3 && xp_done == 1 && !xp_recording && !xp_error);
    start(); XP_BEGIN(gp0); XP_END(spu);
    assert(xp_error == 3 && !xp_recording);
    start(); for (i = 0; i < XP_DEPTH; ++i) XP_BEGIN(gp0);
    assert(xp_error == 3 && !xp_recording);
    start(); xp_boundary(); assert(xp_error == 4 && !xp_recording);
    fail_open = 1;
    start(); xp_button(1); sim_us += 20; xp_boundary();
    assert(xp_error == 1 && !xp_recording);
    fail_open = 0; fail_write = 1; destination = "failed.csv";
    start(); xp_button(1); sim_us += 20; xp_boundary();
    assert(xp_error == 2 && !xp_recording);
    printf("Capture tests passed. Buffer size %u bytes\n", (unsigned)sizeof(frames));
    return 0;
}
