//-----------------------------------------------------------------------------
// xbox_fastmem.c - PTE-aliased mirrored PS1 RAM for lightrec "fast memory".
//
// lightrec runs fastest when the PS1's 2MB RAM is mapped FOUR TIMES (the PS1
// address mirrors) contiguously at base + 0/0x200000/0x400000/0x600000, so it
// can skip the per-access C-wrapper fallbacks (mirrors_mapped path). The POSIX
// build does this with a memfd mmap'd 4x; the Xbox has no mmap, so we do it by
// hand: reserve an 8MB window, then rewrite the page-table entries of the upper
// 6MB to alias the lower 2MB (we're ring-0, the page tables are reachable).
//
// SAFETY: we VERIFY the self-mapped page-table base read-only (comparing a PTE's
// frame against MmGetPhysicalAddress) before writing a single PTE. If anything
// looks wrong we bail with a negative status and the caller falls back to the
// normal (sub-par) allocator -- no crash, no kernel corruption.
//-----------------------------------------------------------------------------

#include <xtl.h>

#define PTE_BASE   0xC0000000u   /* x86 self-mapped page tables (NT-derived) */
#define PAGE_4K    0x1000u
#define RAM_BYTES  0x200000u     /* 2MB PS1 RAM */
#define WIN_BYTES  0x800000u     /* 8MB window = RAM mirrored 4x */

/* kernel imports (linkable from xboxkrnl, not in the RXDK headers) */
LONG WINAPI NtAllocateVirtualMemory(PVOID *BaseAddress, ULONG ZeroBits,
                        PULONG RegionSize, ULONG AllocationType, ULONG Protect);
PVOID WINAPI MmGetPhysicalAddress(PVOID Base);
ULONG WINAPI MmIsAddressValid(PVOID Base);

static void *g_ram;          /* 8MB mirrored window base (RAM lives at +0) */
static int   g_status;       /* 0 untried, 1 ok, <0 = failure stage */
/* originals of the upper-6MB (3 mirrors x 512 pages) PTEs we overwrite, so we can
 * UN-alias before a warm relaunch -- otherwise title teardown frees each aliased
 * physical frame up to 4x (free-list corruption -> the next instance gets garbage
 * memory; observed as XFONT text vanishing after a soft-reset relaunch). */
static unsigned int g_orig_pte[3 * (RAM_BYTES / PAGE_4K)];

int   xbox_fastmem_status(void) { return g_status; }
void *xbox_fastmem_ram(void)    { return g_ram; }

/* the PTE that maps virtual address va (self-mapped page tables) */
static unsigned int *pte_of(void *va)
{
	return (unsigned int *)(PTE_BASE + (((unsigned int)va >> 12) << 2));
}

/* read-only sanity check: the PTE's frame must equal the real physical frame */
static int pte_base_ok(void *va)
{
	unsigned int *pte = pte_of(va);
	unsigned int phys;
	if (!MmIsAddressValid(pte))               /* self-map not where we think */
		return 0;
	phys = (unsigned int)MmGetPhysicalAddress(va);
	return ((*pte & ~0xFFFu) == (phys & ~0xFFFu));
}

/* allocate the 8MB window and alias the upper 6MB onto the lower 2MB.
 * returns 0 on success (g_ram set), negative on any failure. */
int xbox_fastmem_init(void)
{
	void *base = NULL;
	ULONG size = WIN_BYTES;
	unsigned int i, m, pages = RAM_BYTES / PAGE_4K;   /* 512 pages per 2MB */

	if (g_status) return g_status > 0 ? 0 : g_status;  /* once */

	if (NtAllocateVirtualMemory(&base, 0, &size,
	        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) < 0) {
		g_status = -1; return -1;
	}
	memset(base, 0, WIN_BYTES);                 /* fault every page in */

	if (!pte_base_ok(base) || !pte_base_ok((char *)base + 0x400000)) {
		g_status = -2; return -2;               /* PTE base wrong -> bail safely */
	}

	/* point each upper-mirror page's PTE at the matching lower-2MB frame, saving the
	 * original PTE first so xbox_fastmem_teardown() can restore it before a relaunch */
	for (i = 0; i < pages; i++) {
		unsigned int src = *pte_of((char *)base + i * PAGE_4K);
		unsigned int frame = src & ~0xFFFu, flags = src & 0xFFFu;
		for (m = 1; m <= 3; m++) {
			unsigned int *dst = pte_of((char *)base + m * RAM_BYTES + i * PAGE_4K);
			g_orig_pte[(m - 1) * pages + i] = *dst;
			*dst = frame | flags;
		}
	}
	__asm { mov eax, cr3   /* flush TLB so the new aliases take effect */
	        mov cr3, eax }

	/* prove the aliasing: a write through a mirror must appear at the base */
	*(volatile unsigned int *)((char *)base + RAM_BYTES) = 0xDEADBEEFu;
	if (*(volatile unsigned int *)base != 0xDEADBEEFu) { g_status = -3; return -3; }
	*(volatile unsigned int *)((char *)base + 3 * RAM_BYTES + 4) = 0xCAFEF00Du;
	if (*(volatile unsigned int *)((char *)base + 4) != 0xCAFEF00Du) { g_status = -4; return -4; }

	g_ram = base;
	g_status = 1;
	return 0;
}

/* Restore the aliased upper-6MB PTEs to their originals so a subsequent title
 * teardown (XLaunchNewImage warm relaunch) frees each physical frame exactly once.
 * Call right before relaunching. No-op if aliasing never succeeded. */
void xbox_fastmem_teardown(void)
{
	unsigned int i, m, pages = RAM_BYTES / PAGE_4K;
	if (g_status != 1 || !g_ram) return;
	for (i = 0; i < pages; i++)
		for (m = 1; m <= 3; m++)
			*pte_of((char *)g_ram + m * RAM_BYTES + i * PAGE_4K) = g_orig_pte[(m - 1) * pages + i];
	__asm { mov eax, cr3   /* flush TLB so the restored (un-aliased) mappings take effect */
	        mov cr3, eax }
	g_status = 0;
}
