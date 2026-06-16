/*
 * Frontend glue for the libpcsxcore port: defines the global Config/SaveFuncs
 * and the Sys* functions the core expects the frontend to provide. Host build
 * routes logging to stdio; the Xbox build will route to OutputDebugStringA.
 */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <windows.h>

#include "psxcommon.h"
#include "r3000a.h"

/* Executable code-buffer allocation for the Lightrec JIT. On the desktop
   (DEP/NX) it must be VirtualAlloc'd executable; on Xbox plain memory is
   already executable but VirtualAlloc works there too. */
void *pcsx_alloc_code_buffer(unsigned int size)
{
	return VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE,
			    PAGE_EXECUTE_READWRITE);
}

PcsxConfig Config;
struct PcsxSaveFuncs SaveFuncs;

void SysPrintf(const char *fmt, ...) { va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a); }
void SysMessage(const char *fmt, ...) { va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a); }

int  SysInit(void)  { return 0; }
void SysReset(void) { }
void SysClose(void) { }
void SysRunGui(void) { }
void SysUpdate(void) { }

void *SysLoadLibrary(const char *lib) { (void)lib; return NULL; }
void *SysLoadSym(void *lib, const char *sym) { (void)lib; (void)sym; return NULL; }
const char *SysLibError(void) { return NULL; }
void SysCloseLibrary(void *lib) { (void)lib; }

/* zlib stub: PCSX uncompress() is used only for cosmetic HLE BIOS fonts. */
int uncompress(unsigned char *dest, unsigned long *destLen,
	       const unsigned char *source, unsigned long sourceLen)
{
	(void)dest; (void)source; (void)sourceLen;
	if (destLen) *destLen = 0;
	return -1;
}
