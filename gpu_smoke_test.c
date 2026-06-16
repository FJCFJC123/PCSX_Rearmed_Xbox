/*
 * gpu_smoke_test.c - isolates the software-GPU present chain:
 *   xbox_gpu_wire() -> gpulib GPUinit/GPUopen -> issue raw GP0/GP1 commands ->
 *   gpu_unai rasterizes into VRAM -> our DX8 vout_update() blits to screen.
 *
 * No CPU/DMA/BIOS involved: this proves gpulib + gpu_unai + the DX8 vout work
 * end-to-end on the console before we hand the GPU to the emulated PS1. Expect a
 * dark-blue field with a red triangle.
 */
#include "plugins/gpulib/gpu.h"  /* struct psx_gpu gpu; GPUwriteData/Status; vout_update
                                   * (explicit path: libpcsxcore/ also has gpu.h) */

extern void xbox_gpu_wire(void);

/* pack a PS1 vertex: bits31..16 = y, bits15..0 = x */
static uint32_t xy(int x, int y) { return ((uint32_t)(y & 0xffff) << 16) | (x & 0xffff); }

int run_gpu_smoke_test(void)
{
  /* GPUwriteData only flushes at CMD_BUFFER_LEN, so feed the whole list via
   * GPUwriteDataMem(), which runs do_cmd_buffer() immediately (the rasterizer).
   * Colors pack as cmd<<24 | B<<16 | G<<8 | R; vertices as (y<<16)|x. */
  uint32_t list[] = {
    0xe1000000u,                          /* GP0(E1) draw mode (texpage def) */
    0xe3000000u,                          /* GP0(E3) draw area TL = (0,0)     */
    0xe4000000u | (239u << 10) | 319u,    /* GP0(E4) draw area BR = (319,239) */
    0xe5000000u,                          /* GP0(E5) draw offset = (0,0)      */

    0x02ff0000u,                          /* GP0(02) fill rect, blue          */
    0x00000000u,                          /*   xy = (0,0)                     */
    (240u << 16) | 320u,                  /*   (h<<16)|w = 240x320            */

    0x200000ffu,                          /* GP0(20) flat triangle, red       */
    xy(160, 20),                          /*   v0                             */
    xy(40, 220),                          /*   v1                             */
    xy(280, 220),                         /*   v2                             */
  };

  xbox_gpu_wire();
  GPUwriteStatus(0x00000000);             /* GP1(00): reset GPU (allocs vram) */

  /* describe the visible region for the vout (320x240 from VRAM origin) */
  gpu.status &= ~PSX_GPU_STATUS_RGB24;
  gpu.screen.x = 0;     gpu.screen.y = 0;
  gpu.screen.w = 320;   gpu.screen.h = 240;
  gpu.screen.src_x = 0; gpu.screen.src_y = 0;

  for (;;) {
    /* DX8 back-buffer model clears each frame -> redraw the geometry */
    GPUwriteDataMem(list, (int)(sizeof(list) / sizeof(list[0])));
    vout_update(&gpu, gpu.screen.src_x, gpu.screen.src_y);
  }

  /* not reached */
  return 1;
}
