/* The main thread owns the controls. A separate, low-frequency monitor can
 * release a manual request even if guest execution or rendering stalls.
 * No thread, timer or bus traffic on an untouched Auto session. */
#ifndef XBOX_FAN_MOCK
#include <xtl.h>
extern LONG WINAPI HalReadSMBusValue(UCHAR, UCHAR, BOOLEAN, ULONG *);
extern LONG WINAPI HalWriteSMBusValue(UCHAR, UCHAR, BOOLEAN, ULONG);
#endif
#include "xbox_fan.h"

enum { SMC = 0x20, MODE = 0x05, SPEED = 0x06, CPU_C = 0x09,
       BOARD_C = 0x0a, FAN_DRIVE = 0x10 };
static struct {
    int ready, open, selected, confirm, release, pending;
    unsigned prev;
    CRITICAL_SECTION lock;
    HANDLE stop, thread;
    /* Access below under lock while the monitor exists. */
    int active, cpu, board, drive;
    DWORD last_frame, measured, notice_time;
    const char *notice;
} fan;

static int smc_read(UCHAR reg)
{
    ULONG data = 0;
    if (HalReadSMBusValue(SMC, reg, FALSE, &data) != 0) return -1;
    return (int)(data & 255);
}
static int smc_write(UCHAR reg, int value)
{
    return HalWriteSMBusValue(SMC, reg, FALSE, (ULONG)value) == 0;
}

static void notify(const char *text)
{
    fan.notice = text;
    fan.notice_time = GetTickCount();
}

/* If manual mode might still be active, request maximum cooling and keep
 * trying to release it. Do not report Auto after a failed SMBus command. */
static void release_fan(const char *reason)
{
    if (fan.active != FAN_AUTO) {
        if (fan.active < 20) smc_write(SPEED, 50);
        if (!smc_write(MODE, 0)) {
            smc_write(SPEED, 50);
            fan.active = FAN_UNCERTAIN;
            notify("FAN ERROR / RETRYING AUTO");
            return;
        }
        fan.active = FAN_AUTO;
        fan.drive = -1;
    }
    notify(reason);
}

static void measure(void)
{
    int raw;
    fan.cpu = smc_read(CPU_C);
    fan.board = smc_read(BOARD_C);
    raw = smc_read(FAN_DRIVE);
    fan.drive = raw >= 0 && raw <= 50 ? raw * 2 : -1;
    fan.measured = GetTickCount();
}

/* Conservative application policy in C, not a claim about the console's
 * shutdown limits. Low duty may stall a fan. Never resume it automatically. */
static const char *guard(int pct)
{
    if (fan.cpu <= 0 || fan.board <= 0 || fan.cpu > 110 || fan.board > 110)
        return "SENSOR ERROR / AUTO";
    if ((pct < 20 && (fan.cpu >= 50 || fan.board >= 45)) ||
        (pct < 100 && (fan.cpu >= 60 || fan.board >= 55)))
        return "TEMP LIMIT / AUTO";
    return NULL;
}

static void monitor_once(void)
{
    const char *reason;
    if (fan.active == FAN_AUTO) return;
    if (fan.active == FAN_UNCERTAIN) {
        release_fan("AUTO RESTORED");
        return;
    }
    if (GetTickCount() - fan.last_frame >= 5000u) {
        release_fan("NO FRAMES / AUTO");
        return;
    }
    measure();
    reason = guard(fan.active);
    if (reason) release_fan(reason);
}

#ifndef XBOX_FAN_TEST
static DWORD WINAPI monitor_thread(void *unused)
{
    DWORD wait;
    (void)unused;
    for (;;) {
        wait = WaitForSingleObject(fan.stop, 1000);
        if (wait == WAIT_OBJECT_0) break;
        EnterCriticalSection(&fan.lock);
        if (wait == WAIT_TIMEOUT) monitor_once();
        else release_fan("MONITOR ERROR / AUTO");
        LeaveCriticalSection(&fan.lock);
        if (wait != WAIT_TIMEOUT) return 1;
    }
    return 0;
}
static int ensure_monitor(void)
{
    if (fan.thread) return WaitForSingleObject(fan.thread, 0) == WAIT_TIMEOUT;
    fan.stop = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!fan.stop) return 0;
    fan.thread = CreateThread(NULL, 16384, monitor_thread, NULL, 0, NULL);
    if (!fan.thread) { CloseHandle(fan.stop); fan.stop = NULL; return 0; }
    return 1;
}
#else
static int ensure_monitor(void) { return test_monitor_ok; }
#endif

static void apply(int pct)
{
    const char *reason;
    if (pct == FAN_AUTO) {
        release_fan("AUTO");
        return;
    }
    if (pct < 0 || pct > 100 || pct % 10 || !ensure_monitor()) {
        release_fan("MONITOR ERROR / AUTO");
        return;
    }
    measure();
    reason = guard(pct);
    if (reason) { release_fan(reason); return; }
    fan.last_frame = GetTickCount();
    /* PIC uses 0..50, one unit per 2%. Prime the target before enabling
     * custom mode and resend after switching for PIC revisions that latch it. */
    fan.active = FAN_UNCERTAIN;
    if (!smc_write(SPEED, pct / 2) || !smc_write(MODE, 1) ||
        !smc_write(SPEED, pct / 2)) {
        release_fan("FAN WRITE ERROR / AUTO");
        return;
    }
    fan.active = pct;
    fan.drive = -1;
    notify(NULL);
}

void xbox_fan_start(int preset)
{
    if (fan.ready) return;
    ZeroMemory(&fan, sizeof(fan));
    InitializeCriticalSection(&fan.lock);
    fan.ready = 1;
    fan.active = FAN_AUTO;
    fan.drive = fan.cpu = fan.board = -1;
    /* Delay until the first emulated image. The launcher and CHD preload
     * never run under a manual override. */
    fan.pending = preset >= 0 && preset <= 100 && !(preset % 10) ? preset : FAN_AUTO;
}

void xbox_fan_stop(void)
{
    int i;
    if (!fan.ready) return;
    if (fan.thread) {
        SetEvent(fan.stop);
        WaitForSingleObject(fan.thread, INFINITE);
        CloseHandle(fan.thread);
        CloseHandle(fan.stop);
    }
    for (i = 0; i < 3 && fan.active != FAN_AUTO; ++i)
        release_fan(NULL);
    DeleteCriticalSection(&fan.lock);
    fan.ready = 0;
}

void xbox_fan_disconnect(void)
{
    if (!fan.ready) return;
    fan.prev = fan.open = fan.confirm = fan.release = 0;
    fan.pending = FAN_AUTO;
    EnterCriticalSection(&fan.lock);
    if (fan.active != FAN_AUTO) release_fan("PAD LOST / AUTO");
    LeaveCriticalSection(&fan.lock);
}

int xbox_fan_pad(unsigned buttons)
{
    unsigned edge;
    if (!fan.ready) return 0;
    edge = buttons & ~fan.prev;
    fan.prev = buttons;
    if (fan.release) {
        if (!buttons) fan.release = 0;
        return 1;
    }
    if (!fan.open && !(edge & FAN_OPEN)) return 0;
    if (!edge) return 1;
    EnterCriticalSection(&fan.lock);
    if (!fan.open) {
        fan.pending = FAN_AUTO;
        fan.open = fan.release = 1;
        fan.confirm = 0;
        fan.selected = fan.active < 0 ? FAN_AUTO : fan.active;
        measure();
    } else if (edge & (FAN_CLOSE | FAN_OPEN)) {
        fan.open = fan.confirm = 0;
        fan.release = 1;
    } else if (edge & FAN_SYSTEM) {
        fan.selected = FAN_AUTO;
        fan.confirm = 0;
        apply(FAN_AUTO);
    } else if (edge & (FAN_LEFT | FAN_RIGHT)) {
        fan.confirm = 0;
        fan.selected = xbox_fan_step(fan.selected, !!(buttons & FAN_RIGHT) - !!(buttons & FAN_LEFT));
    } else if (edge & FAN_APPLY) {
        if (fan.selected >= 0 && fan.selected < 20 && !fan.confirm)
            fan.confirm = 1;
        else {
            fan.confirm = 0;
            apply(fan.selected);
        }
    }
    LeaveCriticalSection(&fan.lock);
    return 1;
}

int xbox_fan_snapshot(xbox_fan_view *view)
{
    DWORD now;
    int visible;
    if (!fan.ready) return 0;
    if (fan.pending == FAN_AUTO && !fan.thread && !fan.open && !fan.notice) return 0;
    EnterCriticalSection(&fan.lock);
    now = GetTickCount();
    fan.last_frame = now;
    if (fan.notice && now - fan.notice_time > 5000u && fan.active != FAN_UNCERTAIN)
        fan.notice = NULL;
    if (fan.pending != FAN_AUTO) {
        int pct = fan.pending;
        fan.pending = FAN_AUTO;
        if (pct < 20) {
            fan.selected = pct;
            fan.open = fan.release = fan.confirm = 1;
            measure();
        } else apply(pct);
    }
    if (fan.open && GetTickCount() - fan.measured >= 1000u) measure();
    visible = fan.open || fan.notice != NULL;
    if (visible) {
        view->open = fan.open;
        view->selected = fan.selected;
        view->active = fan.active;
        view->cpu = fan.cpu;
        view->board = fan.board;
        view->drive = fan.drive;
        view->notice = fan.notice;
        view->confirm = fan.confirm;
    }
    LeaveCriticalSection(&fan.lock);
    return visible;
}
