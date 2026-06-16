/*
 * Lightrec MIPS-execution test (host). Writes a tiny MIPS R3000A program into
 * RAM, runs it via lightrec_execute(), and reads back $v0. Success means
 * Lightrec recompiled real MIPS -> x86 and executed it.
 *
 *   addiu $v0, $zero, 42     ; $v0 = 42
 *   beq   $zero, $zero, self ; infinite loop (delay slot below)
 *   nop
 */
#include <windows.h>
#include <stdio.h>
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
{ m->pc = pc; m->length = len; m->address = addr; m->ops = o; m->mirror_of = 0; }

int main(void)
{
	struct lightrec_mem_map maps[PSX_MAP_PPORT_MIRROR + 1];
	struct lightrec_state *state;
	struct lightrec_registers *regs;
	u32 *ram32;
	void *ram, *bios, *scratch, *hwregs, *pport, *cache, *codebuf;
	u32 ret, v0;

	memset(maps, 0, sizeof(maps));
	ram     = calloc(1, 0x200000);
	bios    = calloc(1, 0x80000);
	scratch = calloc(1, 0x400);
	hwregs  = calloc(1, 0x2000);
	pport   = calloc(1, 0x10000);
	cache   = calloc(1, 0x200);
	codebuf = VirtualAlloc(NULL, 2u*1024*1024, MEM_COMMIT|MEM_RESERVE, PAGE_EXECUTE_READWRITE);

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

	/* MIPS program at RAM offset 0 (little-endian words) */
	ram32 = (u32 *)ram;
	ram32[0] = 0x2402002A;   /* addiu $v0, $zero, 42      */
	ram32[1] = 0x1000FFFF;   /* beq   $zero, $zero, -1    */
	ram32[2] = 0x00000000;   /* nop  (delay slot)         */

	state = lightrec_init("lrexec", maps, PSX_MAP_PPORT_MIRROR + 1, &ops);
	printf("lightrec_init = %p\n", (void *)state); fflush(stdout);
	if (!state) { printf("FAIL init\n"); return 2; }

	regs = lightrec_get_registers(state);

	printf("executing...\n"); fflush(stdout);
	ret = lightrec_execute(state, 0x00000000, 64);   /* run ~64 cycles */
	v0  = regs->gpr[2];
	printf("execute returned pc=0x%08x, $v0=%u, exit_flags=0x%x\n",
	       ret, v0, lightrec_exit_flags(state)); fflush(stdout);

	lightrec_destroy(state);

	if (v0 == 42) { printf("PASS: $v0 == 42\n"); return 0; }
	printf("FAIL: $v0 = %u (expected 42)\n", v0);
	return 1;
}
