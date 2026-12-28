/* Source region for a same-position snapshot of the native 1024x512 VRAM RT.
 * The RT pass is orthographic. Its UVs cannot leave the vertex bounds, and both
 * renderers clamp at edges. Unexpected UVs select the full snapshot. */
#ifndef XBOX_FEEDBACK_H
#define XBOX_FEEDBACK_H

struct FeedbackBounds {
    float u0, v0, u1, v1;
    int left, top, right, bottom;
    bool any, full;

    FeedbackBounds() : u0(1024), v0(512), u1(0), v1(0), any(false), full(false) {}

    void include(float u, float v) {
        any = true;
        if (!(u >= 0 && u <= 1024 && v >= 0 && v <= 512)) { full = true; return; }
        if (u < u0) u0 = u;
        if (u > u1) u1 = u;
        if (v < v0) v0 = v;
        if (v > v1) v1 = v;
    }

    bool partial() {
        if (!any || full) return false;
        /* Keep two extra texels on all edges, round outward for CopyRects. */
        left   = u0 < 2 ? 0 : ((int)u0 - 2) & ~15;
        top    = v0 < 2 ? 0 : ((int)v0 - 2) & ~15;
        right  = u1 >= 1022 ? 1024 : ((int)u1 + 3 + 15) & ~15;
        bottom = v1 >= 510 ? 512 : ((int)v1 + 3 + 15) & ~15;
        return (right - left) * (bottom - top) < 3 * 1024 * 512 / 4;
    }
};
#endif
