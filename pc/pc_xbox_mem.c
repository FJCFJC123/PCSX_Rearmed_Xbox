/* pc_xbox_mem.c -- emulate the OG Xbox memory model on the PC (PC_DX8) build.
 *
 * Goal (the "shared memory bus"): run the lightrec JIT + PS1 memory + GPU memory
 * from a layout that matches the console -- 64/128MB modes, a contiguous pool, and
 * the fast-mem RAM mirror -- so PC and Xbox behave alike (only sound stays
 * platform-specific). This reproduces, with portable Win32 file mappings, the two
 * Xbox-only tricks:
 *   - xbox_fastmem.c : 2MB PS1 RAM aliased 4x in a contiguous 8MB window (PTE trick
 *     on console; here a 2MB section mapped four times via reserve/free/MapViewOfFileEx)
 *   - xbox_gpu_dx8.cpp MmAllocateContiguousMemoryEx upper-bank pool : a single
 *     mode-sized section + a bump allocator honoring a low/upper-bank split.
 *
 * PC-only: this file is compiled only in the PC_DX8 build.
 */
#include <windows.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>

/* =====================================================================
 * lightrec fast-mem: 2MB PS1 RAM mirrored 4x in a contiguous 8MB window.
 * Provides the xbox_fastmem_* interface that pcsx_stubs.c's LIGHTREC_CUSTOM_MAP
 * path calls, so on PC the mirrors are TRUE aliases (lightrec sets mirrors_mapped
 * and skips its C-wrapper fallbacks -- matching the console's fast path).
 * ===================================================================== */
#define FM_RAM   0x200000u   /* 2 MB PS1 RAM */
#define FM_WIN   0x800000u   /* 8 MB window = RAM mirrored 4x */

static HANDLE g_fm_sect;
static void  *g_fm_base;     /* 8MB window base (RAM at +0, mirrors at +2/+4/+6MB), or NULL */

static int    g_fm_unified;  /* the window sits at one of the console's fixed bases */
static struct { unsigned offset, size; void *at; } g_fm_area[4];

void *xbox_fastmem_ram(void) { return g_fm_base; }

/* As on the console: a block at window base + offset, kept once placed. */
void *xbox_fastmem_area(unsigned int offset, unsigned int bytes)
{
	void *want;
	int i;
	if (!g_fm_base || !g_fm_unified) return NULL;
	for (i = 0; i < 4 && g_fm_area[i].at; i++)
		if (g_fm_area[i].offset == offset)
			return g_fm_area[i].size >= bytes ? g_fm_area[i].at : NULL;
	if (i == 4) return NULL;
	want = (char *)g_fm_base + offset;
	if (VirtualAlloc(want, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) != want)
		return NULL;
	g_fm_area[i].offset = offset; g_fm_area[i].size = bytes; g_fm_area[i].at = want;
	fprintf(stdout, "[xmem] area +%08X (%u KB) at %p\n", offset, bytes >> 10, want);
	return want;
}

int xbox_fastmem_init(void)
{
	char *base; int i;
	if (g_fm_base) return 1;
	g_fm_sect = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, FM_RAM, NULL);
	if (!g_fm_sect) return -1;
	/* reserve a contiguous 8MB VA, release it, then map the SAME 2MB section 4x into
	 * it at adjacent addresses. Single-threaded init, so the reserve/free/map window
	 * is safe; if any mapping doesn't land where asked, unwind and let the caller
	 * fall back to a plain malloc'd 8MB block (mirrors then aren't true aliases). */
	/* Prefer the bases the console build uses, so the scratchpad and BIOS can
	 * sit at base + their PS1 physical address (xbox_fastmem_area). */
	base = (char *)VirtualAlloc((void *)0x40000000, FM_WIN, MEM_RESERVE, PAGE_NOACCESS);
	if (!base) base = (char *)VirtualAlloc((void *)0x10000000, FM_WIN, MEM_RESERVE, PAGE_NOACCESS);
	g_fm_unified = base != NULL;
	if (!base) base = (char *)VirtualAlloc(NULL, FM_WIN, MEM_RESERVE, PAGE_NOACCESS);
	if (!base) { CloseHandle(g_fm_sect); g_fm_sect = 0; return -1; }
	VirtualFree(base, 0, MEM_RELEASE);
	for (i = 0; i < 4; i++) {
		void *want = base + (size_t)i * FM_RAM;
		void *got  = MapViewOfFileEx(g_fm_sect, FILE_MAP_WRITE, 0, 0, FM_RAM, want);
		if (got != want) {
			int j; for (j = 0; j < i; j++) UnmapViewOfFile(base + (size_t)j * FM_RAM);
			if (got) UnmapViewOfFile(got);
			CloseHandle(g_fm_sect); g_fm_sect = 0;
			fprintf(stdout, "[xmem] fastmem 2MBx4 mirror unavailable -> malloc fallback\n");
			return -1;
		}
	}
	g_fm_base = base;
	/* self-test: write through mirror 3, read through the base (must alias) */
	{
		volatile unsigned *p0 = (volatile unsigned *)base;
		volatile unsigned *p3 = (volatile unsigned *)(base + 3u * FM_RAM);
		*p0 = 0xCAFEBABEu;
		if (*p3 != 0xCAFEBABEu)
			fprintf(stdout, "[xmem] WARNING: fastmem mirror self-test FAILED\n");
		else
			fprintf(stdout, "[xmem] fastmem 2MBx4 mirror OK @ %p (mirrors are true aliases)\n", base);
		*p0 = 0;
	}
	return 1;
}

void xbox_fastmem_teardown(void)
{
	int i;
	if (g_fm_base) { for (i = 0; i < 4; i++) UnmapViewOfFile((char *)g_fm_base + (size_t)i * FM_RAM); g_fm_base = 0; }
	if (g_fm_sect) { CloseHandle(g_fm_sect); g_fm_sect = 0; }
}

/* =====================================================================
 * Contiguous pool: mimic MmAllocateContiguousMemoryEx + the 64/128MB split.
 * One mode-sized pagefile-backed section mapped once; a bump allocator hands out
 * aligned blocks from either the LOW bank (offset 0 up) or the UPPER bank
 * (offset 64MB up, 128MB mode only) so the renderer can place its 16bpp texture
 * cache in the upper bank like the console and exercise 64MB-mode pressure on PC.
 * ===================================================================== */
#define XMEM_UPPER_BASE 0x04000000u   /* 64 MB: start of the upper bank (128MB mode) */

static HANDLE         g_pool_sect;
static unsigned char *g_pool;          /* mapped base; pool offset 0 == "physical 0" */
static size_t         g_pool_size;
static size_t         g_lo_next;       /* low-bank bump cursor (from 0) */
static size_t         g_hi_next;       /* upper-bank bump cursor (from 64MB) */
static int            g_pool_mb;       /* 64 or 128 */

int  xbox_pcmem_mode_mb(void) { return g_pool_mb; }

/* total_mb: 64 or 128 (the emulated console memory mode). */
int xbox_pcmem_init(int total_mb)
{
	if (g_pool) return 1;
	if (total_mb != 64 && total_mb != 128) total_mb = 128;
	g_pool_mb   = total_mb;
	g_pool_size = (size_t)total_mb << 20;
	g_pool_sect = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
	                                 (DWORD)g_pool_size, NULL);
	if (!g_pool_sect) return -1;
	g_pool = (unsigned char *)MapViewOfFile(g_pool_sect, FILE_MAP_WRITE, 0, 0, g_pool_size);
	if (!g_pool) { CloseHandle(g_pool_sect); g_pool_sect = 0; return -1; }
	g_lo_next = 0;
	g_hi_next = (total_mb == 128) ? XMEM_UPPER_BASE : 0;   /* 64MB: everything is "low" */
	fprintf(stdout, "[xmem] contiguous pool: %d MB @ %p (upper bank %s)\n",
	        total_mb, (void *)g_pool, total_mb == 128 ? "64-128MB" : "n/a (64MB mode)");
	return 1;
}

/* Allocate a contiguous, aligned block. want_upper requests the upper bank (128MB
 * mode); on 64MB it transparently comes from the single low arena. Returns NULL on
 * exhaustion (so the caller can fall back / report 64MB-mode pressure). */
void *xbox_pcmem_contig_alloc(size_t size, int want_upper, size_t align)
{
	size_t *cur, top, off;
	if (!g_pool || size == 0) return 0;
	if (align < 0x1000) align = 0x1000;                  /* page-align like the console */
	if (want_upper && g_pool_mb == 128) { cur = &g_hi_next; top = g_pool_size; }
	else if (want_upper)                { cur = &g_lo_next; top = XMEM_UPPER_BASE ? g_pool_size : g_pool_size; }
	else                                { cur = &g_lo_next; top = (g_pool_mb == 128) ? XMEM_UPPER_BASE : g_pool_size; }
	off = (*cur + (align - 1)) & ~(align - 1);
	if (off + size > top) return 0;                      /* bank exhausted */
	*cur = off + size;
	return g_pool + off;
}

/* gpu.vram (PS1 VRAM) from the contiguous pool -- mimics the NV2A, where gpu.vram
 * is MmAllocateContiguousMemoryEx'd from the same contiguous pool as the textures.
 * Lazy-inits the pool (128MB default) and caches the block so repeated GPUinit/
 * shutdown cycles (game switches) reuse it (the bump allocator doesn't free); each
 * call re-zeroes it to match gpulib's fresh-calloc semantics. Falls back to calloc. */
void *xbox_pcmem_vram_alloc(unsigned int size)
{
	static void *s_vram; static unsigned int s_size;
	if (!s_vram) {
		if (!g_pool) xbox_pcmem_init(128);
		s_vram = xbox_pcmem_contig_alloc(size, 0 /*low bank*/, 0x1000);
		if (!s_vram) { s_vram = calloc(size, 1); fprintf(stdout, "[xmem] gpu.vram pool full -> calloc fallback\n"); }
		else fprintf(stdout, "[xmem] gpu.vram %u KB from contiguous pool @ %p (NV2A-style)\n", size >> 10, s_vram);
		s_size = size;
	}
	if (s_vram && size <= s_size) memset(s_vram, 0, size);   /* fresh, like the calloc path */
	return s_vram;
}

void xbox_pcmem_teardown(void)
{
	if (g_pool)      { UnmapViewOfFile(g_pool); g_pool = 0; }
	if (g_pool_sect) { CloseHandle(g_pool_sect); g_pool_sect = 0; }
}
