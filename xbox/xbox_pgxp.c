/*
 * xbox_pgxp.c - PGXP core: vertex cache + precise-vertex lookup (Geometry tier).
 *
 * Memory- and CPU-mode value shadowing (the RAM shadow + the pgxp_cpu / pgxp_mem
 * propagation helpers driven by Lightrec-emitted hooks) are added on top of this
 * in their own stages; this file owns the data model + the GTE/consumer path.
 *
 * Adapted from DuckStation src/core/cpu_pgxp.cpp (CC-BY-NC-ND-4.0 portions).
 */
#include <stdlib.h>
#include <string.h>

#include "xbox_pgxp.h"

#define PGXP_MAX_Z   65535.0f      /* GTE::MAX_Z */

/* validity flags on a tracked value */
enum { PV_VALID = 1u };

typedef struct {
	float x, y, z;       /* precise PS1-space screen X/Y + view-space depth */
	unsigned int value;  /* the integer packed SXY this precise value belongs to */
	unsigned int flags;
} pgxp_value;

int g_pgxp_mode = PGXP_OFF;

/* Compact direct-mapped vertex cache (DuckStation's full 2048x2048 table is
 * ~80MB -- infeasible here). 2^17 entries * 20B ~= 2.6MB, allocated lazily so OFF
 * costs nothing. Collisions overwrite; a value-tag check rejects wrong hits. */
#define PGXP_VC_BITS 17
#define PGXP_VC_SIZE (1u << PGXP_VC_BITS)
#define PGXP_VC_MASK (PGXP_VC_SIZE - 1u)
static pgxp_value *s_vcache;

/* tolerance (px) between precise and integer coords before a cache hit is
 * trusted; < 0 disables the check. A value-matched hit is already ~exact, so this
 * is a cheap guard against gross cross-frame staleness. */
static const float s_tolerance = 2.0f;

/* ---- MEMORY/FULL tier shadows ----
 * A precise value is followed from the GTE through CPU registers and RAM so a
 * vertex stored into the GP0 command list carries its precise X/Y/Z. The RAM
 * shadow is address-keyed -> its Z is reliable (unlike the SXY vertex cache), so
 * MEMORY mode gets true perspective-correct W. Allocated only for mode >= MEMORY. */
#define PGXP_RAM_BYTES  0x200000u
#define PGXP_RAM_WORDS  (PGXP_RAM_BYTES / 4u)
#define PGXP_SCR_WORDS  (0x400u / 4u)
static pgxp_value *s_ram;            /* [PGXP_RAM_WORDS] */
static pgxp_value  s_scr[PGXP_SCR_WORDS];
static pgxp_value  s_gpr[34];        /* CPU GPR shadow */
static pgxp_value  s_cp2d[32];       /* COP2 data-register shadow */
static void       *s_ram_base;       /* host base of PS1 RAM (psxM) */

void  pgxp_set_ram_base(void *psxM) { s_ram_base = psxM; }
void *pgxp_ram_base(void)           { return s_ram_base; }

/* PS1 data address -> shadow slot (RAM + its mirrors, or scratchpad), or NULL. */
static pgxp_value *shadow_ptr(unsigned int a)
{
	if ((a & 0xfffffc00u) == 0x1f800000u)            /* scratchpad (1KB) */
		return &s_scr[(a & 0x3ffu) >> 2];
	{
		unsigned int k = a & 0x1fffffffu;            /* strip KSEG0/1 */
		if (k < 0x800000u && s_ram)                  /* 2MB RAM mirrored 4x in 8MB */
			return &s_ram[(k & (PGXP_RAM_BYTES - 1u)) >> 2];
	}
	return 0;
}

static unsigned int vc_index(unsigned int sxy)
{
	unsigned int h = sxy * 2654435761u;          /* Knuth multiplicative hash */
	return (h >> (32 - PGXP_VC_BITS)) & PGXP_VC_MASK;
}

static int sext11(unsigned int v)
{
	int x = (int)(v & 0x7ffu);
	return (x & 0x400) ? x - 0x800 : x;
}

/* Normalise a packed SXY (16:16) to its sign-extended 11-bit X/Y so the GTE
 * output and the GP0 command vertex word hash/compare equal regardless of any
 * garbage in the unused high bits. */
static unsigned int norm_sxy(unsigned int sxy)
{
	unsigned int x = (unsigned int)(sext11(sxy) & 0xffff);
	unsigned int y = (unsigned int)(sext11(sxy >> 16) & 0xffff);
	return (y << 16) | x;
}

/* Replay the GPU's 11-bit coord truncation on the precise position so it lands on
 * the same pixel the game intended (matches DuckStation TruncateVertexPosition). */
static float truncate_pos(float p)
{
	int ip = (int)p;
	int t  = (ip << 21) >> 21;                   /* sign-extend low 11 bits */
	return (float)t + (p - (float)ip);
}

void pgxp_set_mode(int mode)
{
	g_pgxp_mode = mode;

	if (mode == PGXP_OFF) {
		if (s_vcache) { free(s_vcache); s_vcache = 0; }
		if (s_ram)    { free(s_ram);    s_ram = 0; }
		return;
	}

	if (!s_vcache) {
		s_vcache = (pgxp_value *)malloc(PGXP_VC_SIZE * sizeof(pgxp_value));
		if (s_vcache)
			memset(s_vcache, 0, PGXP_VC_SIZE * sizeof(pgxp_value));
		else
			g_pgxp_mode = PGXP_OFF;              /* OOM -> behave as OFF */
	} else {
		memset(s_vcache, 0, PGXP_VC_SIZE * sizeof(pgxp_value));
	}

	/* MEMORY/FULL: the ~8MB address-keyed RAM shadow (only when needed). */
	if (mode >= PGXP_MEMORY) {
		if (!s_ram) s_ram = (pgxp_value *)malloc(PGXP_RAM_WORDS * sizeof(pgxp_value));
		if (s_ram)  memset(s_ram, 0, PGXP_RAM_WORDS * sizeof(pgxp_value));
		memset(s_scr, 0, sizeof(s_scr));
		memset(s_gpr, 0, sizeof(s_gpr));
		memset(s_cp2d, 0, sizeof(s_cp2d));
	} else if (s_ram) {
		free(s_ram); s_ram = 0;
	}
}

void pgxp_gte_rtps(float x, float y, float z, unsigned int sxy, int creg)
{
	pgxp_value v;
	unsigned int key;
	if (g_pgxp_mode == PGXP_OFF)
		return;
	key = norm_sxy(sxy);
	v.x = x; v.y = y; v.z = z; v.value = key; v.flags = PV_VALID;

	if (s_vcache)                                 /* GEOMETRY: SXY-keyed cache */
		s_vcache[vc_index(key)] = v;
	/* MEMORY/FULL: seed the COP2 result register so SWC2/MFC2 can follow the
	 * precise value into RAM (with the reliable Z). */
	if (g_pgxp_mode >= PGXP_MEMORY && creg >= 0 && creg < 32)
		s_cp2d[creg] = v;
}

/* ---- value-tracking hooks (MEMORY/FULL) ---- */
void pgxp_cpu_mfc2(unsigned int reg, unsigned int creg)
{
	if (reg < 34 && creg < 32) s_gpr[reg] = s_cp2d[creg];
}
void pgxp_cpu_mtc2(unsigned int creg, unsigned int reg)
{
	if (creg < 32 && reg < 34) s_cp2d[creg] = s_gpr[reg];
}
void pgxp_mem_sw(unsigned int addr, unsigned int reg, unsigned int val)
{
	pgxp_value *m = shadow_ptr(addr);
	if (m && reg < 34) { *m = s_gpr[reg]; m->value = norm_sxy(val); }
}
void pgxp_mem_swc2(unsigned int addr, unsigned int creg, unsigned int val)
{
	pgxp_value *m = shadow_ptr(addr);
	if (m && creg < 32) { *m = s_cp2d[creg]; m->value = norm_sxy(val); }
}
void pgxp_mem_lw(unsigned int reg, unsigned int addr, unsigned int val)
{
	pgxp_value *m = shadow_ptr(addr);
	if (reg < 34) {
		if (m) s_gpr[reg] = *m; else s_gpr[reg].flags = 0;
		(void)val;
	}
}
void pgxp_mem_lwc2(unsigned int creg, unsigned int addr, unsigned int val)
{
	pgxp_value *m = shadow_ptr(addr);
	if (creg < 32) {
		if (m) s_cp2d[creg] = *m; else s_cp2d[creg].flags = 0;
		(void)val;
	}
}

int pgxp_get_vertex_at(unsigned int addr, unsigned int value,
                       float *ox, float *oy, float *ow)
{
	const pgxp_value *m;
	unsigned int key;
	float z;
	if (g_pgxp_mode < PGXP_MEMORY)
		return 0;
	m = shadow_ptr(addr);
	if (!m) return 0;
	key = norm_sxy(value);
	if (!(m->flags & PV_VALID) || m->value != key)
		return 0;
	*ox = truncate_pos(m->x);
	*oy = truncate_pos(m->y);
	/* address-keyed Z is reliable -> real perspective W. Clamp to a sane range so
	 * 1/w can't explode (the producer already clamps z >= H/2). */
	z = m->z;
	if (z < 1.0f) z = 1.0f;
	*ow = z / PGXP_MAX_Z;
	if (*ow > 1.0f) *ow = 1.0f;
	return 1;
}

int pgxp_get_vertex(unsigned int sxy, float *ox, float *oy, float *ow)
{
	const pgxp_value *e;
	unsigned int key;
	float px, py;
	if (g_pgxp_mode == PGXP_OFF || !s_vcache)
		return 0;

	key = norm_sxy(sxy);
	e = &s_vcache[vc_index(key)];
	if (!(e->flags & PV_VALID) || e->value != key)
		return 0;

	px = truncate_pos(e->x);
	py = truncate_pos(e->y);

	if (s_tolerance >= 0.0f) {
		float dx = px - (float)sext11(sxy);
		float dy = py - (float)sext11(sxy >> 16);
		if (dx < 0) dx = -dx; if (dy < 0) dy = -dy;
		if (dx > s_tolerance || dy > s_tolerance)
			return 0;
	}

	*ox = px;
	*oy = py;
	/* The vertex cache is keyed on SXY, so its Z is depth-ambiguous (two vertices
	 * can project to the same pixel at different depths). Using it for perspective
	 * W causes warping / vortex / geometry blow-ups, so the GEOMETRY tier is
	 * de-wobble only: precise X/Y, affine textures (w = 1). Perspective W comes from
	 * the address-matched path added in MEMORY mode, where the Z is reliable. */
	*ow = 1.0f;
	return 1;
}
