/*
 * pc_input.c - input for the PC debug build (PAD1_readPort callback).
 *
 * pad.c (the PS1 controller protocol) calls PAD*_readPort each poll to fetch the
 * current controller type + button state. We report a DualShock on port 1 driven
 * by an XInput gamepad (player 1) with the keyboard as a fallback, and "no device"
 * on port 2. buttonStatus is 16-bit ACTIVE-LOW (0 = pressed), one bit per DKEY_*.
 *
 * Gamepad map (Xbox -> PS1):
 *   D-pad -> D-pad   Start -> Start   Back -> Select
 *   A -> Cross(X)   B -> Circle(O)   X -> Square   Y -> Triangle
 *   LB/RB -> L1/R1   LT/RT -> L2/R2   sticks -> analog
 * Keyboard fallback:
 *   Arrows = D-pad   Enter = Start   RShift = Select
 *   Z = Cross   X = Circle   A = Square   S = Triangle   Q/W = L1/R1   E/R = L2/R2
 */
#include <windows.h>
#define XINPUT_USE_9_1_0          /* link the always-present XInput9_1_0.dll (Win7+) */
#include <xinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "psxcommon.h"
#include "plugins.h"          /* PadDataS, PAD*_readPort, PSE_PAD_TYPE_* */
#include "plugin_lib.h"       /* DKEY_* bit positions */

static unsigned short read_keyboard(void)
{
	unsigned short b = 0xffff;     /* nothing pressed */
#define PRESS(vk, dkey) do { if (GetAsyncKeyState(vk) & 0x8000) b &= ~(1u << (dkey)); } while (0)
	PRESS(VK_UP,    DKEY_UP);
	PRESS(VK_DOWN,  DKEY_DOWN);
	PRESS(VK_LEFT,  DKEY_LEFT);
	PRESS(VK_RIGHT, DKEY_RIGHT);
	PRESS(VK_RETURN, DKEY_START);
	PRESS(VK_RSHIFT, DKEY_SELECT);
	PRESS('Z', DKEY_CROSS);
	PRESS('X', DKEY_CIRCLE);
	PRESS('S', DKEY_TRIANGLE);
	PRESS('A', DKEY_SQUARE);
	PRESS('Q', DKEY_L1);
	PRESS('W', DKEY_R1);
	PRESS('E', DKEY_L2);
	PRESS('R', DKEY_R2);
#undef PRESS
	return b;
}

/* XInput thumb -> PS1 analog byte (0..255, center 0x80) with a center deadzone. */
static unsigned char stick(short v, int invert)
{
	int u;
	if (v > -8000 && v < 8000) return 0x80;   /* deadzone -> centered */
	u = (v + 32768) >> 8;                      /* 0..255 */
	if (invert) u = 255 - u;
	if (u < 0) u = 0; else if (u > 255) u = 255;
	return (unsigned char)u;
}

/* Scripted input for unattended runs: PS1_KEYS="start:600-620,cross:900-905,..."
 * presses each named button from the first frame to the last (pc_frame_tick,
 * see pc_frontend.c). With PS1_KEYS or PS1_HIDE set, the real keyboard and
 * gamepad are ignored so nothing typed elsewhere reaches the game. */
extern unsigned int pc_frame_tick;
static int g_scripted = -1;
#define STICK_KEY 100
static struct { int dkey; unsigned int from, to; } g_keys[256];
static int g_nkeys;

static void script_init(void)
{
	static const struct { const char *name; int dkey; } names[] = {
		{ "up", DKEY_UP }, { "down", DKEY_DOWN }, { "left", DKEY_LEFT }, { "right", DKEY_RIGHT },
		{ "start", DKEY_START }, { "select", DKEY_SELECT }, { "cross", DKEY_CROSS },
		{ "circle", DKEY_CIRCLE }, { "square", DKEY_SQUARE }, { "triangle", DKEY_TRIANGLE },
		{ "l1", DKEY_L1 }, { "r1", DKEY_R1 }, { "l2", DKEY_L2 }, { "r2", DKEY_R2 },
		/* analog sticks pushed fully one way (needs analog mode: PS1_ANALOG=1) */
		{ "lleft", STICK_KEY + 0 }, { "lright", STICK_KEY + 1 }, { "lup", STICK_KEY + 2 }, { "ldown", STICK_KEY + 3 },
		{ "rleft", STICK_KEY + 4 }, { "rright", STICK_KEY + 5 }, { "rup", STICK_KEY + 6 }, { "rdown", STICK_KEY + 7 },
	};
	const char *s = getenv("PS1_KEYS");
	g_scripted = (s || getenv("PS1_HIDE")) ? 1 : 0;
	while (s && *s && g_nkeys < 256) {
		size_t n = strcspn(s, ":,"), i;
		for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
			if (strlen(names[i].name) == n && !strncmp(s, names[i].name, n)) break;
		if (s[n] == ':' && i < sizeof(names) / sizeof(names[0])) {
			unsigned int a = 0, b = 0;
			if (sscanf(s + n + 1, "%u-%u", &a, &b) >= 1) {
				if (b < a) b = a;
				g_keys[g_nkeys].dkey = names[i].dkey;
				g_keys[g_nkeys].from = a; g_keys[g_nkeys].to = b;
				g_nkeys++;
			}
		}
		s = strchr(s, ',');
		if (s) s++;
	}
}

/* Recording and replaying a played session.
 *   PS1_REC=<file>   play normally (keyboard / gamepad); the pad state of every
 *                    emulated frame is written to the file.
 *   PS1_PLAY=<file>  feed that file back, frame for frame. Past its end the pad
 *                    is idle, or PS1_KEYS takes over if given.
 * One sample is taken per emulated frame and used for every pad read in that
 * frame, so a replay gives the game exactly what the recording gave it. The
 * run must start from the same state (same disc, BIOS, memory card files,
 * PS1_ANALOG and PS1_REGION). Six bytes a frame: buttons (2), then the left
 * and right stick X and Y. */
static FILE *g_rec, *g_play;
static int g_recplay = -1;
static unsigned int g_rp_frame = 0xffffffffu;
static unsigned char g_rp_state[6] = { 0xff, 0xff, 0x80, 0x80, 0x80, 0x80 };   /* nothing pressed */

static void recplay_init(void)
{
	const char *r = getenv("PS1_REC"), *p = getenv("PS1_PLAY");
	g_recplay = 0;
	if (p && (g_play = fopen(p, "rb")) != NULL) g_recplay = 2;
	else if (r && (g_rec = fopen(r, "wb")) != NULL) g_recplay = 1;
}

static void pad_from_state(struct PadDataS *pad, const unsigned char *st)
{
	pad->controllerType = PSE_PAD_TYPE_ANALOGPAD;
	pad->buttonStatus = (unsigned short)(st[0] | (st[1] << 8));
	pad->leftJoyX = st[2]; pad->leftJoyY = st[3];
	pad->rightJoyX = st[4]; pad->rightJoyY = st[5];
}

static void pad1_live(struct PadDataS *pad, int *is_multitap);

void PAD1_readPort(struct PadDataS *pad, int *is_multitap)
{
	if (g_recplay < 0) recplay_init();
	if (g_recplay == 2) {                      /* replay */
		if (g_rp_frame != pc_frame_tick) {
			unsigned char st[6];
			long at = (long)pc_frame_tick * 6;
			g_rp_frame = pc_frame_tick;
			if (g_play && fseek(g_play, at, SEEK_SET) == 0 && fread(st, 1, 6, g_play) == 6)
				memcpy(g_rp_state, st, 6);
			else if (g_play) {
				printf("replay ended at frame %u\n", pc_frame_tick); fflush(stdout);
				fclose(g_play); g_play = NULL;
			}
		}
		if (g_play) {
			pad_from_state(pad, g_rp_state);
			if (is_multitap) *is_multitap = 0;
			return;
		}
	}
	if (g_recplay == 1) {                      /* record */
		if (g_rp_frame != pc_frame_tick) {
			static unsigned int written;
			pad1_live(pad, is_multitap);
			/* frames without a pad read repeat the previous sample */
			while (written < pc_frame_tick) { fwrite(g_rp_state, 1, 6, g_rec); written++; }
			g_rp_state[0] = (unsigned char)pad->buttonStatus;
			g_rp_state[1] = (unsigned char)(pad->buttonStatus >> 8);
			g_rp_state[2] = pad->leftJoyX;  g_rp_state[3] = pad->leftJoyY;
			g_rp_state[4] = pad->rightJoyX; g_rp_state[5] = pad->rightJoyY;
			fwrite(g_rp_state, 1, 6, g_rec); written++;
			fflush(g_rec);
			g_rp_frame = pc_frame_tick;
		}
		pad_from_state(pad, g_rp_state);
		if (is_multitap) *is_multitap = 0;
		return;
	}
	pad1_live(pad, is_multitap);
}

static void pad1_live(struct PadDataS *pad, int *is_multitap)
{
	XINPUT_STATE xs;
	unsigned short b;

	if (g_scripted < 0) script_init();
	if (g_scripted) {
		int i;
		b = 0xffff;
		pad->controllerType = PSE_PAD_TYPE_ANALOGPAD;
		pad->leftJoyX = pad->leftJoyY = 0x80;
		pad->rightJoyX = pad->rightJoyY = 0x80;
		for (i = 0; i < g_nkeys; i++) {
			if (pc_frame_tick < g_keys[i].from || pc_frame_tick > g_keys[i].to) continue;
			switch (g_keys[i].dkey) {
			case STICK_KEY + 0: pad->leftJoyX = 0x00; break;
			case STICK_KEY + 1: pad->leftJoyX = 0xff; break;
			case STICK_KEY + 2: pad->leftJoyY = 0x00; break;
			case STICK_KEY + 3: pad->leftJoyY = 0xff; break;
			case STICK_KEY + 4: pad->rightJoyX = 0x00; break;
			case STICK_KEY + 5: pad->rightJoyX = 0xff; break;
			case STICK_KEY + 6: pad->rightJoyY = 0x00; break;
			case STICK_KEY + 7: pad->rightJoyY = 0xff; break;
			default: b &= ~(1u << g_keys[i].dkey);
			}
		}
		pad->buttonStatus = b;
		if (is_multitap) *is_multitap = 0;
		return;
	}
	b = read_keyboard();   /* keyboard fallback (active-low) */

	pad->controllerType = PSE_PAD_TYPE_ANALOGPAD;   /* DualShock */
	pad->leftJoyX = pad->leftJoyY = 0x80;
	pad->rightJoyX = pad->rightJoyY = 0x80;

	if (XInputGetState(0, &xs) == ERROR_SUCCESS) {
		WORD w = xs.Gamepad.wButtons;
#define XB(mask, dkey) do { if (w & (mask)) b &= ~(1u << (dkey)); } while (0)
		XB(XINPUT_GAMEPAD_DPAD_UP,        DKEY_UP);
		XB(XINPUT_GAMEPAD_DPAD_DOWN,      DKEY_DOWN);
		XB(XINPUT_GAMEPAD_DPAD_LEFT,      DKEY_LEFT);
		XB(XINPUT_GAMEPAD_DPAD_RIGHT,     DKEY_RIGHT);
		XB(XINPUT_GAMEPAD_START,          DKEY_START);
		XB(XINPUT_GAMEPAD_BACK,           DKEY_SELECT);
		XB(XINPUT_GAMEPAD_A,              DKEY_CROSS);
		XB(XINPUT_GAMEPAD_B,              DKEY_CIRCLE);
		XB(XINPUT_GAMEPAD_X,              DKEY_SQUARE);
		XB(XINPUT_GAMEPAD_Y,              DKEY_TRIANGLE);
		XB(XINPUT_GAMEPAD_LEFT_SHOULDER,  DKEY_L1);
		XB(XINPUT_GAMEPAD_RIGHT_SHOULDER, DKEY_R1);
#undef XB
		if (xs.Gamepad.bLeftTrigger  > 40) b &= ~(1u << DKEY_L2);
		if (xs.Gamepad.bRightTrigger > 40) b &= ~(1u << DKEY_R2);
		pad->leftJoyX  = stick(xs.Gamepad.sThumbLX, 0);
		pad->leftJoyY  = stick(xs.Gamepad.sThumbLY, 1);   /* PS1 Y: up=small, XInput up=+ */
		pad->rightJoyX = stick(xs.Gamepad.sThumbRX, 0);
		pad->rightJoyY = stick(xs.Gamepad.sThumbRY, 1);
	}

	/* keyboard sticks, for playing without a gamepad: I J K L = left stick,
	 * T F G H = right stick (up, left, down, right) */
#define HELD(vk) (GetAsyncKeyState(vk) & 0x8000)
	if (HELD('J')) pad->leftJoyX = 0x00;  if (HELD('L')) pad->leftJoyX = 0xff;
	if (HELD('I')) pad->leftJoyY = 0x00;  if (HELD('K')) pad->leftJoyY = 0xff;
	if (HELD('F')) pad->rightJoyX = 0x00; if (HELD('H')) pad->rightJoyX = 0xff;
	if (HELD('T')) pad->rightJoyY = 0x00; if (HELD('G')) pad->rightJoyY = 0xff;
#undef HELD

	pad->buttonStatus = b;
	if (is_multitap) *is_multitap = 0;
}

void PAD2_readPort(struct PadDataS *pad, int *is_multitap)
{
	pad->controllerType = 0;         /* no controller in port 2 */
	pad->buttonStatus = 0xffff;
	if (is_multitap) *is_multitap = 0;
}
