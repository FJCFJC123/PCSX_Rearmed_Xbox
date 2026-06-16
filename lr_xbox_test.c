/*
 * Xbox link-and-init test for the Lightrec + Lightning backend.
 * Builds a minimal-but-valid PS1 memory map + ops and calls lightrec_init();
 * a non-NULL state means the whole stack linked and Lightrec successfully ran
 * Lightning codegen (dispatcher/wrapper) on the console.
 *
 * Compiled as C (avoids _Bool-in-C++). Returns 1 on success, 0 on failure.
 * Code buffer is a plain malloc'd block -- executable on Xbox (no NX bit).
 */
#include <stdlib.h>
#include <string.h>

#define LIGHTREC_STATIC
#include "lightrec.h"

static void op_cop2(struct lightrec_state *s, u32 op)        { (void)s; (void)op; }
static void op_enable_ram(struct lightrec_state *s, _Bool e) { (void)s; (void)e; }

static const struct lightrec_ops ops = { 0, op_cop2, op_enable_ram, 0, 0 };

static void hw_sb(struct lightrec_state *s, u32 o, void *h, u32 a, u32 d){ (void)s;(void)o;(void)h;(void)a;(void)d; }
static void hw_sh(struct lightrec_state *s, u32 o, void *h, u32 a, u32 d){ (void)s;(void)o;(void)h;(void)a;(void)d; }
static void hw_sw(struct lightrec_state *s, u32 o, void *h, u32 a, u32 d){ (void)s;(void)o;(void)h;(void)a;(void)d; }
static u8  hw_lb(struct lightrec_state *s, u32 o, void *h, u32 a){ (void)s;(void)o;(void)h;(void)a; return 0; }
static u16 hw_lh(struct lightrec_state *s, u32 o, void *h, u32 a){ (void)s;(void)o;(void)h;(void)a; return 0; }
static u32 hw_lw(struct lightrec_state *s, u32 o, void *h, u32 a){ (void)s;(void)o;(void)h;(void)a; return 0; }

static const struct lightrec_mem_map_ops hw_ops = { hw_sb, hw_sh, hw_sw, hw_lb, hw_lh, hw_lw, 0, 0 };

static void set_map(struct lightrec_mem_map *m, u32 pc, u32 len, void *addr,
		    const struct lightrec_mem_map_ops *o)
{
	m->pc = pc; m->length = len; m->address = addr; m->ops = o; m->mirror_of = 0;
}

int run_lightrec_init_test(void)
{
	struct lightrec_mem_map maps[PSX_MAP_PPORT_MIRROR + 1];
	struct lightrec_state *state;
	struct lightrec_registers *regs;
	u32 *ram32, v0;
	void *ram, *bios, *scratch, *hwregs, *pport, *cache, *codebuf;

	memset(maps, 0, sizeof(maps));

	ram     = calloc(1, 0x200000);
	bios    = calloc(1, 0x80000);
	scratch = calloc(1, 0x400);
	hwregs  = calloc(1, 0x2000);
	pport   = calloc(1, 0x10000);
	cache   = calloc(1, 0x200);
	codebuf = malloc(2u * 1024 * 1024);   /* executable on Xbox (no NX) */

	if (!ram || !bios || !scratch || !hwregs || !pport || !cache || !codebuf)
		return 0;

	set_map(&maps[PSX_MAP_KERNEL_USER_RAM], 0x00000000, 0x200000, ram,     0);
	set_map(&maps[PSX_MAP_BIOS],            0x1fc00000, 0x80000,  bios,    0);
	set_map(&maps[PSX_MAP_SCRATCH_PAD],     0x1f800000, 0x400,    scratch, 0);
	set_map(&maps[PSX_MAP_PARALLEL_PORT],   0x1f000000, 0x10000,  pport,   0);
	set_map(&maps[PSX_MAP_HW_REGISTERS],    0x1f801000, 0x2000,   hwregs,  &hw_ops);
	set_map(&maps[PSX_MAP_CACHE_CONTROL],   0x5ffe0000, 0x200,    cache,   0);
	set_map(&maps[PSX_MAP_MIRROR1],         0x00200000, 0x200000, ram,     0);
	set_map(&maps[PSX_MAP_MIRROR2],         0x00400000, 0x200000, ram,     0);
	set_map(&maps[PSX_MAP_MIRROR3],         0x00600000, 0x200000, ram,     0);
	set_map(&maps[PSX_MAP_CODE_BUFFER],     0x00000000, 0x200000, codebuf, 0);
	set_map(&maps[PSX_MAP_PPORT_MIRROR],    0x1f000000, 0x10000,  pport,   0);

	/* MIPS R3000A program at RAM offset 0:
	 *   addiu $v0, $zero, 42     ; $v0 = 42
	 *   beq   $zero, $zero, self ; loop
	 *   nop                      ; delay slot
	 */
	ram32 = (u32 *)ram;
	ram32[0] = 0x2402002A;
	ram32[1] = 0x1000FFFF;
	ram32[2] = 0x00000000;

	state = lightrec_init("lrtest", maps, PSX_MAP_PPORT_MIRROR + 1, &ops);
	if (!state)
		return 0;

	regs = lightrec_get_registers(state);
	lightrec_execute(state, 0x00000000, 64);   /* recompile + run ~64 cycles */
	v0 = regs->gpr[2];

	lightrec_destroy(state);

	return v0 == 42;   /* GREEN only if Lightrec executed the MIPS code */
}
