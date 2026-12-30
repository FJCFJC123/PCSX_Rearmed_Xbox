/*
 * Null device/plugin stubs for the libpcsxcore port. The CPU core (Lightrec +
 * GTE + DMA + timers + HLE BIOS) is fully linked; these satisfy the peripheral
 * symbols it references so we can boot and run PS1 code without GPU/SPU/CD yet.
 * Real implementations (gpu_unai, spunull, cdrom) replace these incrementally.
 *
 * Note: lightrec_init_mmap/free_mmap are only referenced under
 * if(LIGHTREC_CUSTOM_MAP)==0 (never executed) — that's the seam where the
 * future fast direct-mapped Xbox memory (XPhysicalAllocEx + PTE aliasing) plugs
 * in by setting LIGHTREC_CUSTOM_MAP=1.
 */
#include "xbox/xbox_profile.h"
#include <zlib.h>

#include "psxcommon.h"
#include "r3000a.h"
#include "psxcounters.h"
#include "plugins.h"
#include "cdrom.h"
#include "cdrom-async.h"
#include "ppf.h"
#include "sio.h"
#include "spu.h"
#include "psxdma.h"
#include "psxevents.h"
#include "psxhw.h"
#include "database.h"
#include "lightrec/mem.h"

/* ---- lightrec custom-map: fast direct-mapped Xbox RAM (LIGHTREC_CUSTOM_MAP=1)
 * psxM points at the PTE-aliased 8MB window from xbox_fastmem.c (PS1 RAM at +0,
 * the three mirrors as TRUE aliases at +0x200000/0x400000/0x600000), so lightrec
 * sets mirrors_mapped and skips the C-wrapper fallbacks. BIOS/scratch/parallel/
 * code are separate allocations -- crucially psxP is NOT psxM+0x200000 (that's a
 * RAM mirror now). Falls back to a plain 8MB block if PTE aliasing wasn't set up
 * (mirrors then aren't true aliases, but games virtually never read them). */
#if LIGHTREC_CUSTOM_MAP
extern void *xbox_fastmem_ram(void);   /* aliased 8MB window base, or NULL */
extern int   xbox_fastmem_init(void);
extern void *pcsx_alloc_code_buffer(unsigned int size);
extern void *xbox_fastmem_area(unsigned int offset, unsigned int bytes);
#ifdef XBOX_GUARD
#include "xbox_guard.h"
extern char CdromId[10];
#endif

/* The parallel port, scratchpad and BIOS at window base + their PS1 physical
 * address, as Lightrec's own mapper places them. With RAM, scratchpad and BIOS
 * at one offset the recompiler emits one short load and store form instead of
 * a copy per area. Any block that cannot be placed comes from malloc, and
 * Lightrec then falls back to the per-area form by itself. */
static unsigned char fixed_area[3];
static void *map_area(int which, unsigned int offset, unsigned int bytes, int aliased)
{
	void *p = aliased ? xbox_fastmem_area(offset, bytes) : NULL;
	fixed_area[which] = p != NULL;
	return p ? p : malloc(bytes);
}

int lightrec_init_mmap(void)
{
	void *ram = xbox_fastmem_ram();
	int aliased;
#ifdef _XBOX
	{
		extern int xbox_prefetch_lines, lightrec_prefetch_lines;
		lightrec_prefetch_lines = xbox_prefetch_lines;   /* read at Lightrec init */
	}
#endif
	if (!ram) { xbox_fastmem_init(); ram = xbox_fastmem_ram(); }
	aliased = ram != NULL;
	if (!ram) ram = malloc(0x800000);          /* fallback: non-aliased 8MB */
	if (!ram) return -1;

	psxRegs.ptrs.psxM = (u8 *)ram;             /* RAM + 4x mirror window */
	psxRegs.ptrs.psxP = (u8 *)map_area(0, 0x1f000000, 0x10000, aliased); /* parallel port (separate!) */
	psxRegs.ptrs.psxH = (u8 *)map_area(1, 0x1f800000, 0x10000, aliased); /* scratch (+0) + hw regs (+0x1000) */
	psxRegs.ptrs.psxR = (u8 *)map_area(2, 0x1fc00000, 0x80000, aliased); /* BIOS 512K */
	code_buffer = pcsx_alloc_code_buffer(CODE_BUFFER_SIZE);

	if (!psxRegs.ptrs.psxP || !psxRegs.ptrs.psxH ||
	    !psxRegs.ptrs.psxR || !code_buffer)
		return -1;
#ifdef XBOX_GUARD
	/* Only the unified layout leaves unmapped gaps a direct access can reach. */
	xbox_guard_setup(fixed_area[0] && fixed_area[1] && fixed_area[2] ? ram : NULL, CdromId);
	xbox_guard_selftest();
#endif
	return 0;
}

void lightrec_free_mmap(void)
{
	/* Blocks at fixed addresses are kept for the next game, like the window. */
	if (!fixed_area[0]) free(psxRegs.ptrs.psxP);
	if (!fixed_area[1]) free(psxRegs.ptrs.psxH);
	if (!fixed_area[2]) free(psxRegs.ptrs.psxR);
	/* psxM (fastmem window) is one-shot; leave it mapped */
}
#else  /* !LIGHTREC_CUSTOM_MAP (PC build): not used, simple stubs */
int  lightrec_init_mmap(void) { return -1; }
void lightrec_free_mmap(void) { }
#endif

u32  lightrec_hacks;

/* ---- GPU plugin: now provided by gpulib + gpu_unai + DX8 vout ----------
 * The GPU_* pointers and their wiring moved to xbox_gpu_glue.c
 * (xbox_gpu_wire()). The null GPU stubs that used to live here are gone. */

/* ---- SPU plugin: now provided by xbox_spu.c (null SPU w/ real registers) -
 * The SPU_* pointers + their backing functions moved to xbox_spu.c; the old
 * always-zero stubs here hung the BIOS (SPU RAM test / ADSR-vol poll). */

/* xa_decode_sector now comes from dfsound (spu.c includes xa.c). */
/* PPF patching + SBI (libcrypt) now come from ppf.c (Spyro needs libcrypt). */

/* ---- pad: now provided by pad.c (protocol) + PAD*_readPort (our input) --
 * pad.c needs these two frontend hooks; we don't do rumble or lightgun. */
void plat_trigger_vibrate(int pad, int low, int high) { (void)pad; (void)low; (void)high; }
void pl_gun_byte2(int port, unsigned char byte)       { (void)port; (void)byte; }

/* ---- sio: now provided by sio.c (real controller/memcard SIO) ---------- */

/* ---- memory cards: data buffers here, Load/Save/CreateMcd live in sio.c -- */
char Mcd1Data[MCD_SIZE], Mcd2Data[MCD_SIZE];
unsigned char McdDisable[2];
unsigned char McdFlag[2];

/* ---- cdrom: now provided by cdrom.c (controller) + xbox_cdra.c -----------
 * The null cdr, cdra, and psxDma3 stubs that used to live here are gone. Only
 * the real-physical-CD hook CDR__getStatus stays stubbed (we read disc images,
 * not the Xbox DVD drive; HAVE_CDROM and rcdrom_ paths are off). */
int   CDR__getStatus(struct CdrStat *stat) { (void)stat; return -1; }

/* Per-game fixes (we don't compile database.c). GPU DMA linked-list
 * "slow walking": these titles build the GPU command list with CPU<->DMA timing
 * dependencies that the all-at-once fast walk breaks (e.g. Crash Bash's pause-menu
 * text vanishes). Process the chain incrementally instead. SPEED-NEUTRAL: only
 * these IDs get the slow path; GpuListWalking=-1 (auto) leaves every other game on
 * the fast path. List = notaz's gpu_slow_llist_db (pcsx_rearmed database.c). */
extern char CdromId[10];
#define ENABLE_SLOW_LLIST_HACK 1   /* slow-list ON for Crash Bash et al (flicker handled by vout deferral) */
void  Apply_Hacks_Cdrom(void)
{
#if !ENABLE_SLOW_LLIST_HACK
	Config.GpuListWalking = 0;   /* slow-list DISABLED: Crash text will be missing again, but no flicker if the hack was the cause */
#else
	static const char * const slow_llist[] = {
		"SLPS00636",                                                   /* Alice in Cyberland */
		"SLES01712","SLPS01525","SLPS91138","SLPM87102","SLUS00823",   /* Bomberman Fantasy Race */
		"SCES02834","SCUS94570","SCUS94616","SCUS94654",               /* Crash Bash */
		"SLUS01120","SLES02722","SLES02723","SLES02724","SLPS02758","SLPM80564", /* F1 2000 */
		"SCES03840","SLPM86028","SLUS01360",                           /* Final Fantasy IV */
		"SCUS94550","SCES00392","SCUS94174","SCES01022",               /* NHL FaceOff 97/98 */
		"SCED00287","SCES00886","SLUS00481",                           /* Point Blank */
		"SLPM86715",                                                   /* The Meiro */
		"SLES00330","SLPS00394","SLUS00014",                           /* Spot Goes to Hollywood */
		"SCES01338","SCES02072","SCUS94427",                           /* Tiny Tank */
		"SLES02731","SLPS02477","SLPS03198","SLUS01138",               /* Vampire Hunter D */
	};
	int i;
	Config.GpuListWalking = -1;   /* auto -> the per-game flag below decides */
	for (i = 0; i < (int)(sizeof(slow_llist) / sizeof(slow_llist[0])); i++) {
		if (strncmp(CdromId, slow_llist[i], 9) == 0) {
			Config.hacks.gpu_slow_list_walking = 1;
			SysPrintf("hack: gpu_slow_list_walking (%s)\n", CdromId);
			break;
		}
	}
#endif
	/* Final Fantasy II (Japan) queues an asset read in its VBlank callback.
	 * At the port's faster instruction rate the loader can test the empty
	 * buffer before the transfer starts, fail startup and return to PC 0.
	 * Use the core's normal timing for this disc, including when the menu
	 * requested an overclock. CheckCdrom runs after the initial ApplyConfig. */
	if (!strcmp(CdromId, "SLPS03502") && Config.cycle_multiplier != CYCLE_MULT_DEFAULT) {
		Config.cycle_multiplier = CYCLE_MULT_DEFAULT;
		psxCpu->ApplyConfig();
	}
}

/* ---- gz, misc (PPF/SBI now provided by ppf.c) -------------------------- */
/* zlib inflate is now provided by the real zlib (third_party\zlib) for CHD +
 * compressed-disc support, so the old stubs are gone. gz* stays stubbed (the
 * inflate-only zlib subset has no gz layer; save-states aren't used at boot). */
gzFile gzopen(const char *path, const char *mode) { (void)path; (void)mode; return 0; }
int    gzread(gzFile f, void *buf, unsigned len)  { (void)f; (void)buf; (void)len; return -1; }
int    gzwrite(gzFile f, const void *buf, unsigned len) { (void)f; (void)buf; (void)len; return 0; }
int    gzclose(gzFile f)              { (void)f; return 0; }
long   gzseek(gzFile f, long off, int whence) { (void)f; (void)off; (void)whence; return -1; }

unsigned int xbox_idle_pc;           /* DIAG: PC at each vblank (kept; referenced elsewhere) */
unsigned int xbox_loop_code[7];
unsigned int xbox_t1_mode, xbox_t1_rate, xbox_t1_targ;
unsigned int xbox_t2_mode, xbox_t2_rate, xbox_t2_targ;
extern void xbox_frame_limit(void);  /* xbox_frametime.c: wall-clock master clock */
void EmuUpdate(void)
{
#ifdef PSX_PROFILE
	extern void xbox_profile_poll_pad(void);
	xbox_profile_poll_pad();
#endif
#ifdef _XBOX
	{ extern void xbox_disc_poll(void); xbox_disc_poll(); }   /* a disc change asked for on the pad */
#endif
	XP_BEGIN(limiter);
	xbox_frame_limit();
	XP_END(limiter);
#ifdef PSX_PROFILE
	xp_boundary();
#endif
#ifdef XBOX_GUARD
	xbox_guard_report();
#endif
#ifdef _XBOX
	{
		/* Compile time Lightrec may spend before the next vblank: 3 ms at
		 * 733 MHz. Past that, new blocks are interpreted and compiled on
		 * later vblanks, so a burst of new code no longer freezes a frame. */
		extern int lightrec_budget_on;
		extern long long lightrec_budget_left;
		lightrec_budget_left = 2200000;
		lightrec_budget_on = 1;
	}
#endif
}
/* ---- SPU <-> CPU -------------------------------------------------------
 * The core's own spu.c is not compiled here, so its two callbacks live in
 * this file. xbox_spu_wire.c registers them with dfsound.
 *   xbox_spu_irq:      the SPU reached its interrupt address. Raise the SPU
 *                      line in the interrupt status register, now or after a
 *                      delay (a DMA block that crosses the address).
 *   xbox_spu_schedule: dfsound predicts a voice will reach the interrupt
 *                      address before the next frame and asks to be run at
 *                      that time, so the interrupt is not up to a frame late.
 * Games that stream speech or music through SPU memory refill the stream
 * from this interrupt; without it the same buffer plays round and round. */
void xbox_spu_irq(int cycles_after)
{
	if (cycles_after > 0) {
		set_event(PSXINT_SPU_IRQ, cycles_after);
		return;
	}
	psxHu32ref(0x1070) |= SWAPu32(0x200);
}
void spuDelayedIrq(void)
{
	psxHu32ref(0x1070) |= SWAPu32(0x200);
}
void xbox_spu_schedule(unsigned int cycles_after)
{
	set_event(PSXINT_SPU_UPDATE, cycles_after);
}
void spuUpdate(void)
{
	SPU_async(psxRegs.cycle, 0);
}
