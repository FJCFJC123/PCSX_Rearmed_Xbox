/* Opt-in Xbox profiler experiment for Driver 2 US disc 1. No core headers.
 * At two call sites the game loops on VSync(-1) until two blanks elapse.
 * Recheck the actual hardware read pattern before advancing whole iterations.
 * See docs/DRIVER2.md for scope, timing assumptions and replay checks. */
#ifndef XBOX_DRIVER2_WAIT_H
#define XBOX_DRIVER2_WAIT_H

struct d2_wait_state {
    unsigned enabled, last, caller, status, timer, phase, streak;
};

extern struct d2_wait_state xp_d2_wait;

static __inline void d2_wait_init(struct d2_wait_state *w, const char *disc, unsigned disallow)
{
    const char *id = "SLUS01161";
    unsigned i;
    w->enabled = w->last = w->caller = w->status = w->timer = w->phase = w->streak = 0;
    if (disallow || !disc) return;
    for (i = 0; id[i]; ++i)
        if (disc[i] != id[i]) return;
    w->enabled = disc[i] == 0;
}

/* 0 = no match, 1/2 = awaiting first/second Timer 1 read,
 * 3 = both returned the same value at the expected cycle. */
static __inline unsigned d2_wait_step(struct d2_wait_state *w, unsigned addr, unsigned op,
    unsigned value, unsigned cycle, unsigned next, const unsigned *gpr, int blocked)
{
    unsigned caller, repeats, room;
    if (!w->enabled) return 0;
    if (!blocked && addr == 0x1f801110 && op == 0x8ca20000 && cycle - w->last == 9) {
        if (w->phase == 1) { w->timer = value; w->phase = 2; return 0; }
        if (w->phase == 2 && value == w->timer) { w->phase = 3; return 0; }
    }
    if (blocked || addr != 0x1f801814 || op != 0x8c500000 ||
        !gpr || gpr[4] != 0xffffffffu || gpr[5] != 0x1f801110 ||
        gpr[2] != 0x1f801814 || (gpr[31] != 0x5c118 && gpr[31] != 0x5c3ac)) {
        w->phase = w->streak = 0;
        return 0;
    }
    caller = gpr[31];
    if (w->phase == 3 && w->caller == caller && cycle - w->last == 41 && w->status == value)
        w->streak++;
    else
        w->streak = 0;
    w->phase = 1;
    w->last = cycle;
    w->status = value;
    w->caller = caller;
    /* No wrap, no pending deadline and no advance to the event itself.
     * Leave three normal iterations for guest register and stack updates. */
    if (w->streak < 2 || next <= cycle) return 0;
    room = next - cycle;
    if (room < 4 * 41 || room >= 1000000) return 0;
    repeats = room / 41 - 3;
    w->phase = w->streak = 0;
    return repeats > 256 ? 256 : repeats;
}
#endif
