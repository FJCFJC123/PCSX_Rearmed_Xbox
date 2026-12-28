/* xbox_guard.c - see xbox_guard.h. */
#ifdef _XBOX
#include <xtl.h>
LONG WINAPI NtAllocateVirtualMemory(PVOID *BaseAddress, ULONG ZeroBits,
                        PULONG RegionSize, ULONG AllocationType, ULONG Protect);
LONG WINAPI NtFreeVirtualMemory(PVOID *BaseAddress, PULONG RegionSize, ULONG FreeType);
#else
#include <windows.h>
#endif
#include <string.h>
#include "xbox_guard.h"

#ifndef XBOX_GUARD_FILE
/* D: is the folder default.xbe was started from. */
#define XBOX_GUARD_FILE "D:\\faults.txt"
#endif

#define WINDOW   0x20000000u   /* the 512 MB a direct access can reach */
#define PAGE     0x1000u
#define RING     32            /* pages kept mapped; the oldest is given back */
#define KEEP     16            /* accesses listed in the report */
#define TEST_AT  0x10000000u   /* window offset the self-test faults at */

static unsigned g_base;
static const char *g_disc;
static unsigned g_ring[RING], g_next;
static unsigned g_count, g_written;
static int g_test, g_dirty;
static struct { unsigned addr, eip, write; char disc[12]; } g_seen[KEEP];
static unsigned g_kept;

static int page_commit(unsigned page)
{
	void *p = (void *)(page & ~0xFFFFu);
#ifdef _XBOX
	ULONG n = 0x10000;
	/* Refused when an earlier page already reserved this 64 KiB block. */
	NtAllocateVirtualMemory(&p, 0, &n, MEM_RESERVE, PAGE_READWRITE);
	p = (void *)page; n = PAGE;
	return NtAllocateVirtualMemory(&p, 0, &n, MEM_COMMIT, PAGE_READWRITE) >= 0;
#else
	VirtualAlloc(p, 0x10000, MEM_RESERVE, PAGE_READWRITE);
	return VirtualAlloc((void *)page, PAGE, MEM_COMMIT, PAGE_READWRITE) != NULL;
#endif
}

static void page_decommit(unsigned page)
{
#ifdef _XBOX
	void *p = (void *)page;
	ULONG n = PAGE;
	NtFreeVirtualMemory(&p, &n, MEM_DECOMMIT);
#else
	VirtualFree((void *)page, PAGE, MEM_DECOMMIT);
#endif
}

int __cdecl xbox_guard_handler(void *record, void *frame, void *context, void *dispatch)
{
	EXCEPTION_RECORD *er = (EXCEPTION_RECORD *)record;
	CONTEXT *ctx = (CONTEXT *)context;
	unsigned addr, page, i;

	(void)frame; (void)dispatch;
	/* 1 passes the exception on, 0 retries the instruction. */
	if (!g_base || (er->ExceptionFlags & 6) ||
	    er->ExceptionCode != 0xC0000005u || er->NumberParameters < 2)
		return 1;
	addr = (unsigned)er->ExceptionInformation[1];
	if (addr - g_base >= WINDOW)
		return 1;
	page = addr & ~(PAGE - 1);
	for (i = 0; i < RING; i++)
		if (g_ring[i] == page)
			return 1;           /* already mapped, so not ours to fix */
	if (!page_commit(page))
		return 1;
	if (g_ring[g_next])
		page_decommit(g_ring[g_next]);
	g_ring[g_next] = page;
	g_next = (g_next + 1) % RING;

	if (g_kept < KEEP) {
		g_seen[g_kept].addr = addr - g_base;
		g_seen[g_kept].eip = (unsigned)ctx->Eip;
		g_seen[g_kept].write = er->ExceptionInformation[0] != 0;
		g_seen[g_kept].disc[0] = 0;
		if (g_disc)
			strncpy(g_seen[g_kept].disc, g_disc, sizeof(g_seen[0].disc) - 1);
		g_seen[g_kept].disc[sizeof(g_seen[0].disc) - 1] = 0;
		++g_kept;
	}
	++g_count;
	return 0;
}

static void ring_clear(void)
{
	unsigned i;
	for (i = 0; i < RING; i++) {
		if (g_ring[i]) page_decommit(g_ring[i]);
		g_ring[i] = 0;
	}
	g_next = 0;
}

void xbox_guard_setup(void *base, const char *disc)
{
	if (g_base && g_base != (unsigned)base)
		ring_clear();
	g_base = (unsigned)base;
	g_disc = disc;
	g_dirty = 1;
}

unsigned xbox_guard_count(void) { return g_count; }

int xbox_guard_selftest(void)
{
	volatile struct xbox_guard_frame frame;
	volatile unsigned *p, *q;
	unsigned before = g_count, kept = g_kept, read = 1;
	int ok;

	g_dirty = 1;
	if (!g_base) return g_test = 0;
	p = (volatile unsigned *)(g_base + TEST_AT);
	q = p + PAGE / sizeof(*p);

	/* The kernel must be able to place a page here before we fault on it. */
	if (!page_commit((unsigned)p)) { g_base = 0; return g_test = -1; }
	p[0] = 0x1234;
	ok = p[0] == 0x1234;
	page_decommit((unsigned)p);
	if (!ok) { g_base = 0; return g_test = -1; }

	xbox_guard_enter(&frame);
	read = p[1];              /* load from an unmapped page */
	p[2] = 0x600DF00Du;
	q[0] = 0xC0DEu;           /* store to another */
	xbox_guard_leave(&frame);

	ok = read == 0 && p[2] == 0x600DF00Du && q[0] == 0xC0DEu &&
	     g_count == before + 2;
	ring_clear();
	g_count = before;
	g_kept = kept;
	return g_test = ok ? 1 : -2;
}

static char *put(char *o, const char *s) { while (*s) *o++ = *s++; return o; }
static char *put_hex(char *o, unsigned v)
{
	int i;
	for (i = 28; i >= 0; i -= 4) *o++ = "0123456789ABCDEF"[(v >> i) & 15];
	return o;
}
static char *put_num(char *o, unsigned v, int digits)
{
	int i;
	for (i = digits - 1; i >= 0; i--) { o[i] = (char)('0' + v % 10); v /= 10; }
	return o + digits;
}
static char *put_time(char *o)
{
	SYSTEMTIME t;
	GetLocalTime(&t);
	o = put_num(o, t.wYear, 4); *o++ = '-';
	o = put_num(o, t.wMonth, 2); *o++ = '-';
	o = put_num(o, t.wDay, 2); *o++ = ' ';
	o = put_num(o, t.wHour, 2); *o++ = ':';
	o = put_num(o, t.wMinute, 2);
	return put(o, "  ");
}

static HANDLE log_try(const char *path)
{
	return CreateFileA(path, GENERIC_WRITE, 0, NULL, OPEN_ALWAYS,
	                   FILE_ATTRIBUTE_NORMAL, NULL);
}

#ifdef _XBOX
/* The kernel's own record of the running image, such as
 * \Device\Harddisk0\Partition6\Apps\PS1\default.xbe. */
typedef struct { unsigned short Length, MaximumLength; char *Buffer; } guard_str;
__declspec(dllimport) extern guard_str XeImageFileName;
extern char g_path_root[128];

/* The image's folder through the drive letter of its partition, for when
 * D: cannot be written. 0 if the image is not on a hard disk partition. */
static int image_folder(char *out, unsigned room)
{
	static const char dev[] = "\\Device\\Harddisk0\\Partition";
	static const char letter[] = "ECXYZFG";       /* partitions 1..7 */
	const char *s = XeImageFileName.Buffer;
	unsigned n = XeImageFileName.Length, k = sizeof(dev) - 1, end;
	if (!s || n < k + 3 || memcmp(s, dev, k) || s[k] < '1' || s[k] > '7' || s[k + 1] != '\\')
		return 0;
	for (end = n; end > k + 1 && s[end - 1] != '\\'; end--) ;
	if (end - (k + 1) + 2 + sizeof("faults.txt") > room) return 0;
	out[0] = letter[s[k] - '1']; out[1] = ':';
	memcpy(out + 2, s + k + 1, end - (k + 1));       /* "\dir\" */
	strcpy(out + 2 + end - (k + 1), "faults.txt");
	return 1;
}
#endif

static HANDLE log_open(void)
{
	HANDLE f = log_try(XBOX_GUARD_FILE);
#ifdef _XBOX
	char path[200];
	if (f == INVALID_HANDLE_VALUE && image_folder(path, sizeof(path)))
		f = log_try(path);
	if (f == INVALID_HANDLE_VALUE && strlen(g_path_root) < 128) {
		strcpy(path, g_path_root);                /* where the settings file lives */
		strcat(path, "\\faults.txt");
		f = log_try(path);
	}
#endif
	return f;
}

/* A running log beside default.xbe. Lines are only added: one when the file
 * is created, one for each caught access (the first KEEP per power on) and
 * one whenever the self-test fails. */
void xbox_guard_report(void)
{
	static char text[512 + KEEP * 80];
	static unsigned logged;
	static int test_logged, full_logged;
	char *o = text;
	HANDLE f;
	DWORD done;
	int fresh;

	if (!g_dirty && g_count == g_written) return;
	g_dirty = 0;
	g_written = g_count;

	f = log_open();
	if (f == INVALID_HANDLE_VALUE) return;
	fresh = SetFilePointer(f, 0, NULL, FILE_END) == 0;

	if (fresh)
		o = put(o, "PS1 fault guard log. A line is added for each guest access that\r\n"
		           "missed every mapped area and was given a blank page instead.\r\n"
		           "time              disc         PS1 address  access  host code\r\n");
	if (g_test && (fresh || g_test < 0) && test_logged != g_test) {
		test_logged = g_test;
		o = put_time(o);
		o = put(o, g_test == 1 ? "self-test passed" :
		           g_test == -1 ? "self-test FAILED, a page could not be placed; guard is off" :
		                          "self-test FAILED, the faults were not handled as expected");
		o = put(o, "\r\n");
	}
	for (; logged < g_kept; logged++) {
		char *col;
		o = put_time(o);
		col = o + 13;
		o = put(o, g_seen[logged].disc);
		while (o < col) *o++ = ' ';
		o = put_hex(o, g_seen[logged].addr);
		o = put(o, g_seen[logged].write ? "     store   " : "     load    ");
		o = put_hex(o, g_seen[logged].eip);
		o = put(o, "\r\n");
	}
	if (g_count > g_kept && !full_logged) {
		full_logged = 1;
		o = put_time(o);
		o = put(o, "more accesses followed; no more are listed until the next power on\r\n");
	}
	if (o != text)
		WriteFile(f, text, (DWORD)(o - text), &done, NULL);
	CloseHandle(f);
}
