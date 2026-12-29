/*
 * pcsx_bios_render.c - boot the REAL PlayStation BIOS (no disc) and render it.
 *
 * With no CD inserted, SCPH1001.BIN draws the "Sony Computer Entertainment" /
 * PlayStation logo intro and then the BIOS shell (memory card / CD player
 * menu). That exercises the full emulation loop -> the BIOS's own GP0+DMA
 * stream -> gpulib -> gpu_unai -> our DX8 vout, with present driven by the core
 * at each vblank (psxcounters.c GPU_vBlank). Gateway to the eventual CD boot.
 *
 * BIOS load: the upstream psxMemReset() loader uses fopen("<dir>/<bios>"), which
 * the RXDK CRT doesn't resolve on the Xbox disc. We instead read the packed
 * D:\SCPH1001.BIN with Win32 and inject it into psxR ourselves, then run
 * psxReset()'s non-HLE tail by hand (psxMemReset does the essential RAM/LUT
 * setup; we just skip its broken fopen path and force Config.HLE = 0).
 */
#include "xbox/xbox_profile.h"
#include <xtl.h>
#include <string.h>
#include <stddef.h>

#include "psxcommon.h"
#include "r3000a.h"
#include "psxmem.h"
#include "psxhw.h"
#include "psxbios.h"
#include "plugins.h"     /* padReset */
#include "misc.h"        /* CheckCdrom, LoadCdrom (HLE fast-boot) */
#include "xbox_pace.h"
#include "xbox_gui_settings.h"  /* g_gui_settings (front-end choices) */
#include "xbox_paths.h"         /* g_path_bios */
#include "xbox_pgxp.h"          /* pgxp_set_mode (anti-wobble) */

extern void xbox_gpu_wire(void);
extern void xbox_spu_wire(void);  /* dfsound + Xbox DirectSound */
extern void xbox_frametime_set_enabled(int on);  /* wall-clock master clock toggle */
extern void xbox_dx8_overlay(int on);             /* diag overlay toggle */
extern int  xbox_dx8_ram_mb(void);                /* total console RAM (MB) */
extern void xbox_dx8_set_aspect(int aspect);      /* image area: 0=4:3 1=Stretch 2=16:9 */
extern void gteSetWidescreen(int on);             /* gte.c: 16:9 horizontal FOV scale */
extern int  cdra_init(void);   /* xbox_cdra.c */
extern void SetIsoFile(const char *);  /* xbox_cdra.c */
extern int  cdra_open(void);
extern int  CheckCdrom(void);          /* misc.c */
extern int  padToggleAnalog(unsigned int index);  /* pad.c */

/* DIAG: Xbox loader investigation -- after open, exercise our read path */
extern int   cdra_getTN(unsigned char *tn);
extern int   cdra_readTrack(const unsigned char *time);
extern void *cdra_getBuffer(void);
unsigned int xbox_dbg_ntracks = 0xEE;   /* track count cdriso parsed */
unsigned int xbox_dbg_readret = 0xEE;   /* cdra_readTrack(sector16) return */
unsigned int xbox_dbg_s16[6] = {0,0,0,0,0,0};  /* first 24 bytes read back (look for "CD001" = 43 44 30 30 31) */
unsigned int xbox_dbg_cdid[2] = {0xAA, 0xAA};   /* CdromId after CheckCdrom ("SCUS"=53554353 / 0=empty=unlicensed) */
unsigned int xbox_dbg_cc_step = 0;  /* CheckCdrom progress: 1=enter 2=past-early-bail 3=read-rootdir 4=found-SYSTEM.CNF 5=reached-id */
unsigned int xbox_dbg_cc_lic  = 0;  /* early-bail breakdown: 0x100=shell 0x010=cdda 0x00X=readTrack ret */
unsigned int xbox_dbg_exe[4]  = {0,0,0,0};   /* parsed boot exename ("SCUS"=53554353) */
unsigned int xbox_dbg_scnf[2] = {0,0};       /* SYSTEM.CNF content start ("BOOT"=544F4F42) */
unsigned int xbox_dbg_sret = 0xBB;           /* sscanf return (1=parsed ok, 0/-1=sscanf broken) */
unsigned int xbox_dbg_scus = 0xBB;           /* offset of "SCUS" in root-dir buffer (FFFFFFFF=not present) */
unsigned int xbox_dbg_t1len  = 0xCC;         /* cdriso ti[1].length (data track sector count; tiny=miscomputed) */
unsigned int xbox_dbg_hcount = 0xCC;         /* (numtracks<<8)|opened-audio-handles, e.g. 0E0D = 14 trk, 13 audio ok */
unsigned int xbox_dbg_parse  = 0xDD;         /* which ISOopen parser won: 1=toc 2=ccd 3=mds 4=cue 0=none; |10=default-1track */

static int load_bios_file(unsigned char *dst, unsigned int len)
{
	DWORD got = 0;
	HANDLE h = CreateFileA(g_path_bios, GENERIC_READ, FILE_SHARE_READ,
	                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)              /* fallback: XBE dir (ISO test) */
		h = CreateFileA("D:\\SCPH1001.BIN", GENERIC_READ, FILE_SHARE_READ,
		                NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	ReadFile(h, dst, len, &got, NULL);
	CloseHandle(h);
	return got == len;
}

/* CPU core select. Lightrec (dynarec) is fast but jumps psxRegs.cycle by up to
 * ~1 frame between consecutive I/O reads, which breaks games that read a hardware
 * counter twice for a glitch-free value (Ape Escape -> 8fps crater). The
 * interpreter advances cycle ~1/op so those idioms work (Ape -> solid 30fps on
 * the PC harness). Flip this to 1 to test whether the 733MHz Xbox can sustain the
 * interpreter for these timing-sensitive titles. */
#define PS1_USE_INTERPRETER 0
#if PS1_USE_INTERPRETER
#  define PS1_CPU CPU_INTERPRETER
#else
#  define PS1_CPU CPU_DYNAREC
#endif

int run_pcsx_bios_render(void)
{
	Config.Cpu = PS1_CPU;
	Config.PsxType = PSX_TYPE_NTSC;
	Config.PsxRegion = PSX_REGION_US;
	Config.cycle_multiplier = 100;
	Config.SlowBoot = 1;                  /* play the intro, don't bypass */
	Config.HLE = 1;

	if (psxInit() != 0)
		return 0;

	/* wire gpulib + gpu_unai + DX8 vout before the CPU issues GPU commands */
	xbox_gpu_wire();
	xbox_spu_wire();                     /* dfsound SPU + Xbox DirectSound */
	cdra_init();                         /* CD disc-access layer (no disc yet) */

	/* essential memory setup (RAM clear, mapRam, LUTs); also zeroes psxR and,
	 * since its fopen fails, leaves Config.HLE = 1 -- we override below. */
	psxMemReset();

	if (!load_bios_file(psxRegs.ptrs.psxR, 0x80000)) {
		SysPrintf("BIOS load FAILED: CreateFile D:\\SCPH1001.BIN\n");
		return 0;
	}
	SysPrintf("Real BIOS loaded; booting...\n");
	Config.HLE = 0;

	/* psxReset()'s non-HLE tail, by hand (BIOS already in psxR) */
	memset(&psxRegs, 0, offsetof(psxRegisters, ptrs));
	psxRegs.pc = 0xbfc00000;              /* BIOS reset vector */
	psxRegs.CP0.n.SR   = 0x10600000;
	psxRegs.CP0.n.PRid = 0x00000002;
	psxCpu->ApplyConfig();
	psxCpu->Reset();
	padReset();
	psxHwReset();
	psxBiosInit();                        /* no-op hooks while Config.HLE == 0 */

	psxRegs.stop = 0;
	psxCpu->Execute(&psxRegs);            /* runs forever; vblank presents frames */

	return 1;
}

/*
 * Boot a CD game (real BIOS, dynarec). Same Win32-inject + manual re-stage as
 * the shell, but with a disc mounted: the real BIOS then boots the game itself
 * (avoiding the lightrec+HLE exception crash). The disc image (.bin) is read by
 * cdriso.c through xbox_file.c (Win32). iso_path is on D:\ (packed in the ISO).
 */
/* use_hle: 1 = HLE BIOS (skip the real-BIOS intro, fast-boot straight to the
 * game EXE); 0 = run the real SCPH1001.BIN. Toggleable -- future GUI option. */
int run_pcsx_cd_boot_ex(const char *iso_path, int use_hle)
{
	Config.Cpu = PS1_CPU;
	Config.PsxType = PSX_TYPE_NTSC;       /* USA disc + US BIOS */
	Config.PsxRegion = PSX_REGION_US;
	Config.cycle_multiplier = 100;
	Config.SlowBoot = use_hle ? 0 : 1;    /* HLE skips the intro entirely */
	Config.HLE = 1;
	Config.hacks.dualshock_init_analog = 1;  /* DualShock analog from boot */

	/* front-end overrides (System category): CPU core, region, fast-boot */
	if (g_gui_settings.valid) {
		Config.Cpu = g_gui_settings.cpu_interp ? CPU_INTERPRETER : CPU_DYNAREC;
		Config.cycle_multiplier = xbox_cycle_cost(g_gui_settings.cpu_interp, g_gui_settings.cpu_speed);
		if (g_gui_settings.region == 2) {            /* PAL */
			Config.PsxType = PSX_TYPE_PAL; Config.PsxRegion = PSX_REGION_EU;
		} else if (g_gui_settings.region == 1) {     /* NTSC-J */
			Config.PsxType = PSX_TYPE_NTSC; Config.PsxRegion = PSX_REGION_JP;
		} else {                                     /* NTSC-U */
			Config.PsxType = PSX_TYPE_NTSC; Config.PsxRegion = PSX_REGION_US;
		}
		if (!use_hle)                                /* real BIOS: skip intro if Fast Boot on */
			Config.SlowBoot = g_gui_settings.fast_boot ? 0 : 1;

		/* audio enables (Config.Xa / Config.Cdda are "disable" flags -> invert) */
		Config.Xa   = g_gui_settings.xa_audio ? 0 : 1;
		Config.Cdda = g_gui_settings.cd_audio ? 0 : 1;
		/* Xbox master clock and Video debug display */
		xbox_frametime_set_enabled(g_gui_settings.master_clock == 0);  /* 0 = wall-clock on */
		xbox_dx8_overlay(xbox_debug_overlay_enabled());
		/* Video category: PGXP anti-wobble. Set before the CPU runs (fresh JIT, no
		 * blocks to flush yet). Memory/Full need the 10 MiB address-keyed RAM shadow,
		 * which a stock 64MB console has no headroom for -> downgrade to Geometry
		 * there (128MB consoles keep the full address-matched depth). */
		{
			int pmode = g_gui_settings.pgxp;
			if (pmode >= PGXP_MEMORY && xbox_dx8_ram_mb() < 96)
				pmode = PGXP_GEOMETRY;
			pgxp_set_mode(pmode);
		}
		/* Aspect ratio: display image area + (for 16:9) the GTE horizontal FOV scale.
		 * Read once here -- the image area recomputes from the stored backbuffer size
		 * and the GTE scale is a per-vertex global, so no device recreate / soft reset
		 * is needed (unlike resolution). 16:9 widens the FOV so the game submits more
		 * world; Stretch is anamorphic only; 4:3 is the unchanged default. */
		gteSetWidescreen(g_gui_settings.aspect == 2);
		xbox_dx8_set_aspect(g_gui_settings.aspect);
	}

	if (psxInit() != 0)
		return 0;

	xbox_gpu_wire();
	xbox_spu_wire();
	cdra_init();

	SetIsoFile(iso_path);
	/* DIAG: which file did find_rom hand us? (reuse t1len/hcount rows; parsecue overwrites them if it runs) */
	{ size_t L = strlen(iso_path); size_t o = L > 8 ? L - 8 : 0;  /* last 8 chars = filename tail */
	  xbox_dbg_t1len  = *(const unsigned int *)&iso_path[o];
	  xbox_dbg_hcount = *(const unsigned int *)&iso_path[o + 4]; }
	if (cdra_open() != 0) {
		SysPrintf("cdra_open FAILED: %s\n", iso_path);
		return 0;
	}
	SysPrintf("disc opened: %s\n", iso_path);

	/* DIAG: does our Xbox read path return real sector data? read LBA 16 (PVD). */
	{
		unsigned char tn[3] = {1,1,0};
		unsigned char tm[3];
		const unsigned char *b;
		int i;
		cdra_getTN(tn); xbox_dbg_ntracks = tn[1];
		tm[0] = 0; tm[1] = 2; tm[2] = 16;          /* MSF for LBA 16 (150+16) */
		xbox_dbg_readret = (unsigned)cdra_readTrack(tm);
		b = (const unsigned char *)cdra_getBuffer();
		for (i = 0; i < 6; i++)
			xbox_dbg_s16[i] = b ? *(const unsigned int *)(b + i * 4) : 0xDEAD0000u;
	}

	psxMemReset();
	if (!use_hle) {
		if (!load_bios_file(psxRegs.ptrs.psxR, 0x80000)) {
			SysPrintf("BIOS load FAILED\n");
			return 0;
		}
		Config.HLE = 0;
	}

	memset(&psxRegs, 0, offsetof(psxRegisters, ptrs));
	psxRegs.pc = 0xbfc00000;
	psxRegs.CP0.n.SR   = 0x10600000;       /* COP0 | BEV=1 (ROM vectors) | TS */
	psxRegs.CP0.n.PRid = 0x00000002;
	if (use_hle) {                         /* match psxReset()'s HLE setup */
		psxRegs.CP0.n.SR |= 1u << 30;      /* COP2 (GTE) enabled */
		psxRegs.CP0.n.SR &= ~(1u << 22);   /* BEV=0: exception vector in RAM */
	}
	psxCpu->ApplyConfig();
	psxCpu->Reset();
	/* Pads start in digital mode, like a real DualShock at power-on. Games
	 * that know the DualShock switch it to analog themselves; older games
	 * only recognise the digital pad ID and saw no controller when analog
	 * was forced here. */
	padReset();
	psxHwReset();
	psxBiosInit();

	/* Two persistent memory cards as files beside default.xbe (see
	 * xbox_paths_memcard). Test Drive Off-Road's boot card scan needs a
	 * valid formatted card present. */
	{ extern void xbox_mcd_init(void); xbox_mcd_init(); }

	if (use_hle) {
		/* set up the HLE kernel boot state (TCB/events/exception vectors) --
		 * the piece our manual boot was missing, which crashed HLE before. */
		psxBiosSetupBootState();
		CheckCdrom();                     /* read TOC/SYSTEM.CNF, set CdromId */
		LoadCdrom();                      /* load EXE; SetBootRegs -> game entry */
		SysPrintf("HLE booting disc...\n");
	} else {
		CheckCdrom();
		{ extern char CdromId[];   /* empty => GetID reports unlicensed => "insert CD-ROM" */
		  xbox_dbg_cdid[0] = *(unsigned int *)&CdromId[0];
		  xbox_dbg_cdid[1] = *(unsigned int *)&CdromId[4]; }
		SysPrintf("real BIOS booting disc...\n");
	}

#ifdef XP_GENERAL
	/* CheckCdrom can change the requested rate for a timing-sensitive
	 * title. WAIT is calibrated only for the effective Normal rate. */
	if (Config.cycle_multiplier != 100 && xp_run_mode == 2) xp_run_mode = 1;
#endif
#ifdef PSX_PROFILE
	/* Do not arm automatic boot capture or keep a hidden recorder running
	 * when the debug controls are disabled. CPU shortcuts are independent. */
	if (xbox_debug_overlay_enabled()) {
		extern char CdromId[];
		xp_cpu_percent = Config.cycle_multiplier == CYCLE_MULT_DEFAULT ? 57 :
		                 Config.cycle_multiplier == 80 ? 125 :
		                 Config.cycle_multiplier == 67 ? 150 :
		                 Config.cycle_multiplier == 60 ? 167 : 100;
#ifdef XP_PROBE
		xp_pgxp_requested = g_gui_settings.pgxp;
		xp_pgxp_bytes = xbox_pgxp_bytes();
#endif
		xp_init(CdromId, Config.PsxType == PSX_TYPE_PAL, Config.Cpu == CPU_INTERPRETER,
		        Config.HLE, g_gui_settings.master_clock, g_pgxp_mode,
		        g_gui_settings.video_mode, g_gui_settings.aspect,
		        g_gui_settings.hw_spu, xbox_dx8_ram_mb());
	}
#endif
	psxRegs.stop = 0;
	psxCpu->Execute(&psxRegs);
	return 1;
}

/* back-compat entry: real BIOS is the working default. HLE fast-boot
 * (run_pcsx_cd_boot_ex(path, 1)) still hangs early in xemu -- debug on the PC
 * build where it's visible, then flip this / expose as a GUI toggle. */
int run_pcsx_cd_boot(const char *iso_path)
{
	int hle = g_gui_settings.valid ? g_gui_settings.use_hle : 0;  /* GUI BIOS choice */
	return run_pcsx_cd_boot_ex(iso_path, hle);
}
