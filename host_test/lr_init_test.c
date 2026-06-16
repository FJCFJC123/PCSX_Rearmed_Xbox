/*
 * Link-and-init harness for Lightrec on top of our GNU Lightning backend.
 * Builds a minimal-but-valid PS1 memory map + ops, then calls lightrec_init().
 * Success means the whole stack linked AND Lightrec ran Lightning codegen
 * (generate_dispatcher / generate_wrapper emit into the TLSF code buffer).
 *
 * Host (desktop) version: code buffer is VirtualAlloc'd executable (DEP); on
 * Xbox a plain buffer suffices (no NX bit).
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIGHTREC_STATIC
#include "lightrec.h"

/* ---- mandatory ops (stubs; never called during init) ------------------- */
static void op_cop2(struct lightrec_state *s, u32 op)            { (void)s; (void)op; }
static void op_enable_ram(struct lightrec_state *s, _Bool e)     { (void)s; (void)e; }

static const struct lightrec_ops ops = {
	0,              /* cop2_notify (optional) */
	op_cop2,
	op_enable_ram,
	0,              /* hw_direct (optional) */
	0,              /* code_inv  (optional) */
};

/* ---- hw-register access ops (stubs; not exercised at init) -------------- */
static void hw_sb(struct lightrec_state *s, u32 o, void *h, u32 a, u32 d){ (void)s;(void)o;(void)h;(void)a;(void)d; }
static void hw_sh(struct lightrec_state *s, u32 o, void *h, u32 a, u32 d){ (void)s;(void)o;(void)h;(void)a;(void)d; }
static void hw_sw(struct lightrec_state *s, u32 o, void *h, u32 a, u32 d){ (void)s;(void)o;(void)h;(void)a;(void)d; }
static u8  hw_lb(struct lightrec_state *s, u32 o, void *h, u32 a){ (void)s;(void)o;(void)h;(void)a; return 0; }
static u16 hw_lh(struct lightrec_state *s, u32 o, void *h, u32 a){ (void)s;(void)o;(void)h;(void)a; return 0; }
static u32 hw_lw(struct lightrec_state *s, u32 o, void *h, u32 a){ (void)s;(void)o;(void)h;(void)a; return 0; }

static const struct lightrec_mem_map_ops hw_ops = {
	hw_sb, hw_sh, hw_sw, hw_lb, hw_lh, hw_lw, 0, 0,
};

static void set_map(struct lightrec_mem_map *m, u32 pc, u32 len, void *addr,
		    const struct lightrec_mem_map_ops *o)
{
	m->pc = pc; m->length = len; m->address = addr;
	m->ops = o; m->mirror_of = 0;
}

int main(void)
{
	struct lightrec_mem_map maps[PSX_MAP_PPORT_MIRROR + 1];
	struct lightrec_state *state;
	void *ram, *bios, *scratch, *hwregs, *pport, *cache, *codebuf;

	memset(maps, 0, sizeof(maps));

	ram     = calloc(1, 0x200000);                 /* 2 MB main RAM   */
	bios    = calloc(1, 0x80000);                  /* 512 KB BIOS     */
	scratch = calloc(1, 0x400);                    /* 1 KB scratchpad */
	hwregs  = calloc(1, 0x2000);                   /* 8 KB I/O        */
	pport   = calloc(1, 0x10000);                  /* parallel port   */
	cache   = calloc(1, 0x200);                    /* cache control   */
	codebuf = VirtualAlloc(NULL, 2u * 1024 * 1024,
			       MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);

	printf("buffers: ram=%p bios=%p code=%p\n", ram, bios, codebuf);
	fflush(stdout);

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

	printf("calling lightrec_init...\n"); fflush(stdout);
	state = lightrec_init("lrtest", maps, PSX_MAP_PPORT_MIRROR + 1, &ops);
	printf("lightrec_init returned %p\n", (void *)state); fflush(stdout);

	if (!state) {
		printf("FAIL: lightrec_init returned NULL\n");
		return 1;
	}

	lightrec_destroy(state);
	printf("PASS: init + destroy OK\n");
	return 0;
}
