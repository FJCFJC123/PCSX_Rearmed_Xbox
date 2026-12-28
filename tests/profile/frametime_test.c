/* Exercise the actual Xbox limiter with a deterministic millisecond clock. */
#include <assert.h>
#include <stdio.h>
typedef unsigned long DWORD;
typedef unsigned __int64 ULONGLONG;
typedef __int64 LONGLONG;

static ULONGLONG sim_us;
static unsigned reads;
static double test_fps;
static double psxGetFps(void) { return test_fps; }
static DWORD GetTickCount(void)
{
    /* Let a polling loop reach the next interrupt. Stop a runaway spin. */
    assert(++reads < 100000);
    return (DWORD)(sim_us++ / 1000);
}

#include "../../xbox/xbox_frametime.c"

static unsigned step(unsigned work_us)
{
    unsigned before = xbox_fl_spin_ms;
    sim_us += work_us;
    reads = 0;
    xbox_frame_limit();
    return xbox_fl_spin_ms - before;
}

static void start(double rate)
{
    test_fps = rate;
    sim_us = 5000000;
    xbox_fl_resets = xbox_fl_spin_ms = xbox_fl_calls = 0;
    xbox_frametime_set_enabled(1);
    xbox_frametime_prepare();
    assert(!step(0));
}

static void steady(double rate, unsigned interval)
{
    unsigned i;
    ULONGLONG base, span, expected;
    start(rate);
    base = sim_us;
    for (i = 0; i < 1200; ++i)
        assert(step(i % 2 ? 3600 : 5900) <= 20);
    span = sim_us - base;
    expected = (ULONGLONG)1200 * interval;
    assert(span + 1000 >= expected && span < expected + 1000);
    assert(!xbox_fl_resets);
}

int main(void)
{
    int n;
    steady(60,16667);
    steady(50,20000);
    steady(0,16667);
    start(60);
    /* Overloaded paired draws, as measured on a stock console. */
    for (n = 0; n < 300; ++n) {
        assert(!step(39000));
        assert(!step(7200));
    }
    assert(xbox_fl_resets > 0 && !xbox_fl_spin_ms);
    start(60);
    /* A 30 FPS game can sustain 60 refreshes with uneven work. */
    for (n = 0; n < 300; ++n) {
        assert(!step(24000));
        assert(step(5000) <= 6);
    }
    assert(sim_us >= 15000000 && sim_us < 15002000);
    assert(!xbox_fl_resets);
    start(60);
    assert(!step(1921000));
    assert(xbox_fl_resets == 1);
    assert(!step(7200));
    assert(step(3000) <= 8 && xbox_fl_spin_ms > 0);
    xbox_frametime_set_enabled(0);
    assert(!step(2000000) && !reads);
    xbox_frametime_set_enabled(1);
    assert(!step(1500));
    assert(step(4000) <= 13);
    start(60);
    sim_us = ((ULONGLONG)0xffffffff - 5) * 1000;
    xbox_frametime_prepare();
    assert(!step(0));
    assert(step(1000) == 16); /* tick wraps inside the spin */
    assert(!step(3000));
    assert(step(7000) <= 10);
    puts("Frame limiter passed: NTSC, PAL, uneven draws, stalls, restart and rollover");
    return 0;
}
