/* Exercise the production monitor thread with a simulated SMBus. */
#include <windows.h>
#include <stdio.h>
#define XBOX_FAN_MOCK
static int cpu = 32, board = 30, mode, speed = 12, writes, failed, bad;
static LONG WINAPI HalReadSMBusValue(UCHAR device, UCHAR reg, BOOLEAN word, ULONG *data)
{
    if (word || device != 0x20 || (reg != 9 && reg != 10 && reg != 16)) ++bad;
    if (reg == failed) return -1;
    *data = reg == 9 ? cpu : reg == 10 ? board : speed;
    return 0;
}
static LONG WINAPI HalWriteSMBusValue(UCHAR device, UCHAR reg, BOOLEAN word, ULONG data)
{
    if (word || device != 0x20 || (reg != 5 && reg != 6) || data > 50 ||
        (reg == 5 && data > 1)) ++bad;
    ++writes;
    if (reg == failed) return -1;
    if (reg == 5) mode = data;
    else speed = data;
    return 0;
}
#include "../../xbox/xbox_fan.c"

#define CHECK(c) do {if (!(c)) {printf("Fan line %d failed %s\n",__LINE__,#c);return 1;}}while(0)
static void tap(unsigned buttons)
{
    xbox_fan_pad(buttons);
    xbox_fan_pad(0);
}

int main(void)
{
    int i;
    xbox_fan_view v;
    xbox_fan_start(FAN_AUTO);
    CHECK(!xbox_fan_snapshot(&v) && !fan.thread && !writes);
    CHECK(!xbox_fan_pad(FAN_APPLY));
    xbox_fan_pad(0);
    tap(FAN_OPEN);
    tap(FAN_LEFT);
    CHECK(xbox_fan_snapshot(&v) && v.selected == FAN_AUTO && !writes);
    for (i = 0; i <= 100; i += 10) {
        int n = writes;
        CHECK(xbox_fan_pad(FAN_RIGHT));
        CHECK(xbox_fan_pad(FAN_RIGHT)); /* held, not a second step */
        xbox_fan_pad(0);
        CHECK(xbox_fan_snapshot(&v) && v.selected == i && n == writes);
        tap(FAN_APPLY);
        if (i < 20) {
            CHECK(xbox_fan_snapshot(&v) && v.confirm && n == writes);
            tap(FAN_APPLY);
        }
        CHECK(xbox_fan_snapshot(&v) && !v.confirm && v.active == i);
        CHECK(fan.thread && mode == 1 && speed == i/2);
    }
    tap(FAN_RIGHT);
    CHECK(xbox_fan_snapshot(&v) && v.selected == 100);
    tap(FAN_LEFT);
    tap(FAN_CLOSE);
    CHECK(!xbox_fan_snapshot(&v) && mode && speed == 50);
    tap(FAN_OPEN);
    CHECK(xbox_fan_snapshot(&v) && v.selected == 100 && v.drive == 100);
    tap(FAN_SYSTEM);
    CHECK(xbox_fan_snapshot(&v) && v.active == FAN_AUTO && !mode);
    xbox_fan_stop();
    xbox_fan_stop();
    CHECK(!mode && !bad);

    /* A launch preset must wait until the first presentation. */
    i = writes;
    xbox_fan_start(0);
    CHECK(writes == i);
    CHECK(xbox_fan_snapshot(&v) && v.confirm && v.open && writes == i && !mode);
    xbox_fan_pad(0);
    tap(FAN_APPLY);
    CHECK(mode && !speed);
    EnterCriticalSection(&fan.lock);
    cpu = 50;
    LeaveCriticalSection(&fan.lock);
    /* No main-thread poll. The worker must independently hand control back. */
    Sleep(1500);
    CHECK(xbox_fan_snapshot(&v) && !mode && v.active == FAN_AUTO && v.notice);
    tap(FAN_APPLY);
    tap(FAN_APPLY);
    CHECK(xbox_fan_snapshot(&v) && !mode && v.active == FAN_AUTO);
    EnterCriticalSection(&fan.lock);
    cpu = 40;
    board = 45;
    apply(10);
    CHECK(!mode);
    board = 30;
    apply(20);
    CHECK(mode && speed == 10);
    cpu = 60;
    monitor_once();
    CHECK(!mode);
    cpu = 35;
    failed = 9;
    apply(50);
    CHECK(!mode);
    failed = 0;
    apply(30);
    CHECK(mode);
    failed = 10;
    monitor_once();
    CHECK(!mode);
    failed = 6;
    apply(70);
    CHECK(!mode && fan.active == FAN_AUTO);
    failed = 0;
    apply(10);
    failed = 5;
    release_fan(NULL);
    CHECK(fan.active == FAN_UNCERTAIN && speed == 50);
    failed = 0;
    monitor_once();
    CHECK(!mode && fan.active == FAN_AUTO);
    apply(40);
    fan.last_frame = GetTickCount() - 5001u;
    monitor_once();
    CHECK(!mode && fan.active == FAN_AUTO);
    LeaveCriticalSection(&fan.lock);
    xbox_fan_stop();

    xbox_fan_start(80);
    CHECK(!mode);
    xbox_fan_snapshot(&v);
    CHECK(mode && speed == 40);
    xbox_fan_disconnect();
    CHECK(!mode);
    xbox_fan_stop();
    xbox_fan_start(100);
    xbox_fan_snapshot(&v);
    CHECK(mode && speed == 50);
    xbox_fan_stop();
    CHECK(!mode && !bad);
    puts("Fan steps, confirmation, hardware faults, watchdog, thermal limits and restoration passed");
    return 0;
}
