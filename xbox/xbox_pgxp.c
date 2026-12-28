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

/* validity flags on a tracked value. PV_VALID = X/Y precise. PV_ZVALID = the Z
 * (depth) is a genuine GTE 3D value, not an arithmetic-derived approximation;
 * the SRA heuristic uses it to decide precise-vs-integer for partial shifts. */
enum { PV_VALID = 1u, PV_ZVALID = 2u };

typedef struct {
	float x, y, z;       /* precise PS1-space screen X/Y + view-space depth */
	unsigned int value;  /* the integer packed SXY this precise value belongs to */
	unsigned int flags;
} pgxp_value;

int g_pgxp_mode = PGXP_OFF;

/* The screen cache returns X/Y with affine W. Only the separate
 * register and address shadows consume depth. */
typedef char pgxp_screen_size[sizeof(pgxp_screen) == 12 ? 1 : -1];
#define PGXP_VC_BITS_SMALL 17u    /* 1.5 MiB for Geometry */
#define PGXP_VC_BITS_BIG   18u    /* 3 MiB for Memory/Full */
static pgxp_screen *s_vcache;

/* NCLIP can also operate on arbitrary CPU-written coordinates. Only
 * trust recent projections for culling, even though the renderer needs
 * the cache to survive until the command list arrives. The high byte
 * of each tag indexes a ring of full SXY words. Reusing a slot retires
 * the old projection without growing the 12-byte screen entries. */
#define NCLIP_HISTORY 128u
static unsigned int s_recent[NCLIP_HISTORY];
static unsigned int s_next;

/* Low 22 bits = two 11-bit coordinates. Bit 22 validates the origin. */
#define SCREEN_TAG_MASK 0x007fffffu
static unsigned int screen_tag(unsigned int sxy)
{
	return (sxy & 0x7ffu) | ((sxy & 0x07ff0000u) >> 5) | 0x00400000u;
}
static unsigned int s_vc_bits = PGXP_VC_BITS_SMALL;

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

/* total bytes the PGXP shadows currently hold (memory overlay). On-demand from live
 * state: vertex cache (mode-adaptive) + RAM shadow (Memory/Full only). 0 when OFF. */
unsigned xbox_pgxp_bytes(void)
{
	unsigned b = 0;
	if (s_vcache) b += (1u << s_vc_bits) * (unsigned)sizeof(*s_vcache);
	if (s_ram)    b += PGXP_RAM_WORDS    * (unsigned)sizeof(pgxp_value);
	return b;
}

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
	return h >> (32 - s_vc_bits);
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
	/* Replicate each sign bit into the five unused bits of its half.
	 * 0x0400 * 62 == 0xf800, with no carry into the other half. */
	return (sxy & 0x07ff07ffu) | ((sxy & 0x04000400u) * 62u);
}

/* Replay the GPU's 11-bit coord truncation on the precise position so it lands on
 * the same pixel the game intended (matches DuckStation TruncateVertexPosition). */
static float truncate_pos(float p)
{
	int ip, t;
	/* Inside the signed 11-bit range the integer part cannot wrap.
	 * Avoid a float-to-int round trip on the Xbox x87. */
	if (p >= -1024.0f && p < 1024.0f) return p;
	ip = (int)p;
	t = sext11((unsigned int)ip);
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

	{
		/* mode-adaptive cache size: bigger on Memory/Full (128MB-only) to reduce
		 * collision cracks; small on Geometry so a 64MB console stays bootable. */
		unsigned int bits = (mode >= PGXP_MEMORY) ? PGXP_VC_BITS_BIG : PGXP_VC_BITS_SMALL;
		unsigned int n    = 1u << bits;
		if (!s_vcache || s_vc_bits != bits) {     /* (re)allocate on a size change */
			if (s_vcache) { free(s_vcache); s_vcache = 0; }
			s_vcache = (pgxp_screen *)malloc(n * sizeof(*s_vcache));
			s_vc_bits = bits;
		}
		if (s_vcache)
			memset(s_vcache, 0, n * sizeof(*s_vcache));
		else
			g_pgxp_mode = PGXP_OFF;               /* OOM -> behave as OFF */
	}

	/* MEMORY/FULL: the 10 MiB address-keyed RAM shadow (only when needed). */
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
	if (g_pgxp_mode == PGXP_OFF)
		return;
	if (s_vcache) {
		unsigned int key = norm_sxy(sxy);
		unsigned int slot = s_next++ & (NCLIP_HISTORY - 1u);
		pgxp_screen *entry = &s_vcache[vc_index(key)];
		/* Every alias of this tag compares to the same integer X/Y.
		 * Validate once per projection, before adjacent triangles reuse it.
		 * A rejected write must still evict the previous occupant. */
		float px = truncate_pos(x), py = truncate_pos(y);
		float dx = px - (float)(short)key;
		float dy = py - (float)(short)(key >> 16);
		if (dx < 0) dx = -dx;
		if (dy < 0) dy = -dy;
		entry->x = px;
		entry->y = py;
		s_recent[slot] = sxy;
		entry->tag = (s_tolerance >= 0.0f && (dx > s_tolerance || dy > s_tolerance))
		           ? 0u : screen_tag(sxy) | (slot << 24);
	}
	/* MEMORY/FULL: seed the COP2 result register so SWC2/MFC2 can follow the
	 * precise value into RAM. Tag with the FULL register value (not normalized) so
	 * the register-tracking Validate() matches the real cp2d register. */
	if (g_pgxp_mode >= PGXP_MEMORY && creg >= 0 && creg < 32) {
		pgxp_value v;
		v.x = x; v.y = y; v.z = z;
		v.flags = PV_VALID | PV_ZVALID;
		v.value = sxy;
		s_cp2d[creg] = v;
	}
}

/* ---- CPU value propagation (FULL mode), ported from DuckStation cpu_pgxp.cpp ----
 * A register's precise value is a sub-pixel screen position with X in the low
 * 16 bits and Y in the high 16 bits, so arithmetic is 16-bit-component fixed
 * point with carry between halves. Shadows are tagged with the full integer
 * value; Validate() drops a shadow whose tag no longer matches the live register
 * (i.e. an untracked op overwrote it). */
static void pv_validate(pgxp_value *p, unsigned int curval)
{
	if (p->value != curval) p->flags = 0;
}
static double f16_sign(double v)
{
	int s = (int)((long long)(v * 65536.0));
	return (double)s / 65536.0;
}
static double f16_unsign(double v)
{
	return (v >= 0.0) ? v : (v + 65536.0);
}

void pgxp_cpu_move(unsigned int rd, unsigned int rs, unsigned int rsVal)
{
	if (rd >= 34 || rs >= 34) return;
	pv_validate(&s_gpr[rs], rsVal);
	s_gpr[rd] = s_gpr[rs];
}

void pgxp_cpu_addi(unsigned int rt, unsigned int rs, unsigned int rsVal, unsigned int imm)
{
	pgxp_value v;
	if (rt >= 34 || rs >= 34) return;
	pv_validate(&s_gpr[rs], rsVal);
	v = s_gpr[rs];
	if (imm == 0) { s_gpr[rt] = v; return; }      /* pure move */
	if (rsVal == 0) {                             /* result IS the immediate */
		v.x = (float)(short)(imm & 0xffff);
		v.y = (float)(short)(imm >> 16);
		v.value = imm; v.flags = PV_VALID;
		s_gpr[rt] = v; return;
	}
	if (!(v.flags & PV_VALID)) { s_gpr[rt].flags = 0; return; }
	{
		double x  = f16_unsign((double)v.x) + (double)(unsigned short)(imm & 0xffff);
		double of = (x > 65535.0) ? 1.0 : (x < 0.0) ? -1.0 : 0.0;
		double yy = (double)v.y + (double)(short)(imm >> 16) + of;
		if (yy > 32767.0) yy -= 65536.0; else if (yy < -32768.0) yy += 65536.0;
		v.x = (float)f16_sign(x);
		v.y = (float)yy;
		v.value = rsVal + imm;
		v.flags = PV_VALID;
	}
	s_gpr[rt] = v;
}

void pgxp_cpu_add(unsigned int rd, unsigned int rs, unsigned int rt,
                  unsigned int rsVal, unsigned int rtVal)
{
	pgxp_value v;
	if (rd >= 34 || rs >= 34 || rt >= 34) return;
	pv_validate(&s_gpr[rs], rsVal);
	pv_validate(&s_gpr[rt], rtVal);
	if (rtVal == 0) { s_gpr[rd] = s_gpr[rs]; return; }   /* move rs */
	if (rsVal == 0) { s_gpr[rd] = s_gpr[rt]; return; }   /* move rt */
	if (!(s_gpr[rs].flags & PV_VALID) || !(s_gpr[rt].flags & PV_VALID)) {
		s_gpr[rd].flags = 0; return;
	}
	{
		double x  = f16_unsign((double)s_gpr[rs].x) + f16_unsign((double)s_gpr[rt].x);
		double of = (x > 65535.0) ? 1.0 : (x < 0.0) ? -1.0 : 0.0;
		double yy = (double)s_gpr[rs].y + (double)s_gpr[rt].y + of;
		if (yy > 32767.0) yy -= 65536.0; else if (yy < -32768.0) yy += 65536.0;
		v.x = (float)f16_sign(x);
		v.y = (float)yy;
		v.z = s_gpr[rs].z;            /* carry depth (coord math doesn't change it) */
		v.value = rsVal + rtVal;
		v.flags = PV_VALID;
	}
	s_gpr[rd] = v;
}

static double f16_overflow(double v)
{
	return (double)((long long)v >> 16);
}

void pgxp_cpu_sub(unsigned int rd, unsigned int rs, unsigned int rt,
                  unsigned int rsVal, unsigned int rtVal)
{
	pgxp_value v;
	if (rd >= 34 || rs >= 34 || rt >= 34) return;
	pv_validate(&s_gpr[rs], rsVal);
	pv_validate(&s_gpr[rt], rtVal);
	if (rtVal == 0) { s_gpr[rd] = s_gpr[rs]; return; }   /* subtract 0 = move rs */
	if (!(s_gpr[rs].flags & PV_VALID) || !(s_gpr[rt].flags & PV_VALID)) {
		s_gpr[rd].flags = 0; return;
	}
	{
		double x  = f16_unsign((double)s_gpr[rs].x) - f16_unsign((double)s_gpr[rt].x);
		double of = (x > 65535.0) ? 1.0 : (x < 0.0) ? -1.0 : 0.0;
		double yy = (double)s_gpr[rs].y - ((double)s_gpr[rt].y - of);
		if (yy > 32767.0) yy -= 65536.0; else if (yy < -32768.0) yy += 65536.0;
		v.x = (float)f16_sign(x);
		v.y = (float)yy;
		v.z = s_gpr[rs].z;
		v.value = rsVal - rtVal;
		v.flags = PV_VALID;
	}
	s_gpr[rd] = v;
}

/* rd = rt << sh. Left shift scales/relocates the 16:16 components; the precise
 * value tracks it (DuckStation CPU_SLL). Requires a fully-precise input. */
void pgxp_cpu_sll(unsigned int rd, unsigned int rt, unsigned int rtVal, unsigned int sh)
{
	pgxp_value v;
	if (rd >= 34 || rt >= 34) return;
	pv_validate(&s_gpr[rt], rtVal);
	if (!(s_gpr[rt].flags & PV_VALID)) { s_gpr[rd].flags = 0; return; }
	v = s_gpr[rt];                         /* carry z */
	v.value = rtVal << sh;
	v.flags = PV_VALID;
	if (sh >= 32) {
		v.x = 0.0f; v.y = 0.0f;
	} else if (sh == 16) {
		v.y = s_gpr[rt].x; v.x = 0.0f;     /* low half -> high half */
	} else if (sh > 16) {
		v.y = (float)f16_sign(f16_unsign((double)s_gpr[rt].x * (double)(1u << (sh - 16))));
		v.x = 0.0f;
	} else {
		double x = f16_unsign((double)s_gpr[rt].x) * (double)(1u << sh);
		double y = f16_unsign((double)s_gpr[rt].y) * (double)(1u << sh) + f16_overflow(x);
		v.x = (float)f16_sign(x);
		v.y = (float)f16_sign(y);
	}
	s_gpr[rd] = v;
}

/* rd = rt >> sh, arithmetic (sign=1, SRA) or logical (sign=0, SRL). The right
 * shift can pull the high (Y) component down into the low (X) component, so it
 * needs the full component-shift test (ported from DuckStation CPU_SRx). For an
 * arithmetic-derived value (no genuine Z) shifted by a partial SRA, fall back to
 * the integer -- the precise path has too many false positives there. */
void pgxp_cpu_srx(unsigned int rd, unsigned int rt, unsigned int rtVal,
                  unsigned int sh, int sign)
{
	pgxp_value v;
	double x, y;
	unsigned int iX, iY, rdVal;
	int dX, dY, hiX;
	if (rd >= 34 || rt >= 34) return;
	pv_validate(&s_gpr[rt], rtVal);
	if (!(s_gpr[rt].flags & PV_VALID)) { s_gpr[rd].flags = 0; return; }

	rdVal = sign ? (unsigned int)((int)rtVal >> sh) : (rtVal >> sh);

	if (sign && !(s_gpr[rt].flags & PV_ZVALID) && sh < 16) {   /* heuristic fallback */
		v.x = (float)(short)(unsigned short)rdVal;
		v.y = (float)(short)(unsigned short)(rdVal >> 16);
		v.z = 0.0f; v.value = rdVal; v.flags = PV_VALID;
		s_gpr[rd] = v;
		return;
	}

	x = (double)s_gpr[rt].x;
	y = sign ? (double)s_gpr[rt].y : f16_unsign((double)s_gpr[rt].y);

	iX  = (unsigned int)(int)(short)(unsigned short)rtVal;       /* sign-ext low 16 */
	iY  = (rtVal & 0xffff0000u) | (unsigned short)(iX >> 16);    /* hi16 | sign-of-x */
	dX  = (int)iX >> sh;
	dY  = sign ? ((int)iY >> sh) : (int)(iY >> sh);
	hiX = (short)(unsigned short)(iX >> 16);                     /* HIWORD_S16(iX) */

	if ((short)(unsigned short)dX != hiX)
		x = x / (double)(1u << sh);
	else
		x = (double)(short)(unsigned short)dX;                   /* only sign bits left */

	if ((short)(unsigned short)dY != hiX) {
		if (sh == 16)
			x = y;
		else if (sh < 16) {
			x += y * (double)(1u << (16 - sh));
			if (s_gpr[rt].x < 0.0f) x += (double)(1u << (16 - sh));
		} else {
			x += y / (double)(1u << (sh - 16));
		}
	}

	{
		int hidY = (short)(unsigned short)(dY >> 16);            /* HIWORD_S16(dY) */
		if (hidY == 0 || hidY == -1)
			y = (double)hidY;
		else
			y = y / (double)(1u << sh);
	}

	v.x = (float)f16_sign(x);
	v.y = (float)f16_sign(y);
	v.z = s_gpr[rt].z;
	v.value = rdVal;
	v.flags = PV_VALID;
	s_gpr[rd] = v;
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
/* On a store, copy the source's precise value into the RAM shadow, but only trust
 * it if the source shadow's tracked integer matches the value actually stored.
 * That Validate makes Full-mode over-tainting harmless: a SW flagged for a reg the
 * (untracked) code overwrote just lands an invalid shadow slot, never bad geometry. */
void pgxp_mem_sw(unsigned int addr, unsigned int reg, unsigned int val)
{
	pgxp_value *m = shadow_ptr(addr);
	if (!m || reg >= 34) return;
	*m = s_gpr[reg];
	if (m->value != val) m->flags = 0;        /* stale GPR shadow -> don't trust */
	else                 m->value = norm_sxy(val);
}
void pgxp_mem_swc2(unsigned int addr, unsigned int creg, unsigned int val)
{
	pgxp_value *m = shadow_ptr(addr);
	if (!m || creg >= 32) return;
	*m = s_cp2d[creg];
	if (m->value != val) m->flags = 0;
	else                 m->value = norm_sxy(val);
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

	/* reject a precise position that diverges wildly from the integer (a garbage
	 * arithmetic result that still tag-matched) -> prevents stretched geometry. */
	if (s_tolerance >= 0.0f) {
		float dx = *ox - (float)sext11(value);
		float dy = *oy - (float)sext11(value >> 16);
		if (dx < 0) dx = -dx; if (dy < 0) dy = -dy;
		if (dx > s_tolerance || dy > s_tolerance)
			return 0;
	}

	/* Perspective W ONLY for a genuine 3D depth (un-modified GTE vertex). After CPU
	 * arithmetic the Z is an approximation (PV_ZVALID cleared) -> w = 1 so the vertex
	 * de-wobbles but never warps, and 2D elements that pass through tracked math
	 * stay flat. Matches DuckStation's VALID_Z handling. */
	if (m->flags & PV_ZVALID) {
		z = m->z;
		if (z < 1.0f) z = 1.0f;
		*ow = z / PGXP_MAX_Z;
		if (*ow > 1.0f) *ow = 1.0f;
	} else {
		*ow = 1.0f;
	}
	return 1;
}

const pgxp_screen *pgxp_lookup_screen(unsigned int sxy)
{
	const pgxp_screen *e;
	if (g_pgxp_mode == PGXP_OFF || !s_vcache)
		return NULL;
	e = &s_vcache[vc_index(norm_sxy(sxy))];
	return (e->tag & SCREEN_TAG_MASK) == screen_tag(sxy) ? e : NULL;
}

void pgxp_lookup_triangle(unsigned int a, unsigned int b, unsigned int c,
                          const pgxp_screen *hit[3])
{
	const pgxp_screen *cache = s_vcache;
	const pgxp_screen *p, *q, *r;
	if (!cache || g_pgxp_mode == PGXP_OFF) {
		hit[0] = hit[1] = hit[2] = NULL;
		return;
	}
	/* Compute all three independent addresses before loading any
	 * tags. The tag must match even if two indices collide. */
	p = &cache[vc_index(norm_sxy(a))];
	q = &cache[vc_index(norm_sxy(b))];
	r = &cache[vc_index(norm_sxy(c))];
	hit[0] = (p->tag & SCREEN_TAG_MASK) == screen_tag(a) ? p : NULL;
	hit[1] = (q->tag & SCREEN_TAG_MASK) == screen_tag(b) ? q : NULL;
	hit[2] = (r->tag & SCREEN_TAG_MASK) == screen_tag(c) ? r : NULL;
}

/* Rounding a thin face to integer SXY can collapse it or reverse its
 * winding. If the game culls it, the surrounding subpixel edges expose
 * a hole (e.g. the road in Crash Team Racing). Preserve native MAC0
 * whenever its sign agrees, including its exact magnitude. */
int pgxp_nclip(unsigned int a, unsigned int b, unsigned int c, int mac0)
{
	const pgxp_screen *v[3];
	float area;
	pgxp_lookup_triangle(a, b, c, v);
	if (!v[0] || !v[1] || !v[2] ||
	    s_recent[v[0]->tag >> 24] != a ||
	    s_recent[v[1]->tag >> 24] != b ||
	    s_recent[v[2]->tag >> 24] != c)
		return mac0;

	area = (v[0]->x - v[2]->x) * (v[1]->y - v[2]->y)
	     - (v[0]->y - v[2]->y) * (v[1]->x - v[2]->x);
	/* Preserve the winding of areas smaller than one integer unit. */
	if (area > 0.0f && mac0 <= 0) return area < 1.0f ? 1 : (int)area;
	if (area < 0.0f && mac0 >= 0) return area > -1.0f ? -1 : (int)area;
	return mac0;
}

int pgxp_get_vertex(unsigned int sxy, float *ox, float *oy, float *ow)
{
	const pgxp_screen *e = pgxp_lookup_screen(sxy);
	if (!e) return 0;
	*ox = e->x;
	*oy = e->y;
	/* The vertex cache is keyed on SXY, so its Z is depth-ambiguous (two vertices
	 * can project to the same pixel at different depths). Using it for perspective
	 * W causes warping / vortex / geometry blow-ups, so the GEOMETRY tier is
	 * de-wobble only: precise X/Y, affine textures (w = 1). Perspective W comes from
	 * the address-matched path added in MEMORY mode, where the Z is reliable. */
	*ow = 1.0f;
	return 1;
}
