/*
 * xbox_input.c - Xbox gamepad input for the Xbox build (PAD1_readPort callback).
 *
 * Counterpart to pc/pc_input.c. pad.c (the PS1 controller protocol) calls
 * PAD*_readPort each poll; we report a standard digital pad on port 1 driven by
 * the Xbox controller in port 0, and "no device" on port 2. buttonStatus is
 * 16-bit ACTIVE-LOW (0 = pressed), one bit per DKEY_*.
 *
 * Xbox -> PS1: D-pad->D-pad, A->Cross, B->Circle, X->Square, Y->Triangle,
 * White->L1, Black->R1, L-trig->L2, R-trig->R2, L/R-thumb->L3/R3, Start->Start,
 * Back->Select. Devices are init'd + opened lazily (they take a couple frames to
 * enumerate after XInitDevices). Only reserve the stick clicks when Debug
 * Overlay is on in a recording build. Stick axes always reach the game.
 */
#include "xbox_profile.h"
#include "xbox_gui_settings.h"
#include "xbox_fan.h"
#include <xtl.h>

#include "psxcommon.h"
#include "plugins.h"          /* PadDataS, PSE_PAD_TYPE_STANDARD */
#include "plugin_lib.h"       /* DKEY_* */

#define ANALOG_THRESH 30      /* analog-button pressure -> "pressed" */

/* In-app soft reset: hold L-trigger + R-trigger + White + Black together for
 * ~1s to save config and relaunch back to the GUI. Four deliberate analog inputs
 * + a time-based hold so it can't fire by accident mid-game. Time-based (not a
 * frame counter) so it's robust to the game's pad-poll rate. */
#define RESET_COMBO_HOLD_MS 1000
extern void xbox_soft_reset(void);        /* xbox_paths.c */
extern void xbox_dx8_overlay_cycle(void);     /* xbox_gpu_dx8.cpp: off->perf->memory */
int g_reset_hold_ms;                 /* DIAG: ms the reset combo has been held (0 = not held); shown in the corner overlay */
unsigned g_pad_reads;                /* DIAG: PAD1_readPort calls this frame (overlay PAD row); reset by present */

static int    g_inited;
static HANDLE g_pad;

static void ensure_open(void)
{
	if (!g_inited) { XInitDevices(0, NULL); g_inited = 1; }
	if (g_pad == NULL) {
		DWORD present = XGetDevices(XDEVICE_TYPE_GAMEPAD);
		if (present & XDEVICE_PORT0_MASK)
			g_pad = XInputOpen(XDEVICE_TYPE_GAMEPAD, XDEVICE_PORT0,
			                   XDEVICE_NO_SLOT, NULL);
	}
}

/* Xbox stick (SHORT -32768..32767) -> PS1 analog byte (0x00..0x80..0xFF). */
static unsigned char stick(SHORT v, int invert)
{
	int b = ((invert ? -(int)v : (int)v) >> 8) + 0x80;
	return (unsigned char)(b < 0 ? 0 : b > 255 ? 255 : b);
}

#ifdef PSX_PROFILE
/* Take ownership of the GUI handle. XInitDevices has already run at launch. */
void xbox_profile_take_pad(HANDLE pad)
{
	g_inited = 1;
	g_pad = pad;
}

static int sampled_since_vblank;
static int left_held;

static void profile_keys(WORD w)
{
	int left;
	if (!xbox_debug_overlay_enabled()) return;
	left = !!(w & XINPUT_GAMEPAD_LEFT_THUMB);
	if (left && !left_held) xbox_dx8_overlay_cycle();
	left_held = left;
	xp_button(!!(w & XINPUT_GAMEPAD_RIGHT_THUMB));
}
#endif

static DWORD combo_t0;
static int reset_started;
static int handle_menu(const XINPUT_STATE *st)
{
	const BYTE *a = st->Gamepad.bAnalogButtons;
	WORD w = st->Gamepad.wButtons;
	unsigned keys = 0;
	/* soft-reset combo (L-trig + R-trig + White + Black, held ~1s) -> back to GUI */
	{
		int combo = a[XINPUT_GAMEPAD_LEFT_TRIGGER]  > ANALOG_THRESH
		         && a[XINPUT_GAMEPAD_RIGHT_TRIGGER] > ANALOG_THRESH
		         && a[XINPUT_GAMEPAD_WHITE]         > ANALOG_THRESH
		         && a[XINPUT_GAMEPAD_BLACK]         > ANALOG_THRESH;
		if (combo) {
			DWORD now = GetTickCount();
			if (!reset_started) { combo_t0 = now; reset_started = 1; }
			g_reset_hold_ms = (int)(now - combo_t0);   /* DIAG: climbs while held */
			if (g_reset_hold_ms >= RESET_COMBO_HOLD_MS)
				xbox_soft_reset();   /* saves config + relaunches; does not return */
		} else {
			reset_started = 0;
			g_reset_hold_ms = 0;
		}
	}

	/* Keep IGR available even while the fan controls own the pad. */
	if ((w & XINPUT_GAMEPAD_BACK) && a[XINPUT_GAMEPAD_WHITE] > ANALOG_THRESH &&
	    a[XINPUT_GAMEPAD_BLACK] > ANALOG_THRESH && !reset_started) keys |= FAN_OPEN;
	if (w & XINPUT_GAMEPAD_DPAD_LEFT)  keys |= FAN_LEFT;
	if (w & XINPUT_GAMEPAD_DPAD_RIGHT) keys |= FAN_RIGHT;
	if (a[XINPUT_GAMEPAD_A] > ANALOG_THRESH) keys |= FAN_APPLY;
	if (a[XINPUT_GAMEPAD_B] > ANALOG_THRESH) keys |= FAN_CLOSE;
	if (a[XINPUT_GAMEPAD_X] > ANALOG_THRESH) keys |= FAN_SYSTEM;
	if (w || a[XINPUT_GAMEPAD_WHITE] > ANALOG_THRESH ||
	    a[XINPUT_GAMEPAD_BLACK] > ANALOG_THRESH) keys |= FAN_HELD;
	return xbox_fan_pad(keys);
}

static int sample_pad(XINPUT_STATE *st)
{
	ensure_open();
	if (g_pad && XInputGetState(g_pad, st) == ERROR_SUCCESS) {
		if (handle_menu(st)) {
#ifdef PSX_PROFILE
			profile_keys(0);
#endif
			return 0;
		}
#ifdef PSX_PROFILE
		profile_keys(st->Gamepad.wButtons);
#endif
		return 1;
	}
	reset_started = g_reset_hold_ms = 0;
	xbox_fan_disconnect();
	if (g_pad) {
		XInputClose(g_pad);
		g_pad = NULL;
	}
#ifdef PSX_PROFILE
	profile_keys(0);
#endif
	return 0;
}

#ifdef PSX_PROFILE
/* Games can go many vblanks without a PS1 pad read. Avoid duplicate I/O
 * when a normal game poll already serviced the profiler in this interval. */
void xbox_profile_poll_pad(void)
{
	/* When debug is off, only fall back after consecutive missed polls.
	 * This also keeps IGR and fan controls available in cutscenes. */
	static unsigned missed;
	if (sampled_since_vblank) missed = 0;
	else if (xbox_debug_overlay_enabled() || ++missed >= 3) {
		XINPUT_STATE st;
		missed = 0;
		XP_BEGIN(input);
		sample_pad(&st);
		XP_END(input);
	}
	sampled_since_vblank = 0;
}
#endif

static void read_gamepad(struct PadDataS *pad)
{
	XINPUT_STATE st;
	unsigned short b = 0xffff;            /* nothing pressed */
	WORD w;
	const BYTE *a;

	pad->buttonStatus = 0xffff;
	pad->leftJoyX = pad->leftJoyY = 0x80; /* centered */
	pad->rightJoyX = pad->rightJoyY = 0x80;

#ifdef PSX_PROFILE
	sampled_since_vblank = 1;
#endif
	if (!sample_pad(&st)) return;

	w = st.Gamepad.wButtons;
	a = st.Gamepad.bAnalogButtons;
#ifdef PSX_PROFILE
	if (xbox_debug_overlay_enabled())
		w &= (WORD)~(XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB);
#endif


#ifndef PSX_PROFILE
	/* overlay-cycle combo: L3 + R3 (both stick-clicks) together, EDGE-triggered ->
	 * cycles off -> perf -> memory. Cosmetic, so a rare 2-button gesture is fine;
	 * change the mask if a game actually uses L3+R3 simultaneously. */
	{
		static int was_down;
		int down = (w & XINPUT_GAMEPAD_LEFT_THUMB) && (w & XINPUT_GAMEPAD_RIGHT_THUMB);
		if (xbox_debug_overlay_enabled() && down && !was_down) xbox_dx8_overlay_cycle();
		was_down = down;
	}

#endif
#define DIG(mask, dkey)  do { if (w & (mask)) b &= ~(1u << (dkey)); } while (0)
#define ANA(idx, dkey)   do { if (a[idx] > ANALOG_THRESH) b &= ~(1u << (dkey)); } while (0)
	DIG(XINPUT_GAMEPAD_DPAD_UP,    DKEY_UP);
	DIG(XINPUT_GAMEPAD_DPAD_DOWN,  DKEY_DOWN);
	DIG(XINPUT_GAMEPAD_DPAD_LEFT,  DKEY_LEFT);
	DIG(XINPUT_GAMEPAD_DPAD_RIGHT, DKEY_RIGHT);
	DIG(XINPUT_GAMEPAD_START,      DKEY_START);
	DIG(XINPUT_GAMEPAD_BACK,       DKEY_SELECT);
	DIG(XINPUT_GAMEPAD_LEFT_THUMB,  DKEY_L3);
	DIG(XINPUT_GAMEPAD_RIGHT_THUMB, DKEY_R3);
	ANA(XINPUT_GAMEPAD_A, DKEY_CROSS);
	ANA(XINPUT_GAMEPAD_B, DKEY_CIRCLE);
	ANA(XINPUT_GAMEPAD_X, DKEY_SQUARE);
	ANA(XINPUT_GAMEPAD_Y, DKEY_TRIANGLE);
	ANA(XINPUT_GAMEPAD_WHITE,         DKEY_L1);
	ANA(XINPUT_GAMEPAD_BLACK,         DKEY_R1);
	ANA(XINPUT_GAMEPAD_LEFT_TRIGGER,  DKEY_L2);
	ANA(XINPUT_GAMEPAD_RIGHT_TRIGGER, DKEY_R2);
#undef DIG
#undef ANA
	pad->buttonStatus = b;
	pad->leftJoyX  = stick(st.Gamepad.sThumbLX, 0);
	pad->leftJoyY  = stick(st.Gamepad.sThumbLY, 1);  /* Xbox up=+, PS1 up=0 */
	pad->rightJoyX = stick(st.Gamepad.sThumbRX, 0);
	pad->rightJoyY = stick(st.Gamepad.sThumbRY, 1);
}

void PAD1_readPort(struct PadDataS *pad, int *is_multitap)
{
	g_pad_reads++;   /* DIAG: count game pad-reads/frame (each does one XInputGetState) */
	pad->controllerType = PSE_PAD_TYPE_ANALOGPAD;   /* DualShock */
	XP_INC(pad_reads);
	XP_BEGIN(input);
	read_gamepad(pad);
	XP_END(input);
	if (is_multitap) *is_multitap = 0;
}

void PAD2_readPort(struct PadDataS *pad, int *is_multitap)
{
	pad->controllerType = 0;              /* no controller in port 2 */
	pad->buttonStatus = 0xffff;
	if (is_multitap) *is_multitap = 0;
}
