//-----------------------------------------------------------------------------
// xbox_codepage.c - the recompiler's 8 MB code buffer on two 4 MB pages.
//
// The buffer used to come from malloc: about 2,000 scattered 4 KiB pages. The
// Pentium III drops a software prefetch whose page is not in the data TLB,
// and code pages are never there (they are only executed), so the
// dispatcher's code prefetch did nothing. It also has only 32 instruction
// TLB entries for 4 KiB pages against a few hundred code pages run per
// vblank. Two 4 MB pages have their own TLB entries (8 for data, 2 for
// instructions), so the whole buffer stays mapped in both.
//
// We run in ring 0 and already rewrite page table entries (xbox_fastmem.c).
// Here two page directory entries are written for an address range nothing
// else uses. SAFETY: the self-mapped page directory is verified read-only
// first, the two entries must be empty, the physical memory must be 4 MB
// aligned, and the mapping is tested before use. Any failure leaves the
// page directory as it was and the caller falls back to malloc.
//-----------------------------------------------------------------------------

#include <xtl.h>
#include <string.h>

#define PTE_BASE  0xC0000000u
#define PDE_BASE  0xC0300000u
#define BIG       0x400000u
#define CHUNKS    2
#define CODE_VA   0x60000000u   /* above the fast memory window's last block */

PVOID WINAPI MmAllocateContiguousMemoryEx(ULONG Bytes, ULONG Lowest,
                        ULONG Highest, ULONG Alignment, ULONG Protect);
VOID  WINAPI MmFreeContiguousMemory(PVOID Base);
PVOID WINAPI MmGetPhysicalAddress(PVOID Base);
ULONG WINAPI MmIsAddressValid(PVOID Base);

static void *g_chunk[CHUNKS];        /* kernel addresses of the two blocks */
static unsigned g_phys[CHUNKS];
static int g_status;                 /* 0 untried, 1 mapped, <0 failure stage */
static int g_set_pse;

int xbox_codepage_status(void) { return g_status; }

static unsigned *pde_of(unsigned va)
{
	return (unsigned *)(PDE_BASE + ((va >> 22) << 2));
}

static void flush_tlb(void)
{
	__asm { mov eax, cr3
	        mov cr3, eax }
}

/* The directory entry of an ordinary address must point at the page table
 * that the self map shows for it. */
static int pde_base_ok(void *sample)
{
	unsigned va = (unsigned)sample;
	unsigned *pde = pde_of(va);
	unsigned *pte = (unsigned *)(PTE_BASE + ((va >> 12) << 2));
	if (!MmIsAddressValid(pde) || !MmIsAddressValid(pte)) return 0;
	if (!(*pde & 1) || (*pde & 0x80)) return 0;
	return (*pde & ~0xFFFu) == ((unsigned)MmGetPhysicalAddress(pte) & ~0xFFFu);
}

static void release(void)
{
	int i;
	for (i = 0; i < CHUNKS; i++) {
		if (g_chunk[i]) MmFreeContiguousMemory(g_chunk[i]);
		g_chunk[i] = NULL;
	}
}

static void write_status(void)
{
	static const char hex[] = "0123456789ABCDEF";
	char text[160], *o = text;
	const char *s = g_status == 1 ? "code buffer on 4 MB pages: yes" :
	                "code buffer on 4 MB pages: no, stage ";
	HANDLE f;
	DWORD done;
	int i, k;
	while (*s) *o++ = *s++;
	if (g_status != 1) *o++ = (char)('0' - g_status);
	for (i = 0; i < CHUNKS && g_status == 1; i++) {
		const char *p = "  physical ";
		while (*p) *o++ = *p++;
		for (k = 28; k >= 0; k -= 4) *o++ = hex[(g_phys[i] >> k) & 15];
	}
	if (g_set_pse) { const char *p = "  (page size extension switched on)"; while (*p) *o++ = *p++; }
	*o++ = '\r'; *o++ = '\n';
	f = CreateFileA("D:\\codepage.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
	                FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) return;
	WriteFile(f, text, (DWORD)(o - text), &done, NULL);
	CloseHandle(f);
}

/* One buffer for the whole session, handed out again for each game.
 * NULL if it could not be set up; the caller then uses malloc. */
void *xbox_codepage_alloc(unsigned int size)
{
	unsigned cr4_value, i;
	volatile unsigned *probe;

	if (g_status == 1) return size <= CHUNKS * BIG ? (void *)CODE_VA : NULL;
	if (g_status) return NULL;
	g_status = -1;
	if (size > CHUNKS * BIG) goto done;

	g_status = -2;
	if (!pde_base_ok(&i)) goto done;        /* the stack: ordinary 4 KiB pages */

	g_status = -3;
	for (i = 0; i < CHUNKS; i++)
		if (!MmIsAddressValid(pde_of(CODE_VA + i * BIG)) ||
		    *pde_of(CODE_VA + i * BIG))
			goto done;

	g_status = -4;
	for (i = 0; i < CHUNKS; i++) {
		g_chunk[i] = MmAllocateContiguousMemoryEx(BIG, 0, 0x7FFFFFFF, BIG,
		                                          PAGE_READWRITE);
		if (!g_chunk[i]) { release(); goto done; }
		g_phys[i] = (unsigned)MmGetPhysicalAddress(g_chunk[i]);
		if (!g_phys[i] || (g_phys[i] & (BIG - 1))) { release(); goto done; }
	}

	__asm { _emit 0x0F
	        _emit 0x20
	        _emit 0xE0              /* mov eax, cr4 */
	        mov cr4_value, eax }
	if (!(cr4_value & 0x10)) {
		cr4_value |= 0x10;      /* page size extension */
		__asm { mov eax, cr4_value
		        _emit 0x0F
		        _emit 0x22
		        _emit 0xE0 }    /* mov cr4, eax */
		g_set_pse = 1;
	}

	/* present, writable, accessed, dirty, 4 MB */
	for (i = 0; i < CHUNKS; i++)
		*pde_of(CODE_VA + i * BIG) = g_phys[i] | 0xE3;
	flush_tlb();

	/* The new range and the kernel's view of the same memory must agree,
	 * and code placed there must run. */
	g_status = -5;
	for (i = 0; i < CHUNKS; i++) {
		probe = (volatile unsigned *)(CODE_VA + i * BIG + (BIG - 8));
		*probe = 0xC0DE0000u + i;
		if (*(volatile unsigned *)((char *)g_chunk[i] + (BIG - 8)) != 0xC0DE0000u + i)
			goto undo;
		*(volatile unsigned *)g_chunk[i] = 0x900DF00Du + i;
		if (*(volatile unsigned *)(CODE_VA + i * BIG) != 0x900DF00Du + i)
			goto undo;
	}
	*(volatile unsigned char *)CODE_VA = 0xC3;       /* ret */
	((void (*)(void))CODE_VA)();
	g_status = 1;
	goto done;

undo:
	for (i = 0; i < CHUNKS; i++)
		*pde_of(CODE_VA + i * BIG) = 0;
	flush_tlb();
	release();
done:
	write_status();
	return g_status == 1 ? (void *)CODE_VA : NULL;
}

int xbox_codepage_owns(const void *p)
{
	return g_status == 1 && (unsigned)p - CODE_VA < CHUNKS * BIG;
}

/* The kernel's own lookup is not asked about a range it did not map. */
unsigned xbox_codepage_phys(const void *p)
{
	unsigned at = (unsigned)p - CODE_VA;
	return xbox_codepage_owns(p) ? g_phys[at / BIG] + at % BIG : 0;
}

/* Before a relaunch or a return to the dashboard: remove the two entries and
 * hand the memory back, so the next title starts from a clean page directory. */
void xbox_codepage_teardown(void)
{
	unsigned i;
	if (g_status != 1) return;
	for (i = 0; i < CHUNKS; i++)
		*pde_of(CODE_VA + i * BIG) = 0;
	flush_tlb();
	release();
	g_status = 0;
}
