/*
 * xbox_input.c - Xbox gamepad input for the Xbox build (PAD1_readPort callback).
 *
 * Counterpart to pc/pc_input.c. pad.c (the PS1 controller protocol) calls
 * PAD*_readPort each poll. Every connected Xbox controller is a DualShock
 * that powers on in digital mode, as the real one does: games that know the
 * DualShock switch it to analog themselves, and older games see the plain
 * digital pad they expect. buttonStatus is 16-bit ACTIVE-LOW (0 = pressed),
 * one bit per DKEY_*.
 *
 * Xbox ports -> PS1 (System > Multitap):
 *   Off     port 1 = Xbox 1, port 2 = Xbox 2
 *   Port 1  multitap 1A-1D = Xbox 1-4, port 2 empty
 *   Port 2  port 1 = Xbox 1, multitap 2A-2C = Xbox 2-4
 * An unplugged Xbox controller reads as an empty PS1 port (player 1 excepted).
 *
 * Holding both stick clicks for 3/4 s is the DualShock's Analog button.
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
#include <stdio.h>
#include <string.h>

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
#define DISC_COMBO_HOLD_MS 1000
extern void xbox_disc_request_next(void); /* xbox_disc.c */
extern void xbox_dx8_overlay_cycle(void);     /* xbox_gpu_dx8.cpp: off->perf->memory */
int g_reset_hold_ms;                 /* DIAG: ms the reset combo has been held (0 = not held); shown in the corner overlay */
unsigned g_pad_reads;                /* DIAG: PAD1_readPort calls this frame (overlay PAD row); reset by present */

#define NPADS 4
extern void xbox_dx8_notice(const char *text);   /* xbox_gpu_dx8.cpp: short on-screen message */

static int    g_inited;
static HANDLE g_pads[NPADS];         /* Xbox controller ports 1-4; [0] is player 1 */
#define g_pad g_pads[0]

static void ensure_open(int n)
{
	static const DWORD port[NPADS] = { XDEVICE_PORT0, XDEVICE_PORT1, XDEVICE_PORT2, XDEVICE_PORT3 };
	static const DWORD mask[NPADS] = { XDEVICE_PORT0_MASK, XDEVICE_PORT1_MASK,
	                                   XDEVICE_PORT2_MASK, XDEVICE_PORT3_MASK };
	static DWORD retry[NPADS];
	if (!g_inited) { XInitDevices(0, NULL); g_inited = 1; }
	if (g_pads[n] == NULL) {
		DWORD present;
		/* An empty extra port is polled several times a frame: look for a
		 * newly plugged controller there only twice a second. */
		if (n) {
			DWORD now = GetTickCount();
			if (now - retry[n] < 500u) return;
			retry[n] = now;
		}
		present = XGetDevices(XDEVICE_TYPE_GAMEPAD);
		if (present & mask[n])
			g_pads[n] = XInputOpen(XDEVICE_TYPE_GAMEPAD, port[n],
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

	/* next disc of a multi-disc game: L-trig + R-trig + Back, held ~1s, with
	 * White and Black up (those four together are the reset above) */
	{
		static DWORD t0;
		static int fired;
		int combo = a[XINPUT_GAMEPAD_LEFT_TRIGGER]  > ANALOG_THRESH
		         && a[XINPUT_GAMEPAD_RIGHT_TRIGGER] > ANALOG_THRESH
		         && (w & XINPUT_GAMEPAD_BACK)
		         && a[XINPUT_GAMEPAD_WHITE] <= ANALOG_THRESH
		         && a[XINPUT_GAMEPAD_BLACK] <= ANALOG_THRESH;
		if (!combo) { t0 = 0; fired = 0; }
		else {
			DWORD now = GetTickCount();
			if (!t0) t0 = now ? now : 1;
			else if (!fired && now - t0 >= DISC_COMBO_HOLD_MS) {
				fired = 1;
				xbox_disc_request_next();
			}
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
	ensure_open(0);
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

/* The DualShock's Analog button: hold both stick clicks for 3/4 s. Fires once
 * per hold and says so on screen, since there is no LED to look at. */
static void analog_button(int n, struct PadDataS *pad, WORD w)
{
	static DWORD t0[NPADS];
	static char fired[NPADS];
	DWORD now;
	if (!(w & XINPUT_GAMEPAD_LEFT_THUMB) || !(w & XINPUT_GAMEPAD_RIGHT_THUMB)) {
		t0[n] = 0; fired[n] = 0;
		return;
	}
	now = GetTickCount();
	if (!t0[n]) t0[n] = now ? now : 1;
	else if (!fired[n] && now - t0[n] >= 750u) {
		fired[n] = 1;
		xbox_dx8_notice(padToggleAnalog((unsigned)pad->requestPadIndex) == 1
		                ? "ANALOG ON" : "ANALOG OFF");
	}
}

/* Xbox state -> PS1 buttons and sticks. w is wButtons after any masking. */
static void map_pad(struct PadDataS *pad, const XINPUT_STATE *st, WORD w)
{
	unsigned short b = 0xffff;            /* nothing pressed */
	const BYTE *a = st->Gamepad.bAnalogButtons;
#define DIG(mask, dkey)  do { if (w & (mask)) b &= ~(1u << (dkey)); } while (0)
#define ANA(idx, dkey)   do { if (a[idx] > ANALOG_THRESH) b &= ~(1u << (dkey)); } while (0)
	DIG(XINPUT_GAMEPAD_DPAD_UP,    DKEY_UP);
	DIG(XINPUT_GAMEPAD_DPAD_DOWN,  DKEY_DOWN);
	DIG(XINPUT_GAMEPAD_DPAD_LEFT,  DKEY_LEFT);
	DIG(XINPUT_GAMEPAD_DPAD_RIGHT, DKEY_RIGHT);
	DIG(XINPUT_GAMEPAD_START,      DKEY_START);
	DIG(XINPUT_GAMEPAD_BACK,       DKEY_SELECT);
	/* A DualShock in digital mode never reports its stick clicks. */
	if (pad->ds.padMode || pad->ds.configMode) {
		DIG(XINPUT_GAMEPAD_LEFT_THUMB,  DKEY_L3);
		DIG(XINPUT_GAMEPAD_RIGHT_THUMB, DKEY_R3);
	}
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
	pad->leftJoyX  = stick(st->Gamepad.sThumbLX, 0);
	pad->leftJoyY  = stick(st->Gamepad.sThumbLY, 1);  /* Xbox up=+, PS1 up=0 */
	pad->rightJoyX = stick(st->Gamepad.sThumbRX, 0);
	pad->rightJoyY = stick(st->Gamepad.sThumbRY, 1);
}

static void idle_pad(struct PadDataS *pad)
{
	pad->buttonStatus = 0xffff;
	pad->leftJoyX = pad->leftJoyY = 0x80; /* centered */
	pad->rightJoyX = pad->rightJoyY = 0x80;
}

/* Player 1: also owns the reset combo, the fan panel and the recorder keys. */
static void read_gamepad(struct PadDataS *pad)
{
	XINPUT_STATE st;
	WORD w;

	pad->controllerType = PSE_PAD_TYPE_ANALOGPAD;   /* DualShock */
	idle_pad(pad);

#ifdef PSX_PROFILE
	sampled_since_vblank = 1;
#endif
	if (!sample_pad(&st)) return;

	w = st.Gamepad.wButtons;
#ifdef PSX_PROFILE
	if (xbox_debug_overlay_enabled())
		w &= (WORD)~(XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB);
#else
	/* overlay-cycle combo: L3 + R3 (both stick-clicks) together, EDGE-triggered ->
	 * cycles off -> perf -> memory. Only while the debug overlay is on, where it
	 * replaces the Analog button below. */
	{
		static int was_down;
		int down = (w & XINPUT_GAMEPAD_LEFT_THUMB) && (w & XINPUT_GAMEPAD_RIGHT_THUMB);
		if (xbox_debug_overlay_enabled()) {
			if (down && !was_down) xbox_dx8_overlay_cycle();
			w &= (WORD)~(XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB);
		}
		was_down = down;
	}
#endif
	analog_button(0, pad, w);
	map_pad(pad, &st, w);
}

/* Players 2-4: plain controllers. Unplugged = an empty PS1 port. */
static void read_extra(int n, struct PadDataS *pad)
{
	XINPUT_STATE st;

	idle_pad(pad);
	ensure_open(n);
	if (!g_pads[n] || XInputGetState(g_pads[n], &st) != ERROR_SUCCESS) {
		if (g_pads[n]) { XInputClose(g_pads[n]); g_pads[n] = NULL; }
		pad->controllerType = PSE_PAD_TYPE_NONE;
		return;
	}
	pad->controllerType = PSE_PAD_TYPE_ANALOGPAD;
	analog_button(n, pad, st.Gamepad.wButtons);
	map_pad(pad, &st, st.Gamepad.wButtons);
}

/* ---- pad transaction log (diagnostic) ----
 * While the debug display is on, every pad exchange that differs from the last
 * one on that port is appended to padlog.txt beside default.xbe:
 *   f=<frame> p<pad index> c=<SIO control reg> tx <bytes sent> | rx <bytes back>
 * tx starts at the command byte (the 01 that opens the exchange is not shown).
 * Capped per boot so a noisy analog stick cannot fill the disk. */
#define PADLOG_MAX_LINES 1500
extern unsigned short sioReadCtrl16(void);
static char *padlog_hex(char *o, const unsigned char *b, int n)
{
	static const char hx[] = "0123456789abcdef";
	int i;
	for (i = 0; i < n; i++) { *o++ = ' '; *o++ = hx[b[i] >> 4]; *o++ = hx[b[i] & 15]; }
	return o;
}
void xbox_padlog(int port, const unsigned char *tx, const unsigned char *rx,
	int n, unsigned int frame)
{
	static unsigned char last[8][70];
	static unsigned char last_n[8];
	static unsigned int last_frame, lines;
	static int opened;
	char text[300], *o = text;
	unsigned char *l;
	HANDLE f;
	DWORD done;

	if (!xbox_debug_overlay_enabled()) return;
	if (port < 0 || port >= 8 || n <= 0) return;
	if (n > 35) n = 35;
	if (frame < last_frame) {              /* a new game was started */
		lines = 0;
		memset(last_n, 0, sizeof(last_n));
	}
	last_frame = frame;
	l = last[port];
	if (last_n[port] == n && !memcmp(l, tx, n) && !memcmp(l + 35, rx, n)) return;
	last_n[port] = (unsigned char)n;
	memcpy(l, tx, n); memcpy(l + 35, rx, n);
	if (lines >= PADLOG_MAX_LINES) return;

	if (lines == 0) o += sprintf(o, "---- new boot ----\r\n");
	o += sprintf(o, "f=%u p%d c=%04x tx", frame, port, (unsigned)sioReadCtrl16());
	o = padlog_hex(o, tx, n);
	*o++ = ' '; *o++ = '|'; *o++ = ' '; *o++ = 'r'; *o++ = 'x';
	o = padlog_hex(o, rx, n);
	if (++lines == PADLOG_MAX_LINES) o += sprintf(o, "\r\n(log full for this boot)");
	*o++ = '\r'; *o++ = '\n';

	f = CreateFileA("D:\\padlog.txt", GENERIC_WRITE, 0, NULL,
	                opened ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) return;
	opened = 1;
	SetFilePointer(f, 0, NULL, FILE_END);
	WriteFile(f, text, (DWORD)(o - text), &done, NULL);
	CloseHandle(f);
}

static void empty_port(struct PadDataS *pad)
{
	pad->controllerType = PSE_PAD_TYPE_NONE;
	idle_pad(pad);
}

/* pad.c sets requestPadIndex before each call: 0 for port 1, then 1-3 for the
 * other pads behind a port-1 multitap. */
void PAD1_readPort(struct PadDataS *pad, int *is_multitap)
{
	int n = pad->requestPadIndex;
	g_pad_reads++;   /* DIAG: count game pad-reads/frame (each does one XInputGetState) */
	XP_INC(pad_reads);
	XP_BEGIN(input);
	if (n <= 0)          read_gamepad(pad);
	else if (n < NPADS)  read_extra(n, pad);
	else                 empty_port(pad);
	XP_END(input);
	if (is_multitap) *is_multitap = g_gui_settings.multitap == 1;
}

/* Port 2 is index 1 when port 1 has no multitap (then 2-4 behind a port-2
 * multitap), and index 4 when port 1 does: with a port-1 multitap all four
 * Xbox controllers are already in use, so port 2 is empty. */
void PAD2_readPort(struct PadDataS *pad, int *is_multitap)
{
	int n = pad->requestPadIndex;
	XP_BEGIN(input);
	if (g_gui_settings.multitap != 1 && n >= 1 && n < NPADS) read_extra(n, pad);
	else                                                    empty_port(pad);
	XP_END(input);
	if (is_multitap) *is_multitap = g_gui_settings.multitap == 2;
}
