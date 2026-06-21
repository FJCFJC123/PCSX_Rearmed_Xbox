/*
 * xbox_spu_wire.c - bind dfsound (the real software SPU) to the core's SPU_*
 * function pointers and bring it up. Replaces the silent xbox_spu.c.
 *
 * dfsound's functions are named SPUreadRegister/etc, which collide with the
 * plugins.h typedefs of the same name -- so this TU does NOT include plugins.h;
 * the SPU_* pointer types are written inline (names differ by the underscore,
 * so there's no clash). Single file, no void* dance.
 *
 * Driven synchronously: psxcounters calls SPU_async(cycle, 1) each frame, which
 * mixes the 24 voices and feeds the PCM to out_current (our DirectSound back end
 * via SetupSound()). iUseThread=0 keeps dfsound's optional worker thread off.
 */
#ifdef PC_DX8
#include <windows.h>               /* QueryPerformanceCounter (PC twin build) */
#else
#include <xtl.h>                   /* QueryPerformanceCounter (RXDK) */
#endif
#include "spu_config.h"            /* SPUConfig spu_config (no plugins.h dep) */
#include "xbox_gui_settings.h"     /* g_gui_settings (front-end Audio choices) */

struct xa_decode;

/* dfsound entry points (spu.c / registers.c / dma.c) */
extern unsigned short SPUreadRegister(unsigned long, unsigned int);
extern void           SPUwriteRegister(unsigned long, unsigned short, unsigned int);
extern void           SPUreadDMAMem(unsigned short *, int, unsigned int);
extern void           SPUwriteDMAMem(unsigned short *, int, unsigned int);
extern void           SPUasync(unsigned int, unsigned int);
extern void           SPUplayADPCMchannel(struct xa_decode *, unsigned int, int);
extern int            SPUplayCDDAchannel(short *, int, unsigned int, int);
extern void           SPUsetCDvol(unsigned char, unsigned char, unsigned char,
                                  unsigned char, unsigned int);
extern long           SPUinit(void);
extern long           SPUopen(void);

extern SPUConfig spu_config;

/* the core's SPU plugin pointers (declared extern in plugins.h elsewhere) */
unsigned short (*SPU_readRegister)(unsigned long, unsigned int)            = SPUreadRegister;
void           (*SPU_writeRegister)(unsigned long, unsigned short, unsigned int) = SPUwriteRegister;
void           (*SPU_readDMAMem)(unsigned short *, int, unsigned int)      = SPUreadDMAMem;
void           (*SPU_writeDMAMem)(unsigned short *, int, unsigned int)     = SPUwriteDMAMem;
/* PHASE 0 PROBE: time the software SPU per-frame work (dfsound's 24-voice mix +
 * reverb + output feed) so the overlay can show what a hardware SPU would offload.
 * SPU_async is what psxcounters calls each frame; wrap it and accumulate us/frame.
 * g_spu_us_frame is read + reset by the present path (xbox_gpu_dx8.cpp). */
unsigned g_spu_us_frame;
static long long s_spu_qpf;
static void SPUasync_timed(unsigned int cycle, unsigned int flags)
{
	LARGE_INTEGER a, b;
	if (!s_spu_qpf) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_spu_qpf = f.QuadPart ? f.QuadPart : 1; }
	QueryPerformanceCounter(&a);
	SPUasync(cycle, flags);
	QueryPerformanceCounter(&b);
	g_spu_us_frame += (unsigned)((b.QuadPart - a.QuadPart) * 1000000 / s_spu_qpf);
}
void           (*SPU_async)(unsigned int, unsigned int)                    = SPUasync_timed;
void           (*SPU_playADPCMchannel)(struct xa_decode *, unsigned int, int) = SPUplayADPCMchannel;
int            (*SPU_playCDDAchannel)(short *, int, unsigned int, int)     = SPUplayCDDAchannel;
void           (*SPU_setCDvol)(unsigned char, unsigned char, unsigned char,
                               unsigned char, unsigned int)                = SPUsetCDvol;

/* dfsound SPUfreeze has a different signature; savestates aren't used at boot,
 * so the core's SPU_freeze pointer gets a no-op (revisit for save states). */
static long spu_freeze_noop(unsigned int mode, void *f) { (void)mode; (void)f; return 1; }
long (*SPU_freeze)(unsigned int, void *) = spu_freeze_noop;

void xbox_spu_wire(void)
{
	spu_config.iVolume           = 1024;   /* 1.0 (vol * iVolume >> 10) */
	spu_config.iUseReverb        = 1;
	spu_config.iUseInterpolation = 1;
	spu_config.iTempo            = 0;
	spu_config.iXAPitch          = 0;
	spu_config.iUseThread        = 0;       /* synchronous; no worker thread */

	/* front-end overrides (Audio category) */
	if (g_gui_settings.valid) {
		spu_config.iVolume           = g_gui_settings.volume * 1024 / 100;
		spu_config.iUseReverb        = g_gui_settings.reverb;
		spu_config.iUseInterpolation = g_gui_settings.interp;
		spu_config.iXAPitch          = g_gui_settings.xa_pitch;
	}

	SPUinit();
	SPUopen();                              /* calls SetupSound() -> out_current */
}
