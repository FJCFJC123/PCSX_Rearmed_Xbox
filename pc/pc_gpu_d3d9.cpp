//-----------------------------------------------------------------------------
// pc_gpu_d3d9.cpp - PC implementation of the xbox_dx8.h renderer-backend
// interface, using Direct3D 9.
//
// This is the PC twin of xbox/xbox_gpu_dx8.cpp (the NV2A/DX8 backend). The
// renderer LOGIC lives in the shared xbox_gpu_dx8_glue.c (GP0 parsing, coord
// transform, batching, texture decode) -- both consoles run the SAME glue and
// only differ in this file, the device backend. So the PC build exercises the
// exact submission path the Xbox runs, which is the point: debug renderer logic
// on PC with a real debugger + PIX/RenderDoc, free of NV2A hardware quirks.
//
// Why D3D9 and not PC D3D8: the PC d3d8 headers/libs are not in modern SDKs,
// but d3d9.h/d3d9.lib ship with the Windows SDK. D3D9 is a near-superset of the
// Xbox D3D8 API, so the port is mechanical. The deltas vs the Xbox backend:
//   * IDirect3DDevice8        -> IDirect3DDevice9
//   * SetVertexShader(FVF)    -> SetFVF(FVF)
//   * filter/address states   -> SetSamplerState (split out of SetTextureStageState)
//   * CreateTexture           -> extra trailing NULL (pSharedHandle) arg
//   * D3DFMT_LIN_*            -> plain (un-tiled) formats
//   * BLENDCOLOR/CONSTANTCOLOR-> BLENDFACTOR/BLENDFACTOR (exact same semantics,
//                                so the two PS1 constant-weight blend modes are
//                                reproduced EXACTLY, unlike plain PC D3D8)
//   * P8 paletted textures    -> dropped (modern PC GPUs don't expose D3DFMT_P8).
//                                idx_slots()/pal_slots() return 0, so the glue
//                                automatically uses its 16bpp expansion path.
//   * Xbox kernel/UMA tricks  -> dropped (128MB cap patch, contiguous upper-bank
//                                pool, swizzle): PC has separate VRAM.
//-----------------------------------------------------------------------------

#include <windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#pragma comment(lib, "d3dcompiler.lib")
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "xbox_dx8.h"

static IDirect3DDevice9 *g_dev;
static int g_scene;

/* UNIFIED accumulator vertices (mimic NV2A DXV/DXVT): each vertex carries BOTH the
 * SCREEN position (read by the screen pass via FVF) AND the NATIVE VRAM position
 * nx,ny,nz (read by the RT replay via a vertex declaration mapping nx->POSITION).
 * ONE buffer feeds both the g_comp/backbuffer screen pass and the g_frt native pass. */
/* untransformed verts (XYZ) through an ortho matrix -> proper frustum clipping. */
struct DXV  { float x, y, z; DWORD color; float nx, ny, nz; };
/* textured verts are PRE-TRANSFORMED (XYZRHW); rhw = 1/w carries PGXP depth so the
 * GPU interpolates texcoords perspective-correct. rhw == 1 == affine (PS1-native). */
struct DXVT { float x, y, z, rhw; DWORD color; float u, v; float nx, ny, nz; };
#define FVF_GEOM (D3DFVF_XYZ | D3DFVF_DIFFUSE)
#define FVF_TEX  (D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1)

/* ---- output geometry (set by the frontend via xbox_dx8_set_screen) ---------
 * Mirrors the Xbox backend: the PS1 picture is rendered into an image area of
 * g_img_w x g_img_h at (g_img_x, g_img_y) inside the g_fb_w x g_fb_h backbuffer.
 * Defaults = 640x480 SD 4:3 == whole screen. */
static int g_fb_w = 640, g_fb_h = 480;
static int g_img_w = 640, g_img_h = 480, g_img_x = 0, g_img_y = 0;
static int g_aspect = 0;

extern "C" void xbox_dx8_set_aspect(int aspect)
{
	if (aspect < 0 || aspect > 2) aspect = 0;
	g_aspect = aspect;
	switch (aspect) {
	default: /* 4:3 */
		g_img_h = g_fb_h;
		g_img_w = g_fb_h * 4 / 3;
		if (g_img_w > g_fb_w) g_img_w = g_fb_w;
		break;
	case 1:  /* Stretch: anamorphic full-screen fill */
		g_img_w = g_fb_w;
		g_img_h = g_fb_h;
		break;
	case 2:  /* 16:9: full width, height bound to 16:9 */
		g_img_w = g_fb_w;
		g_img_h = g_fb_w * 9 / 16;
		if (g_img_h > g_fb_h) g_img_h = g_fb_h;
		break;
	}
	g_img_x = (g_fb_w - g_img_w) / 2;
	g_img_y = (g_fb_h - g_img_h) / 2;
	if (g_dev) g_dev->Clear(0, 0, D3DCLEAR_TARGET, 0, 1.0f, 0);
}

extern "C" void xbox_dx8_set_screen(int fb_w, int fb_h)
{
	if (fb_w <= 0 || fb_h <= 0) return;
	g_fb_w = fb_w; g_fb_h = fb_h;
	xbox_dx8_set_aspect(g_aspect);
}
extern "C" int xbox_dx8_img_w(void) { return g_img_w; }
extern "C" int xbox_dx8_img_h(void) { return g_img_h; }
extern "C" int xbox_dx8_img_x(void) { return g_img_x; }
extern "C" int xbox_dx8_img_y(void) { return g_img_y; }

static int g_req_vmode, g_vf_bits;   /* DIAG */
extern "C" void xbox_dx8_set_req_mode(int vm) { g_req_vmode = vm; }
extern "C" void xbox_dx8_set_vf(int bits)     { g_vf_bits = bits; }
extern "C" void xbox_dx8_set_clear_next(int v) { (void)v; }   /* link compat */

/* map backbuffer pixels [0,g_fb_w]x[0,g_fb_h] -> clip space; identity world/view.
 * The glue bakes the pillarbox offset/scale into vertex coords, so this is a plain
 * full-backbuffer ortho (XYZRHW textured prims use these pixels directly). */
static void set_ortho(void)
{
	D3DMATRIX id   = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
	D3DMATRIX proj = { 2.0f/(float)g_fb_w, 0, 0, 0,
	                   0, -2.0f/(float)g_fb_h, 0, 0,
	                   0, 0, 1, 0,
	                   -1.0f, 1.0f, 0.0f, 1.0f };
	g_dev->SetTransform(D3DTS_WORLD, &id);
	g_dev->SetTransform(D3DTS_VIEW, &id);
	g_dev->SetTransform(D3DTS_PROJECTION, &proj);
}

/* keep the border bars black without touching the persistent content area. */
static void clear_pillarbox_bars(void)
{
	D3DRECT r[4];
	int n = 0;
	if (g_img_x > 0) {
		r[n].x1 = 0;                 r[n].y1 = 0; r[n].x2 = g_img_x; r[n].y2 = g_fb_h; n++;
		r[n].x1 = g_img_x + g_img_w; r[n].y1 = 0; r[n].x2 = g_fb_w;  r[n].y2 = g_fb_h; n++;
	}
	if (g_img_y > 0) {
		r[n].x1 = 0; r[n].y1 = 0;                 r[n].x2 = g_fb_w; r[n].y2 = g_img_y; n++;
		r[n].x1 = 0; r[n].y1 = g_img_y + g_img_h; r[n].x2 = g_fb_w; r[n].y2 = g_fb_h;  n++;
	}
	if (n) g_dev->Clear(n, r, D3DCLEAR_TARGET, 0, 1.0f, 0);
}

/* 16bpp texture pool (A1R5G5B5). On PC this is the ONLY pool: the glue's paletted
 * (P8) path is disabled here (idx/pal slots == 0), so it routes everything through
 * 16bpp expansion. D3DPOOL_MANAGED so LockRect works and survives device loss. */
#define TEX_POOL_N 512   /* same as the Xbox pool: with no palette path here, 256 ran out in Extreme 500 */
static IDirect3DTexture9 *g_texpool[TEX_POOL_N];
static int g_texpool_n;
static IDirect3DTexture9 *g_strip_tex;
static IDirect3DSurface9 *g_row_stage;
static IDirect3DTexture9 *g_vram_tex;   /* 1024x512 X1R5G5B5 = 1MB, VRAM background */

/* ---- hybrid VRAM-RT (Phase 1) ---------------------------------------------
 * A native 1024x512 render target that will mirror rendered geometry so the
 * game's framebuffer-feedback texture reads see what we drew (fixes the loader
 * legal-text bleed). MILESTONE 1: just stand it up + an F8 debug view that
 * presents the RT instead of the frame, to prove the plumbing. Geometry
 * mirroring (M2), upload mirroring (M3) and feedback routing (M4) come next. */
static IDirect3DTexture9 *g_vram_rt;
static IDirect3DSurface9 *g_vram_rt_surf;
static IDirect3DTexture9 *g_copy_rt;       /* intermediate for RT->RT VRAM-to-VRAM copies */
static IDirect3DSurface9 *g_copy_surf;

/* ---- display double-buffer (the menu/overlay strobe fix) -------------------
 * Two persistent SCREEN-sized RTs = the two PS1 VRAM display buffers the game
 * ping-pongs between (band 0 = VRAM y<128, band 1 = y>=128). Geometry + fills
 * render into the band CURRENTLY BEING DRAWN (g_draw_band, signalled by the glue
 * from the draw-area); present blits the band BEING DISPLAYED (from src_y). The
 * in-progress back buffer is never shown, so double-buffered games stop strobing
 * -- the cheap HW form of DuckStation/P.E.Op.S.'s "display reads the front rect of
 * persistent VRAM" (2 RTs instead of a software VRAM rasterizer). */
static IDirect3DTexture9 *g_dbuf[2];
static IDirect3DSurface9 *g_dbuf_surf[2];
static int g_dbuf_w, g_dbuf_h;   /* size the RTs were created at (recreate on resize) */
static int g_draw_band;          /* band the game is currently drawing into (the back) */
static int g_present_band;       /* last COMPLETED band (the front) -- what we present, held until the next buffer swap */
static int g_show_vram_rt;   /* F8 debug: present the VRAM-RT instead of the frame */
extern "C" void xbox_dx8_show_vram_rt(int on) { g_show_vram_rt = on; }
static int g_show_gpu_vram;   /* F12 debug: present raw gpu.vram (PS1 VRAM) instead of the frame */
extern "C" void xbox_dx8_show_gpu_vram(int on) { g_show_gpu_vram = on; }
/* 24-bit FMV frame (already unpacked to A1R5G5B5 by the glue): present() draws it fullscreen to the
 * backbuffer, bypassing the band double-buffer (FMVs are single fullscreen images). Set per-frame. */
static const unsigned short *g_fmv_img; static int g_fmv_w, g_fmv_h;
extern "C" void xbox_dx8_set_fmv(const unsigned short *img, int w, int h) { g_fmv_img = img; g_fmv_w = w; g_fmv_h = h; }
extern "C" const unsigned short *xbox_glue_gpu_vram(void);   /* raw PS1 VRAM (glue accessor) */

/* GP0(80) VRAM-to-VRAM copy on the RENDERED content (the RT), not gpu.vram (which
 * lacks our rendered geometry). Two-step via g_copy_rt since a surface can't be both
 * StretchRect source and dest. Immediate: the source is persistent RT content. */
extern "C" void xbox_dx8_rt_copy(int sx, int sy, int dx, int dy, int w, int h);
static int g_ram_mb;

// --------------------------- batching state --------------------------------
/* UNIFIED whole-frame batch: g_bflat/g_btex hold the ENTIRE frame's geometry (not
 * reused mid-frame). flush_batch draws each same-state SEGMENT [g_batch_start..g_bn]
 * to the screen and advances g_batch_start; the verts persist so rt_flush can replay
 * the whole frame into g_frt at native coords via a vertex declaration (NV2A model). */
#define BATCH_VTX 131070               /* whole-frame; divisible by 6 (quads) and 3 (tris) */
static DXV  g_bflat[BATCH_VTX];
static DXVT g_btex[BATCH_VTX];
static int  g_bn   = 0;
static int  g_batch_start = 0;         /* start of the un-flushed screen segment */
static int  g_bmode = -1;             /* -1 empty, 0 flat, 1 textured */
static int  g_bslot = -1;
static int  g_bblend = 0;
static int  g_flush_count = 0;
static int  g_frame_feedback = 0;   /* RTF gate: set when this frame read VRAM back (draw_tris_fb);
                                     * only then does rt_flush replay geometry (the expensive 2nd
                                     * render). Mirrors the Xbox backend. Reset each present. */

/* ---- hybrid VRAM-RT frame replay (UNIFIED) --------------------------------
 * The unified g_bflat/g_btex (native nx,ny,nz) ARE the RT geometry now -- rt_flush
 * replays the same whole-frame buffer into the persistent VRAM-RT at native coords
 * via g_rtdecl_* (nx,ny,nz -> POSITION through the RT ortho), so there is NO separate
 * native accumulator (matches the NV2A single-accumulator + RT-shader replay).
 * g_rtcmd records each draw as an index range into g_bflat/g_btex. RTV/RT_FVF below
 * are only for the on-the-fly upload quads (type 2). */
struct RTV { float x, y, z; DWORD color; float u, v; };   /* XYZ | DIFFUSE | TEX1 (upload quads) */
#define RT_FVF (D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1)
#define RT_CMD 8192   /* whole-frame draw-command count */
static IDirect3DVertexDeclaration9 *g_rtdecl_tex;   /* DXVT: nx,ny,nz->POSITION, color, u,v */
static IDirect3DVertexDeclaration9 *g_rtdecl_flat;  /* DXV:  nx,ny,nz->POSITION, color */
/* ordered RT command stream: type 0 = geometry (start,count,tex,blend),
 * type 1 = fill (fx,fy,fw,fh,fc). Replayed in order so fills clear regions
 * exactly as the game does -- this is what lets the RT persist without smearing. */
/* type 2 = upload: blit captured pixels (g_rt_upbuf[bufoff], X1R5G5B5) into the RT at (fx,fy,fw,fh). */
static struct { int type, start, count, tex, blend, fx, fy, fw, fh, bufoff; DWORD fc; } g_rtcmd[RT_CMD];
static int g_rtcmdn;
#define RT_UPBUF (1024 * 1024)   /* staging for one frame of upload pixels (shorts) */
static unsigned short g_rt_upbuf[RT_UPBUF];
static int g_rt_upn;

#include "xbox_draw_area.h"
#include "xbox_feedback.h"

static void rt_push_cmd(int tex, int blend, int start, int count)
{
	if (g_rtcmdn > 0) {   /* merge contiguous same-state geometry runs */
		int k = g_rtcmdn - 1;
		if (g_rtcmd[k].type == 0 && g_rtcmd[k].tex == tex && g_rtcmd[k].blend == blend &&
		    same_area(k) && g_rtcmd[k].start + g_rtcmd[k].count == start) { g_rtcmd[k].count += count; return; }
	}
	if (g_rtcmdn < RT_CMD) {
		remember_area(g_rtcmdn);
		g_rtcmd[g_rtcmdn].type = 0;
		g_rtcmd[g_rtcmdn].start = start; g_rtcmd[g_rtcmdn].count = count;
		g_rtcmd[g_rtcmdn].tex = tex; g_rtcmd[g_rtcmdn].blend = blend; g_rtcmdn++;
	}
}

/* ---- dirty-region map (M4) -------------------------------------------------
 * 32x32-px grid over the 1024x512 RT; a cell is "rendered" once geometry or a
 * fill has written it. The glue queries this to tell framebuffer-FEEDBACK reads
 * (texpage over a rendered region) apart from plain uploaded-texture reads.
 * Persistent like the RT (matches its lifetime). */
#define RT_CW 32   /* cells across (1024/32) */
#define RT_CH 16   /* cells down  (512/32)  */
static unsigned char g_rt_dirty[RT_CW * RT_CH];

static void rt_mark_dirty(int x0, int y0, int x1, int y1)
{
	int cx0 = x0 / 32, cy0 = y0 / 32, cx1 = (x1 - 1) / 32, cy1 = (y1 - 1) / 32, cx, cy;
	if (cx0 < 0) cx0 = 0; if (cy0 < 0) cy0 = 0;
	if (cx1 > RT_CW - 1) cx1 = RT_CW - 1; if (cy1 > RT_CH - 1) cy1 = RT_CH - 1;
	for (cy = cy0; cy <= cy1; cy++) for (cx = cx0; cx <= cx1; cx++) g_rt_dirty[cy * RT_CW + cx] = 1;
}

extern "C" int xbox_dx8_region_rendered(int x, int y, int w, int h)
{
	int cx0 = x / 32, cy0 = y / 32, cx1 = (x + w - 1) / 32, cy1 = (y + h - 1) / 32, cx, cy;
	if (cx0 < 0) cx0 = 0; if (cy0 < 0) cy0 = 0;
	if (cx1 > RT_CW - 1) cx1 = RT_CW - 1; if (cy1 > RT_CH - 1) cy1 = RT_CH - 1;
	for (cy = cy0; cy <= cy1; cy++) for (cx = cx0; cx <= cx1; cx++)
		if (g_rt_dirty[cy * RT_CW + cx]) return 1;
	return 0;
}

/* GP0(02) fill: mirror into the RT command stream as a clear-rect (raw VRAM coords). */
extern "C" void xbox_dx8_rt_fill(int fx, int fy, int fw, int fh, unsigned long argb)
{
	if (g_rtcmdn >= RT_CMD || fw <= 0 || fh <= 0) return;
	g_rtcmd[g_rtcmdn].type = 1;
	g_rtcmd[g_rtcmdn].fx = fx; g_rtcmd[g_rtcmdn].fy = fy;
	g_rtcmd[g_rtcmdn].fw = fw; g_rtcmd[g_rtcmdn].fh = fh;
	g_rtcmd[g_rtcmdn].fc = (DWORD)argb; g_rtcmdn++;
	rt_mark_dirty(fx, fy, fx + fw, fy + fh);
}

/* VRAM upload / VRAM-to-VRAM copy: capture the (already-written) gpu.vram region and
 * mirror it into the RT so framebuffer-feedback reads of uploaded content are correct.
 * src is PS1 BGR555 with stride 1024; converted to X1R5G5B5 into the staging ring. */
extern "C" void xbox_dx8_rt_upload(int x, int y, int w, int h, const unsigned short *src)
{
	int row, col, off;
	if (g_rtcmdn >= RT_CMD || w <= 0 || h <= 0 || !src) return;
	if (w > 1024) w = 1024; if (h > 512) h = 512;
	if (g_rt_upn + w * h > RT_UPBUF) return;   /* ring full this frame -> drop (transient) */
	off = g_rt_upn;
	for (row = 0; row < h; row++) {
		const unsigned short *s = src + row * 1024;
		unsigned short *d = g_rt_upbuf + off + row * w;
		for (col = 0; col < w; col++) {
			unsigned short t = s[col];                       /* PS1 BGR555 */
			d[col] = (unsigned short)(((t & 0x1f) << 10) | (t & 0x3e0) | ((t >> 10) & 0x1f));  /* -> X1R5G5B5 */
		}
	}
	g_rt_upn += w * h;
	g_rtcmd[g_rtcmdn].type = 2;
	g_rtcmd[g_rtcmdn].fx = x; g_rtcmd[g_rtcmdn].fy = y;
	g_rtcmd[g_rtcmdn].fw = w; g_rtcmd[g_rtcmdn].fh = h;
	g_rtcmd[g_rtcmdn].bufoff = off; g_rtcmdn++;
	rt_mark_dirty(x, y, x + w, y + h);
}

static void create_tex_pool(void);

static void set_states(void)
{
	g_dev->SetRenderState(D3DRS_LIGHTING, FALSE);
	g_dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
	/* invariant texture-stage states (COLOROP toggled per mode in flush_batch) */
	g_dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
	g_dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);   /* MODULATE2X (PS1 texel*color/128) */
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
	/* filter/address are SAMPLER states in D3D9 (were texture-stage states in D3D8) */
	g_dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
	g_dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
	g_dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
	g_dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
	g_dev->SetRenderState(D3DRS_ALPHAREF, 0);
	g_dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
	g_dev->SetTexture(0, NULL);
}

/* redundant-state cache (mirrors the Xbox backend) */
static int g_applied_mode  = -1;
static int g_applied_blend = -1;
static IDirect3DTexture9 *g_applied_tex = NULL;
static void invalidate_state_cache(void)
{ g_applied_mode = -1; g_applied_blend = -1; g_applied_tex = NULL; }

/* PS1 semi-transparency -> D3D9 blend states. b: 0 opaque, 1 avg(.5B+.5F),
 * 2 add(B+F), 3 sub(B-F), 4 quarter(B+.25F).
 * D3D9's BLENDFACTOR is the exact equivalent of the Xbox BLENDCOLOR/CONSTANTCOLOR,
 * so modes 1 and 4 are reproduced exactly (plain PC D3D8 couldn't do this). */
static void apply_blend(int b)
{
	if (b == g_applied_blend) return;
	g_applied_blend = b;
	if (b == 0) { g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE); return; }
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	switch (b) {
	case 1:  /* 0.5*B + 0.5*F */
		g_dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
		g_dev->SetRenderState(D3DRS_BLENDFACTOR, 0x80808080);
		g_dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_BLENDFACTOR);
		g_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVBLENDFACTOR);
		break;
	case DX8_MASK_ADD:  /* B + (1 - mask) * F. A successful write sets the mask. */
		g_dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
		g_dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_INVDESTALPHA);
		g_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
		break;
	case 2:  /* B + F (additive) */
		g_dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
		g_dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
		g_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
		break;
	case 3:  /* B - F (subtractive) */
		g_dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_REVSUBTRACT);
		g_dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
		g_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
		break;
	case 4:  /* B + 0.25*F */
		g_dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
		g_dev->SetRenderState(D3DRS_BLENDFACTOR, 0x40404040);
		g_dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_BLENDFACTOR);
		g_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
		break;
	}
}

/* PC equivalent of the NV2A zero-texel kill for opaque and averaged feedback.
 * The persistent X1R5G5B5 target stores RGB without a coverage bit. */
static IDirect3DPixelShader9 *feedback_key;
static void create_feedback_key(void)
{
	static const char source[] =
		"sampler2D s:register(s0);"
		"float4 main(float2 uv:TEXCOORD0,float4 color:COLOR0):COLOR0 {"
		" float3 rgb=tex2D(s,uv).rgb;"
		" clip(dot(rgb,float3(1,1,1)) - 0.001);"
		" return float4(2*rgb*color.rgb,1); }";
	ID3DBlob *code = NULL;
	if (feedback_key) return;
	if (SUCCEEDED(D3DCompile(source, sizeof(source)-1, NULL, NULL, NULL,
	                         "main", "ps_2_0", 0, 0, &code, NULL))) {
		g_dev->CreatePixelShader((const DWORD *)code->GetBufferPointer(), &feedback_key);
		code->Release();
	}
}

/* emit the queued batch as ONE DrawPrimitiveUP, applying the mode states once */
static void flush_batch(void)
{
	int mode = g_bmode;
	int base = g_batch_start, n = g_bn - g_batch_start;
	if (n <= 0) { g_bmode = -1; return; }
	/* An offscreen draw can still be needed by the native replay. */
	if (area_empty(screen_area)) { g_batch_start = g_bn; g_bmode = -1; return; }
	AreaState clip;
	/* Presentation already clears the bars around the entire image. */
	if (screen_area.left > g_img_x || screen_area.top > g_img_y ||
	    screen_area.right < g_img_x + g_img_w || screen_area.bottom < g_img_y + g_img_h)
		clip.set(screen_area, g_fb_w, g_fb_h);
	g_flush_count++;
	apply_blend(g_bblend == DX8_MASK_CLEAR ? 0 : g_bblend);
	if (mode != g_applied_mode) {
		if (mode == 0) {
			g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_DISABLE);   /* -> diffuse */
			g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
			g_dev->SetFVF(FVF_GEOM);
		} else {
			g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE2X); /* texel*diffuse*2 */
			/* mode 1 = uploaded texture (skip transparent texel 0); mode 2 = framebuffer
			 * feedback uses the zero-texel shader instead of texture alpha. */
			g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, mode == 2 ? FALSE : TRUE);
			g_dev->SetFVF(FVF_TEX);
		}
		g_applied_mode = mode;
	}
	/* Keep the usual zero-texel discard, but leave mask=0 in the target
	 * for visible solid texels. Both the P8 and expanded paths use 0/1 alpha. */
	if (g_bblend == DX8_MASK_CLEAR) {
		g_dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE | D3DTA_COMPLEMENT);
		g_dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_EQUAL);
	}
	if (mode == 0) {
		g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, n / 3, g_bflat + base, sizeof(DXV));
	} else {                                     /* 1 = 16bpp cache texture, 2 = VRAM-RT feedback */
		IDirect3DTexture9 *t = (mode == 2) ? g_vram_rt : g_texpool[g_bslot];
		if (t != g_applied_tex) { g_dev->SetTexture(0, t); g_applied_tex = t; }
		if (mode == 2 && g_bblend <= 1 && feedback_key) g_dev->SetPixelShader(feedback_key);
		g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, n / 3, g_btex + base, sizeof(DXVT));
		if (mode == 2 && g_bblend <= 1 && feedback_key) g_dev->SetPixelShader(NULL);
	}
	if (g_bblend == DX8_MASK_CLEAR) {
		g_dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
		g_dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
	}
	clip.reset();
	g_batch_start = g_bn; g_bmode = -1;
}

static int g_clear_each;   /* DIAG (F9): clear the backbuffer each frame to test for
                            * persistent-backbuffer geometry accumulation (text doubling) */
extern "C" void xbox_dx8_clear_each(int on) { g_clear_each = on; }

/* DIAG: dump the rendered backbuffer to a 24-bit BMP (what we actually present, incl.
 * geometry the VRAM dump can't see). Used to inspect the disc-screen text doubling. */
static int g_bb_dump_pending;   /* set by F10; actual dump runs post-EndScene (present) so it
                                 * captures the fully-flushed frame, not a mid-scene surface */
extern "C" unsigned int pc_frame_tick;   /* pc_frontend.c: emulated frame counter */
extern "C" void pc_dump_vram_named(const char *name);   /* xbox_gpu_dx8_glue.c */
static char g_dump_name[64];    /* file name for the next dump; empty = bb_dump_NN.bmp */
static void do_dump_backbuffer(void)
{
	static int n;
	IDirect3DSurface9 *bb = 0, *sys = 0;
	D3DSURFACE_DESC d; D3DLOCKED_RECT lr;
	char name[64]; FILE *f; int row, col, pad, imgsz, filesz; unsigned char hdr[54], *line;
	if (!g_dev) return;
	if (FAILED(g_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return;
	bb->GetDesc(&d);
	if (d.Format != D3DFMT_X8R8G8B8 && d.Format != D3DFMT_A8R8G8B8) { bb->Release(); return; }
	if (FAILED(g_dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, NULL))) { bb->Release(); return; }
	if (SUCCEEDED(g_dev->GetRenderTargetData(bb, sys)) && SUCCEEDED(sys->LockRect(&lr, NULL, D3DLOCK_READONLY))) {
		if (g_dump_name[0]) { strcpy(name, g_dump_name); g_dump_name[0] = 0; }
		else sprintf(name, "bb_dump_%02d.bmp", n++);
		f = fopen(name, "wb");
		if (f) {
			pad = (4 - (d.Width * 3) % 4) % 4;
			imgsz = (d.Width * 3 + pad) * d.Height; filesz = 54 + imgsz;
			memset(hdr, 0, 54);
			hdr[0] = 'B'; hdr[1] = 'M';
			*(int *)(hdr + 2) = filesz; *(int *)(hdr + 10) = 54;
			*(int *)(hdr + 14) = 40; *(int *)(hdr + 18) = (int)d.Width; *(int *)(hdr + 22) = (int)d.Height;
			hdr[26] = 1; hdr[28] = 24; *(int *)(hdr + 34) = imgsz;
			fwrite(hdr, 1, 54, f);
			line = (unsigned char *)malloc(d.Width * 3 + pad);
			for (row = (int)d.Height - 1; row >= 0; row--) {     /* BMP bottom-up */
				const unsigned char *s = (const unsigned char *)lr.pBits + row * lr.Pitch;
				memset(line, 0, d.Width * 3 + pad);
				for (col = 0; col < (int)d.Width; col++) {       /* X8R8G8B8 mem = B,G,R,X */
					line[col*3+0] = s[col*4+0];
					line[col*3+1] = s[col*4+1];
					line[col*3+2] = s[col*4+2];
				}
				fwrite(line, 1, d.Width * 3 + pad, f);
			}
			free(line);
			fclose(f);
			printf("[feed] dumped %s (%lux%lu)\n", name, (unsigned long)d.Width, (unsigned long)d.Height);
			fflush(stdout);
		}
		sys->UnlockRect();
	}
	sys->Release(); bb->Release();
}

/* F10 entry: defer the dump to post-EndScene (a mid-scene GetRenderTargetData misses
 * un-flushed draws, e.g. the loader text -> it looked "absent" though it's on screen). */
extern "C" void xbox_dx8_dump_backbuffer(void) { g_bb_dump_pending = 1; }
static int g_bb_roll;   /* F6 roll-capture: dump bb every frame for N frames (catches transients) */
extern "C" void xbox_dx8_roll_capture(int n) { g_bb_roll = n; }
/* Clear the display backbuffer to black, independent of the current render target (ColorFill
 * targets the backbuffer surface directly). Called on a display-width change so stale content
 * from the previous (narrower) mode doesn't show in the newly-exposed area -- e.g. Driver 2's
 * new-game transition where the game widens to 640 but only fills/draws the left 320, leaving
 * the old menu in the right half until it redraws a frame later. */
extern "C" void xbox_dx8_clear_backbuffer(void)
{
	IDirect3DSurface9 *bb = 0;
	if (!g_dev) return;
	if (SUCCEEDED(g_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
		g_dev->ColorFill(bb, NULL, D3DCOLOR_XRGB(0, 0, 0));
		bb->Release();
	}
}

/* (re)create the two screen-sized display-band RTs; persistent (cleared to black
 * once here, never per-frame). Called from begin_frame; recreates on resolution change. */
static void ensure_dbuf(void)
{
	int i;
	if (!g_dev || g_fb_w <= 0 || g_fb_h <= 0) return;
	if (g_dbuf[0] && g_dbuf_w == g_fb_w && g_dbuf_h == g_fb_h) return;
	for (i = 0; i < 2; i++) {
		if (g_dbuf_surf[i]) { g_dbuf_surf[i]->Release(); g_dbuf_surf[i] = 0; }
		if (g_dbuf[i])      { g_dbuf[i]->Release();      g_dbuf[i] = 0; }
		if (FAILED(g_dev->CreateTexture(g_fb_w, g_fb_h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
		                                D3DPOOL_DEFAULT, &g_dbuf[i], NULL)))
			g_dev->CreateTexture(g_fb_w, g_fb_h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8,
			                     D3DPOOL_DEFAULT, &g_dbuf[i], NULL);
		if (g_dbuf[i]) g_dbuf[i]->GetSurfaceLevel(0, &g_dbuf_surf[i]);
	}
	g_dbuf_w = g_fb_w; g_dbuf_h = g_fb_h;
	{   /* init both bands to black (persistent like the VRAM-RT) */
		IDirect3DSurface9 *bb = NULL;
		if (SUCCEEDED(g_dev->GetRenderTarget(0, &bb))) {
			for (i = 0; i < 2; i++) if (g_dbuf_surf[i]) {
				g_dev->SetRenderTarget(0, g_dbuf_surf[i]);
				g_dev->Clear(0, NULL, D3DCLEAR_TARGET, 0, 1.0f, 0);
			}
			if (bb) { g_dev->SetRenderTarget(0, bb); bb->Release(); }
		}
	}
}

/* Glue tells us which VRAM display buffer the game is now drawing into. Switch the
 * active render target to that band's RT (flushing the previous band's pending geometry
 * first) so the back buffer is built independently of the displayed front. */
extern "C" void xbox_dx8_set_draw_band(int band)
{
	band = band ? 1 : 0;
	if (band == g_draw_band) return;
	/* the game switched draw buffers -> the band we were drawing is now COMPLETE (the new
	 * front). Present that one and hold it until the next swap -- never the band being rebuilt. */
	flush_batch();
	g_present_band = g_draw_band;
	g_draw_band = band;
	if (g_scene && g_dbuf_surf[band]) { g_dev->SetRenderTarget(0, g_dbuf_surf[band]); set_ortho(); }
}

static void begin_frame(void)
{
	g_dev->BeginScene();
	g_scene = 1;
	ensure_dbuf();
	/* render the frame into the CURRENT draw-band RT (not the swap-chain backbuffer).
	 * persistent: not cleared per frame -- the game's own fill-rects clear regions. */
	if (g_dbuf_surf[g_draw_band]) { g_dev->SetRenderTarget(0, g_dbuf_surf[g_draw_band]); set_ortho(); }
	if (g_clear_each) g_dev->Clear(0, NULL, D3DCLEAR_TARGET, 0, 1.0f, 0);
	set_states();
	invalidate_state_cache();
	g_bn = 0; g_batch_start = 0; g_bmode = -1; g_bslot = -1; g_bblend = 0;
}

extern "C" void xbox_dx8_set_device(void *dev) { g_dev = (IDirect3DDevice9 *)dev; }
extern "C" void xbox_dx8_prealloc(void) { if (g_dev) create_tex_pool(); }

/* PC-only: create a windowed D3D9 device on the frontend's HWND and hand it to the
 * backend. Keeps all D3D9/COM code in this C++ TU so the C frontend never touches
 * d3d9.h. Mirrors the Xbox main()'s device setup (set_device/screen/aspect/prealloc).
 * SwapEffect COPY = persistent backbuffer (the renderer never clears between flips). */
static IDirect3D9 *g_d3d;
extern "C" int xbox_dx8_pc_create_device(void *hwnd, int w, int h)
{
	D3DDISPLAYMODE dm;
	D3DPRESENT_PARAMETERS pp;
	IDirect3DDevice9 *dev = NULL;
	g_d3d = Direct3DCreate9(D3D_SDK_VERSION);
	if (!g_d3d) return -1;
	if (FAILED(g_d3d->GetAdapterDisplayMode(D3DADAPTER_DEFAULT, &dm))) return -1;
	ZeroMemory(&pp, sizeof(pp));
	pp.Windowed            = TRUE;
	pp.SwapEffect          = D3DSWAPEFFECT_COPY;   /* persistent framebuffer */
	pp.BackBufferFormat    = dm.Format;
	pp.BackBufferWidth     = w;
	pp.BackBufferHeight    = h;
	pp.BackBufferCount     = 1;
	pp.hDeviceWindow       = (HWND)hwnd;
	pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;   /* unpaced debug build */
	if (FAILED(g_d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, (HWND)hwnd,
	                               D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev)) || !dev) {
		/* some drivers refuse HW vertex processing -> retry with software T&L */
		if (FAILED(g_d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, (HWND)hwnd,
		                               D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev)) || !dev)
			return -1;
	}
	g_dev = dev;
	xbox_dx8_set_screen(w, h);
	xbox_dx8_set_aspect(0);
	xbox_dx8_prealloc();
	return 0;
}

extern "C" int xbox_dx8_init(void)
{
	if (!g_dev) return -1;
	create_tex_pool();
	set_ortho();
	begin_frame();
	return 0;
}

extern "C" void xbox_dx8_finish(void) { }
extern "C" void xbox_dx8_frame_begin(void) { }

extern "C" void xbox_dx8_shutdown(void)
{
	int i;
	flush_batch();
	for (i = 0; i < g_texpool_n; i++) if (g_texpool[i]) { g_texpool[i]->Release(); g_texpool[i] = 0; }
	g_texpool_n = 0;
	if (g_strip_tex) { g_strip_tex->Release(); g_strip_tex = 0; }
	if (g_row_stage) { g_row_stage->Release(); g_row_stage = 0; }
	if (g_vram_tex) { g_vram_tex->Release(); g_vram_tex = 0; }
	if (g_vram_rt_surf) { g_vram_rt_surf->Release(); g_vram_rt_surf = 0; }
	if (feedback_key) { feedback_key->Release(); feedback_key = 0; }
	if (g_vram_rt) { g_vram_rt->Release(); g_vram_rt = 0; }
	if (g_copy_surf) { g_copy_surf->Release(); g_copy_surf = 0; }
	if (g_copy_rt) { g_copy_rt->Release(); g_copy_rt = 0; }
	if (g_rtdecl_tex)  { g_rtdecl_tex->Release();  g_rtdecl_tex = 0; }
	if (g_rtdecl_flat) { g_rtdecl_flat->Release(); g_rtdecl_flat = 0; }
	{ int i; for (i = 0; i < 2; i++) {
		if (g_dbuf_surf[i]) { g_dbuf_surf[i]->Release(); g_dbuf_surf[i] = 0; }
		if (g_dbuf[i])      { g_dbuf[i]->Release();      g_dbuf[i] = 0; }
	} g_dbuf_w = g_dbuf_h = 0; }
	if (g_dev) { g_dev->Release(); g_dev = 0; }
}

extern "C" void xbox_dx8_draw_tris(const dx8_vert *v, int ntris, int blend)
{
	int batch = dx8_flat_batch(blend);
	int i, nv = ntris * 3, start;
	float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
	if (!g_dev || !g_scene || ntris <= 0) return;
	if (nv > BATCH_VTX) nv = BATCH_VTX;
	if (g_bmode != 0 || g_bblend != batch) flush_batch();
	if (g_bn + nv > BATCH_VTX) return;   /* whole-frame buffer full (never in practice) */
	g_bmode = 0; g_bblend = batch;
	start = g_bn;
	for (i = 0; i < nv; i++) {
		DXV *o = &g_bflat[g_bn++];
		o->x = v[i].x; o->y = v[i].y; o->z = 0.0f;
		o->color = (xbox_gpu_mask_mode & 1) ? v[i].color : (v[i].color & 0xffffffu);
		o->nx = v[i].nx; o->ny = v[i].ny; o->nz = 0.0f;   /* native VRAM pos for the RT replay */
		if (v[i].nx < minx) minx = v[i].nx; if (v[i].nx > maxx) maxx = v[i].nx;
		if (v[i].ny < miny) miny = v[i].ny; if (v[i].ny > maxy) maxy = v[i].ny;
	}
	rt_push_cmd(-1, blend, start, nv);   /* g_bflat[start..] IS the RT geometry */
	rt_mark_dirty((int)minx, (int)miny, (int)maxx + 1, (int)maxy + 1);
}

static int g_pool_done;

static void create_tex_pool(void)
{
	MEMORYSTATUS ms;
	int i;
	if (g_pool_done || !g_dev) return;
	g_pool_done = 1;
	GlobalMemoryStatus(&ms);
	g_ram_mb = (int)(ms.dwTotalPhys >> 20);
	for (i = 0; i < TEX_POOL_N; i++) {
		if (FAILED(g_dev->CreateTexture(256, 256, 1, 0, D3DFMT_A1R5G5B5,
		                                D3DPOOL_MANAGED, &g_texpool[i], NULL)))
			break;
		g_texpool_n = i + 1;
	}
	g_dev->CreateTexture(1024, 512, 1, 0, D3DFMT_X1R5G5B5,
	                     D3DPOOL_MANAGED, &g_vram_tex, NULL);

	/* hybrid VRAM-RT: native 1024x512 render-target texture, X1R5G5B5 to match PS1
	 * VRAM; fall back to A8R8G8B8 if 16-bit render targets aren't supported. */
	if (FAILED(g_dev->CreateTexture(1024, 512, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X1R5G5B5,
	                                D3DPOOL_DEFAULT, &g_vram_rt, NULL)))
		g_dev->CreateTexture(1024, 512, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
		                     D3DPOOL_DEFAULT, &g_vram_rt, NULL);
	if (g_vram_rt) g_vram_rt->GetSurfaceLevel(0, &g_vram_rt_surf);
	create_feedback_key();
	if (g_vram_rt_surf) {   /* init the persistent RT to black (it is never blanket-cleared after this) */
		IDirect3DSurface9 *bb = NULL;
		if (SUCCEEDED(g_dev->GetRenderTarget(0, &bb))) {
			g_dev->SetRenderTarget(0, g_vram_rt_surf);
			g_dev->Clear(0, NULL, D3DCLEAR_TARGET, 0, 1.0f, 0);
			g_dev->SetRenderTarget(0, bb); bb->Release();
		}
	}
	if (g_vram_rt) {   /* matching-format intermediate for RT->RT VRAM-to-VRAM copies */
		D3DSURFACE_DESC sd;
		g_vram_rt->GetLevelDesc(0, &sd);
		g_dev->CreateTexture(1024, 512, 1, D3DUSAGE_RENDERTARGET, sd.Format,
		                     D3DPOOL_DEFAULT, &g_copy_rt, NULL);
		if (g_copy_rt) g_copy_rt->GetSurfaceLevel(0, &g_copy_surf);
	}
	{   /* RT replay vertex declarations: map the UNIFIED buffer's native nx,ny,nz to POSITION
	     * (transformed by the RT ortho), so rt_flush replays g_btex/g_bflat at native VRAM coords
	     * -- the D3D9 equivalent of the NV2A RT vertex shader (g_rt_vs_tex/flat). */
		static const D3DVERTEXELEMENT9 decl_tex[] = {
			{ 0, (WORD)offsetof(DXVT, nx),    D3DDECLTYPE_FLOAT3,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
			{ 0, (WORD)offsetof(DXVT, color), D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR,    0 },
			{ 0, (WORD)offsetof(DXVT, u),     D3DDECLTYPE_FLOAT2,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
			D3DDECL_END()
		};
		static const D3DVERTEXELEMENT9 decl_flat[] = {
			{ 0, (WORD)offsetof(DXV, nx),    D3DDECLTYPE_FLOAT3,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
			{ 0, (WORD)offsetof(DXV, color), D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR,    0 },
			D3DDECL_END()
		};
		if (g_rtdecl_tex)  { g_rtdecl_tex->Release();  g_rtdecl_tex = 0; }
		if (g_rtdecl_flat) { g_rtdecl_flat->Release(); g_rtdecl_flat = 0; }
		g_dev->CreateVertexDeclaration(decl_tex,  &g_rtdecl_tex);
		g_dev->CreateVertexDeclaration(decl_flat, &g_rtdecl_flat);
	}
}

/* VRAM-to-VRAM copy on the RT (rendered content). src region -> g_copy_rt -> dst region. */
extern "C" void xbox_dx8_rt_copy(int sx, int sy, int dx, int dy, int w, int h)
{
	RECT sr, dr;
	if (!g_vram_rt_surf || !g_copy_surf || w <= 0 || h <= 0) return;
	if (sx + w > 1024) w = 1024 - sx; if (sy + h > 512) h = 512 - sy;
	if (dx + w > 1024) w = 1024 - dx; if (dy + h > 512) h = 512 - dy;
	if (w <= 0 || h <= 0 || sx < 0 || sy < 0 || dx < 0 || dy < 0) return;
	sr.left = sx; sr.top = sy; sr.right = sx + w; sr.bottom = sy + h;
	dr.left = dx; dr.top = dy; dr.right = dx + w; dr.bottom = dy + h;
	if (FAILED(g_dev->StretchRect(g_vram_rt_surf, &sr, g_copy_surf, &sr, D3DTEXF_NONE))) return;
	g_dev->StretchRect(g_copy_surf, &sr, g_vram_rt_surf, &dr, D3DTEXF_NONE);
	rt_mark_dirty(dx, dy, dx + w, dy + h);
}

/* upload a VRAM sub-rect (already A1R5G5B5) and draw it onto the backbuffer at
 * screen rect [dx,dy,dw,dh]. Used by the glue's unified-feed path for 2D images. */
static int blit_pixels(IDirect3DTexture9 *tex, const void *src, int bytes, int sw, int sh,
                       int dx, int dy, int dw, int dh)
{
	D3DLOCKED_RECT lr;
	int y, i;
	DXVT q[6];
	float fx0, fy0, fx1, fy1;
	if (!g_dev || !g_scene || !tex) return 0;
	if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return 0;
	if (sw > 1024) sw = 1024;
	if (sh > 512)  sh = 512;
	flush_batch();   /* preserve ordering: pending geometry draws before this blit */
	if (FAILED(tex->LockRect(0, &lr, NULL, 0))) return 0;
	for (y = 0; y < sh; y++)
		memcpy((char *)lr.pBits + y * lr.Pitch, (const char *)src + y * sw * bytes, sw * bytes);
	tex->UnlockRect(0);
	fx0 = (float)dx; fy0 = (float)dy; fx1 = (float)(dx + dw); fy1 = (float)(dy + dh);
	/* D3D9 pixel centers are at integer positions. A 1:1 restore
	 * must sample inside the texels, never on their shared boundaries. */
	if (sw == dw && sh == dh) {
		fx0 -= 0.5f; fy0 -= 0.5f; fx1 -= 0.5f; fy1 -= 0.5f;
	}
	/* normalized UVs (plain non-tiled texture on D3D9) */
	q[0].x = fx0; q[0].y = fy0; q[0].u = 0;                  q[0].v = 0;
	q[1].x = fx1; q[1].y = fy0; q[1].u = (float)sw / 1024.f; q[1].v = 0;
	q[2].x = fx1; q[2].y = fy1; q[2].u = (float)sw / 1024.f; q[2].v = (float)sh / (bytes == 4 ? (float)DX8_STRIP_ROWS : 512.f);
	q[3] = q[0];  q[4] = q[2];
	q[5].x = fx0; q[5].y = fy1; q[5].u = 0;                  q[5].v = (float)sh / (bytes == 4 ? (float)DX8_STRIP_ROWS : 512.f);
	for (i = 0; i < 6; i++) { q[i].z = 0.0f; q[i].rhw = 1.0f; q[i].color = 0xffffffff; }
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetTexture(0, tex);
	g_dev->SetFVF(FVF_TEX);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
	g_bmode = -1; g_bslot = -1; g_bblend = 0;
	invalidate_state_cache();
	return 1;
}

extern "C" void xbox_dx8_blit_vram_rect(const unsigned short *src, int sw, int sh,
                                        int dx, int dy, int dw, int dh)
{
	blit_pixels(g_vram_tex, src, 2, sw, sh, dx, dy, dw, dh);
}

extern "C" void xbox_dx8_blit_vram_bg(const unsigned short *src, int w, int h)
{
	if (w <= 0 || h <= 0) return;
	xbox_dx8_blit_vram_rect(src, w, h, g_img_x, g_img_y, g_img_w, g_img_h);
}

/* Optional 32 KiB strip, created only on the first matching restore. */
extern "C" int xbox_dx8_restore_strip(const void *pixels, int w, int h, int x, int y)
{
	if (!g_dev || !g_scene || !pixels || w <= 0 || w > 1024 || h <= 0 || h > DX8_STRIP_ROWS)
		return 0;
	if (!g_strip_tex && FAILED(g_dev->CreateTexture(1024, DX8_STRIP_ROWS, 1, 0,
	                          D3DFMT_X8R8G8B8, D3DPOOL_MANAGED, &g_strip_tex, NULL))) return 0;
	return blit_pixels(g_strip_tex, pixels, 4, w, h, x, y, w, h);
}

/* DIAG: dump every populated 16bpp texture-pool slot (A1R5G5B5) to tex_NN.bmp so we
 * can inspect the decoded font texpages behind the disc-screen text doubling. */
extern "C" void xbox_dx8_dump_tex_pool(void)
{
	int s, row, col, pad, imgsz, filesz; D3DLOCKED_RECT lr; FILE *f; char name[64];
	unsigned char hdr[54], *line; const int W = 256, H = 256;
	for (s = 0; s < g_texpool_n; s++) {   /* full pool dump (256 slots ~= 50MB, brief freeze) */
		if (!g_texpool[s] || FAILED(g_texpool[s]->LockRect(0, &lr, NULL, D3DLOCK_READONLY))) continue;
		sprintf(name, "tex_%02d.bmp", s);
		f = fopen(name, "wb");
		if (f) {
			pad = (4 - (W * 3) % 4) % 4; imgsz = (W * 3 + pad) * H; filesz = 54 + imgsz;
			memset(hdr, 0, 54); hdr[0] = 'B'; hdr[1] = 'M';
			*(int *)(hdr + 2) = filesz; *(int *)(hdr + 10) = 54;
			*(int *)(hdr + 14) = 40; *(int *)(hdr + 18) = W; *(int *)(hdr + 22) = H;
			hdr[26] = 1; hdr[28] = 24; *(int *)(hdr + 34) = imgsz;
			fwrite(hdr, 1, 54, f);
			line = (unsigned char *)malloc(W * 3 + pad);
			for (row = H - 1; row >= 0; row--) {
				const unsigned short *sp = (const unsigned short *)((const char *)lr.pBits + row * lr.Pitch);
				memset(line, 0, W * 3 + pad);
				for (col = 0; col < W; col++) {
					unsigned short t = sp[col];
					line[col*3+0] = (unsigned char)(((t >> 10) & 0x1f) << 3);
					line[col*3+1] = (unsigned char)(((t >>  5) & 0x1f) << 3);
					line[col*3+2] = (unsigned char)(( t        & 0x1f) << 3);
				}
				fwrite(line, 1, W * 3 + pad, f);
			}
			free(line); fclose(f);
		}
		g_texpool[s]->UnlockRect(0);
	}
	printf("[feed] dumped %d texture slots\n", g_texpool_n); fflush(stdout);
}

extern "C" int xbox_dx8_tex_slots(void) { return g_texpool_n; }
extern "C" int xbox_dx8_ram_mb(void)    { return g_ram_mb; }
/* DIAG getters with no PC analogue (Xbox kernel/UMA introspection) */
extern "C" int xbox_dx8_phys_lo_mb(void) { return -1; }
extern "C" int xbox_dx8_phys_hi_mb(void) { return -1; }
extern "C" int xbox_dx8_pfn_patched(void) { return 0; }
extern "C" int xbox_dx8_kfn_b0(void)      { return 0; }
extern "C" int xbox_dx8_kfn_thunk(void)   { return 0; }
extern "C" int xbox_dx8_pfn_reg(void)     { return -1; }
extern "C" int xbox_dx8_upper_ok(void)    { return 0; }
extern "C" int xbox_dx8_take_flush_count(void) { int n = g_flush_count; g_flush_count = 0; return n; }

extern "C" void xbox_dx8_tex_update(int slot, const unsigned short *texels)
{
	D3DLOCKED_RECT lr;
	int y;
	if (slot < 0 || slot >= g_texpool_n) return;
	if (g_bmode == 1 && g_bslot == slot) flush_batch();   /* slot may be in-flight */
	if (SUCCEEDED(g_texpool[slot]->LockRect(0, &lr, NULL, 0))) {
		for (y = 0; y < 256; y++)
			memcpy((char *)lr.pBits + y * lr.Pitch, texels + y * 256, 256 * 2);
		g_texpool[slot]->UnlockRect(0);
	}
}

extern "C" void xbox_dx8_draw_tris_tex(const dx8_tvert *v, int ntris, int slot, int blend)
{
	int batch = dx8_texture_batch(blend);
	int i, nv = ntris * 3, start;
	float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
	if (!g_dev || !g_scene || ntris <= 0 || slot < 0 || slot >= g_texpool_n) return;
	if (nv > BATCH_VTX) nv = BATCH_VTX;
	if (g_bmode != 1 || g_bslot != slot || g_bblend != batch) flush_batch();
	if (g_bn + nv > BATCH_VTX) return;   /* whole-frame buffer full (never in practice) */
	g_bmode = 1; g_bslot = slot; g_bblend = batch;
	start = g_bn;
	for (i = 0; i < nv; i++) {
		DXVT *o = &g_btex[g_bn++];
		o->x = v[i].x; o->y = v[i].y; o->z = 0.0f;
		o->rhw = (v[i].w != 1.0f && v[i].w > 0.0f) ? (1.0f / v[i].w) : 1.0f;   /* PGXP depth -> perspective */
		o->color = v[i].color;
		/* The shared glue feeds the 16bpp path TEXEL UVs (0..255), correct for the
		 * Xbox LIN_A1R5G5B5 format. Plain D3D9 textures sample NORMALIZED (0..1), so
		 * divide by the 256-texel page size here -- else CLAMP collapses every sprite
		 * to one edge texel (the "small square" instead of the SCE/glyph texture). */
		o->u = v[i].u * (1.0f / 256.0f);
		o->v = v[i].v * (1.0f / 256.0f);
		o->nx = v[i].nx; o->ny = v[i].ny; o->nz = 0.0f;   /* native VRAM pos for the RT replay */
		if (v[i].nx < minx) minx = v[i].nx; if (v[i].nx > maxx) maxx = v[i].nx;
		if (v[i].ny < miny) miny = v[i].ny; if (v[i].ny > maxy) maxy = v[i].ny;
	}
	rt_push_cmd(slot, blend, start, nv);   /* g_btex[start..] IS the RT geometry */
	rt_mark_dirty((int)minx, (int)miny, (int)maxx + 1, (int)maxy + 1);
}

/* M4: framebuffer-FEEDBACK draw -- sample the VRAM-RT (rendered content) instead of the
 * CPU texture cache. v->u,v are RT-normalized (0..1 over the 1024x512 RT), set by the
 * glue from the texpage base. Drawn to the backbuffer (screen coords) like normal tex. */
extern "C" void xbox_dx8_draw_tris_fb(const dx8_tvert *v, int ntris, int blend)
{
	int i, nv = ntris * 3, start;
	float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
	if (!g_dev || !g_scene || ntris <= 0 || !g_vram_rt) return;
	g_frame_feedback = 1;   /* this frame reads VRAM back -> the RT geometry replay IS needed */
	if (nv > BATCH_VTX) nv = BATCH_VTX;
	if (g_bmode != 2 || g_bblend != blend) flush_batch();
	if (g_bn + nv > BATCH_VTX) return;   /* whole-frame buffer full (never in practice) */
	g_bmode = 2; g_bblend = blend;
	start = g_bn;
	for (i = 0; i < nv; i++) {
		DXVT *o = &g_btex[g_bn++];
		o->x = v[i].x; o->y = v[i].y; o->z = 0.0f;
		o->rhw = (v[i].w != 1.0f && v[i].w > 0.0f) ? (1.0f / v[i].w) : 1.0f;
		o->color = v[i].color;
		o->u = v[i].u; o->v = v[i].v;   /* already RT-normalized -- do NOT divide by 256 */
		o->nx = v[i].nx; o->ny = v[i].ny; o->nz = 0.0f;   /* native VRAM pos for the RT replay */
		if (v[i].nx < minx) minx = v[i].nx; if (v[i].nx > maxx) maxx = v[i].nx;
		if (v[i].ny < miny) miny = v[i].ny; if (v[i].ny > maxy) maxy = v[i].ny;
	}
	/* On real HW a feedback draw WRITES the framebuffer (VRAM); mirror it into the RT
	 * at the dest native coords (RT->RT via the rt_flush snapshot) so a later feedback
	 * read of this region sees the composited result -- fixes loader feedback chains. */
	if (g_rtcmdn < RT_CMD) {   /* g_btex[start..] IS the RT geometry (dest=native pos, UV=RT source) */
		remember_area(g_rtcmdn);
		g_rtcmd[g_rtcmdn].type = 4; g_rtcmd[g_rtcmdn].start = start;
		g_rtcmd[g_rtcmdn].count = nv; g_rtcmd[g_rtcmdn].blend = blend; g_rtcmdn++;
		rt_mark_dirty((int)minx, (int)miny, (int)maxx + 1, (int)maxy + 1);
	}
}

/* ---- paletted (P8) path: DISABLED on PC ------------------------------------
 * Modern PC GPUs don't expose D3DFMT_P8. Reporting 0 index/palette slots makes
 * the glue (get_texture) route all 4/8-bit texpages through 16bpp expansion. */
extern "C" int  xbox_dx8_idx_slots(void) { return 0; }
extern "C" int  xbox_dx8_pal_slots(void) { return 0; }
extern "C" void xbox_dx8_idx_update(int slot, const unsigned char *idx) { (void)slot; (void)idx; }
extern "C" void xbox_dx8_pal_update(int palslot, const unsigned int *pal, int ncol) { (void)palslot; (void)pal; (void)ncol; }
extern "C" void xbox_dx8_draw_tris_pal(const dx8_tvert *v, int ntris, int idxslot, int palslot, int blend)
{ (void)v; (void)ntris; (void)idxslot; (void)palslot; (void)blend; }   /* never called (0 slots) */

extern "C" void xbox_dx8_clear_rect(int x, int y, int w, int h, unsigned long argb)
{
	D3DRECT r;
	if (!g_dev || w <= 0 || h <= 0) return;
	flush_batch();   /* preserve ordering: pending geometry draws before the clear */
	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > g_fb_w) w = g_fb_w - x;
	if (y + h > g_fb_h) h = g_fb_h - y;
	if (w <= 0 || h <= 0) return;
	r.x1 = x; r.y1 = y; r.x2 = x + w; r.y2 = y + h;
	g_dev->Clear(1, &r, D3DCLEAR_TARGET, argb, 1.0f, 0);
}

/* ============================ DIAGNOSTIC OVERLAY ============================
 * Ported from the Xbox backend so the PC build shows the same per-frame counters
 * (FPS, draw calls, cache hit/miss, renderer %%). Self-contained: one batched
 * DrawPrimitiveUP. The Xbox-only limiter/reset diagnostics read 0 here. */
static int g_diag_prims, g_diag_tex, g_diag_hit, g_diag_miss, g_diag_upl, g_diag_gpu, g_diag_pms;
extern "C" void xbox_dx8_set_diag(int prims, int tex, int hit, int miss, int upl, int gpu_pct, int palmiss)
{ g_diag_prims = prims; g_diag_tex = tex; g_diag_hit = hit; g_diag_miss = miss; g_diag_upl = upl; g_diag_gpu = gpu_pct; g_diag_pms = palmiss; }

static int g_overlay_on = 1;
extern "C" void xbox_dx8_overlay(int on) { g_overlay_on = on; }

static unsigned int g_fps_frames, g_fps_t0, g_fps_value;

/* 3x5 dot font. bit0=left column, bit1=mid, bit2=right; 5 rows top->bottom. */
static const char DFONT_CHARS[] = "0123456789FPSRMTEXHIDWULNCAO:/%";
static const unsigned char DFONT[][5] = {
	{7,5,5,5,7},{2,3,2,2,7},{7,4,7,1,7},{7,4,7,4,7},{5,5,7,4,4}, /* 0-4 */
	{7,1,7,4,7},{7,1,7,5,7},{7,4,4,4,4},{7,5,7,5,7},{7,5,7,4,7}, /* 5-9 */
	{7,1,7,1,1}, /* F */ {7,5,7,1,1}, /* P */ {7,1,7,4,7}, /* S */
	{7,5,7,3,5}, /* R */ {5,7,5,5,5}, /* M */ {7,2,2,2,2}, /* T */
	{7,1,7,1,7}, /* E */ {5,5,2,5,5}, /* X */ {5,5,7,5,5}, /* H */
	{7,2,2,2,7}, /* I */ {3,5,5,5,3}, /* D */ {5,5,5,7,5}, /* W */
	{5,5,5,5,7}, /* U */ {1,1,1,1,7}, /* L */ {5,7,7,7,5}, /* N */
	{7,1,1,1,7}, /* C */ {7,5,7,5,5}, /* A */ {7,5,5,5,7}, /* O */
	{0,2,0,2,0}, /* : */ {4,4,2,1,1}, /* / */ {5,4,2,1,5}  /* % */
};

static DXV  g_ov[8192];
static int  g_ov_n;
static void ov_rect(float x, float y, float w, float h, DWORD c)
{
	DXV *q;
	if (g_ov_n + 6 > 8192) return;
	q = &g_ov[g_ov_n];
	q[0].x = x;     q[0].y = y;     q[0].z = 0; q[0].color = c;
	q[1].x = x + w; q[1].y = y;     q[1].z = 0; q[1].color = c;
	q[2].x = x + w; q[2].y = y + h; q[2].z = 0; q[2].color = c;
	q[3] = q[0]; q[4] = q[2];
	q[5].x = x;     q[5].y = y + h; q[5].z = 0; q[5].color = c;
	g_ov_n += 6;
}
static void ov_text(int x, int y, const char *s, DWORD c)
{
	int i, j, row, col;
	for (i = 0; s[i]; i++) {
		int gi = (int)(sizeof(DFONT_CHARS) - 1);
		for (j = 0; DFONT_CHARS[j]; j++) if (DFONT_CHARS[j] == s[i]) { gi = j; break; }
		if (s[i] == ' ' || gi >= (int)(sizeof(DFONT_CHARS) - 1)) continue;
		for (row = 0; row < 5; row++)
			for (col = 0; col < 3; col++)
				if (DFONT[gi][row] & (1 << col))
					ov_rect((float)(x + i*8 + col*2), (float)(y + row*2), 2.0f, 2.0f, c);
	}
}
static void ov_u2s(unsigned v, char *out)
{
	char tmp[12]; int n = 0, i;
	if (v == 0) { out[0] = '0'; out[1] = 0; return; }
	while (v && n < 11) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
	for (i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
	out[n] = 0;
}
static void ov_row(int x, int y, const char *label, unsigned val, DWORD c)
{
	char num[12];
	ov_text(x, y, label, 0xffb0b0b0);
	ov_u2s(val, num);
	ov_text(x + 4*8, y, num, c);
}
static void ov_flush(void)
{
	if (g_ov_n <= 0) return;
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_DISABLE);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetFVF(FVF_GEOM);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_ov_n / 3, g_ov, sizeof(DXV));
	g_ov_n = 0;
	g_bmode = -1; g_bslot = -1; g_bblend = 0;
	invalidate_state_cache();
}

static void draw_corner(void)
{
	MEMORYSTATUS ms;
	const int x = 552;
	unsigned usedmb;
	GlobalMemoryStatus(&ms);
	usedmb = (unsigned)((ms.dwTotalPhys - ms.dwAvailPhys) >> 20);
	g_ov_n = 0;
	ov_rect((float)(x - 6), 3.0f, 92.0f, 51.0f, 0xff101018);
	ov_row(x, 6,  "FPS", g_fps_value, g_fps_value >= 55 ? 0xff00ff00 : 0xffffc000);
	ov_row(x, 18, "RAM", usedmb,      0xff00ffff);
	ov_row(x, 30, "RES", (unsigned)g_fb_w, 0xffffd040);
	ov_row(x, 42, "VM",  (unsigned)g_req_vmode, 0xffff80ff);
	ov_flush();
}
static void draw_overlay(int flush_count)
{
	const int x = 8, y = 8, dy = 12;
	g_ov_n = 0;
	ov_rect(3.0f, 3.0f, 110.0f, (float)(10*dy + 6), 0xff101018);
	ov_row(x, y + 0*dy, "FPS", g_fps_value,            g_fps_value >= 55 ? 0xff00ff00 : 0xffffc000);
	ov_row(x, y + 1*dy, "GPU", (unsigned)g_diag_gpu,   g_diag_gpu >= 50 ? 0xffff5050 : 0xff00ffff);
	ov_row(x, y + 2*dy, "PRM", (unsigned)g_diag_prims, 0xffffffff);
	ov_row(x, y + 3*dy, "TEX", (unsigned)g_diag_tex,   0xffffffff);
	ov_row(x, y + 4*dy, "HIT", (unsigned)g_diag_hit,   0xff80ff80);
	ov_row(x, y + 5*dy, "MIS", (unsigned)g_diag_miss,  0xffff5050);
	ov_row(x, y + 6*dy, "PMS", (unsigned)g_diag_pms,   0xffff50c0);
	ov_row(x, y + 7*dy, "DRW", (unsigned)flush_count,  0xffffff00);
	ov_row(x, y + 8*dy, "UPL", (unsigned)g_diag_upl,   0xffff8000);
	ov_row(x, y + 9*dy, "SLT", (unsigned)g_texpool_n,  0xffa0a0a0);
	ov_flush();
}

/* ortho mapping native VRAM space [0,1024]x[0,512] -> clip, for the VRAM-RT pass */
static void set_rt_ortho(void)
{
	D3DMATRIX id   = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
	D3DMATRIX proj = { 2.0f/1024.0f, 0, 0, 0,
	                   0, -2.0f/512.0f, 0, 0,
	                   0, 0, 1, 0,
	                   -1.0f, 1.0f, 0.0f, 1.0f };
	g_dev->SetTransform(D3DTS_WORLD, &id);
	g_dev->SetTransform(D3DTS_VIEW, &id);
	g_dev->SetTransform(D3DTS_PROJECTION, &proj);
}

/* replay the frame's accumulated native-coord geometry into the VRAM-RT */
static void rt_flush(int replay_geom)
{
	IDirect3DSurface9 *bb = NULL;
	int i;
	if (!g_vram_rt_surf || g_rtcmdn == 0) { g_rtcmdn = 0; g_rt_upn = 0; return; }  /* nothing to mirror */
	/* RTF gate: a frame with no VRAM read-back doesn't need the geometry replay (the expensive
	 * 2nd full render). Still apply persistent fills/uploads (a later frame may read them); if
	 * there are none either, skip the whole pass + RT switch. Mirrors the Xbox backend. */
	if (!replay_geom) {
		int has_persist = 0;
		for (i = 0; i < g_rtcmdn; i++) if (g_rtcmd[i].type == 1 || g_rtcmd[i].type == 2) { has_persist = 1; break; }
		if (!has_persist) { g_rtcmdn = 0; g_rt_upn = 0; return; }
	}
	if (FAILED(g_dev->GetRenderTarget(0, &bb))) { g_rtcmdn = 0; g_rt_upn = 0; return; }
	/* feedback write-back samples a SNAPSHOT of the RT (can't sample + render the same
	 * surface). Take it now, while the RT isn't the active target. */
	if (g_copy_surf) {
		FeedbackBounds fb;
		for (i = 0; i < g_rtcmdn && !fb.full; ++i) if (g_rtcmd[i].type == 4) {
			const DXVT *src = g_btex + g_rtcmd[i].start;
			for (int j = 0; j < g_rtcmd[i].count; ++j)
				fb.include(src[j].u * 1024.0f, src[j].v * 512.0f);
		}
		/* Only type 4 samples the snapshot. Keep its UVs unchanged, even
		 * for disjoint sources. A failed region copy retries the full RT. */
		if (fb.any) {
			bool copied = false;
			if (fb.partial()) {
				RECT r = { fb.left, fb.top, fb.right, fb.bottom };
				copied = SUCCEEDED(g_dev->StretchRect(g_vram_rt_surf, &r, g_copy_surf, &r, D3DTEXF_NONE));
			}
			if (!copied) g_dev->StretchRect(g_vram_rt_surf, NULL, g_copy_surf, NULL, D3DTEXF_NONE);
		}
	}
	g_dev->SetRenderTarget(0, g_vram_rt_surf);
	/* M3: NO per-frame clear -- the RT persists like real VRAM; the game's own
	 * fill-rects (type 1 below) clear regions in command order. */
	set_rt_ortho();
	/* per-command vertex format: RT_FVF for the upload quads (type 2); g_rtdecl_* for the
	 * UNIFIED geometry/feedback replay -- nx,ny,nz -> POSITION transformed by the RT ortho. */
	AreaState clip;
	for (i = 0; i < g_rtcmdn; i++) {
		if (!clip.replay(i)) continue;
		if (g_rtcmd[i].type == 1) {   /* fill: clear the VRAM rect (RT pixels == VRAM pixels) */
			D3DRECT r;
			int x0 = g_rtcmd[i].fx, y0 = g_rtcmd[i].fy;
			int x1 = x0 + g_rtcmd[i].fw, y1 = y0 + g_rtcmd[i].fh;
			if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
			if (x1 > 1024) x1 = 1024; if (y1 > 512) y1 = 512;
			if (x1 <= x0 || y1 <= y0) continue;
			r.x1 = x0; r.y1 = y0; r.x2 = x1; r.y2 = y1;
			g_dev->Clear(1, &r, D3DCLEAR_TARGET, g_rtcmd[i].fc, 1.0f, 0);
		} else if (g_rtcmd[i].type == 2) {   /* upload: stage into g_vram_tex, blit into the RT (opaque copy) */
			int ux = g_rtcmd[i].fx, uy = g_rtcmd[i].fy, uw = g_rtcmd[i].fw, uh = g_rtcmd[i].fh, row;
			D3DLOCKED_RECT lr; RECT dst; RTV q[6]; int j;
			float x0 = (float)ux, y0 = (float)uy, x1 = (float)(ux + uw), y1 = (float)(uy + uh);
			float u0 = ux / 1024.0f, v0 = uy / 512.0f, u1 = (ux + uw) / 1024.0f, v1 = (uy + uh) / 512.0f;
			dst.left = ux; dst.top = uy; dst.right = ux + uw; dst.bottom = uy + uh;
			if (!g_vram_tex || FAILED(g_vram_tex->LockRect(0, &lr, &dst, 0))) continue;
			for (row = 0; row < uh; row++)
				memcpy((char *)lr.pBits + row * lr.Pitch, g_rt_upbuf + g_rtcmd[i].bufoff + row * uw, uw * 2);
			g_vram_tex->UnlockRect(0);
			q[0].x = x0; q[0].y = y0; q[0].u = u0; q[0].v = v0;
			q[1].x = x1; q[1].y = y0; q[1].u = u1; q[1].v = v0;
			q[2].x = x1; q[2].y = y1; q[2].u = u1; q[2].v = v1;
			q[3] = q[0]; q[4] = q[2];
			q[5].x = x0; q[5].y = y1; q[5].u = u0; q[5].v = v1;
			for (j = 0; j < 6; j++) { q[j].z = 0.0f; q[j].color = 0xffffffff; }
			apply_blend(0);
			g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
			g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
			g_dev->SetTexture(0, g_vram_tex);
			g_dev->SetFVF(RT_FVF);
			g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(RTV));
		} else if (g_rtcmd[i].type == 4) {   /* feedback write-back: sample the RT snapshot -> write the RT dest */
			if (!g_copy_rt) continue;
			apply_blend(g_rtcmd[i].blend);
			g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
			g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
			g_dev->SetTexture(0, g_copy_rt);
			g_dev->SetVertexDeclaration(g_rtdecl_tex);   /* unified: g_btex native pos -> POSITION */
			if (g_rtcmd[i].blend <= 1 && feedback_key) g_dev->SetPixelShader(feedback_key);
			g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_rtcmd[i].count / 3, g_btex + g_rtcmd[i].start, sizeof(DXVT));
			if (g_rtcmd[i].blend <= 1 && feedback_key) g_dev->SetPixelShader(NULL);
		} else {                      /* geometry */
			int tex = g_rtcmd[i].tex;
			if (!replay_geom) continue;   /* RTF gate: skip the geometry replay on non-feedback frames */
			apply_blend(g_rtcmd[i].blend);
			/* Flat vertex alpha carries a display mask, never texel coverage.
			 * Replay flat geometry unconditionally, just like the Xbox backend. */
			g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, tex < 0 ? FALSE : TRUE);
			if (tex < 0) {   /* flat: g_bflat native pos -> POSITION */
				g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_DISABLE); g_dev->SetTexture(0, NULL);
				g_dev->SetVertexDeclaration(g_rtdecl_flat);
				g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_rtcmd[i].count / 3, g_bflat + g_rtcmd[i].start, sizeof(DXV));
			} else {         /* textured: g_btex native pos -> POSITION */
				g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE2X); g_dev->SetTexture(0, g_texpool[tex]);
				g_dev->SetVertexDeclaration(g_rtdecl_tex);
				g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_rtcmd[i].count / 3, g_btex + g_rtcmd[i].start, sizeof(DXVT));
			}
		}
	}
	clip.reset();
	g_dev->SetRenderTarget(0, bb);   /* restore backbuffer (resets viewport to full bb) */
	bb->Release();
	set_ortho();                     /* restore backbuffer projection */
	g_dev->SetFVF(FVF_TEX);          /* leave FVF mode active (RT pass set a vertex declaration) */
	invalidate_state_cache();        /* RT pass poked stage/blend/texture state */
	g_rtcmdn = 0; g_rt_upn = 0;
}

/* draw a texture across the whole backbuffer (debug: view the VRAM-RT) */
static void draw_fullscreen_tex(IDirect3DTexture9 *t)
{
	DXVT q[6]; int i;
	float W = (float)g_fb_w, H = (float)g_fb_h;
	q[0].x = 0; q[0].y = 0; q[0].u = 0; q[0].v = 0;
	q[1].x = W; q[1].y = 0; q[1].u = 1; q[1].v = 0;
	q[2].x = W; q[2].y = H; q[2].u = 1; q[2].v = 1;
	q[3] = q[0]; q[4] = q[2];
	q[5].x = 0; q[5].y = H; q[5].u = 0; q[5].v = 1;
	for (i = 0; i < 6; i++) { q[i].z = 0; q[i].rhw = 1; q[i].color = 0xffffffff; }
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetTexture(0, t);
	g_dev->SetFVF(FVF_TEX);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
	invalidate_state_cache();
}

/* Mirror a VRAM->VRAM copy that targets a DISPLAY BUFFER into the matching display band.
 * The game parks a background off-screen in VRAM and copies it into the back/front buffer
 * each frame (Test Drive menu: src 640,256 -> dst 0,0 and 0,256). gpulib does that copy in
 * gpu.vram, but our geometry-only g_dbuf never sees it, so the band shows black. Here we stage
 * the source region (from gpu.vram, via g_vram_tex) and draw it into g_dbuf[band] at the dst
 * screen rect -- BENEATH the overlay geometry (which is batched and flushed afterwards). */
extern "C" void xbox_dx8_vram_blit_band(const unsigned short *vram, int sx, int sy, int srcw, int srch,
                                        int band, int dx, int dy, int dw, int dh)
{
	D3DLOCKED_RECT lr; RECT st; DXVT q[6]; int row, j;
	if (!g_dev || !g_scene || !g_vram_tex || !vram || band < 0 || band > 1 || !g_dbuf_surf[band]) return;
	if (srcw <= 0 || srch <= 0 || sx < 0 || sy < 0 || sx + srcw > 1024 || sy + srch > 512) return;
	st.left = sx; st.top = sy; st.right = sx + srcw; st.bottom = sy + srch;
	if (FAILED(g_vram_tex->LockRect(0, &lr, &st, 0))) return;
	for (row = 0; row < srch; row++) {
		const unsigned short *s = vram + (size_t)(sy + row) * 1024 + sx;
		unsigned short *d = (unsigned short *)((char *)lr.pBits + row * lr.Pitch);
		int col;
		for (col = 0; col < srcw; col++) {   /* PS1 BGR555 -> X1R5G5B5 (swap R<->B), opaque */
			unsigned short t = s[col];
			d[col] = (unsigned short)(0x8000 | ((t & 0x1f) << 10) | (t & 0x3e0) | ((t >> 10) & 0x1f));
		}
	}
	g_vram_tex->UnlockRect(0);
	flush_batch();                                   /* land pending band geometry before switching RT */
	g_dev->SetRenderTarget(0, g_dbuf_surf[band]);
	set_ortho();
	{
		/* Align the locked subrectangle with D3D9 pixel centers. */
		float x0 = dx - 0.5f, y0 = dy - 0.5f, x1 = dx + dw - 0.5f, y1 = dy + dh - 0.5f;
		float u0 = sx / 1024.0f, v0 = sy / 512.0f, u1 = (sx + srcw) / 1024.0f, v1 = (sy + srch) / 512.0f;
		q[0].x = x0; q[0].y = y0; q[0].u = u0; q[0].v = v0;
		q[1].x = x1; q[1].y = y0; q[1].u = u1; q[1].v = v0;
		q[2].x = x1; q[2].y = y1; q[2].u = u1; q[2].v = v1;
		q[3] = q[0]; q[4] = q[2];
		q[5].x = x0; q[5].y = y1; q[5].u = u0; q[5].v = v1;
		for (j = 0; j < 6; j++) { q[j].z = 0; q[j].rhw = 1; q[j].color = 0xffffffff; }
		g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
		g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
		g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		g_dev->SetTexture(0, g_vram_tex);
		g_dev->SetFVF(FVF_TEX);
		g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
		invalidate_state_cache();
	}
	if (g_dbuf_surf[g_draw_band]) { g_dev->SetRenderTarget(0, g_dbuf_surf[g_draw_band]); set_ortho(); }
}

/* Approach B (recovered from main 7a5e99c): snapshot the current backbuffer into a sysmem
 * buffer (ARGB) so the glue can sample it when the game SAVEs an on-screen region into an
 * off-screen VRAM scratch (Driver 2 menu highlight save/restore). Returns the persistent-
 * backbuffer pixels (last presented frame survives via D3DSWAPEFFECT_COPY), which for a
 * static menu is the correct row content. */
static unsigned int *g_bb_snap;
static int g_bb_snap_w, g_bb_snap_h;
/* Shared contract with the NV2A backend: returns the composited frame + its byte pitch; the glue
 * reads directly and then calls xbox_dx8_bb_snapshot_end(). PC packs into a sysmem buffer (pitch =
 * width*4) so _end is a no-op; NV2A holds a lock that _end releases. */
extern "C" const unsigned int *xbox_dx8_snapshot_band(int band, int *w, int *h, int *pitch)
{
	IDirect3DSurface9 *bb = 0, *sys = 0; D3DSURFACE_DESC d; D3DLOCKED_RECT lr;
	if (w) *w = 0; if (h) *h = 0; if (pitch) *pitch = 0;
	int copied = 0;
	if (!g_dev) return 0;
	band = dx8_snapshot_source(band, g_dbuf_surf[1] != NULL);
	if (band < 0 && xbox_single_scanout() && g_dbuf_surf[g_draw_band]) band = g_draw_band;
	if (band >= 0) {
		if (band > 1 || !g_dbuf_surf[band]) return 0;
		flush_batch();
		bb = g_dbuf_surf[band];
		bb->AddRef();
	} else if (FAILED(g_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return 0;
	bb->GetDesc(&d);
	if (d.Format != D3DFMT_X8R8G8B8 && d.Format != D3DFMT_A8R8G8B8) { bb->Release(); return 0; }
	if (FAILED(g_dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, NULL))) { bb->Release(); return 0; }
	int resume = g_scene;
	if (resume) { g_dev->EndScene(); g_scene = 0; }
	HRESULT hr = g_dev->GetRenderTargetData(bb, sys);
	if (resume && SUCCEEDED(g_dev->BeginScene())) g_scene = 1;
	if (SUCCEEDED(hr) && SUCCEEDED(sys->LockRect(&lr, NULL, D3DLOCK_READONLY))) {
		if (!g_bb_snap || g_bb_snap_w != (int)d.Width || g_bb_snap_h != (int)d.Height) {
			free(g_bb_snap); g_bb_snap = (unsigned int *)malloc(d.Width * d.Height * 4);
			g_bb_snap_w = (int)d.Width; g_bb_snap_h = (int)d.Height;
		}
		if (g_bb_snap) { int r; copied = 1; for (r = 0; r < (int)d.Height; r++) memcpy(g_bb_snap + r * d.Width, (const char *)lr.pBits + r * lr.Pitch, d.Width * 4); }
		sys->UnlockRect();
	}
	sys->Release(); bb->Release();
	if (!copied) return 0;
	if (w) *w = g_bb_snap_w; if (h) *h = g_bb_snap_h; if (pitch) *pitch = g_bb_snap_w * 4;
	return g_bb_snap;
}
extern "C" const unsigned int *xbox_dx8_bb_snapshot(int *w, int *h, int *pitch)
{
	return xbox_dx8_snapshot_band(-1, w, h, pitch);
}
/* Use a separate scratch surface because the two spans overlap. */
extern "C" int xbox_dx8_move_row(int band, int sx, int dx, int y, int w, int h)
{
	if (!g_dev || !g_scene || band < 0 || band > 1 || !g_dbuf_surf[band] ||
	    sx < 0 || dx < 0 || y < 0 || w <= 0 || h <= 0 || h > DX8_STRIP_ROWS ||
	    sx + w > g_fb_w || dx + w > g_fb_w || y + h > g_fb_h) return 0;
	if (!g_row_stage && FAILED(g_dev->CreateRenderTarget(g_fb_w, DX8_STRIP_ROWS, D3DFMT_A8R8G8B8,
	                            D3DMULTISAMPLE_NONE, 0, FALSE, &g_row_stage, NULL))) return 0;
	RECT a = { sx, y, sx+w, y+h }, b = { 0, 0, w, h }, c = { dx, y, dx+w, y+h };
	flush_batch();
	g_dev->EndScene(); g_scene = 0;
	HRESULT hr = g_dev->StretchRect(g_dbuf_surf[band], &a, g_row_stage, &b, D3DTEXF_NONE);
	if (SUCCEEDED(hr)) hr = g_dev->StretchRect(g_row_stage, &b, g_dbuf_surf[band], &c, D3DTEXF_NONE);
	if (SUCCEEDED(g_dev->BeginScene())) g_scene = 1;
	return SUCCEEDED(hr);
}

extern "C" int xbox_dx8_copy_band(int from, int to)
{
	if (!g_dev || !g_dbuf_surf[0] || !g_dbuf_surf[1] || from == to) return 0;
	flush_batch();
	int resume = g_scene;
	if (resume) { g_dev->EndScene(); g_scene = 0; }
	HRESULT hr = g_dev->StretchRect(g_dbuf_surf[from], NULL, g_dbuf_surf[to], NULL, D3DTEXF_NONE);
	if (resume && SUCCEEDED(g_dev->BeginScene())) g_scene = 1;
	return SUCCEEDED(hr);
}

extern "C" void xbox_dx8_bb_snapshot_end(void) { }   /* PC: sysmem snapshot already released */

extern "C" void xbox_dx8_present(int src_x, int src_y, int w, int h)
{
	int flush;
	if (!g_dev) return;
	flush_batch();
	flush = g_flush_count; g_flush_count = 0;

	(void)src_x; (void)src_y; (void)w; (void)h;
	/* replay this frame's geometry into the feedback VRAM-RT (native coords; RTF-gated). */
	rt_flush(g_frame_feedback);
	g_frame_feedback = 0;   /* reset for the next frame */

	/* switch from the draw-band RT to the real swap-chain backbuffer, then blit the
	 * DISPLAYED band (the front buffer, chosen by src_y) onto it. The in-progress back
	 * band is never shown -> double-buffered games stop strobing. */
	{
		IDirect3DSurface9 *bb = 0;
		if (SUCCEEDED(g_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
			g_dev->SetRenderTarget(0, bb); bb->Release();
		}
	}
	set_ortho();
	if (g_fmv_img && g_vram_tex && g_fmv_w > 0 && g_fmv_h > 0) {   /* 24-bit FMV: fullscreen, no bands */
		D3DLOCKED_RECT lr; int row, w = g_fmv_w, h = g_fmv_h;
		if (w > 1024) w = 1024; if (h > 512) h = 512;
		if (SUCCEEDED(g_vram_tex->LockRect(0, &lr, NULL, 0))) {
			for (row = 0; row < h; row++)
				memcpy((char *)lr.pBits + row * lr.Pitch, g_fmv_img + row * g_fmv_w, w * 2);
			g_vram_tex->UnlockRect(0);
		}
		{ DXVT q[6]; int i;
		  float x0 = (float)g_img_x, y0 = (float)g_img_y, x1 = (float)(g_img_x + g_img_w), y1 = (float)(g_img_y + g_img_h);
		  float u1 = (float)w / 1024.f, v1 = (float)h / 512.f;
		  q[0].x=x0; q[0].y=y0; q[0].u=0;  q[0].v=0;
		  q[1].x=x1; q[1].y=y0; q[1].u=u1; q[1].v=0;
		  q[2].x=x1; q[2].y=y1; q[2].u=u1; q[2].v=v1;
		  q[3]=q[0]; q[4]=q[2];
		  q[5].x=x0; q[5].y=y1; q[5].u=0;  q[5].v=v1;
		  for (i=0;i<6;i++){ q[i].z=0; q[i].rhw=1; q[i].color=0xffffffff; }
		  g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
		  g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
		  g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		  g_dev->SetTexture(0, g_vram_tex); g_dev->SetFVF(FVF_TEX);
		  g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
		  invalidate_state_cache(); }
		g_fmv_img = 0;   /* consumed */
	} else if (g_show_vram_rt && g_vram_rt) {            /* F8: view the feedback VRAM-RT */
		draw_fullscreen_tex(g_vram_rt);
	} else if (g_show_gpu_vram && g_vram_tex) {   /* F12: view raw gpu.vram (PS1 VRAM) */
		const unsigned short *src = xbox_glue_gpu_vram();
		D3DLOCKED_RECT lr;
		if (src && SUCCEEDED(g_vram_tex->LockRect(0, &lr, NULL, 0))) {
			int row, col;
			for (row = 0; row < 512; row++) {
				const unsigned short *s = src + row * 1024;
				unsigned short *d = (unsigned short *)((char *)lr.pBits + row * lr.Pitch);
				for (col = 0; col < 1024; col++) {
					unsigned short t = s[col];   /* PS1 BGR555 -> X1R5G5B5 */
					d[col] = (unsigned short)(0x8000 | ((t & 0x1f) << 10) | (t & 0x3e0) | ((t >> 10) & 0x1f));
				}
			}
			g_vram_tex->UnlockRect(0);
			draw_fullscreen_tex(g_vram_tex);
		}
	} else {
		/* Which band to present: a DOUBLE-buffered game (src_y ping-pongs) must show the last
		 * COMPLETED front band (held between swaps) or it strobes; but a SINGLE-buffered game
		 * (stable src_y: Driver 1's menus) draws into the band it displays, so show the DRAW band
		 * -- else we present the stale held front band (which an earlier double-buffered screen /
		 * FMV left pointing at the wrong, empty band) and the menu is black. */
		static int last_sy = -0x7fffffff, srun;
		if (src_y == last_sy && !xbox_scanout_pingpong()) { if (srun < 8) srun++; } else srun = 0;
		last_sy = src_y;
		int pb = xbox_dx8_show_draw_band(srun) ? g_draw_band : g_present_band;
		if (g_dbuf[pb]) draw_fullscreen_tex(g_dbuf[pb]);
	}

	/* FPS over ~500ms windows */
	g_fps_frames++;
	{ unsigned int tnow = GetTickCount();
	  if (g_fps_t0 == 0) g_fps_t0 = tnow;
	  else if (tnow - g_fps_t0 >= 500) {
	      g_fps_value = (g_fps_frames * 1000u) / (tnow - g_fps_t0);
	      g_fps_frames = 0; g_fps_t0 = tnow; } }

	if (g_overlay_on) draw_overlay(flush);
	draw_corner();
	clear_pillarbox_bars();

	if (g_scene) { g_dev->EndScene(); g_scene = 0; }
	if (g_bb_dump_pending) { g_bb_dump_pending = 0; do_dump_backbuffer(); }   /* capture the flushed frame */
	if (g_bb_roll > 0) { g_bb_roll--; do_dump_backbuffer(); }   /* F6 roll-capture: dump every frame */
	/* DIAG: PS1_AUTOCAP=N -> dump the backbuffer every N presents, unattended (no F-keys).
	 * Maps a whole boot sequence visually (loading-screen investigations). */
	{ static int autocap = -1, acfr;
	  if (autocap < 0) { const char *e = getenv("PS1_AUTOCAP"); autocap = e ? atoi(e) : 0; }
	  if (autocap > 0 && ++acfr >= autocap) { acfr = 0; do_dump_backbuffer(); } }
	/* Unattended runs: PS1_SHOTS="600,900,1200+8" saves the picture at those
	 * emulated frames (pc_frame_tick) as shot_<frame>_<k>.bmp. "+N" saves N
	 * presents in a row, which is how flicker shows up. */
	{ static const char *s; static int init, k;
	  if (!init) { init = 1; s = getenv("PS1_SHOTS"); }
	  if (s && *s && pc_frame_tick >= (unsigned int)atoi(s)) {
		const char *plus = s + strcspn(s, "+,");
		int burst = (*plus == '+') ? atoi(plus + 1) : 1;
		sprintf(g_dump_name, "shot_%06d_%02d.bmp", atoi(s), k);
		do_dump_backbuffer();
		if (k == 0 && getenv("PS1_VRAMSHOTS")) {   /* PS1 VRAM as the core sees it, same frame */
			char vn[64]; sprintf(vn, "vram_%06d.bmp", atoi(s));
			pc_dump_vram_named(vn);
		}
		if (++k >= burst) { k = 0; s = strchr(s, ','); if (s) s++; }
	  } }
	g_dev->Present(NULL, NULL, NULL, NULL);   /* COPY swap preserves the backbuffer */
	begin_frame();
}
