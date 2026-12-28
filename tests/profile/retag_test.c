/* Re-enter a conditional load block and modify the guest code while
 * specialization is pending. Run the real x86 dispatcher and cache. */
#include <windows.h>
#include <stdio.h>
#include "lightrec-private.h"
#include "blockcache.h"
static void cop2(struct lightrec_state *s,u32 op)
{
	s->regs.cp2d[24] += op & 63;
}
#ifdef _M_IX86
static int direct_calls;
static void direct_nclip(struct lightrec_registers *r, u32 op)
{
	++direct_calls;
	r->cp2d[24] += op & 63;
}
static void (*const direct[64])(struct lightrec_registers *, u32) = {
	[6] = direct_nclip
};
#endif
static void enable(struct lightrec_state *s,_Bool e) { (void)s; (void)e; }
static const struct lightrec_ops ops = {
	.cop2_op = cop2,
	.enable_ram = enable,
#ifdef _M_IX86
	.cop2_direct = direct,
#endif
	.cop2_register_only = 1
};
#define CHECK(x) do { if (!(x)) {printf("Failed %d %s\n",__LINE__,#x);return 1;} }while(0)

static void set_map(struct lightrec_mem_map *m, u32 pc, u32 len, void *addr,
		    const struct lightrec_mem_map_ops *o)
{
	m->pc = pc; m->length = len; m->address = addr; m->ops = o; m->mirror_of = 0;
}

int main(void)
{
	struct lightrec_mem_map maps[PSX_MAP_PPORT_MIRROR + 1];
	struct lightrec_state *state;
	struct lightrec_registers *regs;
	u32 *w; struct block *b; int i;
	void *ram, *bios, *scratch, *hwregs, *pport, *cache, *codebuf;

	memset(maps, 0, sizeof(maps));

	ram     = calloc(1, 0x200000);
	bios    = calloc(1, 0x80000);
	scratch = calloc(1, 0x400);
	hwregs  = calloc(1, 0x2000);
	pport   = calloc(1, 0x10000);
	cache   = calloc(1, 0x200);
	codebuf = VirtualAlloc(NULL, 0x200000, MEM_RESERVE|MEM_COMMIT, PAGE_EXECUTE_READWRITE);

	if (!ram || !bios || !scratch || !hwregs || !pport || !cache || !codebuf)
		return 1;

	set_map(&maps[PSX_MAP_KERNEL_USER_RAM], 0x00000000, 0x200000, ram,     0);
	set_map(&maps[PSX_MAP_BIOS],            0x1fc00000, 0x80000,  bios,    0);
	set_map(&maps[PSX_MAP_SCRATCH_PAD],     0x1f800000, 0x400,    scratch, 0);
	set_map(&maps[PSX_MAP_PARALLEL_PORT],   0x1f000000, 0x10000,  pport,   0);
	set_map(&maps[PSX_MAP_HW_REGISTERS],    0x1f801000, 0x2000,   hwregs,  0);
	set_map(&maps[PSX_MAP_CACHE_CONTROL],   0x5ffe0000, 0x200,    cache,   0);
	set_map(&maps[PSX_MAP_MIRROR1],         0x00200000, 0x200000, ram,     0);
	set_map(&maps[PSX_MAP_MIRROR2],         0x00400000, 0x200000, ram,     0);
	set_map(&maps[PSX_MAP_MIRROR3],         0x00600000, 0x200000, ram,     0);
	set_map(&maps[PSX_MAP_CODE_BUFFER],     0x00000000, 0x200000, codebuf, 0);
	set_map(&maps[PSX_MAP_PPORT_MIRROR],    0x1f000000, 0x10000,  pport,   0);


	w=(u32*)ram;
	w[0]=0x8c820000; /* lw v0,0(a0) */
	w[1]=0x10a00002; /* beq a1,zero,4 */
	w[2]=0;
	w[3]=0x8c830004; /* lw v1,4(a0) */
	w[4]=0x10c00002; /* beq a2,zero,7 */
	w[5]=0;
	w[6]=0x8c870008; /* lw a3,8(a0) */
	w[7]=0x03e00008; /* jr ra */
	w[8]=0;
	w[64]=0x1000ffff; /* terminal spin */
	w[65]=0;
	w[1024]=111;w[1025]=222;w[1026]=333;
	state=lightrec_init("retag",maps,PSX_MAP_PPORT_MIRROR+1,&ops);
	CHECK(state);
	regs=lightrec_get_registers(state);
	for(i=0;i<16;i++) {
		regs->gpr[2]=regs->gpr[3]=regs->gpr[7]=0;
		regs->gpr[4]=4096;
		regs->gpr[5]=(i>0 && i!=11);
		regs->gpr[6]=(i>=7 && i<11);
		if (i==11 || i==14) {
			/* Second change interrupts the retag window. */
			w[0]=(i==11?0x8c820004:0x8c820008);
			lightrec_invalidate(state,0,4);
		}
		regs->gpr[31]=256;
		lightrec_reset_cycle_count(state,0);
		lightrec_execute(state,0,64*1024);
		b=lightrec_find_block(state->block_cache,0);
		CHECK(b);
		if (i==1 || i==12) CHECK(b->flags & BLOCK_SHOULD_RECOMPILE);
		if (i>=2 && i<=5) CHECK(b->retag_left==5-i);
		if (i==6) CHECK(!(b->flags & BLOCK_SHOULD_RECOMPILE));
		if (i==8) CHECK(b->flags & BLOCK_NO_OPCODE_LIST);
		if (i==13) CHECK(b->retag_left==3);
		CHECK(regs->gpr[2]==(i<11?111:i<14?222:333));
		CHECK(regs->gpr[3]==(i>0 && i!=11?222:0));
		CHECK(regs->gpr[7]==(i>=7 && i<11?333:0));
	}
	/* A direct jump to a fresh slot, then a warm one. Keep registers
	 * live across GTE calls, including in the jump delay slot. */
	{
		u32 *from = w + 0x2000 / 4, *to = w + 0x3000 / 4;
		u32 pc, cycles;
		from[0] = 0x24880001; /* addiu t0,a0,1 */
		from[1] = 0x24a90002; /* addiu t1,a1,2 */
		from[2] = 0x4a180001; /* rtps */
		from[3] = 0x01095021; /* addu t2,t0,t1 */
		from[4] = 0x08000c00; /* j 0x3000 */
		from[5] = 0x4a000006; /* nclip */
		to[0] = 0x25420007;   /* addiu v0,t2,7 */
		to[1] = 0x03e00008;   /* jr ra */
		to[2] = 0;
		for (i = 0; i < 8; i++) {
			regs->gpr[31] = 256;
			regs->gpr[4] = 3 + i;
			regs->gpr[5] = 10;
			regs->cp2d[24] = 0;
			if (i == 4) {
				to[0] = 0x25420009;
				lightrec_invalidate(state, 0x80203000, 4); /* RAM mirror */
			}
			lightrec_reset_cycle_count(state, 0);
			lightrec_execute(state, 0x80002000, 128);
			CHECK(regs->gpr[2] == (u32)(16 + i + (i < 4 ? 7 : 9)));
			CHECK(regs->cp2d[24] == 7);
		}
		/* The scheduler must get the destination on cycle expiry.
		 * The target must not execute even when its slot is hot. */
		regs->gpr[2] = 123;
		regs->cp2d[24] = 0;
		lightrec_reset_cycle_count(state, 0);
		pc = lightrec_execute(state, 0x80002000, 1);
		cycles = lightrec_current_cycle_count(state);
		CHECK(pc == 0x80003000 && regs->gpr[2] == 123);
		CHECK(regs->cp2d[24] == 7 && cycles == 12);
#ifdef _M_IX86
		/* Only NCLIP has a specialized entry. RTPS stays generic. */
		CHECK(direct_calls > 0 && direct_calls <= 9);
#endif

		/* A load in the delay slot still uses the delayed-load handler. */
		from[64] = 0x08000c40;  /* j 0x3100 */
		from[65] = 0x8c820000;  /* lw v0,0(a0) */
		to[64] = 0x00401821;    /* addu v1,v0,zero */
		to[65] = 0x03e00008;
		to[66] = 0x00403821;    /* addu a3,v0,zero */
		for (i = 0; i < 6; i++) {
			regs->gpr[4] = 4096;
			regs->gpr[2] = 99;
			regs->gpr[3] = regs->gpr[7] = 0;
			lightrec_reset_cycle_count(state, 0);
			lightrec_execute(state, 0x80002100, 128);
			CHECK(regs->gpr[3] == 99 && regs->gpr[7] == 111);
		}
	}
	puts("Direct dispatch, cycle expiry, mirrored invalidation, GTE and load delay passed");
	/* Reuse the same compiled sites with three different runtime maps.
	 * Warm them on main RAM before changing the address registers. */
	{
		u32 *code = w + 0x4000 / 4;
		static const u32 src[] = { 0x80000180, 0xbfc00180, 0x9f800180, 0x80600180 };
		static const u32 dst[] = { 0xa0000180, 0x80200180, 0x9f800180, 0xa0600180 };
		int pass;
		code[0] = 0x8c88fffc; /* lw t0,-4(a0) */
		code[1] = 0x8089ffff; /* lb t1,-1(a0) */
		code[2] = 0x948afffe; /* lhu t2,-2(a0) */
		code[3] = 0x848bfffe; /* lh t3,-2(a0) */
		code[4] = 0x908cffff; /* lbu t4,-1(a0) */
		code[5] = 0x8c84fffc; /* lw a0,-4(a0) */
		code[6] = 0xaca6fffc; /* sw a2,-4(a1) */
		code[7] = 0xa0a60001; /* sb a2,1(a1) */
		code[8] = 0xa4a60006; /* sh a2,6(a1) */
		code[9] = 0xaca00008; /* sw zero,8(a1) */
		code[10] = 0xaca5000c; /* sw a1,12(a1) */
		code[11] = 0x03e00008;
		code[12] = 0;
		/* Use a fresh block for each policy. Clearing the dispatch LUT
		 * alone can let a matching cached block be relinked. */
		memcpy(code + 0x1000 / 4, code, 13 * sizeof(*code));
		for (pass = 0; pass < 2; pass++) {
			if (pass) lightrec_set_unsafe_opt_flags(state, LIGHTREC_OPT_INV_DMA_ONLY);
			for (i = 0; i < 24; i++) {
				int m = i < 8 ? 0 : i & 3, j;
				u32 *p = m == 2 ? (u32 *)scratch : w;
				u32 sample = 0x81e46700u + i, value = 0x7890ab00u + i;
				u32 *out = p + 0x190 / 4;
				w[0x180 / 4] = 0;
				((u32 *)bios)[0x180 / 4] = 0;
				((u32 *)scratch)[0x180 / 4] = 0;
				(m == 1 ? (u32 *)bios : p)[0x180 / 4] = sample;
				memset(out, 0x55, 5 * sizeof(*out));
				regs->gpr[4] = src[m] + 4;
				regs->gpr[5] = dst[m] + 0x14;
				regs->gpr[6] = value;
				regs->gpr[31] = 256;
				for (j = 0; j < 6; j++)
					lut_write(state, 0x190/4 + j, codebuf);
				lightrec_reset_cycle_count(state, 0);
				lightrec_execute(state, 0x80004000 + pass * 0x1000, 256);
				CHECK(regs->gpr[4] == sample && regs->gpr[8] == sample);
				CHECK(regs->gpr[9] == 0xffffff81 && regs->gpr[10] == 0x81e4);
				CHECK(regs->gpr[11] == 0xffff81e4 && regs->gpr[12] == 0x81);
				CHECK(out[0] == value && out[1] == (0x55550055u | (i << 8)));
				CHECK(out[2] == ((value << 16) | 0x5555u) && !out[3]);
				CHECK(out[4] == dst[m] + 0x14);
				for (j = 0; j < 6; j++)
					CHECK(lut_read(state, 0x190/4 + j) ==
					      (pass || m == 2 || j == 5 ? codebuf : NULL));
			}
		}
		puts("Mapped loads, stores, signed displacements, aliases and LUT checks passed");
	}
	lightrec_destroy(state);
	VirtualFree(codebuf,0,MEM_RELEASE);
	free(ram); free(bios); free(scratch); free(hwregs); free(pport); free(cache);
	puts("JIT retag deadline, completion and guest code invalidation passed");
	return 0;
}
