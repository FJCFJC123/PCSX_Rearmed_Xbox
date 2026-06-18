/*
 * xbox_pgxp.h - Precision Geometry Transform Pipeline ("anti-wobble").
 *
 * Recovers the sub-pixel-precise, perspective-correct vertex positions the PS1
 * GTE computed before it truncated screen X/Y to 16-bit integers and the GPU
 * rasterized affine. Adapted from DuckStation's cpu_pgxp.cpp.
 *
 * Pure C, NO xtl.h: included by the core (lightrec/plugin.c), the gpu.h-world
 * renderer glue (xbox_gpu_dx8_glue.c), and called from Lightrec wrappers.
 *
 * Modes (g_pgxp_mode):
 *   0 OFF       - no tracking (zero overhead)
 *   1 GEOMETRY  - GTE producer + SXY-keyed vertex cache (JIT-resident)
 *   2 MEMORY    - + RAM/scratch value shadow (Lightrec emits load/store hooks)
 *   3 FULL/CPU  - + per-instruction precision propagation (Lightrec ALU hooks)
 */
#ifndef XBOX_PGXP_H
#define XBOX_PGXP_H

#ifdef __cplusplus
extern "C" {
#endif

enum { PGXP_OFF = 0, PGXP_GEOMETRY = 1, PGXP_MEMORY = 2, PGXP_FULL = 3 };

extern int g_pgxp_mode;          /* current mode (set at boot from the GUI) */

/* (Re)initialise for the active mode: (re)allocates the vertex cache (and the
 * RAM shadow for mode >= MEMORY), or frees everything for OFF. Safe to call when
 * the mode changes; the caller must also flush the JIT (lightrec_invalidate_all). */
void pgxp_set_mode(int mode);

/* GTE producer: precise projected screen coords (PS1 space, pre-truncation) for
 * the vertex whose integer packed SXY (16:16) the GTE just produced. Called from
 * cop2_op() after RTPS/RTPT. z is the view-space depth (SZ3). */
void pgxp_gte_rtps(float x, float y, float z, unsigned int sxy);

/* Consumer: look up the precise vertex for an integer packed SXY (16:16).
 * On success returns 1 and fills *ox,*oy (precise PS1-space screen coords, the
 * caller applies the same scaling it uses for integer coords) and *ow (the
 * homogeneous W in (0,1] for perspective-correct interpolation). Returns 0 ->
 * caller falls back to the integer coord with w = 1. */
int pgxp_get_vertex(unsigned int sxy, float *ox, float *oy, float *ow);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_PGXP_H */
