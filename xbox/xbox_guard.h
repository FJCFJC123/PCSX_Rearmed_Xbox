/* xbox_guard.h - catch direct guest accesses that miss every mapped area.
 *
 * With the unified layout a recompiled load or store is "mask to 512 MB, add
 * the window base". Only RAM, the parallel port, the scratchpad and hardware
 * page, and the BIOS are mapped inside that 512 MB, so a guest access through
 * a bad pointer faults. The guard maps a zeroed page at the address, records
 * the access and resumes, which is the old "wrong bytes, keeps running"
 * behaviour at no cost to the generated code. */
#ifndef XBOX_GUARD_H
#define XBOX_GUARD_H

#include <intrin.h>

#ifdef __cplusplus
extern "C" {
#endif

/* An x86 exception registration record. It must live on the stack of the
 * function that stays active while the guarded code runs. */
struct xbox_guard_frame { void *prev; void *handler; };

int __cdecl xbox_guard_handler(void *record, void *frame, void *context, void *dispatch);

/* base is the unified window, or NULL to switch the guard off. disc names the
 * running game in the report. */
void xbox_guard_setup(void *base, const char *disc);
/* Fault on purpose. 1 passed, 0 guard off, negative failed. */
int xbox_guard_selftest(void);
/* Rewrite the report file if anything changed. Call once per vblank. */
void xbox_guard_report(void);
unsigned xbox_guard_count(void);

static __forceinline void xbox_guard_enter(volatile struct xbox_guard_frame *f)
{
	f->prev = (void *)__readfsdword(0);
	f->handler = (void *)xbox_guard_handler;
	__writefsdword(0, (unsigned long)f);
}

static __forceinline void xbox_guard_leave(volatile struct xbox_guard_frame *f)
{
	__writefsdword(0, (unsigned long)f->prev);
}

#ifdef __cplusplus
}
#endif
#endif
