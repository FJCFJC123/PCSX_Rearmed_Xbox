/*
 * Xbox frontend glue for libpcsxcore (counterpart to the host pcsx_glue.c).
 * Logging goes to the debug channel; the JIT code buffer is plain malloc --
 * directly executable on Xbox (no NX bit).
 */
#include <xtl.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>

#include "psxcommon.h"
#include "r3000a.h"

PcsxConfig Config;
struct PcsxSaveFuncs SaveFuncs;

/* vsnprintf now works (xbox_crt_shim.c), so format properly for the debug log. */
void SysPrintf(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	OutputDebugStringA(buf);
}
void SysMessage(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	OutputDebugStringA(buf);
}

int  SysInit(void)  { return 0; }
void SysReset(void) { }
void SysClose(void) { }
void SysRunGui(void) { }
void SysUpdate(void) { }
void *SysLoadLibrary(const char *lib) { (void)lib; return 0; }
void *SysLoadSym(void *lib, const char *sym) { (void)lib; (void)sym; return 0; }
const char *SysLibError(void) { return 0; }
void SysCloseLibrary(void *lib) { (void)lib; }

/* Executable code buffer. The session-long buffer on 4 MB pages when it could
 * be set up (xbox_codepage.c), else malloc, which is executable on Xbox. */
extern void *xbox_codepage_alloc(unsigned int size);
void *pcsx_alloc_code_buffer(unsigned int size)
{
	void *p = xbox_codepage_alloc(size);
	return p ? p : malloc(size);
}

/* The RXDK CRT's getenv() hangs with no environment block. All callers use it
   for optional config (defaulting off when NULL), so override it to return NULL.
   An obj definition takes precedence over the CRT lib's. */
char *getenv(const char *name) { (void)name; return 0; }

/* zlib uncompress stub (HLE BIOS fonts only). */
int uncompress(unsigned char *dest, unsigned long *destLen,
	       const unsigned char *source, unsigned long sourceLen)
{
	(void)dest; (void)source; (void)sourceLen;
	if (destLen) *destLen = 0;
	return -1;
}
