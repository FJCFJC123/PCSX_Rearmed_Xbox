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

void PAD1_readPort(struct PadDataS *pad, int *is_multitap)
{
	XINPUT_STATE xs;
	unsigned short b = read_keyboard();   /* keyboard fallback (active-low) */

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

	pad->buttonStatus = b;
	if (is_multitap) *is_multitap = 0;
}

void PAD2_readPort(struct PadDataS *pad, int *is_multitap)
{
	pad->controllerType = 0;         /* no controller in port 2 */
	pad->buttonStatus = 0xffff;
	if (is_multitap) *is_multitap = 0;
}
