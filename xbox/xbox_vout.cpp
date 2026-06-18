//-----------------------------------------------------------------------------
// xbox_vout.cpp - DirectX8 present back-end (DX8 world only).
//
// Deliberately includes ONLY <xtl.h> (no CRT headers / no gpulib gpu.h): mixing
// xtl.h with <stdint.h>/<string.h> in a C++ TU trips an RXDK _Interlocked*
// intrinsic vs extern "C" clash (C2733). The gpulib-facing vout_* glue lives in
// the C file xbox_vout_glue.c and calls the plain-C entry points below.
//
// xbox_present_frame() converts a visible PS1 VRAM rect (BGR555) to a linear
// DX8 texture and draws it as a fullscreen quad. Reused later by the DX8 HW
// rasterizer for its final present.
//-----------------------------------------------------------------------------

#include <xtl.h>

static IDirect3DDevice8 *g_dev = 0;
static IDirect3DTexture8 *g_tex = 0;
static int g_tex_w = 0, g_tex_h = 0;

extern "C" void xbox_vout_set_device(IDirect3DDevice8 *dev)
{
  g_dev = dev;
}

static void release_tex(void)
{
  if (g_tex) { g_tex->Release(); g_tex = 0; }
  g_tex_w = g_tex_h = 0;
}

static int ensure_tex(int w, int h)
{
  if (g_tex && g_tex_w == w && g_tex_h == h)
    return 1;
  release_tex();
  if (!g_dev || w <= 0 || h <= 0)
    return 0;
  // Linear 32-bit: lockable, unswizzled, safe to sample on Xbox.
  if (FAILED(g_dev->CreateTexture(w, h, 1, 0, D3DFMT_LIN_X8R8G8B8,
                                  D3DPOOL_MANAGED, &g_tex))) {
    g_tex = 0;
    return 0;
  }
  g_tex_w = w; g_tex_h = h;
  return 1;
}

static void draw_quad(int tw, int th)
{
  struct V { float x, y, z, rhw, u, v; };
  const float W = 640.0f, H = 480.0f;
  // LIN_ textures want pixel-space (un-normalized) texcoords; -0.5 texel align.
  V q[4] = {
    { -0.5f,    -0.5f,    0.0f, 1.0f, 0.0f,      0.0f      },
    { W - 0.5f, -0.5f,    0.0f, 1.0f, (float)tw, 0.0f      },
    { W - 0.5f, H - 0.5f, 0.0f, 1.0f, (float)tw, (float)th },
    { -0.5f,    H - 0.5f, 0.0f, 1.0f, 0.0f,      (float)th },
  };

  g_dev->SetRenderState(D3DRS_LIGHTING, FALSE);
  g_dev->SetRenderState(D3DRS_ZENABLE, FALSE);
  g_dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
  g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);

  g_dev->SetTexture(0, g_tex);
  g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
  g_dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
  g_dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
  g_dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_LINEAR);
  g_dev->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_LINEAR);
  g_dev->SetTextureStageState(0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
  g_dev->SetTextureStageState(0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);

  g_dev->SetVertexShader(D3DFVF_XYZRHW | D3DFVF_TEX1);
  g_dev->DrawPrimitiveUP(D3DPT_TRIANGLEFAN, 2, q, sizeof(V));
}

// Present a w x h visible rect from PS1 VRAM (BGR555). vram is the base of the
// 1024x512 framebuffer; byte_offset locates the top-left visible pixel.
extern "C" int xbox_present_frame(const unsigned short *vram, int byte_offset,
                                  int w, int h)
{
  if (!g_dev || !vram || w <= 0 || h <= 0)
    return 0;
  if (w > 1024) w = 1024;
  if (h > 512)  h = 512;
  if (!ensure_tex(w, h))
    return 0;

  D3DLOCKED_RECT lr;
  if (FAILED(g_tex->LockRect(0, &lr, 0, 0)))
    return 0;

  const unsigned char *base = (const unsigned char *)vram + byte_offset;
  unsigned char *dstrow = (unsigned char *)lr.pBits;
  for (int row = 0; row < h; row++) {
    const unsigned short *s = (const unsigned short *)(base + row * 1024 * 2);
    unsigned long *d = (unsigned long *)(dstrow + row * lr.Pitch);
    for (int i = 0; i < w; i++) {
      unsigned short p = s[i];
      unsigned long r5 =  p        & 0x1f;
      unsigned long g5 = (p >>  5) & 0x1f;
      unsigned long b5 = (p >> 10) & 0x1f;
      d[i] = 0xff000000ul
           | (((r5 << 3) | (r5 >> 2)) << 16)
           | (((g5 << 3) | (g5 >> 2)) <<  8)
           |  ((b5 << 3) | (b5 >> 2));
    }
  }
  g_tex->UnlockRect(0);

  g_dev->BeginScene();
  draw_quad(w, h);
  g_dev->EndScene();
  g_dev->Present(0, 0, 0, 0);
  return 1;
}

extern "C" void xbox_present_blank(void)
{
  if (!g_dev) return;
  g_dev->Clear(0, 0, D3DCLEAR_TARGET, 0, 1.0f, 0);
  g_dev->Present(0, 0, 0, 0);
}

extern "C" void xbox_present_finish(void)
{
  release_tex();
}

// Debug: clear the whole screen to a solid color and present. Used by the
// spin-watchdog to report where the guest is stuck (the normal present path
// doesn't run while the display is static).
extern "C" void xbox_debug_present_color(unsigned long argb)
{
  if (!g_dev) return;
  g_dev->Clear(0, 0, D3DCLEAR_TARGET, argb, 1.0f, 0);
  g_dev->Present(0, 0, 0, 0);
}
