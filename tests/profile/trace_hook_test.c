/* The block entry trace emitted into the real x86 dispatcher. Lightrec is
 * built with XP_TRACE alone, so this file stands in for the recorder. */
#include <windows.h>
#include <stdio.h>
#include "lightrec-private.h"
#include "blockcache.h"

unsigned *xp_trace_ptr, *xp_trace_end;
void lightrec_xp_trace_blocks(struct lightrec_state *state,
			      void (*emit)(unsigned pc, const void *code,
					   unsigned bytes, unsigned ops));

static void cop2(struct lightrec_state *s, u32 op) { (void)s; (void)op; }
static void enable(struct lightrec_state *s, _Bool e) { (void)s; (void)e; }
static const struct lightrec_ops ops = { .cop2_op = cop2, .enable_ram = enable };
#define CHECK(x) do { if (!(x)) {printf("Failed %d %s\n",__LINE__,#x);return 1;} }while(0)

static void set_map(struct lightrec_mem_map *m, u32 pc, u32 len, void *addr)
{
	m->pc = pc; m->length = len; m->address = addr; m->ops = 0; m->mirror_of = 0;
}

static struct { unsigned pc, bytes, ops; const unsigned char *code; } table[64];
static unsigned table_n;
static void note(unsigned pc, const void *code, unsigned bytes, unsigned n)
{
	if (table_n < 64) {
		table[table_n].pc = pc; table[table_n].code = code;
		table[table_n].bytes = bytes; table[table_n].ops = n;
	}
	++table_n;
}
static int listed(unsigned pc)
{
	unsigned i;
	for (i = 0; i < table_n && i < 64; i++)
		if ((table[i].pc & 0x1fffffff) == (pc & 0x1fffffff))
			return (int)i;
	return -1;
}

int main(void)
{
	struct lightrec_mem_map maps[PSX_MAP_PPORT_MIRROR + 1];
	struct lightrec_state *state;
	struct lightrec_registers *regs;
	static unsigned buf[66];
	u32 *w; unsigned i, n;
	unsigned char *codebuf;
	void *ram, *bios, *scratch, *hwregs, *pport, *cache;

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
	set_map(&maps[PSX_MAP_KERNEL_USER_RAM], 0x00000000, 0x200000, ram);
	set_map(&maps[PSX_MAP_BIOS],            0x1fc00000, 0x80000,  bios);
	set_map(&maps[PSX_MAP_SCRATCH_PAD],     0x1f800000, 0x400,    scratch);
	set_map(&maps[PSX_MAP_PARALLEL_PORT],   0x1f000000, 0x10000,  pport);
	set_map(&maps[PSX_MAP_HW_REGISTERS],    0x1f801000, 0x2000,   hwregs);
	set_map(&maps[PSX_MAP_CACHE_CONTROL],   0x5ffe0000, 0x200,    cache);
	set_map(&maps[PSX_MAP_MIRROR1],         0x00200000, 0x200000, ram);
	set_map(&maps[PSX_MAP_MIRROR2],         0x00400000, 0x200000, ram);
	set_map(&maps[PSX_MAP_MIRROR3],         0x00600000, 0x200000, ram);
	set_map(&maps[PSX_MAP_CODE_BUFFER],     0x00000000, 0x200000, codebuf);
	set_map(&maps[PSX_MAP_PPORT_MIRROR],    0x1f000000, 0x10000,  pport);

	/* Three blocks joined by a known jump, a known jump and a register
	 * jump, then a spin that runs until the cycles expire. */
	w = (u32 *)ram;
	w[0x2000/4 + 0] = 0x24880001;  /* addiu t0,a0,1 */
	w[0x2000/4 + 1] = 0x08000c00;  /* j 0x3000 */
	w[0x2000/4 + 2] = 0;
	w[0x3000/4 + 0] = 0x25090002;  /* addiu t1,t0,2 */
	w[0x3000/4 + 1] = 0x08000c40;  /* j 0x3100 */
	w[0x3000/4 + 2] = 0;
	w[0x3100/4 + 0] = 0x25220003;  /* addiu v0,t1,3 */
	w[0x3100/4 + 1] = 0x03e00008;  /* jr ra */
	w[0x3100/4 + 2] = 0;
	w[64] = 0x1000ffff;            /* spin at 0x100 */
	w[65] = 0;

	state = lightrec_init("trace", maps, PSX_MAP_PPORT_MIRROR + 1, &ops);
	CHECK(state);
	regs = lightrec_get_registers(state);

	/* Idle: the hook must leave the pointer and memory alone. Warm every
	 * block so the traced run below takes only compiled code. */
	for (i = 0; i < 12; i++) {
		regs->gpr[31] = 0x100;
		regs->gpr[4] = 10 + i;
		lightrec_reset_cycle_count(state, 0);
		lightrec_execute(state, 0x80002000, 256);
		CHECK(regs->gpr[2] == 16 + i);
		CHECK(!xp_trace_ptr && !xp_trace_end);
	}

	/* Armed with room to spare. */
	for (i = 0; i < 66; i++) buf[i] = 0xdeadbeef;
	xp_trace_ptr = buf + 1;
	xp_trace_end = buf + 65;
	regs->gpr[31] = 0x100;
	regs->gpr[4] = 40;
	lightrec_reset_cycle_count(state, 0);
	lightrec_execute(state, 0x80002000, 64);
	CHECK(regs->gpr[2] == 46);
	CHECK(xp_trace_ptr > buf + 4 && xp_trace_ptr < buf + 65);
	n = (unsigned)(xp_trace_ptr - (buf + 1));
	CHECK(buf[0] == 0xdeadbeef && *xp_trace_ptr == 0xdeadbeef);
	CHECK(buf[1] == 0x80002000 && buf[2] == 0x80003000 && buf[3] == 0x80003100);
	for (i = 3; i < n; i++)
		CHECK((buf[1 + i] & 0x1fffffff) == 0x100);
	printf("Traced %u block entries: %08X %08X %08X then %u at %08X\n",
	       n, buf[1], buf[2], buf[3], n - 3, buf[4]);

	/* Every traced block is in the table, with code inside the buffer. */
	lightrec_xp_trace_blocks(state, note);
	CHECK(table_n >= 4 && table_n <= 64);
	for (i = 0; i < n; i++) {
		int at = listed(buf[1 + i]);
		CHECK(at >= 0 && table[at].bytes && table[at].ops);
		CHECK(table[at].code >= codebuf &&
		      table[at].code + table[at].bytes <= codebuf + 0x200000);
	}

	/* A full buffer clears the pointer and nothing is written past it. */
	for (i = 0; i < 66; i++) buf[i] = 0xdeadbeef;
	xp_trace_ptr = buf + 1;
	xp_trace_end = buf + 5;   /* room for exactly the four entries */
	regs->gpr[31] = 0x100;
	regs->gpr[4] = 50;
	lightrec_reset_cycle_count(state, 0);
	lightrec_execute(state, 0x80002000, 256);
	CHECK(regs->gpr[2] == 56 && !xp_trace_ptr);
	CHECK(buf[0] == 0xdeadbeef && buf[1] == 0x80002000 && buf[3] == 0x80003100);
	CHECK((buf[4] & 0x1fffffff) == 0x100 && buf[5] == 0xdeadbeef);

	lightrec_destroy(state);
	VirtualFree(codebuf, 0, MEM_RELEASE);
	puts("Dispatcher block trace passed");
	return 0;
}
