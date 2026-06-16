/*
 * xbox_vout_glue.c - gpulib vout backend (the gpu.h world).
 *
 * Implements the vout_* interface gpulib's gpu.c calls each frame, plus
 * GPUopen/GPUclose (which lived in vout_pl.c upstream). Reads the visible rect
 * from gpu->screen and hands the raw VRAM pointer to the DX8 present code in
 * xbox_vout.cpp. No <xtl.h> here -> avoids the RXDK intrinsic/extern-C clash.
 *
 * Note: uses "plugins/gpulib/gpu.h" explicitly because libpcsxcore/ also has a
 * gpu.h and comes first on the include path.
 */
#include "plugins/gpulib/gpu.h"   /* struct psx_gpu gpu; PSX_GPU_STATUS_* */

/* DX8 present entry points (xbox_vout.cpp) */
extern int  xbox_present_frame(const unsigned short *vram, int byte_offset,
                               int w, int h);
extern void xbox_present_blank(void);
extern void xbox_present_finish(void);

int vout_init(void)
{
  return 0;
}

int vout_finish(void)
{
  xbox_present_finish();
  return 0;
}

int vout_update(struct psx_gpu *gpu, int src_x, int src_y)
{
  int x, y, w, h, byte_offset;

  /* 24bpp (FMV) not handled yet; geometry path is 16bpp. */
  if (gpu->status & PSX_GPU_STATUS_RGB24)
    return 0;

  x = gpu->screen.x; y = gpu->screen.y;
  w = gpu->screen.w; h = gpu->screen.h;
  if (x < 0) { w += x; x = 0; }
  if (y < 0) { h += y; src_y -= y; y = 0; }
  if (w <= 0 || h <= 0)
    return 0;

  byte_offset = (src_y * 1024 + src_x) * 2;
  return xbox_present_frame(gpu->vram, byte_offset, w, h);
}

void vout_blank(struct psx_gpu *gpu)
{
  (void)gpu;
  xbox_present_blank();
}

void vout_set_config(const struct rearmed_cbs *config)
{
  (void)config;
}

long GPUopen(unsigned long *disp, char *cap, char *cfg)
{
  (void)disp; (void)cap; (void)cfg;
  gpu.frameskip.active = 0;
  gpu.frameskip.frame_ready = 1;
  vout_update(&gpu, gpu.screen.src_x, gpu.screen.src_y);
  return 0;
}

long GPUclose(void)
{
  return 0;
}
