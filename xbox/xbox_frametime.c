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
#include "xbox_profile.h"
#include <xtl.h>

#include "psxcounters.h"   /* psxGetFps */

#define MAX_LAG_FRAMES 3

static unsigned int g_interval_us;   /* wall-time microseconds per emulated frame */
static ULONGLONG    g_expect_us;     /* accumulated wall-time deadline (us) */
static int          g_primed;        /* g_expect_us seeded yet? */
static int          g_enabled = 1;   /* 1 = wall-clock master, 0 = audio-driven */

/* DIAG: rate instrumentation, read by the present path for on-screen bars */
unsigned int xbox_fl_calls;     /* xbox_frame_limit invocations */
unsigned int xbox_fl_spin_ms;   /* ms spent busy-spinning */
unsigned int xbox_fl_resets;    /* MAX_LAG drift resets */

void xbox_frametime_set_enabled(int on)
{
	if (!!on != !!g_enabled) g_primed = 0;
	g_enabled = on;
}

/* Call once at boot AFTER Config.PsxType is set (region sets the rate). */
void xbox_frametime_prepare(void)
{
	double fps = psxGetFps();
	if (fps < 1.0) fps = 60.0;
	g_interval_us = (unsigned int)(1000000.0 / fps + 0.5);   /* ~16667us NTSC */
	g_primed = 0;
}

/* Called once per emulated vsync from EmuUpdate(). g_expect_us is the
 * deadline of the CURRENT refresh. Advance it only once per call. */
void xbox_frame_limit(void)
{
	ULONGLONG now;
	LONGLONG diff;
	DWORD tick, elapsed;

	if (!g_enabled)
		return;
	xbox_fl_calls++;
	if (!g_interval_us)
		xbox_frametime_prepare();

	tick = GetTickCount();
	now = (ULONGLONG)tick * 1000u;
	if (!g_primed) {
		g_expect_us = now;
		g_primed = 1;
		return;
	}

	g_expect_us += g_interval_us;
	diff = (LONGLONG)(g_expect_us - now);
	if (diff < -(LONGLONG)MAX_LAG_FRAMES * g_interval_us ||
	    diff >  (LONGLONG)MAX_LAG_FRAMES * g_interval_us) {
		/* After a late draw, its cheap partner must not wait for two
		 * periods. Keep at most one period of catch-up on a late reset,
		 * none on a forward reset (e.g. millisecond counter rollover).
		 * The next call will add its own period in either case. */
		g_expect_us = now;
		if (diff < 0 && now >= g_interval_us)
			g_expect_us -= g_interval_us;
		XP_INC(resyncs);
		xbox_fl_resets++;
		return;
	}

	if (diff > 0) {
		/* Compare elapsed DWORD ticks so rollover during a spin is safe.
		 * Round only this wait, preserving the fractional deadline. */
		DWORD wait_ms = ((DWORD)diff + 999u) / 1000u;
		do {
			elapsed = GetTickCount() - tick;
		} while (elapsed < wait_ms);
		xbox_fl_spin_ms += elapsed;
	}
}
