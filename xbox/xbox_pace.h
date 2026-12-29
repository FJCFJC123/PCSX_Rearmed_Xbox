#ifndef XBOX_PACE_H
#define XBOX_PACE_H

/* Lightrec charges this percentage of the normal cycles per instruction.
 * Timers, refresh rate and the Xbox hardware clock are unchanged. */
static __inline int xbox_cycle_cost(int interpreter, int speed)
{
    if (interpreter) return 100;
    switch (speed) {
    case 1: return 80;
    case 2: return 67;
    case 3: return 60;
    case 4: return 175;  /* PCSX-ReARMed default, 100/175 of Normal's instruction rate */
    default: return 100;
    }
}

#ifdef __cplusplus
/* Count flips and emulated VBlanks over the very same wall-time window.
 * The first presentation is the baseline. Unsigned elapsed time handles
 * GetTickCount rollover and a long stretch with no presents. */
struct PaceMeter {
    unsigned start, base, count, fps, vbl;
    bool active;
    void present(unsigned now, unsigned total) {
        if (!active) {
            active = true;
            start = now;
            base = total;
            count = 0;
            return;
        }
        ++count;
        unsigned ms = now - start;
        if (ms < 500) return;
        fps = (count * 1000u + ms / 2) / ms;
        vbl = ((total - base) * 1000u + ms / 2) / ms;
        start = now;
        base = total;
        count = 0;
    }
};
#endif
#endif
