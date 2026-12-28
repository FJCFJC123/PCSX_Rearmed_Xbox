/* Run the real pad and recording paths with stub XInput and a deterministic clock. */
#define PSX_PROFILE
#define XP_HOST_TEST
#define XP_BUILD controls
#include "../../xbox/xbox_profile.c"

typedef unsigned short WORD;
typedef short SHORT;
typedef unsigned char BYTE;
typedef unsigned long DWORD;
typedef void *HANDLE;
typedef struct {
    struct {
        WORD wButtons;
        BYTE bAnalogButtons[8];
        SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY;
    } Gamepad;
} XINPUT_STATE;

struct PadDataS {
    WORD buttonStatus;
    BYTE leftJoyX, leftJoyY, rightJoyX, rightJoyY, controllerType;
};
enum { DKEY_SELECT, DKEY_L3, DKEY_R3, DKEY_START, DKEY_UP, DKEY_RIGHT, DKEY_DOWN,
       DKEY_LEFT, DKEY_L2, DKEY_R2, DKEY_L1, DKEY_R1, DKEY_TRIANGLE, DKEY_CIRCLE,
       DKEY_CROSS, DKEY_SQUARE };
enum { XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y,
       XINPUT_GAMEPAD_BLACK, XINPUT_GAMEPAD_WHITE, XINPUT_GAMEPAD_LEFT_TRIGGER,
       XINPUT_GAMEPAD_RIGHT_TRIGGER };
enum { XINPUT_GAMEPAD_DPAD_UP=1, XINPUT_GAMEPAD_DPAD_DOWN=2,
       XINPUT_GAMEPAD_DPAD_LEFT=4, XINPUT_GAMEPAD_DPAD_RIGHT=8,
       XINPUT_GAMEPAD_START=16, XINPUT_GAMEPAD_BACK=32,
       XINPUT_GAMEPAD_LEFT_THUMB=64, XINPUT_GAMEPAD_RIGHT_THUMB=128 };
enum { PSE_PAD_TYPE_ANALOGPAD=7, XDEVICE_PORT0_MASK=1, ERROR_SUCCESS=0 };

static XINPUT_STATE input_state;
static int cycles, polls, inits, opens, closes, resets, disconnected;
#define XInitDevices(a,b) (++inits)
#define XGetDevices(type) (disconnected ? 0 : XDEVICE_PORT0_MASK)
#define XInputOpen(type,port,slot,params) (++opens, (HANDLE)&input_state)
#define XInputClose(h) (++closes)
#define GetTickCount() ((DWORD)(sim_us/1000))
static DWORD XInputGetState(HANDLE h, XINPUT_STATE *s)
{
    ++polls;
    sim_us += 20;
    if (disconnected || h != &input_state) return 1;
    *s = input_state;
    return ERROR_SUCCESS;
}
void xbox_dx8_overlay_cycle(void) { ++cycles; }
/* Use the same input state machine as the title. The separate monitor
 * test runs real Win32 synchronization with a simulated bus. */
#define XBOX_FAN_TEST
#define XBOX_FAN_MOCK
typedef unsigned char UCHAR;
typedef unsigned long ULONG;
typedef int CRITICAL_SECTION;
#define ZeroMemory(p,n) memset(p, 0, n)
#define InitializeCriticalSection(p) ((void)0)
#define EnterCriticalSection(p) ((void)0)
#define LeaveCriticalSection(p) ((void)0)
#define DeleteCriticalSection(p) ((void)0)
#define SetEvent(p) ((void)0)
#define CloseHandle(p) ((void)0)
#define WaitForSingleObject(h,n) ((void)0)
#ifndef FALSE
#define FALSE 0
#endif
static int test_monitor_ok = 1, manual, duty;
static int HalReadSMBusValue(UCHAR device, UCHAR reg, int word, ULONG *data)
{
    (void)device; (void)word;
    *data = reg == 16 ? duty : 35;
    return 0;
}
static int HalWriteSMBusValue(UCHAR device, UCHAR reg, int word, ULONG data)
{
    (void)device; (void)word;
    if (reg == 5) manual = data;
    if (reg == 6) duty = data;
    return 0;
}
#include "../../xbox/xbox_fan.c"
void xbox_soft_reset(void) { xbox_fan_stop(); ++resets; }
#include "../../xbox/xbox_input.c"

xbox_gui_settings_t g_gui_settings;

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); return 1; } } while (0)
static void boundary(WORD keys)
{
    sim_us += 16647;
    input_state.Gamepad.wButtons = keys;
    xbox_profile_poll_pad();
    xp_boundary();
}

int main(void)
{
    struct PadDataS pad;
    const WORD left = XINPUT_GAMEPAD_LEFT_THUMB, right = XINPUT_GAMEPAD_RIGHT_THUMB;
    g_gui_settings.diag_overlay = 1;
    destination = "controls.csv";
    xp_init("CONTROLS", 0, 0, 0, 0, 1, 0, 0, 0, 64);
    xbox_profile_take_pad(&input_state);
    input_state.Gamepad.wButtons = XINPUT_GAMEPAD_BACK;
    PAD1_readPort(&pad, NULL);
    CHECK(pad.buttonStatus == 0xfffe);
    boundary(XINPUT_GAMEPAD_BACK);
    CHECK(!xp_recording && !cycles && !inits && !opens && polls == 1);
    boundary(0);
    boundary(right);
    CHECK(xp_recording && !xp_done && !cycles);
    boundary(right);
    CHECK(xp_recording && xp_done == 1 && !frames[0].events.pad_reads && frames[0].time[XP_input] == 20);
    boundary(0);
    boundary(left);
    boundary(left);
    CHECK(cycles == 1 && xp_recording);
    input_state.Gamepad.sThumbLX = 16384;
    input_state.Gamepad.sThumbRY = 16384;
    input_state.Gamepad.bAnalogButtons[XINPUT_GAMEPAD_A] = 128;
    PAD1_readPort(&pad, NULL);
    CHECK(pad.buttonStatus == (0xffff ^ (1u << DKEY_CROSS)));
    CHECK(pad.leftJoyX == 192 && pad.rightJoyY == 64);
    boundary(left);
    CHECK(cycles == 1 && polls == 8 && frames[4].events.pad_reads == 1);
    boundary(0);
    input_state.Gamepad.bAnalogButtons[XINPUT_GAMEPAD_A] = 0;
    input_state.Gamepad.wButtons = right;
    PAD1_readPort(&pad, NULL);
    PAD1_readPort(&pad, NULL);
    CHECK(pad.buttonStatus == 0xffff);
    boundary(right);
    CHECK(!xp_recording && !xp_error && opened == 1 && xp_done == 7 && polls == 11);
    boundary(right);
    CHECK(!xp_recording && cycles == 1);
    disconnected = 1;
    boundary(0);
    boundary(0);
    CHECK(closes == 1 && !opens && cycles == 1);
    disconnected = 0;
    boundary(left);
    CHECK(cycles == 2 && opens == 1 && !xp_recording);
    boundary(0);
    boundary(right);
    CHECK(xp_recording && cycles == 2 && !resets && !inits);
    boundary(0);
    xp_finish();
    CHECK(opened == 2 && !xp_error);
    /* Leave the recorder armed in this test to catch accidental clicks
     * even if the boot gate were bypassed. Neither stick is reserved. */
    g_gui_settings.diag_overlay=0;
    xp_init("CONTROLS", 0, 0, 0, 0, 1, 0, 0, 0, 64);
    {
        unsigned i;
        const WORD buttons[]={0, left, 0, right, 0, left|right, left|right, 0};
        int before=polls;
        for (i=0;i<sizeof(buttons)/sizeof(buttons[0]);++i) {
            WORD w=buttons[i];
            input_state.Gamepad.wButtons=w;
            PAD1_readPort(&pad,NULL);
            CHECK(!!(pad.buttonStatus & (1u << DKEY_L3)) == !(w & left));
            CHECK(!!(pad.buttonStatus & (1u << DKEY_R3)) == !(w & right));
            CHECK(pad.leftJoyX==192 && pad.rightJoyY==64);
            boundary(w);
            boundary(w);
            CHECK(!xp_recording && !requested && cycles==2 && opened==2);
        }
        CHECK(polls==before+8);
    }
    {
        xbox_fan_view view;
        BYTE *a = input_state.Gamepad.bAnalogButtons;
        xbox_fan_start(FAN_AUTO);
        a[XINPUT_GAMEPAD_WHITE] = a[XINPUT_GAMEPAD_BLACK] = 255;
        input_state.Gamepad.wButtons = XINPUT_GAMEPAD_BACK;
        PAD1_readPort(&pad, NULL);
        CHECK(pad.buttonStatus == 0xffff && pad.leftJoyX == 128);
        CHECK(xbox_fan_snapshot(&view) && view.open && !resets);
        a[XINPUT_GAMEPAD_WHITE] = a[XINPUT_GAMEPAD_BLACK] = 0;
        input_state.Gamepad.wButtons = 0;
        PAD1_readPort(&pad, NULL);
        /* The controller still works in a cutscene with no guest reads. */
        boundary(0);
        boundary(XINPUT_GAMEPAD_DPAD_RIGHT);
        boundary(XINPUT_GAMEPAD_DPAD_RIGHT);
        boundary(XINPUT_GAMEPAD_DPAD_RIGHT);
        CHECK(xbox_fan_snapshot(&view) && view.selected == 0 && !manual);
        PAD1_readPort(&pad, NULL);
        CHECK(view.selected == 0 && pad.buttonStatus == 0xffff);
        input_state.Gamepad.wButtons = 0;
        PAD1_readPort(&pad, NULL);
        a[XINPUT_GAMEPAD_A] = 255;
        PAD1_readPort(&pad, NULL);
        PAD1_readPort(&pad, NULL);
        CHECK(!manual && xbox_fan_snapshot(&view) && view.confirm);
        a[XINPUT_GAMEPAD_A] = 0;
        PAD1_readPort(&pad, NULL);
        test_monitor_ok = 0;
        a[XINPUT_GAMEPAD_A] = 255;
        PAD1_readPort(&pad, NULL);
        CHECK(!manual && xbox_fan_snapshot(&view) && view.notice);
        test_monitor_ok = 1;
        a[XINPUT_GAMEPAD_A] = 0;
        PAD1_readPort(&pad, NULL);
        input_state.Gamepad.wButtons = XINPUT_GAMEPAD_DPAD_LEFT;
        PAD1_readPort(&pad, NULL);
        CHECK(xbox_fan_snapshot(&view) && view.selected == FAN_AUTO);
        input_state.Gamepad.wButtons = 0;
        a[XINPUT_GAMEPAD_B] = 255;
        PAD1_readPort(&pad, NULL);
        PAD1_readPort(&pad, NULL);
        CHECK(pad.buttonStatus == 0xffff && !fan.open);
        a[XINPUT_GAMEPAD_B] = 0;
        PAD1_readPort(&pad, NULL);
        input_state.Gamepad.wButtons = XINPUT_GAMEPAD_BACK;
        PAD1_readPort(&pad, NULL);
        CHECK(pad.buttonStatus == 0xfffe && pad.leftJoyX == 192);
        input_state.Gamepad.wButtons = 0;
        xbox_fan_stop();
        xbox_fan_start(70);
        xbox_fan_snapshot(&view);
        CHECK(manual && duty == 35);
    }
    input_state.Gamepad.bAnalogButtons[XINPUT_GAMEPAD_LEFT_TRIGGER]=255;
    input_state.Gamepad.bAnalogButtons[XINPUT_GAMEPAD_RIGHT_TRIGGER]=255;
    input_state.Gamepad.bAnalogButtons[XINPUT_GAMEPAD_WHITE]=255;
    input_state.Gamepad.bAnalogButtons[XINPUT_GAMEPAD_BLACK]=255;
    PAD1_readPort(&pad,NULL);
    CHECK(!resets);
    sim_us+=1000000;
    PAD1_readPort(&pad,NULL);
    CHECK(resets==1 && !xp_recording && cycles==2 && !manual);
    xp_finish();
    CHECK(opened==2);
    puts("Controller passed debug clicks, game L3/R3, reset, fallback, reconnect and CSV");
    return 0;
}
