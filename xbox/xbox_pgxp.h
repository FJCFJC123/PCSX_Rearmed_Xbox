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

typedef struct {
	float x, y;
	unsigned int tag;
} pgxp_screen;
/* A hit is borrowed until the next cache write or mode change.
 * Read x and y immediately. Depth is only reliable in the RAM shadow. */
const pgxp_screen *pgxp_lookup_screen(unsigned int sxy);

/* Resolve all three tags against one cache snapshot. A missed
 * corner stays NULL even if another corner has a matching tag. */
void pgxp_lookup_triangle(unsigned int a, unsigned int b, unsigned int c,
                          const pgxp_screen *hit[3]);

/* Correct a collapsed or reversed NCLIP winding on recent GTE projections. */
int pgxp_nclip(unsigned int a, unsigned int b, unsigned int c, int mac0);

extern int g_pgxp_mode;          /* current mode (set at boot from the GUI) */

/* (Re)initialise for the active mode: (re)allocates the vertex cache (and the
 * RAM shadow for mode >= MEMORY), or frees everything for OFF. Safe to call when
 * the mode changes; the caller must also flush the JIT (lightrec_invalidate_all). */
void pgxp_set_mode(int mode);
unsigned xbox_pgxp_bytes(void);

/* GTE producer: precise projected screen coords (PS1 space, pre-truncation) for
 * the vertex whose integer packed SXY (16:16) the GTE just produced. Called from
 * cop2_op() after RTPS/RTPT. z is the view-space depth (SZ3). creg is the COP2
 * data register the result landed in (12/13/14 = SXY0/1/2) so MEMORY mode can
 * follow it through SWC2/MFC2. */
void pgxp_gte_rtps(float x, float y, float z, unsigned int sxy, int creg);

/* Consumer (GEOMETRY tier): look up the precise vertex for an integer packed SXY
 * (16:16) via the SXY-keyed cache. On success returns 1 and fills *ox,*oy (precise
 * PS1-space screen coords) and *ow (= 1 here: the cache Z is depth-ambiguous, so
 * de-wobble only). Returns 0 -> caller uses the integer coord with w = 1. */
int pgxp_get_vertex(unsigned int sxy, float *ox, float *oy, float *ow);

/* Consumer (MEMORY/FULL tier): look up the precise vertex by the RAM address the
 * GP0 command word came from. The address-keyed shadow has a RELIABLE Z, so *ow
 * is the real perspective W in (0,1]. 'value' is the integer command word, matched
 * against the shadow tag. Returns 1 on a validated hit, else 0. */
int pgxp_get_vertex_at(unsigned int addr, unsigned int value,
                       float *ox, float *oy, float *ow);

/* Host base of PS1 RAM (psxM), set by the core so the renderer can turn a DMA
 * command-list host pointer into a PS1 address for pgxp_get_vertex_at(). */
void pgxp_set_ram_base(void *psxM);
void *pgxp_ram_base(void);

/* ---- value-tracking hooks (MEMORY/FULL), called from Lightrec-emitted code ----
 * reg = MIPS GPR index (0..33); creg = COP2 data-reg index (0..31); addr = PS1
 * data address; val = the integer value moved (so the shadow tag matches the GP0
 * word later). These shadow precise values through registers and RAM so a vertex
 * stored to the command list carries its precise X/Y/Z. */
void pgxp_cpu_mfc2(unsigned int reg, unsigned int creg);              /* GPR  <- CP2 */
void pgxp_cpu_mtc2(unsigned int creg, unsigned int reg);             /* CP2  <- GPR */
/* CPU arithmetic propagation (FULL mode): follow the precise value through
 * register math. rsVal/rtVal are the live integer operands. */
void pgxp_cpu_move(unsigned int rd, unsigned int rs, unsigned int rsVal);
void pgxp_cpu_addi(unsigned int rt, unsigned int rs, unsigned int rsVal, unsigned int imm);
void pgxp_cpu_add (unsigned int rd, unsigned int rs, unsigned int rt,
                   unsigned int rsVal, unsigned int rtVal);
void pgxp_cpu_sub (unsigned int rd, unsigned int rs, unsigned int rt,
                   unsigned int rsVal, unsigned int rtVal);
void pgxp_cpu_sll (unsigned int rd, unsigned int rt, unsigned int rtVal, unsigned int sh);
void pgxp_cpu_srx (unsigned int rd, unsigned int rt, unsigned int rtVal,
                   unsigned int sh, int sign);   /* SRL (sign=0) / SRA (sign=1) */
void pgxp_mem_sw  (unsigned int addr, unsigned int reg,  unsigned int val);  /* RAM <- GPR */
void pgxp_mem_swc2(unsigned int addr, unsigned int creg, unsigned int val);  /* RAM <- CP2 */
void pgxp_mem_lw  (unsigned int reg,  unsigned int addr, unsigned int val);  /* GPR <- RAM */
void pgxp_mem_lwc2(unsigned int creg, unsigned int addr, unsigned int val);  /* CP2 <- RAM */

#ifdef __cplusplus
}
#endif

#endif /* XBOX_PGXP_H */
