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
 * enumerate after XInitDevices).
 */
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
extern void xbox_dx8_240p_tune(int sel_d, int adj_d);  /* xbox_gpu_dx8.cpp: live 240p tuner */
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

static void read_gamepad(struct PadDataS *pad)
{
	XINPUT_STATE st;
	unsigned short b = 0xffff;            /* nothing pressed */
	WORD w;
	const BYTE *a;

	pad->buttonStatus = 0xffff;
	pad->leftJoyX = pad->leftJoyY = 0x80; /* centered */
	pad->rightJoyX = pad->rightJoyY = 0x80;

	ensure_open();
	if (g_pad == NULL)
		return;
	if (XInputGetState(g_pad, &st) != ERROR_SUCCESS) {
		XInputClose(g_pad);
		g_pad = NULL;
		return;
	}

	w = st.Gamepad.wButtons;
	a = st.Gamepad.bAnalogButtons;

	/* soft-reset combo (L-trig + R-trig + White + Black, held ~1s) -> back to GUI */
	{
		static DWORD combo_t0;   /* tick when the combo first went fully down (0 = not held) */
		int combo = a[XINPUT_GAMEPAD_LEFT_TRIGGER]  > ANALOG_THRESH
		         && a[XINPUT_GAMEPAD_RIGHT_TRIGGER] > ANALOG_THRESH
		         && a[XINPUT_GAMEPAD_WHITE]         > ANALOG_THRESH
		         && a[XINPUT_GAMEPAD_BLACK]         > ANALOG_THRESH;
		if (combo) {
			DWORD now = GetTickCount();
			if (combo_t0 == 0) combo_t0 = now;
			g_reset_hold_ms = (int)(now - combo_t0);   /* DIAG: climbs while held */
			if (g_reset_hold_ms >= RESET_COMBO_HOLD_MS)
				xbox_soft_reset();   /* saves config + relaunches; does not return */
		} else {
			combo_t0 = 0;
			g_reset_hold_ms = 0;
		}
	}

	/* overlay-cycle combo: L3 + R3 (both stick-clicks) together, EDGE-triggered ->
	 * cycles off -> perf -> memory. Cosmetic, so a rare 2-button gesture is fine;
	 * change the mask if a game actually uses L3+R3 simultaneously. */
	{
		static int was_down;
		int down = (w & XINPUT_GAMEPAD_LEFT_THUMB) && (w & XINPUT_GAMEPAD_RIGHT_THUMB);
		if (down && !was_down) xbox_dx8_overlay_cycle();
		was_down = down;
	}

	/* 240p live timing tuner (no-op unless 240p active): D-pad Up/Down selects a field,
	 * Left/Right nudge by 1 step, L/R triggers nudge by 4 steps. Edge-triggered (one per
	 * press). Step size per field is set big in xbox_gpu_dx8.cpp so a single tap makes an
	 * obvious change -- we're confirming the writes affect output before dialing finer. */
	{
		static int p_up, p_dn, p_lf, p_rg, p_lt, p_rt;
		int sel_d = 0, adj_d = 0;
		int up = !!(w & XINPUT_GAMEPAD_DPAD_UP),   dn = !!(w & XINPUT_GAMEPAD_DPAD_DOWN);
		int lf = !!(w & XINPUT_GAMEPAD_DPAD_LEFT), rg = !!(w & XINPUT_GAMEPAD_DPAD_RIGHT);
		int lt = a[XINPUT_GAMEPAD_LEFT_TRIGGER]  > ANALOG_THRESH;
		int rt = a[XINPUT_GAMEPAD_RIGHT_TRIGGER] > ANALOG_THRESH;
		if (up && !p_up) sel_d = -1;
		if (dn && !p_dn) sel_d =  1;
		if (lf && !p_lf) adj_d = -1;
		if (rg && !p_rg) adj_d =  1;
		if (lt && !p_lt) adj_d = -4;
		if (rt && !p_rt) adj_d =  4;
		p_up = up; p_dn = dn; p_lf = lf; p_rg = rg; p_lt = lt; p_rt = rt;
		if (sel_d || adj_d) xbox_dx8_240p_tune(sel_d, adj_d);
	}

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
	read_gamepad(pad);
	if (is_multitap) *is_multitap = 0;
}

void PAD2_readPort(struct PadDataS *pad, int *is_multitap)
{
	pad->controllerType = 0;              /* no controller in port 2 */
	pad->buttonStatus = 0xffff;
	if (is_multitap) *is_multitap = 0;
}
