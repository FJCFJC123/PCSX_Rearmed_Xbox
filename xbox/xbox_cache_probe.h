/* Observation only. Included after the three cache arrays in xbox_gpu_dx8_glue.c.
 * A remembered key follows the content, even when its old slot is reused.
 * All state is local to a recording and all writes are in PS1 VRAM words. */
#ifndef XBOX_CACHE_PROBE_H
#define XBOX_CACHE_PROBE_H

enum { PROBE_OUTSIDE, PROBE_MASKED, PROBE_TOUCHED };
enum { PROBE_BROAD, PROBE_WRITTEN, PROBE_EVICTED };
#define PROBE_HISTORY 128
struct probe_pending { unsigned key, reason; };
static struct probe_pending probe_lost[PROBE_HISTORY];
static unsigned probe_count, probe_next, probe_epoch;

static void probe_sync(void)
{
    if (probe_epoch != xp_capture_id) {
        probe_epoch = xp_capture_id;
        probe_next = probe_count = 0;
    }
}

/* Test a circular half-open write interval relative to a page's origin.
 * In each dimension the remap fixes only masked bits. The unmasked bits
 * cover all choices, so this tests the exact set reached by the decoder. */
static int probe_axis(unsigned start, unsigned length, unsigned period,
                      unsigned base, unsigned span, unsigned mask, unsigned bits)
{
    unsigned lo, hi, i;
    if (!length) return PROBE_OUTSIDE;
    if (length >= period) return PROBE_TOUCHED;
    lo = (start - base) & (period - 1);
    hi = lo + length;
    if (!mask) return (lo < span || hi > period) ? PROBE_TOUCHED : PROBE_OUTSIDE;
    if (lo >= span && hi <= period) return PROBE_OUTSIDE;
    /* A wrapped interval can intersect both ends of the page. */
    for (i = lo; i < hi && i < span; ++i)
        if ((i & mask) == bits) return PROBE_TOUCHED;
    if (hi > period)
        for (i = 0; i < hi - period && i < span; ++i)
            if ((i & mask) == bits) return PROBE_TOUCHED;
    return PROBE_MASKED;
}

static int probe_page(unsigned key, int x, int y, int w, int h)
{
    unsigned win = key >> 9, shift = (key & 128) ? 1 : 2;
    int a, b;
    if (w <= 0 || h <= 0) return PROBE_OUTSIDE;
    a = probe_axis(x, w, 1024, (key & 15) * 64, 256 >> shift,
                   TEXWIN_MX(win) >> shift, TEXWIN_OX(win) >> shift);
    if (!a) return PROBE_OUTSIDE;
    b = probe_axis(y, h, 512, (key & 16) * 16, 256,
                   TEXWIN_MY(win), TEXWIN_OY(win));
    return a < b ? a : b;
}

/* Bit 5/6 set primitive blending, not P8 texels. E2 offset bits outside
 * the mask also have no effect on the decoded indices. Compare only. */
static unsigned probe_identity(unsigned key)
{
    unsigned win = key >> 9;
    return (key & 0x19fu) | (((win & 1023u) | (win & (win << 10))) << 9);
}

static void probe_remember(unsigned key, unsigned reason)
{
    unsigned i;
    if (probe_count < PROBE_HISTORY) i = probe_count++;
    else {
        i = probe_next++ % PROBE_HISTORY;
        XP_INC(idx_history_lost);
    }
    probe_lost[i].key = key;
    probe_lost[i].reason = reason;
}

/* Keep watching a discarded key until reload. A subsequent real overlap
 * disqualifies it from the broad-only count, even across vblanks. */
static void probe_write(int x, int y, int w, int h)
{
    unsigned i;
    probe_sync();
    XP_INC(vram_writes);
    for (i = 0; i < probe_count; ++i)
        if (probe_lost[i].reason == PROBE_BROAD &&
            probe_page(probe_lost[i].key, x, y, w, h) == PROBE_TOUCHED)
            probe_lost[i].reason = PROBE_WRITTEN;
}

static void probe_invalidate(unsigned key, int x, int y, int w, int h)
{
    int touched = probe_page(key, x, y, w, h);
    XP_INC(idx_invalid);
    if (touched == PROBE_OUTSIDE) XP_INC(idx_wide);
    if (touched == PROBE_MASKED) XP_INC(idx_masked);
    probe_remember(key, touched == PROBE_TOUCHED ? PROBE_WRITTEN : PROBE_BROAD);
}

static void probe_refill(unsigned key, int slot, int n)
{
    unsigned i, live = 0, alias = 0, identity = probe_identity(key);
    probe_sync();
    for (i = 0; i < probe_count; ++i) {
        if (probe_lost[i].key != key) continue;
        switch (probe_lost[i].reason) {
        case PROBE_BROAD: XP_INC(idx_after_broad); break;
        case PROBE_WRITTEN: XP_INC(idx_after_write); break;
        case PROBE_EVICTED: XP_INC(idx_after_evict); break;
        }
        probe_lost[i] = probe_lost[--probe_count];
        break;
    }
    for (i = 0; i < (unsigned)n; ++i) {
        if (!g_idxc[i].valid) continue;
        ++live;
        if (probe_identity(g_idxc[i].key) == identity) alias = 1;
    }
    if (g_idxc[slot].valid) {
        XP_INC(idx_evict);
        probe_remember(g_idxc[slot].key, PROBE_EVICTED);
    } else ++live;
    if (alias) XP_INC(idx_alias);
    if (!(key & 128)) XP_INC(idx4_miss);
    xp_events.idx_capacity = (unsigned)n;
    if (live > xp_events.idx_peak) xp_events.idx_peak = live;
}
#endif
