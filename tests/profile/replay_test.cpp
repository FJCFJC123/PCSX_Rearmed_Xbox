/* Production replay indices and fence polling with a nonblocking mock. */
#include <assert.h>
#include <stdio.h>
typedef unsigned DWORD;
static unsigned xp_capture_id;
struct { unsigned open_checks, open_pending, end_checks, end_pending; } xp_events;
static struct Mock {
    DWORD latest, completed;
    DWORD InsertFence() { return ++latest; }
    bool IsFencePending(DWORD fence) {
        assert(fence == latest);
        return fence > completed;
    }
} mock, *g_dev = &mock;
#define RT_CMD 2048
static struct { int start, type; } g_rtcmd[RT_CMD];
static int g_rtcmdn, g_rt_upn;
#include "replay_under_test.h"
int main()
{
    marker.first_draw(); marker.close_frame();
    marker.first_draw(); marker.first_draw();
    mock.completed=1;
    marker.close_frame();
    assert(xp_events.open_checks==1 && xp_events.open_pending==1);
    assert(xp_events.end_checks==1 && !xp_events.end_pending);
    ++xp_capture_id;
    marker.first_draw(); marker.close_frame();
    assert(xp_events.open_checks==1 && xp_events.end_checks==1);
    marker.close_frame();
    assert(xp_events.end_checks==2 && xp_events.end_pending==1);
    for (int frame=0; frame<3000; ++frame) {
        reset_replay();
        int n = frame < 5 ? RT_CMD : (frame*61)%RT_CMD;
        for (int i=0; i<n; ++i) {
            int type = frame==0 ? 0 : frame==1 ? 1 : frame==2 ? 2 :
                       ((i*53+frame)%7 < 2 ? 1+(i&1) : 0);
            g_rtcmd[i].type=type;
            g_rtcmd[i].start=12345+i;
            if (type) link_persist(i);
            ++g_rtcmdn;
        }
        for (int full=0; full<=1; ++full) {
            int j=replay_first(full);
            for (int i=0; i<n; ++i) {
                if (!g_rtcmd[i].type) assert(g_rtcmd[i].start==12345+i);
                if (!full && !g_rtcmd[i].type) continue;
                assert(j==i);
                j=replay_next(j,full);
            }
            assert(j>=n);
        }
    }
    puts("Replay order, capacity, reset and fence ownership passed");
    return 0;
}
