/*
 * xbox_frametime.c - wall-clock frame limiter (Original Xbox / RXDK).
 *
 * Port of PCSX-ReARMed's pl_frame_limit() (frontend/plugin_lib.c) using the Xbox
 * millisecond tick (GetTickCount) as the wall clock and a cheap busy-spin to
 * wait. Called once per emulated vblank from EmuUpdate(); paces emulated time to
 * real time so a frame's worth of emulated CPU cycles takes a real frame's worth
 * of wall time. The SPU is synchronous on this same thread, so pacing the CPU
 * paces audio and motion with it.
 *
 * Why GetTickCount + spin (not the emulated clock, QPC, Sleep, or audio): the
 * emulated cycle counter (psxRegs.cycle) measures PS1 time but cannot pace
 * itself -- it needs an external real-time reference. The Xbox has three:
 *   - RTC/date-time (saves): seconds resolution -> too coarse for 16ms frames.
 *   - GetTickCount/KeTickCount: ~1ms, a CHEAP memory read of an interrupt-updated
 *     kernel global  <-- we use this.
 *   - QueryPerformanceCounter: sub-us but a SLOW trapping ACPI-port read,
 *     pathological when polled in a spin (it craters the frame rate).
 * Sleep is unusable (coarse scheduler quantum, over-sleeps). ~1ms is well under a
 * frame; a microsecond accumulator keeps the AVERAGE rate exact. Audio-
 * independent, so it works in sparse-audio gameplay where the SPU feedback
 * throttle used to disengage and let emulated time free-run (~2x).
 *
 * Caveat: paces to psxGetFps() (NTSC 60 / PAL 50), region-correct and interlace-
 * independent, exactly like upstream.
 */
#include <xtl.h>

#include "psxcounters.h"   /* psxGetFps */

#define MAX_LAG_FRAMES 3

static unsigned int g_interval_us;   /* wall-time microseconds per emulated frame */
static ULONGLONG    g_expect_us;     /* accumulated wall-time deadline (us) */
static int          g_primed;        /* g_expect_us seeded yet? */
static int          g_enabled = 1;   /* wall-clock master clock (the "real clock"): paces
                                      * one emulated vsync per real frame so emulation and
                                      * present stay in lockstep. Audio (xbox_sound.c) is a
                                      * pure jitter buffer under this. NOTE: this regresses
                                      * Ape Escape gameplay to ~8fps (lightrec counter idiom)
                                      * but keeps Spyro/Crash correct + the paletted texture
                                      * cache in lockstep (sound-clock burst-rendering floods
                                      * the NV2A palette ceiling -> extra misses). */

/* DIAG: rate instrumentation, read by the present path for on-screen bars */
unsigned int xbox_fl_calls;     /* xbox_frame_limit invocations */
unsigned int xbox_fl_spin_ms;   /* ms spent busy-spinning */
unsigned int xbox_fl_resets;    /* MAX_LAG drift resets */

void xbox_frametime_set_enabled(int on) { g_enabled = on; }

/* Call once at boot AFTER Config.PsxType is set (region sets the rate). */
void xbox_frametime_prepare(void)
{
	double fps = psxGetFps();
	if (fps < 1.0) fps = 60.0;
	g_interval_us = (unsigned int)(1000000.0 / fps + 0.5);   /* ~16667us NTSC */
	g_primed = 0;
}

/* "now" in microseconds, from the cheap 1ms tick (so 1000us granularity). */
static ULONGLONG now_us(void) { return (ULONGLONG)GetTickCount() * 1000u; }

/* Called once per emulated vsync from EmuUpdate(). */
void xbox_frame_limit(void)
{
	ULONGLONG now;
	LONGLONG  diff;
	DWORD     spin_t0;

	if (!g_enabled)
		return;
	xbox_fl_calls++;                 /* DIAG */
	if (g_interval_us == 0)
		xbox_frametime_prepare();

	now = now_us();

	if (!g_primed) {
		g_expect_us = now + g_interval_us;
		g_primed = 1;
		return;
	}

	g_expect_us += g_interval_us;
	diff = (LONGLONG)(g_expect_us - now);

	/* Way ahead or way behind (load spike, pause, disc seek, tick wrap) -> resync
	 * so we don't bank debt in either direction. Mirrors upstream's MAX_LAG reset
	 * and bounds the spin below to <= MAX_LAG_FRAMES frames. */
	if (diff >  (LONGLONG)MAX_LAG_FRAMES * g_interval_us ||
	    diff < -(LONGLONG)MAX_LAG_FRAMES * g_interval_us) {
		g_expect_us = now + g_interval_us;
		xbox_fl_resets++;            /* DIAG */
		return;
	}

	/* Ahead of schedule -> busy-spin on the cheap ms tick until the deadline.
	 * Each GetTickCount is a memory read (no port trap, no Sleep quantum), so the
	 * spin burns no real time of its own. The accumulator carries the sub-ms
	 * remainder, so the average rate stays exact despite 1ms tick granularity. */
	if (diff > 0) {
		spin_t0 = GetTickCount();    /* DIAG */
		while ((LONGLONG)(now_us() - g_expect_us) < 0)
			;   /* spin */
		xbox_fl_spin_ms += GetTickCount() - spin_t0;   /* DIAG */
	}
}
