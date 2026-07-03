/*
 * xbox_gpu_glue.c - wires gpulib (gpu.c) + gpu_unai renderer + our DX8 vout
 * into the libpcsxcore GPU_* function-pointer interface.
 *
 * This TU owns the typedef'd GPU_* pointers (declared extern in plugins.h) and
 * assigns them from the raw addresses exported by xbox_gpu_funcs.c (which can't
 * include plugins.h due to the GPUwriteData typedef/function name clash).
 *
 * xbox_gpu_wire() must run once before the core touches the GPU (i.e. before
 * psxReset feeds DMA/commands). Order: GPUinit -> set pointers -> rearmed cbs
 * (with valid frame/hsync counters) -> GPUopen.
 */
#include <string.h>

#include "psxcommon.h"
#include "plugins.h"
#include "plugin_lib.h"   /* struct rearmed_cbs (frontend/ on include path) */

/* raw addresses + call thunks from xbox_gpu_funcs.c */
extern void *xbox_gpu_addr_readStatus, *xbox_gpu_addr_readData,
            *xbox_gpu_addr_readDataMem, *xbox_gpu_addr_writeStatus,
            *xbox_gpu_addr_writeData, *xbox_gpu_addr_writeDataMem,
            *xbox_gpu_addr_dmaChain, *xbox_gpu_addr_freeze,
            *xbox_gpu_addr_vBlank, *xbox_gpu_addr_getScreenInfo;
extern void xbox_gpu_call_init(void);
extern void xbox_gpu_call_rearmed_cbs(const void *cbs);
extern long xbox_gpu_call_open(void);

/* the core's GPU plugin pointers (declared in plugins.h) live here now */
GPUreadStatus   GPU_readStatus;
GPUreadData     GPU_readData;
GPUreadDataMem  GPU_readDataMem;
GPUwriteStatus  GPU_writeStatus;
GPUwriteData    GPU_writeData;
GPUwriteDataMem GPU_writeDataMem;
GPUdmaChain     GPU_dmaChain;
GPUfreeze       GPU_freeze;
GPUvBlank       GPU_vBlank;
GPUgetScreenInfo GPU_getScreenInfo;

/* counters gpulib dereferences via the callbacks; the emu bumps frame_count */
static unsigned int s_frame_count;
static unsigned int s_hcnt;
static struct rearmed_cbs s_cbs;

unsigned int *xbox_gpu_frame_count(void) { return &s_frame_count; }

void xbox_gpu_wire(void)
{
  GPU_readStatus   = (GPUreadStatus)  xbox_gpu_addr_readStatus;
  GPU_readData     = (GPUreadData)    xbox_gpu_addr_readData;
  GPU_readDataMem  = (GPUreadDataMem) xbox_gpu_addr_readDataMem;
  GPU_writeStatus  = (GPUwriteStatus) xbox_gpu_addr_writeStatus;
  GPU_writeData    = (GPUwriteData)   xbox_gpu_addr_writeData;
  GPU_writeDataMem = (GPUwriteDataMem)xbox_gpu_addr_writeDataMem;
  GPU_dmaChain     = (GPUdmaChain)    xbox_gpu_addr_dmaChain;
  GPU_freeze       = (GPUfreeze)      xbox_gpu_addr_freeze;
  GPU_vBlank       = (GPUvBlank)      xbox_gpu_addr_vBlank;
  GPU_getScreenInfo = (GPUgetScreenInfo)xbox_gpu_addr_getScreenInfo;

  xbox_gpu_call_init();

  memset(&s_cbs, 0, sizeof(s_cbs));
  /* gpulib needs the REAL per-vblank counters (frameskip cadence, field state,
   * VRAM-read staleness). Wire to the core's frame_counter/hSyncCount (bumped
   * every vblank in psxcounters.c) -- exactly like libretro's
   * .gpu_frame_count=&frame_counter. The old &s_frame_count/&s_hcnt were never
   * incremented anywhere -> frozen at 0, breaking all frame-based gpulib logic. */
  { extern unsigned int frame_counter, hSyncCount;
    s_cbs.gpu_frame_count = &frame_counter;
    s_cbs.gpu_hcnt        = &hSyncCount; }
  s_cbs.thread_rendering = 0;
  s_cbs.only_16bpp      = 1;
  s_cbs.gpu_neon.allow_interlace = 0;
  s_cbs.gpu_unai.old_renderer = 0;   /* use the new gpu_unai path */
  s_cbs.gpu_unai.lighting     = 1;
  s_cbs.gpu_unai.blending     = 1;
  s_cbs.screen_centering_type = C_AUTO;

  xbox_gpu_call_rearmed_cbs(&s_cbs);
  xbox_gpu_call_open();
}
