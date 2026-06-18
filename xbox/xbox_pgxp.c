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

	/* MEMORY/FULL RAM shadow allocation is wired in their stages. */
}

void pgxp_gte_rtps(float x, float y, float z, unsigned int sxy)
{
	pgxp_value *e;
	unsigned int key;
	if (g_pgxp_mode == PGXP_OFF || !s_vcache)
		return;
	key = norm_sxy(sxy);
	e = &s_vcache[vc_index(key)];
	e->x = x; e->y = y; e->z = z;
	e->value = key;
	e->flags = PV_VALID;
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
