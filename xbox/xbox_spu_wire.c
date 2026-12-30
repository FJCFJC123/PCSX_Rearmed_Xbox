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
extern void           SPUregisterCallback(void (*)(int));
extern void           SPUregisterScheduleCb(void (*)(unsigned int));
extern void           xbox_spu_irq(int);               /* pcsx_stubs.c */
extern void           xbox_spu_schedule(unsigned int); /* pcsx_stubs.c */

extern SPUConfig spu_config;

/* the core's SPU plugin pointers (declared extern in plugins.h elsewhere) */
unsigned short (*SPU_readRegister)(unsigned long, unsigned int)            = SPUreadRegister;
void           (*SPU_writeRegister)(unsigned long, unsigned short, unsigned int) = SPUwriteRegister;
void           (*SPU_readDMAMem)(unsigned short *, int, unsigned int)      = SPUreadDMAMem;
void           (*SPU_writeDMAMem)(unsigned short *, int, unsigned int)     = SPUwriteDMAMem;
void           (*SPU_async)(unsigned int, unsigned int)                    = SPUasync;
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
		extern int xbox_hwspu_enabled;     /* hardware-SPU prototype (branch hard-spu) */
		spu_config.iVolume           = g_gui_settings.volume * 1024 / 100;
		spu_config.iUseReverb        = g_gui_settings.reverb;
		spu_config.iUseInterpolation = g_gui_settings.interp;
		spu_config.iXAPitch          = g_gui_settings.xa_pitch;
		xbox_hwspu_enabled           = g_gui_settings.hw_spu;
	}

	SPUinit();
	SPUopen();                              /* calls SetupSound() -> out_current */
	/* SPU interrupt -> CPU, and SPU-requested updates between frames */
	SPUregisterCallback(xbox_spu_irq);
	SPUregisterScheduleCb(xbox_spu_schedule);
}
