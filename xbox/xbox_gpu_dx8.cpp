//-----------------------------------------------------------------------------
// xbox_gpu_dx8.cpp - DX8 hardware-rendering backend (NV2A side).
//
// PHASE 1 (robust path): render PS1 geometry DIRECTLY to the back buffer (no
// separate render target -- the Xbox render-target path was hanging the NV2A).
// The glue (xbox_gpu_dx8_glue.c) transforms PS1 framebuffer coords -> 640x480
// screen coords before calling in here, so we just draw pre-transformed verts.
// Frame model: clear -> [game draws] -> present -> clear next.
//
// PERF: the PS1 GP0 stream issues thousands of tiny primitives/frame. Issuing
// one DrawPrimitiveUP per primitive crushed the FPS (~4). We now BATCH: verts
// accumulate into a big buffer and only flush a DrawPrimitiveUP when the draw
// mode (flat<->textured) or the bound texture changes (or at present). Long
// runs of same-texture / flat geometry collapse to a single GPU kick.
//-----------------------------------------------------------------------------

#include "xbox_profile.h"
#include "xbox_gui_settings.h"
#include "xbox_fan.h"
#include <xtl.h>
#include <xgraphics.h>   /* XGSetTextureHeader */

#include "xbox_dx8.h"
#include "xbox_pgxp.h"

/* kernel imports (linked from xboxkrnl, not declared in the RXDK headers) */
extern "C" PVOID WINAPI MmAllocateContiguousMemoryEx(ULONG Bytes, ULONG Lowest,
                        ULONG Highest, ULONG Alignment, ULONG Protect);
extern "C" PVOID WINAPI MmGetPhysicalAddress(PVOID Base);
extern "C" VOID  WINAPI MmFreeContiguousMemory(PVOID Base);

static int g_pfn_patched;                 /* DIAG: cap immediate located (DRY RUN: not written) */
static int g_pfn_reg = -1;                /* DIAG: which reg the mov targets (0=eax..7=edi) */
static int g_kfn_b0, g_kfn_thunk;         /* DIAG: resolved-code first byte / thunk-followed */

/* grimdoomer's Halo 2 HD trick: MmAllocateContiguousMemoryEx clamps physical
 * allocations to MAX_USABLE_PFN (64MB-128KB) via a hardcoded "mov reg, 0x3FDF"
 * immediate -- which is why upper-bank allocations return NULL even on a 128MB
 * console. We run ring-0, so rewrite that immediate to 0x7FCF (128MB-128KB).
 * Pattern-matched + bounded, so on an unrecognized kernel it simply no-ops. */
static void patch_kernel_128mb(void)
{
	unsigned char *p = (unsigned char *)MmAllocateContiguousMemoryEx;
	int i;
	if (p[0] == 0xFF && p[1] == 0x25) {          /* jmp dword ptr [IAT slot] */
		unsigned int slot = *(unsigned int *)(p + 2);   /* absolute slot address */
		p = *(unsigned char **)slot;             /* slot holds real kernel addr */
		g_kfn_thunk = 1;
	}
	g_kfn_b0 = p[0];                             /* DIAG: should be a prologue byte */
	/* grimdoomer's exact method: within the first 0x80 bytes of the function the
	 * 64MB PFN cap appears as the raw immediate 0x00003FDF. Rewrite it to
	 * 0x00007FCF (128MB). Kernel .text is write-protected even in ring 0, so clear
	 * CR0.WP around the write or it faults (which is what hung us before). */
	for (i = 0; i < 0x80; i++) {
		if (*(unsigned int *)(p + i) == 0x00003FDFu) {
			unsigned int *target = (unsigned int *)(p + i);
			__asm {
				mov eax, cr0
				and eax, 0FFFEFFFFh        /* clear WP (bit 16) */
				mov cr0, eax
			}
			*target = 0x00007FCFu;
			__asm {
				mov eax, cr0
				or  eax, 00010000h         /* restore WP */
				mov cr0, eax
			}
			g_pfn_patched = 1;
			break;
		}
	}
}

static IDirect3DDevice8 *g_dev;
static int g_scene;
/* Persistent off-screen render target the renderer composites into. The swap chain is a
 * triple-buffered FLIP chain whose back buffers rotate and DON'T preserve their contents,
 * so the cross-frame persistence the 2D/unified-feed path relies on lives here instead.
 * present() draws this onto the current back buffer as a 1:1 fullscreen quad (a render-to-
 * texture present, like blit_vram_bg) rather than CopyRects, whose source/dest can't be the
 * active render target. g_comp is surface level 0 of g_comp_tex. Phase 1: plain (untiled). */
static IDirect3DTexture8 *g_strip_tex;
static IDirect3DSurface8 *g_row_stage;
static unsigned row_attempts, row_completed;
static IDirect3DTexture8 *g_comp_tex;
static IDirect3DSurface8 *g_comp;

/* ---- display double-buffer (NV2A port of the PC two-RT band fix) ------------
 * The two PS1 VRAM display buffers a double-buffered game ping-pongs between
 * (band 0 = VRAM y<128, band 1 = y>=128). g_comp IS band 0; band 1 is a second
 * comp-sized RT, reserved early above 720p and allocated lazily otherwise.
 * Geometry renders into the band being DRAWN (glue signals it from the E5 draw
 * offset / the fill's own fy); present shows the last COMPLETED band, held
 * between swaps -- the in-progress back buffer is never shown, so
 * double-buffered games (Test Drive menu) stop strobing. */
static IDirect3DTexture8 *g_dbuf1_tex;
static IDirect3DSurface8 *g_dbuf1;
static int g_draw_band;      /* band the game is currently drawing into (the back) */
static int g_present_band;   /* last completed band (the front) -- what present shows */
static int g_band_switches;  /* (legacy) counts set_draw_band switches; kept for reference */
static int g_single_buf = 1; /* set per-present from display src_y stability: a SINGLE-buffered
                              * game (stable src_y) draws into the band it displays -> present the
                              * DRAW band; a DOUBLE-buffered game (ping-ponging src_y) -> the held
                              * front band. Replaces the old latched g_band_switches>=2 test, which
                              * never reset -> single-buffer menus after any double-buffered screen
                              * (Driver 1 after its FMV) presented the wrong, empty band = black. */
static IDirect3DSurface8 *band_surf(int b) { return (b && g_dbuf1) ? g_dbuf1 : g_comp; }
static IDirect3DTexture8 *band_tex(int b)  { return (b && g_dbuf1_tex) ? g_dbuf1_tex : g_comp_tex; }
static int front_band(void) { return g_single_buf ? g_draw_band : g_present_band; }
/* ===================== hybrid VRAM-RT (NV2A port of the PC path) ============
 * A PRIVATE 1024x512 X1R5G5B5 render target that mirrors PS1 VRAM (rendered
 * geometry + fills + uploads + copies) in native VRAM coords, so framebuffer-
 * FEEDBACK texture reads sample rendered content instead of stale gpu.vram.
 * NV2A specifics vs the PC D3D9 twin: LIN format (row-major render+sample),
 * LIN textures sample with TEXEL UVs (0..w, not normalized), CopyRects instead
 * of StretchRect. g_frt_copy is the snapshot/copy intermediate (a surface can't
 * be both CopyRects src and dst, nor the active render target). */
static IDirect3DTexture8 *g_frt;          /* the VRAM-RT (X1R5G5B5, 1MB) */
static IDirect3DSurface8 *g_frt_surf;
static IDirect3DTexture8 *g_frt_copy;     /* snapshot intermediate for RT->RT (1MB) */
static IDirect3DSurface8 *g_frt_copy_surf;

/* ordered RT command stream: type 0 = geometry, 1 = fill, 2 = upload, 4 = feedback
 * write-back. Geometry carries texkind (0 flat / 1 16bpp / 2 paletted) + slot +
 * palslot (NV2A paletted path is active, unlike the PC twin). */
#define RT_VTX   16384
#define RT_CMD   2048
#define RT_UPBUF (1024 * 1024)
/* RTF gate: the RT geometry replay (rt_flush's 2nd full render) is the FPS lever -- it's
 * only NEEDED on frames that read VRAM back (feedback/loaders). Set when the glue routes a
 * feedback/VRAM read through draw_tris_fb this frame; if clear at present, skip replaying
 * geometry into the RT (gameplay) -- recording is free (it's the screen buffer), so this is
 * safe (the old gate broke because it gated RECORDING, before feedback was detectable). */
static int g_frame_feedback;
static struct { int type, start, count, texkind, slot, palslot, blend, fx, fy, fw, fh, bufoff; DWORD fc; } g_rtcmd[RT_CMD];
static int g_rtcmdn;
static unsigned short g_rt_upbuf[RT_UPBUF];   /* one frame of upload pixels (X1R5G5B5) */
static int g_rt_upn;

/* Fills and uploads never use the vertex start field. Link only those
 * commands, in issue order, so a non-feedback frame need not touch any
 * queued geometry. The complete stream stays intact until presentation. */
static int first_persist = RT_CMD, last_persist = RT_CMD;
static void link_persist(int i)
{
    if (first_persist == RT_CMD) first_persist = i;
    else g_rtcmd[last_persist].start = i;
    g_rtcmd[i].start = RT_CMD;
    last_persist = i;
}
static void reset_replay(void)
{
    first_persist = last_persist = RT_CMD;
    g_rtcmdn = g_rt_upn = 0;
}
static int replay_first(int geometry) { return geometry ? 0 : first_persist; }
static int replay_next(int i, int geometry) { return geometry ? i + 1 : g_rtcmd[i].start; }


/* 32px dirty-region grid for framebuffer feedback. */
#include "xbox_rt_coverage.h"

/* RT-pass vertex shaders (unified renderer): the RT replays the per-FRAME screen
 * accumulators (g_btex/g_bflat) at NATIVE coords -- no separate g_rtv buffer. The fat
 * vertex carries the screen fields first (the screen FVF reads them; stride skips the
 * rest) + native nx,ny trailing; the RT declaration reads a dummy register for the
 * screen fields, then color/uv, then nx,ny as POSITION (v0) -> RT ortho (c0-c3). RXDK
 * has no D3DVSD_SKIP, hence the dummy register. Pixel side stays fixed-function. Two
 * shaders: textured (oT0 from v9) + flat (no texcoord). NULL handle -> draw skipped. */
static DWORD g_rt_vs_tex, g_rt_vs_flat;
/* fat DXVT {x,y,z,rhw(16), color(4), u,v(8), nx,ny(8)} = 36B */
static const DWORD g_rt_decl_tex[] = {
	D3DVSD_STREAM(0),
	D3DVSD_REG(1,                 D3DVSDT_FLOAT4),     /* dummy: screen x,y,z,rhw (ignored) */
	D3DVSD_REG(D3DVSDE_DIFFUSE,   D3DVSDT_D3DCOLOR),
	D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT2),
	D3DVSD_REG(D3DVSDE_POSITION,  D3DVSDT_FLOAT2),     /* native nx,ny -> v0 */
	D3DVSD_END()
};
/* fat DXV {x,y,z(12), color(4), nx,ny(8)} = 24B */
static const DWORD g_rt_decl_flat[] = {
	D3DVSD_STREAM(0),
	D3DVSD_REG(1,                D3DVSDT_FLOAT3),      /* dummy: screen x,y,z (ignored) */
	D3DVSD_REG(D3DVSDE_DIFFUSE,  D3DVSDT_D3DCOLOR),
	D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT2),      /* native nx,ny -> v0 */
	D3DVSD_END()
};
static DWORD asm_vs(const char *src, const DWORD *decl)
{
	LPXGBUFFER code = 0, err = 0; DWORD h = 0;
	if (SUCCEEDED(XGAssembleShader("rt_vs", src, strlen(src), 0, NULL, &code, &err, NULL, NULL, NULL, NULL)) && code)
		g_dev->CreateVertexShader(decl, (const DWORD *)XGBuffer_GetBufferPointer(code), &h, 0);
	if (code) XGBuffer_Release(code);
	if (err)  XGBuffer_Release(err);
	return h;
}
static void build_rt_vs(void)
{
	static const char tex_src[] =
		"vs.1.1\n"
		"dp4 oPos.x, v0, c0\n" "dp4 oPos.y, v0, c1\n"
		"dp4 oPos.z, v0, c2\n" "dp4 oPos.w, v0, c3\n"
		"mov oD0, v3\n" "mov oT0, v9\n";
	static const char flat_src[] =
		"vs.1.1\n"
		"dp4 oPos.x, v0, c0\n" "dp4 oPos.y, v0, c1\n"
		"dp4 oPos.z, v0, c2\n" "dp4 oPos.w, v0, c3\n"
		"mov oD0, v3\n";
	if (!g_dev || g_rt_vs_tex) return;
	g_rt_vs_tex  = asm_vs(tex_src,  g_rt_decl_tex);
	g_rt_vs_flat = asm_vs(flat_src, g_rt_decl_flat);
}

extern "C" int xbox_dx8_region_rendered(int x, int y, int w, int h)
{
	return rt_intersects(x, y, w, h);
}

/* push a geometry run into the RT command stream (merge contiguous same-state runs) */
#include "xbox_draw_area.h"
#include "xbox_feedback.h"
#include "xbox_pace.h"

static void rt_push_cmd(int texkind, int slot, int palslot, int blend, int start, int count)
{
	if (g_rtcmdn > 0) {
		int k = g_rtcmdn - 1;
		if (g_rtcmd[k].type == 0 && g_rtcmd[k].texkind == texkind && g_rtcmd[k].slot == slot &&
		    g_rtcmd[k].palslot == palslot && g_rtcmd[k].blend == blend &&
		    same_area(k) && g_rtcmd[k].start + g_rtcmd[k].count == start) { g_rtcmd[k].count += count; return; }
	}
	if (g_rtcmdn < RT_CMD) {
		remember_area(g_rtcmdn);
		g_rtcmd[g_rtcmdn].type = 0; g_rtcmd[g_rtcmdn].texkind = texkind;
		g_rtcmd[g_rtcmdn].slot = slot; g_rtcmd[g_rtcmdn].palslot = palslot;
		g_rtcmd[g_rtcmdn].blend = blend; g_rtcmd[g_rtcmdn].start = start;
		g_rtcmd[g_rtcmdn].count = count; g_rtcmdn++;
	}
}

/* GP0(02) fill: mirror into the RT command stream as a clear-rect (raw VRAM coords). */
extern "C" void xbox_dx8_rt_fill(int fx, int fy, int fw, int fh, unsigned long argb)
{
	if (g_rtcmdn >= RT_CMD || fw <= 0 || fh <= 0) return;
	link_persist(g_rtcmdn);
	g_rtcmd[g_rtcmdn].type = 1;
	g_rtcmd[g_rtcmdn].fx = fx; g_rtcmd[g_rtcmdn].fy = fy;
	g_rtcmd[g_rtcmdn].fw = fw; g_rtcmd[g_rtcmdn].fh = fh;
	g_rtcmd[g_rtcmdn].fc = (DWORD)argb; g_rtcmdn++;
	rt_mark_dirty(fx, fy, fx + fw, fy + fh);
}

/* VRAM upload / copy: capture the (already-written) gpu.vram region (PS1 BGR555,
 * stride 1024) converted to A1R5G5B5 into the staging ring; replayed as a blit. */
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
			unsigned short t = s[col];   /* PS1 BGR555 -> A1R5G5B5 (R<<10, B>>10) */
			d[col] = (unsigned short)(0x8000 | ((t & 0x1f) << 10) | (t & 0x3e0) | ((t >> 10) & 0x1f));
		}
	}
	g_rt_upn += w * h;
	link_persist(g_rtcmdn);
	g_rtcmd[g_rtcmdn].type = 2;
	g_rtcmd[g_rtcmdn].fx = x; g_rtcmd[g_rtcmdn].fy = y;
	g_rtcmd[g_rtcmdn].fw = w; g_rtcmd[g_rtcmdn].fh = h;
	g_rtcmd[g_rtcmdn].bufoff = off; g_rtcmdn++;
	rt_mark_dirty(x, y, x + w, y + h);
}


/* untransformed verts (XYZ) through an ortho matrix: lets the NV2A do PROPER
 * frustum clipping. Pre-transformed XYZRHW only gets guard-band clipping, which
 * DROPS whole primitives whose verts are far off-screen (big floor/wall polys
 * when the camera is close) -> missing chunks. */
struct DXV  { float x, y, z; DWORD color; float nx, ny; };   /* nx,ny = native VRAM pos for the RT replay (screen FVF skips them via stride) */
/* textured verts are PRE-TRANSFORMED (XYZRHW): rhw = 1/w carries PGXP depth so the
 * NV2A interpolates texcoords perspective-correct. rhw == 1 == affine (PS1-native),
 * so the PGXP-off path is unchanged. Oversized prims are pre-dropped by the glue's
 * prim_too_big check, so guard-band (vs frustum) clipping is sufficient here. */
struct DXVT { float x, y, z, rhw; DWORD color; float u, v; float nx, ny; };   /* nx,ny = native VRAM pos for the RT replay (screen FVF skips them via stride) */
#define FVF_GEOM (D3DFVF_XYZ | D3DFVF_DIFFUSE)
#define FVF_TEX  (D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1)

/* Output geometry (set once by main() via xbox_dx8_set_screen). The full backbuffer
 * is g_fb_w x g_fb_h; the PS1 picture is rendered into an image area of g_img_w x
 * g_img_h at (g_img_x, g_img_y). The aspect (g_aspect) decides the area:
 *   0 = 4:3      pillarboxed (height-bound 4:3, centered horizontally) -- default
 *   1 = Stretch  whole backbuffer (anamorphic fill)
 *   2 = 16:9     full width, height-bound to 16:9 (letterboxed on a 4:3 backbuffer;
 *                whole screen on a 16:9 HD backbuffer). Pairs with the GTE FOV scale.
 * Defaults = 640x480 SD 4:3 == whole screen. */
static int g_fb_w = 640, g_fb_h = 480;
static unsigned g_flip_count = 2;
extern "C" void xbox_dx8_set_flip_count(unsigned count) { g_flip_count = count; }
/* The flip chain always spans the physical output. Only the two persistent
 * game pages can omit the black side bars. Page coordinates start at zero
 * in that case. The offset is applied exactly once, on the final blit. */
static int g_page_w = 640;
static int display_page_width(int ram, int w, int h, int image_w)
{
	return ram > 0 && ram <= 80 && w == 1280 && h == 720 && image_w == 960 ? image_w : w;
}
static int page_dest_x(void) { return (g_fb_w - g_page_w) / 2; }
static int g_img_w = 640, g_img_h = 480, g_img_x = 0, g_img_y = 0;
static int g_aspect = 0;

/* Recompute the image area from the stored backbuffer size for the given aspect.
 * No device state changes -> safe to call at boot after the GUI choice is known
 * (unlike the resolution change, which needs a device recreate / soft reset). */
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
	g_img_x = (g_fb_w - g_img_w) / 2;   /* center -> side bars */
	g_img_y = (g_fb_h - g_img_h) / 2;   /* center -> top/bottom bars (16:9 on 4:3) */
	/* One-time wipe so the border bars start black (the renderer never clears the
	 * content; bars are then kept black per-frame by the present path). */
	if (g_dev) g_dev->Clear(0, 0, D3DCLEAR_TARGET, 0, 1.0f, 0);
}

extern "C" void xbox_dx8_set_screen(int fb_w, int fb_h)
{
	if (fb_w <= 0 || fb_h <= 0) return;
	g_page_w = g_fb_w = fb_w; g_fb_h = fb_h;
#ifdef XP_PROBE
    xp_fb_width = fb_w;
    xp_fb_height = fb_h;
#endif
	xbox_dx8_set_aspect(g_aspect);  /* derive the image area (defaults to 4:3) */
}
extern "C" int xbox_dx8_img_w(void) { return g_img_w; }
extern "C" int xbox_dx8_img_h(void) { return g_img_h; }
extern "C" int xbox_dx8_img_x(void) { return g_img_x - page_dest_x(); }
extern "C" int xbox_dx8_img_y(void) { return g_img_y; }

static int g_req_vmode;   /* DIAG: video_mode main() loaded from cfg (what was REQUESTED) */
extern "C" void xbox_dx8_set_req_mode(int vm) { g_req_vmode = vm; }
static int g_vf_bits;     /* DIAG: XGetVideoFlags HD support bits */
extern "C" void xbox_dx8_set_vf(int bits) { g_vf_bits = bits; }

/* xbox_dx8_shutdown is defined further down, after the texture-pool statics. */

/* Project in persistent page coordinates, including any local margins. */
static void set_ortho(void)
{
	D3DMATRIX id   = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
	D3DMATRIX proj = { 2.0f/(float)g_page_w, 0, 0, 0,
	                   0, -2.0f/(float)g_fb_h, 0, 0,
	                   0, 0, 1, 0,
	                   -1.0f, 1.0f, 0.0f, 1.0f };
	g_dev->SetTransform(D3DTS_WORLD, &id);
	g_dev->SetTransform(D3DTS_VIEW, &id);
	g_dev->SetTransform(D3DTS_PROJECTION, &proj);
}

/* ortho for the VRAM-RT pass: native VRAM space [0,1024]x[0,512] -> clip */
/* keep the border bars black without touching the persistent content area: clear
 * the strips outside the image area. Side strips for 4:3 pillarbox; top/bottom for
 * a 16:9 letterbox on a 4:3 backbuffer. No-op when the image fills the screen. */
static void clear_pillarbox_bars(void)
{
	D3DRECT r[4];
	int n = 0;
	if (g_img_x > 0) {   /* left + right pillarbox */
		r[n].x1 = 0;                 r[n].y1 = 0; r[n].x2 = g_img_x; r[n].y2 = g_fb_h; n++;
		r[n].x1 = g_img_x + g_img_w; r[n].y1 = 0; r[n].x2 = g_fb_w;  r[n].y2 = g_fb_h; n++;
	}
	if (g_img_y > 0) {   /* top + bottom letterbox */
		r[n].x1 = 0; r[n].y1 = 0;                 r[n].x2 = g_fb_w; r[n].y2 = g_img_y; n++;
		r[n].x1 = 0; r[n].y1 = g_img_y + g_img_h; r[n].x2 = g_fb_w; r[n].y2 = g_fb_h;  n++;
	}
	if (n) g_dev->Clear(n, r, D3DCLEAR_TARGET, 0, 1.0f, 0);
}

/* 16bpp FALLBACK texture pool (A1R5G5B5, 128KB/slot): backs 15-bit direct-color
 * texpages and absorbs paletted overflow. Stock consoles use up to 16 slots,
 * starting with four at 720p. The 128 MB path uses display_budget() to set
 * its upper-bank reservation. */
#define TEX_POOL_N 512
static IDirect3DTexture8 *g_texpool[TEX_POOL_N];
static int g_texpool_n;
/* 128MB path: texture headers + their pixel buffers live in the UPPER 64MB */
static IDirect3DTexture8 g_texobj[TEX_POOL_N];   /* header storage (we own these) */
static void *g_texmem[TEX_POOL_N];               /* upper-RAM pixel buffers */
static int g_tex_upper;                          /* 1 = cache is in the upper 64MB */
static int g_ram_mb;                             /* DIAG: total physical RAM the kernel reports */
static int g_upper_ok;                           /* DIAG: a probe alloc reached the upper bank */
static int g_phys_lo_mb = -1, g_phys_hi_mb = -1; /* DIAG: physaddr range of the texture pool */

/* Tear down before a soft-reset relaunch. XLaunchNewImage is a WARM relaunch: the
 * kernel does NOT reclaim our raw MmAllocateContiguousMemoryEx upper-bank texture
 * pool (~37MB on 128MB), so it would leak and starve the relaunched instance --
 * XFONT then can't allocate its glyphs and the GUI comes up with no text (and it
 * only clears on a full reboot). Free that pool explicitly, then release the device. */
extern "C" void xbox_dx8_shutdown(void)
{
	if (g_tex_upper) {
		int i;
		for (i = 0; i < g_texpool_n; i++)
			if (g_texmem[i]) { MmFreeContiguousMemory(g_texmem[i]); g_texmem[i] = 0; }
		g_texpool_n = 0;
	}
	if (g_comp) { g_comp->Release(); g_comp = 0; }
	if (g_strip_tex) { g_strip_tex->Release(); g_strip_tex = 0; }
	if (g_row_stage) { g_row_stage->Release(); g_row_stage = 0; }
	if (g_comp_tex) { g_comp_tex->Release(); g_comp_tex = 0; }
	if (g_dbuf1) { g_dbuf1->Release(); g_dbuf1 = 0; }
	if (g_dbuf1_tex) { g_dbuf1_tex->Release(); g_dbuf1_tex = 0; }
	if (g_frt_surf) { g_frt_surf->Release(); g_frt_surf = 0; }
	if (g_frt) { g_frt->Release(); g_frt = 0; }
	if (g_frt_copy_surf) { g_frt_copy_surf->Release(); g_frt_copy_surf = 0; }
	if (g_frt_copy) { g_frt_copy->Release(); g_frt_copy = 0; }
	if (g_dev) { g_dev->Release(); g_dev = 0; }
}

/* PALETTED pool (PRIMARY cache, BOTH console types): PS1 4/8-bit texpages stored
 * as swizzled D3DFMT_P8 INDEX textures (64KB = half of 16bpp) + a separate pool of
 * hardware palettes built from the CLUT. 2x more textures fit in the same RAM ->
 * far less cache thrash (the old all-16bpp pool evicted 40-90 texpages/frame). The
 * 16bpp pool above is the 15-bit-direct + paletted-overflow fallback. */
#define IDX_POOL_N  288  /* P8 index array size = 128MB count (was 192; +6MB at 64KB/slot). 64KB/slot */
#define IDX_POOL_64 64   /* 64MB index count: FLOOR PROBE -- 96->64 (6MB->4MB). 96 held 0 MIS/PMS across
                          * Tony Hawk/Test Drive/Spyro/Crash Bash/CTR; see if 4MB finally churns. Frees 9MB total. */
static IDirect3DTexture8 *g_idxpool[IDX_POOL_N];   /* P8 index textures, keyed on texpage */
static int g_idxpool_n;
/* Palettes are the scarce NV2A resource (384 froze the 64MB console; 64 is safe), so
 * they're a SEPARATE small pool keyed on CLUT and shared across every index texture
 * that uses that CLUT -- decoupled from the index pool. */
/* Pool is now a CROSS-FRAME CACHE, decoupled from the per-frame bind ceiling: the
 * glue (get_pal_slot) caps DISTINCT palettes BOUND per frame at PAL_MAX_BINDS=192
 * (under the ~256 NV2A per-frame freeze), so the pool can hold more palettes for
 * camera-revisit hits (Spyro spin churn) without binding >192/frame. 320 stays
 * under the ~384 object-resource limit that froze the 64MB console. */
#define PAL_POOL_N 1024  /* palette objects = PCACHE_MAX (10-bit palslot max). Tiny (P32=128B each)
                          * so ~128KB-1MB total; raised 320->1024 to kill PMS thrash. */
static D3DPalette *g_palpool[PAL_POOL_N];
static unsigned char g_palsize[PAL_POOL_N];   /* current D3DPALETTESIZE per slot (size-aware palettes) */
static int g_palpool_n;

/* NV2A loads palettes proportional to size (256->128clk ... 32->16clk). PS1 4-bit
 * CLUTs need only 16 colors, so a D3DPALETTE_32 is an 8x cheaper HW load than P256.
 * D3DPALETTESIZE is fixed at CreatePalette time -> we size the slot to the fill. */
static D3DPALETTESIZE pal_size_for(int ncol)
{
	if (ncol <= 32)  return D3DPALETTE_32;
	if (ncol <= 64)  return D3DPALETTE_64;
	if (ncol <= 128) return D3DPALETTE_128;
	return D3DPALETTE_256;
}

/* the displayed VRAM region, shown as the frame background for image-only frames
 * (loading screens / logos the game uploads to VRAM but never draws as polys). */
static IDirect3DTexture8 *g_vram_tex;   /* 1024x512 A1R5G5B5 = 1MB */

// --------------------------- batching state --------------------------------
#define BATCH_VTX 8190                 /* divisible by 6 (quads) and 3 (tris) */
static DXV  *g_bflat;                  /* CPU staging arrays, allocated once in create_tex_pool. */
static DXVT *g_btex;                   /* drawn per-batch immediately but kept whole-frame for the RT replay. */
static int  g_bn   = 0;                /* shared vertex index for display and replay */
static int  g_batch_start = 0;         /* start index of the current undrawn batch within g_btex/g_bflat */
static int  g_bmode = -1;             /* -1 empty, 0 flat, 1 textured */
static int  g_btexkind = 0;           /* textured batch: 0 = 16bpp (g_texpool), 1 = paletted (g_idxpool) */
static int  g_bslot = -1;             /* texture slot of current tex batch (index slot if paletted) */
static int  g_bpal = -1;              /* palette slot of current paletted batch */
static int  g_bblend = 0;             /* blend mode of current batch (0=opaque) */
static int  g_flush_count = 0;        /* DIAG: actual DrawPrimitiveUP calls/frame */

static void create_tex_pool(void);    /* defined below */

static void set_states(void)
{
	g_dev->SetRenderState(D3DRS_LIGHTING, FALSE);
	g_dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	/* invariant texture-stage states (set ONCE/frame; COLOROP toggled per mode) */
	g_dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
	g_dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);   /* for MODULATE2X (PS1 texel*color/128) */
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
	g_dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_POINT);
	g_dev->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_POINT);
	g_dev->SetTextureStageState(0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
	g_dev->SetTextureStageState(0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
	g_dev->SetRenderState(D3DRS_ALPHAREF, 0);
	g_dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
	g_dev->SetTexture(0, NULL);
}

/* redundant-state cache: which mode/blend/texture D3D is currently configured for,
 * so flush_batch only re-issues a state when it actually changes (the batch shatters
 * ~4 prims/draw under painter's order, so most flushes share state with the last). */
static int g_applied_mode  = -1;   /* -1 none, 0 flat-config, 1 textured-config */
static int g_applied_blend = -1;
static IDirect3DTexture8 *g_applied_tex = NULL;
static D3DPalette        *g_applied_pal = NULL;
static void invalidate_state_cache(void)   /* after any direct state poke (begin_frame/blits/overlay) */
{ g_applied_mode = -1; g_applied_blend = -1; g_applied_tex = NULL; g_applied_pal = NULL; }

/* PS1 semi-transparency -> NV2A blend states. b: 0 opaque, 1 avg(.5B+.5F),
 * 2 add(B+F), 3 sub(B-F), 4 quarter(B+.25F). */
static void apply_blend(int b)
{
	if (b == g_applied_blend) return;   /* already configured for this blend */
	g_applied_blend = b;
	if (b == 0) { g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE); return; }
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	switch (b) {
	case 1:  /* 0.5*B + 0.5*F */
		g_dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
		g_dev->SetRenderState(D3DRS_BLENDCOLOR, 0x80808080);
		g_dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_CONSTANTCOLOR);
		g_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVCONSTANTCOLOR);
		break;
	case DX8_MASK_ADD:  /* B + (1 - mask) * F. A successful write sets the mask. */
		g_dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
		g_dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_INVDESTALPHA);
		g_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
		break;
	case 2:  /* B + F (additive: fire, glow) */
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
		g_dev->SetRenderState(D3DRS_BLENDCOLOR, 0x40404040);
		g_dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_CONSTANTCOLOR);
		g_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
		break;
	}
}

#ifdef XP_PROBE
/* Poll the prior frame's pre-Present marker at most twice. No waits,
 * callbacks or forced command flushes. Ignore markers from older windows. */
struct FrameMarker {
    DWORD fence;
    unsigned owner;
    bool valid, opened;
    void first_draw() {
        if (!valid || opened || owner != xp_capture_id) return;
        opened = true;
        ++xp_events.open_checks;
        if (g_dev->IsFencePending(fence)) ++xp_events.open_pending;
    }
    void close_frame() {
        if (valid && owner == xp_capture_id) {
            ++xp_events.end_checks;
            if (g_dev->IsFencePending(fence)) ++xp_events.end_pending;
        }
        owner = xp_capture_id;
        fence = g_dev->InsertFence();
        valid = true;
        opened = false;
    }
};
static FrameMarker marker;
#endif

/* emit the queued batch as ONE DrawPrimitiveUP, applying the mode states once */
static void flush_batch(void)
{
	int mode = g_bmode;
	int n;
	/* config id: 0 = flat, 1 = textured + alpha-test, 2 = textured no-alpha-test
	 * (framebuffer feedback, texkind 2 -> sample the VRAM-RT as a copy). */
	int cfg = (mode == 0) ? 0 : (g_btexkind == 2 ? 2 : 1);
	if (g_bn <= g_batch_start) { g_bmode = -1; return; }   /* nothing new since the last draw */
	n = g_bn - g_batch_start;                              /* verts accumulated in THIS batch */
	/* An offscreen draw can still be needed by the native replay. */
	if (area_empty(screen_area)) { g_batch_start = g_bn; g_bmode = -1; return; }
#ifdef XP_PROBE
    unsigned __int64 submit = 0;
    if (xp_recording) {
        marker.first_draw();
        xp_events.vertex_bytes += n * (mode == 0 ? sizeof(DXV) : sizeof(DXVT));
        submit = xp_probe_start();
    }
#endif
	AreaState clip;
	/* Presentation already clears the bars around the entire image. */
	if (screen_area.left > xbox_dx8_img_x() || screen_area.top > g_img_y ||
	    screen_area.right < xbox_dx8_img_x() + g_img_w || screen_area.bottom < g_img_y + g_img_h)
		clip.set(screen_area, g_page_w, g_fb_h);
	g_flush_count++;
	apply_blend(g_bblend == DX8_MASK_CLEAR ? 0 : g_bblend);                       /* cached: no-op if blend unchanged */
	if (cfg != g_applied_mode) {                 /* flat/textured/feedback config: set once per run */
		if (cfg == 0) {
			g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_DISABLE);   /* -> diffuse */
			g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
			g_dev->SetVertexShader(FVF_GEOM);
		} else {
			g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE2X); /* texel*diffuse*2 = PS1 texel*color/128 */
			g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, cfg == 2 ? FALSE : TRUE); /* feedback uses the color key below */
			g_dev->SetVertexShader(FVF_TEX);
		}
		g_applied_mode = cfg;
	}
	/* Keep the usual zero-texel discard, but leave mask=0 in the target
	 * for visible solid texels. Both the P8 and expanded paths use 0/1 alpha. */
	if (g_bblend == DX8_MASK_CLEAR) {
		g_dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE | D3DTA_COMPLEMENT);
		g_dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_EQUAL);
	}
	if (mode == 0) {
		g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, n / 3, g_bflat + g_batch_start, sizeof(DXV));
	} else if (g_btexkind == 0) {                /* 16bpp expanded texture */
		IDirect3DTexture8 *t = g_texpool[g_bslot];
		if (t != g_applied_tex) { g_dev->SetTexture(0, t); g_applied_tex = t; }  /* slot usually changes */
		g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, n / 3, g_btex + g_batch_start, sizeof(DXVT));
	} else if (g_btexkind == 2) {                /* framebuffer feedback: sample the VRAM-RT */
		/* Sampling a freshly rendered texture must discard zero even
		 * when ABE is off. Actual VRAM copies bypass this texture key. */
		if (g_bblend <= 1) {
			g_dev->SetTextureStageState(0, D3DTSS_COLORKEYCOLOR, 0xff000000);
			g_dev->SetTextureStageState(0, D3DTSS_COLORKEYOP, D3DTCOLORKEYOP_KILL);
		}
		if (g_frt != g_applied_tex) { g_dev->SetTexture(0, g_frt); g_applied_tex = g_frt; }
		g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, n / 3, g_btex + g_batch_start, sizeof(DXVT));
		if (g_bblend <= 1)
			g_dev->SetTextureStageState(0, D3DTSS_COLORKEYOP, D3DTCOLORKEYOP_DISABLE);
	} else {                                     /* paletted: P8 index texture + CLUT palette */
		IDirect3DTexture8 *t = g_idxpool[g_bslot];
		D3DPalette *pal = g_palpool[g_bpal];
		if (pal != g_applied_pal) { g_dev->SetPalette(0, pal); g_applied_pal = pal; }
		if (t != g_applied_tex)   { g_dev->SetTexture(0, t);  g_applied_tex = t; }
		g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, n / 3, g_btex + g_batch_start, sizeof(DXVT));
	}
	if (g_bblend == DX8_MASK_CLEAR) {
		g_dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
		g_dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
	}
	clip.reset();
#ifdef XP_PROBE
    if (submit) xp_probe_end(XP_DRAW, submit);
#endif
	g_batch_start = g_bn;   /* accumulate: don't reset g_bn -- keep the frame's verts for the RT replay */
	g_bmode = -1;
}

extern "C" void xbox_dx8_set_clear_next(int v) { (void)v; }   /* (reverted; kept for link compat) */

/* Allocate the two handles as a pair. Never expose a texture that
 * cannot also be bound as a render target. Leave the GUI target alone
 * when reserving display memory before emulator startup. */
static int allocate_display_rt(IDirect3DTexture8 **tex, IDirect3DSurface8 **surf)
{
	IDirect3DTexture8 *t = 0;
	IDirect3DSurface8 *r = 0;
	if (*tex && *surf) return 1;
	if (!g_dev || g_page_w <= 0 || g_fb_h <= 0) return 0;
	if (FAILED(g_dev->CreateTexture(g_page_w, g_fb_h, 1, D3DUSAGE_RENDERTARGET,
	                                D3DFMT_LIN_A8R8G8B8, D3DPOOL_DEFAULT, &t)) || !t ||
	    FAILED(t->GetSurfaceLevel(0, &r)) || !r) {
		if (r) r->Release();
		if (t) t->Release();
		return 0;
	}
	*tex = t;
	*surf = r;
	return 1;
}

/* At 1920x1080 the three flip surfaces and two persistent pages use
 * almost 22 MiB more than at 720p. Reserve both large allocations ahead
 * of the small cache entries. Balance the extra cost against the 128 MiB
 * texture pools (96 x 128 KiB + 160 x 64 KiB instead of 208 + 288).
 * Use the actual output size, including device-mode fallback. */
static void display_budget(int *direct, int *indexed)
{
	*direct = 208;
	*indexed = IDX_POOL_N;
	if (g_fb_h <= 720) return;
	*direct = 96;
	*indexed = 160;
	if (allocate_display_rt(&g_comp_tex, &g_comp))
		allocate_display_rt(&g_dbuf1_tex, &g_dbuf1);
}

/* Lower resolutions still allocate page 1 on demand. A failed early
 * reservation can retry here. Callers flush before changing targets. */
static void ensure_band1(void)
{
	if (g_dbuf1) return;
	if (allocate_display_rt(&g_dbuf1_tex, &g_dbuf1)) {
		g_dev->SetRenderTarget(g_dbuf1, NULL);
		g_dev->Clear(0, 0, D3DCLEAR_TARGET, 0, 1.0f, 0);
	}
#ifdef XP_PROBE
	else if (xp_recording) ++xp_band_failures;
#endif
}

/* Glue tells us which VRAM display buffer the game is now drawing into. Flush the
 * old band's pending geometry, mark it as the completed front, and route subsequent
 * draws to the new band's RT. */
extern "C" void xbox_dx8_set_draw_band(int band)
{
	band = band ? 1 : 0;
	if (band == g_draw_band || !g_dev) return;
	flush_batch();                    /* pending geometry belongs to the old band */
	if (band == 1) {
		ensure_band1();
		if (!g_dbuf1) return;         /* alloc failed: stay single-buffer on g_comp */
	}
	g_present_band = g_draw_band;     /* the band we were drawing is now the front */
	g_draw_band = band;
	if (g_band_switches < 2) g_band_switches++;
	if (g_scene) {
		IDirect3DSurface8 *rt = band_surf(band);
		if (rt) g_dev->SetRenderTarget(rt, NULL);
		set_ortho();
		g_bmode = -1; g_bslot = -1; g_bpal = -1; g_bblend = 0;
		invalidate_state_cache();
	}
}

static void begin_frame(void)
{
	/* Composite into the persistent off-screen RT (g_comp), not the back buffer: the FLIP
	 * chain rotates back buffers and does NOT preserve contents, so the persistence we
	 * rely on (a PS1 double-buffer flip re-showing an already-presented page, and mid-frame
	 * 2D uploads) lives in g_comp. We DON'T clear it -- the game's own fill-rects clear
	 * where it intends a fresh frame. present() copies g_comp to the back buffer and flips.
	 * (Double-buffered games: bind the current DRAW band; band 0 = g_comp.) */
	{ IDirect3DSurface8 *rt = band_surf(g_draw_band); if (rt) g_dev->SetRenderTarget(rt, NULL); }
	g_dev->BeginScene();
	g_scene = 1;
	set_states();
	invalidate_state_cache();   /* set_states re-poked stage/texture state */
	g_bn = 0; g_batch_start = 0; g_bmode = -1; g_btexkind = 0; g_bslot = -1; g_bpal = -1; g_bblend = 0;
}

extern "C" void xbox_dx8_set_device(void *dev) { g_dev = (IDirect3DDevice8 *)dev; }

/* allocate the texture pool EARLY (before the emulator boots its audio), so on a
 * 128MB console the cache fills the upper bank top-down and the DirectSound buffer
 * is forced into the low 64MB the audio DMA can actually reach. */
extern "C" void xbox_dx8_prealloc(void) { if (g_dev) create_tex_pool(); }

/* Start a game with clean pages, including those reserved before the
 * GUI. These are linear textures sampled with texel coordinates. */
static void ensure_comp_rt(void)
{
	if (g_dbuf1 && SUCCEEDED(g_dev->SetRenderTarget(g_dbuf1, NULL)))
		g_dev->Clear(0, 0, D3DCLEAR_TARGET, 0, 1.0f, 0);
	if (allocate_display_rt(&g_comp_tex, &g_comp) &&
	    SUCCEEDED(g_dev->SetRenderTarget(g_comp, NULL)))
		g_dev->Clear(0, 0, D3DCLEAR_TARGET, 0, 1.0f, 0);
}

extern "C" int xbox_dx8_init(void)
{
	if (!g_dev) return -1;
	create_tex_pool();   /* allocate the texture slots ONCE, outside any scene */
	/* The menu has committed its aspect before renderer_init. Leave any
	 * previously reserved high-resolution pages at their original width. */
	if (!g_comp && !g_dbuf1)
		g_page_w = display_page_width(g_ram_mb, g_fb_w, g_fb_h, g_img_w);
	ensure_comp_rt();
	if (!g_comp) g_page_w = g_fb_w;   /* direct backbuffer fallback */
	set_ortho();         /* screen-pixel -> clip space (proper HW clipping) */
	begin_frame();
	return 0;
}

extern "C" void xbox_dx8_finish(void) { }
extern "C" void xbox_dx8_frame_begin(void) { }   /* scene handled by init/present */

extern "C" void xbox_dx8_draw_tris(const dx8_vert *v, int ntris, int blend)
{
	int batch = dx8_flat_batch(blend);
	int i, nv = ntris * 3, start;
	RtBounds bounds;
	if (!g_dev || !g_scene || ntris <= 0) return;
	if (nv > BATCH_VTX) nv = BATCH_VTX;
	if (g_bmode != 0 || g_bblend != batch) flush_batch();   /* mode/blend change */
	if (g_bn + nv > RT_VTX) return;                  /* frame accumulator full -> drop (matches the RT cap) */
	g_bmode = 0; g_bblend = batch;
	start = g_bn;   /* the RT replays g_bflat[start..start+nv) at native coords (no separate g_rtv) */
	for (i = 0; i < nv; i++) {
		DXV *o = &g_bflat[g_bn++];
		o->x = v[i].x; o->y = v[i].y; o->z = 0.0f;
		o->color = (xbox_gpu_mask_mode & 1) ? v[i].color : (v[i].color & 0xffffffu);
		bounds.copy(&o->nx, &v[i].nx);
	}
	rt_push_cmd(0, -1, -1, blend, start, nv);
	bounds.mark();
}

/* Stock 720p starts with four direct pages. Grow one page at a time
 * only on a true miss with no invalid slot. Never move a live texture. */
static int direct_limit;
static int append_direct_page(void)
{
	IDirect3DTexture8 *t = 0;
	if (!g_dev || g_texpool_n >= direct_limit) return 0;
	if (FAILED(g_dev->CreateTexture(256, 256, 1, 0, D3DFMT_LIN_A1R5G5B5,
	                                D3DPOOL_DEFAULT, &t)) || !t) {
		if (t) t->Release();
		direct_limit = g_texpool_n; /* no allocation storm under pressure */
		return 0;
	}
	g_texpool[g_texpool_n++] = t;
	return 1;
}

static void create_low_pool(int n)
{
	direct_limit = n;
	int initial = (g_ram_mb <= 80 && g_fb_w == 1280 && g_fb_h == 720 && n == 16) ? 4 : n;
	while (g_texpool_n < initial && append_direct_page()) {}
}

extern "C" int xbox_dx8_grow_direct(void)
{
	return append_direct_page();
}

/* 64MB paletted: swizzled P8 INDEX textures (64KB each), keyed on texpage. */
static void create_idx_pool(int n)
{
	int i;
	for (i = 0; i < n; i++) {
		if (FAILED(g_dev->CreateTexture(256, 256, 1, 0, D3DFMT_P8,
		                                D3DPOOL_DEFAULT, &g_idxpool[i]))) break;
		g_idxpool_n = i + 1;
	}
}

/* separate small palette pool (the scarce resource), keyed on CLUT. */
static void create_pal_pool(int n)
{
	int i;
	for (i = 0; i < n; i++) {
		/* start small: 4-bit is the common PS1 case; pal_update grows a slot to P256 on demand */
		if (FAILED(g_dev->CreatePalette(D3DPALETTE_32, &g_palpool[i]))) break;
		g_palsize[i] = (unsigned char)D3DPALETTE_32;
		g_palpool_n = i + 1;
	}
}

static int g_pool_done;   /* create_tex_pool runs exactly once (may be pre-called) */

static void create_tex_pool(void)   /* once, OUTSIDE any scene */
{
	MEMORYSTATUS ms;
	int i;
	if (g_pool_done) return;
	g_pool_done = 1;
	/* DrawPrimitiveUP takes CPU pointers. The driver can read the just-written
	 * batch while preparing commands, and feedback reads the same vertices.
	 * Cache these arrays like the existing malloc fallback. Keep the same
	 * physical allocation, alignment, sizes and all GPU resource flags. */
	if (!g_btex) {
		g_btex  = (DXVT *)MmAllocateContiguousMemoryEx(RT_VTX * sizeof(DXVT), 0, 0x7FFFFFFF, 0x1000, PAGE_READWRITE);
		g_bflat = (DXV  *)MmAllocateContiguousMemoryEx(RT_VTX * sizeof(DXV),  0, 0x7FFFFFFF, 0x1000, PAGE_READWRITE);
#ifdef XP_PROBE
		xp_vertex_heap = (!g_btex ? 1u : 0u) | (!g_bflat ? 2u : 0u);
#endif
		if (!g_btex)  g_btex  = (DXVT *)malloc(RT_VTX * sizeof(DXVT));
		if (!g_bflat) g_bflat = (DXV  *)malloc(RT_VTX * sizeof(DXV));
	}
	build_rt_vs();   /* RT-pass vertex shaders (unified renderer): the RT replays g_btex/g_bflat */
	/* On a 128MB console we lift the kernel's 64MB contiguous-alloc cap, then put
	 * the WHOLE cache in the upper bank (NV2A samples it fine) so the low 64MB --
	 * the audio DMA's only reach -- stays free. Stock consoles use the low bank. */
	GlobalMemoryStatus(&ms);
	g_ram_mb = (int)(ms.dwTotalPhys >> 20);
	if (ms.dwTotalPhys > (80u << 20)) {
		patch_kernel_128mb();   /* lift the 64MB contiguous-alloc cap (CR0.WP-safe) */
		g_tex_upper = 1;
		int direct, indexed;
		display_budget(&direct, &indexed);
		for (i = 0; i < direct; i++) {
			ULONG pa;
			/* upper-restricted: confined to the free upper bank, off the low 64MB
			 * the audio DMA needs. Write-combine for coherent GPU texture reads. */
			void *m = MmAllocateContiguousMemoryEx(256 * 256 * 2,
				0x04000000, 0x07FFFFFF, 0x1000, PAGE_READWRITE | PAGE_WRITECOMBINE);
			if (!m) break;
			pa = (ULONG)MmGetPhysicalAddress(m);
			if (g_phys_lo_mb < 0 || (int)(pa >> 20) < g_phys_lo_mb) g_phys_lo_mb = (int)(pa >> 20);
			if ((int)(pa >> 20) > g_phys_hi_mb) g_phys_hi_mb = (int)(pa >> 20);
			g_texmem[i] = m;
			XGSetTextureHeader(256, 256, 1, 0, D3DFMT_LIN_A1R5G5B5, D3DPOOL_DEFAULT,
				&g_texobj[i], (UINT)pa, 256 * 2);
			g_texpool[i] = &g_texobj[i];
			g_texpool_n = i + 1;
		}
		if (g_texpool_n < 64) {   /* unexpected: fall back to the safe low pool, no paletted */
			g_tex_upper = 0; g_texpool_n = 0;
			create_low_pool(g_fb_h > 720 ? direct : 256);
		} else {
			g_upper_ok = 1;
			create_idx_pool(indexed);   /* P8 index (texpage-keyed) + CLUT palettes, low RAM */
			create_pal_pool(PAL_POOL_N);
		}
	} else {
		/* Direct RGB and overflow pages remain capped at 16. */
		create_low_pool(16);
		create_idx_pool(IDX_POOL_64);
		create_pal_pool(PAL_POOL_N);
	}
	g_dev->CreateTexture(1024, 512, 1, 0, D3DFMT_LIN_A1R5G5B5,
	                     D3DPOOL_DEFAULT, &g_vram_tex);   /* VRAM background (1MB, low) */

	/* hybrid VRAM-RT: private X1R5G5B5 render target (=PS1 1555; A1R5G5B5 hangs the
	 * NV2A per the RTT spike) + a same-format copy intermediate. LIN so it renders +
	 * samples row-major (texel UVs), like g_comp/g_vram_tex. */
	if (SUCCEEDED(g_dev->CreateTexture(1024, 512, 1, D3DUSAGE_RENDERTARGET, D3DFMT_LIN_X1R5G5B5,
	                                   D3DPOOL_DEFAULT, &g_frt)) && g_frt)
		g_frt->GetSurfaceLevel(0, &g_frt_surf);
	if (SUCCEEDED(g_dev->CreateTexture(1024, 512, 1, D3DUSAGE_RENDERTARGET, D3DFMT_LIN_X1R5G5B5,
	                                   D3DPOOL_DEFAULT, &g_frt_copy)) && g_frt_copy)
		g_frt_copy->GetSurfaceLevel(0, &g_frt_copy_surf);
	if (g_frt_surf) {   /* init the persistent RT to black (never blanket-cleared after this) */
		IDirect3DSurface8 *bb = 0;
		if (SUCCEEDED(g_dev->GetRenderTarget(&bb)) && bb) {
			g_dev->SetRenderTarget(g_frt_surf, NULL);
			g_dev->Clear(0, 0, D3DCLEAR_TARGET, 0, 1.0f, 0);
			g_dev->SetRenderTarget(bb, NULL); bb->Release();
		}
	}
}

/* Screen-space copies are affine, independent of PGXP. FVF_TEX consumes
 * RHW even for a flat blit. A stale stack value here warps the source UVs. */
static void make_blit_quad(DXVT *q, float x0, float y0, float x1, float y1,
                           float u0, float v0, float u1, float v1)
{
	DXVT tl = { x0, y0, 0.0f, 1.0f, 0xffffffff, u0, v0, 0, 0 };
	DXVT br = { x1, y1, 0.0f, 1.0f, 0xffffffff, u1, v1, 0, 0 };
	q[0] = q[3] = tl;
	q[2] = q[4] = br;
	q[1] = tl; q[1].x = x1; q[1].u = u1;
	q[5] = br; q[5].x = x0; q[5].u = u0;
}

/* Mid-frame uploads and full backgrounds share the same ordered blit. */
static int blit_pixels(IDirect3DTexture8 *tex, const void *src, int bytes, int sw, int sh,
                       int dx, int dy, int dw, int dh)
{
	D3DLOCKED_RECT lr;
	int y;
	DXVT q[6];
	float fx0, fy0, fx1, fy1;
	if (!g_dev || !g_scene || !tex) return 0;
	if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return 0;
	if (sw > 1024) sw = 1024;
	if (sh > 512)  sh = 512;
	flush_batch();   /* preserve ordering: pending geometry draws before this blit */
	if (FAILED(tex->LockRect(0, &lr, NULL, 0))) return 0;
#ifdef XP_PROBE
	XP_ADD(upload_bytes, sw * sh * bytes);
#endif
	for (y = 0; y < sh; y++)
		memcpy((char *)lr.pBits + y * lr.Pitch, (const char *)src + y * sw * bytes, sw * bytes);
	tex->UnlockRect(0);
	fx0 = (float)dx; fy0 = (float)dy; fx1 = (float)(dx + dw); fy1 = (float)(dy + dh);
	/* LIN texture -> texel (not normalized) UVs on the NV2A */
	/* For a 1:1 point copy, keep samples inside each texel even if the
	 * interpolator rounds a boundary down. Both integer and half-integer
	 * sample positions then select the same texel, including the last. */
	{
		float inset = (sw == dw && sh == dh) ? 0.25f : 0.0f;
		make_blit_quad(q, fx0, fy0, fx1, fy1, inset, inset, sw + inset, sh + inset);
	}
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetTexture(0, tex);
	g_dev->SetVertexShader(FVF_TEX);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
	g_bmode = -1; g_bslot = -1; g_bblend = 0;   /* force next geom batch to re-apply states */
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
	xbox_dx8_blit_vram_rect(src, w, h, xbox_dx8_img_x(), g_img_y, g_img_w, g_img_h);
}

/* Optional 32 KiB strip, created only on the first matching restore. */
extern "C" int xbox_dx8_restore_strip(const void *pixels, int w, int h, int x, int y)
{
	if (!g_dev || !g_scene || !pixels || w <= 0 || w > 1024 || h <= 0 || h > DX8_STRIP_ROWS)
		return 0;
	if (!g_strip_tex && FAILED(g_dev->CreateTexture(1024, DX8_STRIP_ROWS, 1, 0,
	                          D3DFMT_LIN_X8R8G8B8, D3DPOOL_DEFAULT, &g_strip_tex))) return 0;
	return blit_pixels(g_strip_tex, pixels, 4, w, h, x, y, w, h);
}

/* Mirror a VRAM->VRAM copy that targets a DISPLAY BUFFER into the matching display band
 * (NV2A twin of the PC D3D9 version). The game parks a background off-screen in VRAM and
 * copies it into the back/front buffer each frame (Test Drive menu: src 640,256 -> dst 0,0
 * and 0,256). gpulib does that copy in gpu.vram, but the geometry-only bands never see it,
 * so the band shows black. Stage the raw gpu.vram source region through g_vram_tex
 * (BGR555 -> A1R5G5B5 swap) and draw it into the band at the dst screen rect -- BENEATH
 * the overlay geometry, which is batched and flushed afterwards. */
extern "C" void xbox_dx8_vram_blit_band(const unsigned short *vram, int sx, int sy, int srcw, int srch,
                                        int band, int dx, int dy, int dw, int dh)
{
	D3DLOCKED_RECT lr; RECT st; DXVT q[6]; int row, cx;
	IDirect3DSurface8 *dst;
	if (!g_dev || !g_scene || !g_vram_tex || !vram || band < 0 || band > 1) return;
	if (dw <= 0 || dh <= 0) return;
	if (srcw <= 0 || srch <= 0 || sx < 0 || sy < 0 || sx + srcw > 1024 || sy + srch > 512) return;
	flush_batch();                    /* land pending band geometry before any RT switch */
	if (band == 1) ensure_band1();    /* the copy often precedes the first E5 band switch */
	dst = band ? g_dbuf1 : g_comp;
	if (!dst) return;
	st.left = sx; st.top = sy; st.right = sx + srcw; st.bottom = sy + srch;
	if (FAILED(g_vram_tex->LockRect(0, &lr, &st, 0))) return;
#ifdef XP_PROBE
	XP_ADD(upload_bytes, srcw * srch * 2);
#endif
	for (row = 0; row < srch; row++) {
		const unsigned short *s = vram + (size_t)(sy + row) * 1024 + sx;
		unsigned short *d = (unsigned short *)((char *)lr.pBits + row * lr.Pitch);
		for (cx = 0; cx < srcw; cx++) {   /* PS1 BGR555 -> A1R5G5B5 (swap R<->B), opaque */
			unsigned short t = s[cx];
			d[cx] = (unsigned short)(0x8000 | ((t & 0x1f) << 10) | (t & 0x3e0) | ((t >> 10) & 0x1f));
		}
	}
	g_vram_tex->UnlockRect(0);
	g_dev->SetRenderTarget(dst, NULL);
	/* Move point samples a quarter output pixel inside the locked
	 * subrectangle. Never pick up the preceding row of staging data. */
	float du = 0.25f * srcw / dw, dv = 0.25f * srch / dh;
	make_blit_quad(q, (float)dx, (float)dy, (float)(dx + dw), (float)(dy + dh),
	               (float)sx + du, (float)sy + dv, (float)(sx + srcw) + du, (float)(sy + srch) + dv);
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetTexture(0, g_vram_tex);
	g_dev->SetVertexShader(FVF_TEX);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
	g_dev->SetTexture(0, NULL);
	{ IDirect3DSurface8 *cur = band_surf(g_draw_band); if (cur) g_dev->SetRenderTarget(cur, NULL); }
	g_bmode = -1; g_bslot = -1; g_bpal = -1; g_bblend = 0;   /* force next geom batch to re-apply states */
	invalidate_state_cache();
}

extern "C" int xbox_dx8_tex_slots(void) { return g_texpool_n; }
extern "C" int xbox_dx8_ram_mb(void) { return g_ram_mb; }   /* DIAG */
extern "C" int xbox_dx8_phys_lo_mb(void) { return g_phys_lo_mb; }   /* DIAG */
extern "C" int xbox_dx8_phys_hi_mb(void) { return g_phys_hi_mb; }   /* DIAG */
extern "C" int xbox_dx8_pfn_patched(void) { return g_pfn_patched; } /* DIAG */
extern "C" int xbox_dx8_kfn_b0(void) { return g_kfn_b0; }           /* DIAG */
extern "C" int xbox_dx8_kfn_thunk(void) { return g_kfn_thunk; }     /* DIAG */
extern "C" int xbox_dx8_pfn_reg(void) { return g_pfn_reg; }         /* DIAG */
extern "C" int xbox_dx8_upper_ok(void) { return g_upper_ok; }       /* DIAG */

extern "C" int xbox_dx8_take_flush_count(void)   /* DIAG: read+reset draw calls */
{
	int n = g_flush_count; g_flush_count = 0; return n;
}

extern "C" void xbox_dx8_tex_update(int slot, const unsigned short *texels)
{
	D3DLOCKED_RECT lr;
	int y;
	if (slot < 0 || slot >= g_texpool_n) return;
	/* a draw may have this slot queued; flush so we don't overwrite in-flight texels */
	if (g_bmode == 1 && g_bslot == slot) flush_batch();
	if (g_tex_upper) {
		/* we own the buffer (pitch == width*2, fully contiguous) -> one memcpy */
		memcpy(g_texmem[slot], texels, 256 * 256 * 2);
#ifdef XP_PROBE
		XP_ADD(upload_bytes, 256 * 256 * 2);
#endif
	} else if (SUCCEEDED(g_texpool[slot]->LockRect(0, &lr, NULL, 0))) {
		for (y = 0; y < 256; y++)
			memcpy((char *)lr.pBits + y * lr.Pitch, texels + y * 256, 256 * 2);
		g_texpool[slot]->UnlockRect(0);
#ifdef XP_PROBE
		XP_ADD(upload_bytes, 256 * 256 * 2);
#endif
	}
}

extern "C" void xbox_dx8_draw_tris_tex(const dx8_tvert *v, int ntris, int slot, int blend)
{
	int batch = dx8_texture_batch(blend);
	int i, nv = ntris * 3;
	if (!g_dev || !g_scene || ntris <= 0 || slot < 0 || slot >= g_texpool_n) return;
	if (nv > BATCH_VTX) nv = BATCH_VTX;
	if (g_bmode != 1 || g_btexkind != 0 || g_bslot != slot || g_bblend != batch) flush_batch();
	if (g_bn + nv > RT_VTX) return;                       /* frame accumulator full -> drop (matches the RT cap) */
	g_bmode = 1; g_btexkind = 0; g_bslot = slot; g_bblend = batch;
	{
		/* one pass: write the fat screen vert (screen x,y,rhw + native nx,ny) and the
		 * dirty bbox. The RT replays g_btex[start..] at native coords (no separate g_rtv). */
		int start = g_bn; RtBounds bounds;
		for (i = 0; i < nv; i++) {
			DXVT *o = &g_btex[g_bn++];
			o->x = v[i].x; o->y = v[i].y; o->z = 0.0f;
			o->rhw = (v[i].w != 1.0f && v[i].w > 0.0f) ? (1.0f / v[i].w) : 1.0f;   /* PGXP depth -> perspective */
			o->color = v[i].color; o->u = v[i].u; o->v = v[i].v;
			bounds.copy(&o->nx, &v[i].nx);
		}
		rt_push_cmd(1, slot, -1, blend, start, nv);
		bounds.mark();
	}
}

extern "C" int xbox_dx8_idx_slots(void) { return g_idxpool_n; }
extern "C" int xbox_dx8_pal_slots(void) { return g_palpool_n; }

/* swizzle a 256x256 8-bit INDEX map into a P8 index slot (keyed on texpage). */
extern "C" void xbox_dx8_idx_update(int slot, const unsigned char *idx)
{
	D3DLOCKED_RECT lr;
	if (slot < 0 || slot >= g_idxpool_n) return;
	if (g_bmode == 1 && g_btexkind == 1 && g_bslot == slot) {
		XP_BEGIN(idx_flush);
		flush_batch();  /* slot in flight */
		XP_END(idx_flush);
	}
	XP_BEGIN(idx_lock);
	if (SUCCEEDED(g_idxpool[slot]->LockRect(0, &lr, NULL, 0))) {
		XP_END(idx_lock);
		XP_BEGIN(idx_swizzle);
		XGSwizzleRect(idx, 256, NULL, lr.pBits, 256, 256, NULL, 1);   /* linear -> swizzled, 1 byte/texel */
		XP_END(idx_swizzle);
		XP_BEGIN(idx_unlock);
		g_idxpool[slot]->UnlockRect(0);
#ifdef XP_PROBE
		XP_ADD(upload_bytes, 256 * 256);
#endif
		XP_END(idx_unlock);
	} else {
		XP_END(idx_lock);
		XP_INC(idx_lock_fail);
	}
}

/* fill a palette slot (keyed on CLUT) from the ARGB-converted CLUT colors. */
extern "C" void xbox_dx8_pal_update(int palslot, const unsigned int *pal_argb, int ncol)
{
	D3DCOLOR *pe;
	int i;
	D3DPALETTESIZE want;
	if (palslot < 0 || palslot >= g_palpool_n) return;
	if (g_bmode == 1 && g_btexkind == 1 && g_bpal == palslot) flush_batch();  /* palette in flight */
	/* size-aware: resize the slot's palette object to fit ncol (4-bit -> P32 = 8x cheaper load).
	 * The glue's in-frame eviction guard + the flush above ensure this slot isn't mid-draw,
	 * so the Release is not on an in-flight resource (avoids the NV2A in-use-release hazard). */
	want = pal_size_for(ncol);
	if ((D3DPALETTESIZE)g_palsize[palslot] != want) {
		if (g_applied_pal == g_palpool[palslot]) { g_dev->SetPalette(0, NULL); g_applied_pal = NULL; }
		if (g_palpool[palslot]) g_palpool[palslot]->Release();
		if (FAILED(g_dev->CreatePalette(want, &g_palpool[palslot]))) { g_palpool[palslot] = NULL; return; }
		g_palsize[palslot] = (unsigned char)want;
	}
	if (SUCCEEDED(g_palpool[palslot]->Lock(&pe, 0))) {
		for (i = 0; i < ncol; i++) pe[i] = pal_argb[i];
		g_palpool[palslot]->Unlock();
#ifdef XP_PROBE
		XP_ADD(upload_bytes, ncol * 4);
#endif
	}
}

extern "C" void xbox_dx8_draw_tris_pal(const dx8_tvert *v, int ntris, int idxslot, int palslot, int blend)
{
	int batch = dx8_texture_batch(blend);
	int i, nv = ntris * 3;
	if (!g_dev || !g_scene || ntris <= 0) return;
	if (idxslot < 0 || idxslot >= g_idxpool_n || palslot < 0 || palslot >= g_palpool_n) return;
	if (nv > BATCH_VTX) nv = BATCH_VTX;
	if (g_bmode != 1 || g_btexkind != 1 || g_bslot != idxslot || g_bpal != palslot || g_bblend != batch) flush_batch();
	if (g_bn + nv > RT_VTX) return;                       /* frame accumulator full -> drop (matches the RT cap) */
	g_bmode = 1; g_btexkind = 1; g_bslot = idxslot; g_bpal = palslot; g_bblend = batch;
	{
		/* one pass: fat screen vert + native nx,ny + dirty bbox. RT replays g_btex[start..]. */
		int start = g_bn; RtBounds bounds;
		for (i = 0; i < nv; i++) {
			DXVT *o = &g_btex[g_bn++];
			o->x = v[i].x; o->y = v[i].y; o->z = 0.0f;
			o->rhw = (v[i].w != 1.0f && v[i].w > 0.0f) ? (1.0f / v[i].w) : 1.0f;   /* PGXP depth -> perspective */
			o->color = v[i].color; o->u = v[i].u; o->v = v[i].v;
			bounds.copy(&o->nx, &v[i].nx);
		}
		rt_push_cmd(2, idxslot, palslot, blend, start, nv);
		bounds.mark();
	}
}

/* framebuffer FEEDBACK draw: sample the VRAM-RT (rendered content) instead of the
 * cache. The glue passes NORMALIZED UVs (PC convention); LIN textures on the NV2A
 * sample with TEXEL coords, so scale by the RT size. Drawn to g_comp (display) like
 * normal tex (texkind 2); ALSO mirrored back INTO the RT (type-4) so a later feedback
 * read of this region sees the composited result (loader feedback chains). */
extern "C" void xbox_dx8_draw_tris_fb(const dx8_tvert *v, int ntris, int blend)
{
	int i, nv = ntris * 3;
	if (!g_dev || !g_scene || ntris <= 0 || !g_frt) return;
	g_frame_feedback = 1;   /* this frame reads VRAM back -> the RT geometry replay IS needed */
	if (nv > BATCH_VTX) nv = BATCH_VTX;
	if (g_bmode != 1 || g_btexkind != 2 || g_bblend != blend) flush_batch();
	if (g_bn + nv > RT_VTX) return;                       /* frame accumulator full -> drop (matches the RT cap) */
	g_bmode = 1; g_btexkind = 2; g_bblend = blend;
	{
		/* feedback: the screen draw samples g_frt at RT-texel UV; the RT write-back (type 4,
		 * samples the rt_flush snapshot g_frt_copy) replays the SAME g_btex verts at native
		 * coords. dest = native nx,ny; source UV = RT texel. One pass. */
		int start = g_bn; RtBounds bounds;
		for (i = 0; i < nv; i++) {
			DXVT *o = &g_btex[g_bn++];
			o->x = v[i].x; o->y = v[i].y; o->z = 0.0f;
			o->rhw = (v[i].w != 1.0f && v[i].w > 0.0f) ? (1.0f / v[i].w) : 1.0f;
			o->color = v[i].color;
			o->u = v[i].u * 1024.0f; o->v = v[i].v * 512.0f;   /* normalized -> RT texel */
			bounds.copy(&o->nx, &v[i].nx);
		}
		if (g_rtcmdn < RT_CMD) {
			remember_area(g_rtcmdn);
			g_rtcmd[g_rtcmdn].type = 4; g_rtcmd[g_rtcmdn].start = start;
			g_rtcmd[g_rtcmdn].count = nv; g_rtcmd[g_rtcmdn].blend = blend; g_rtcmdn++;
			bounds.mark();
		}
	}
}

extern "C" void xbox_dx8_clear_rect(int x, int y, int w, int h, unsigned long argb)
{
	D3DRECT r;
	if (!g_dev || w <= 0 || h <= 0) return;
	flush_batch();   /* preserve ordering: pending geometry draws before the clear */
	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > g_page_w) w = g_page_w - x;
	if (y + h > g_fb_h) h = g_fb_h - y;
	if (w <= 0 || h <= 0) return;
	r.x1 = x; r.y1 = y; r.x2 = x + w; r.y2 = y + h;
	g_dev->Clear(1, &r, D3DCLEAR_TARGET, argb, 1.0f, 0);
}

/* DIAG: Xbox loader investigation (pcsx_bios_render.c) */
extern "C" unsigned int g_dbg_prims, g_dbg_sxsy, g_dbg_wh, g_dbg_bg, g_dbg_pix;
extern "C" unsigned int xbox_dbg_ntracks;
extern "C" unsigned int xbox_dbg_readret;
extern "C" unsigned int xbox_dbg_s16[6];
extern "C" unsigned int xbox_dbg_cdid[2];
extern "C" unsigned int xbox_dbg_cc_step;
extern "C" unsigned int xbox_dbg_cc_lic;
extern "C" unsigned int xbox_dbg_exe[4];
extern "C" unsigned int xbox_dbg_scnf[2];
extern "C" unsigned int xbox_dbg_sret;
extern "C" unsigned int xbox_dbg_scus;
extern "C" unsigned int xbox_dbg_t1len;
extern "C" unsigned int xbox_dbg_hcount;
extern "C" unsigned int xbox_dbg_parse;

/* draw a 32-bit value as 8 hex digits using a 3x5 dot font (2px dots) */
static void draw_hex32(unsigned int v, int x0, int y0)
{
	static const unsigned char f[16][5] = {
		{7,5,5,5,7},{2,3,2,2,7},{7,4,7,1,7},{7,4,7,4,7},
		{5,5,7,4,4},{7,1,7,4,7},{7,1,7,5,7},{7,4,4,4,4},
		{7,5,7,5,7},{7,5,7,4,7},{7,5,7,5,5},{3,5,3,5,3},
		{7,1,1,1,7},{3,5,5,5,3},{7,1,7,1,7},{7,1,7,1,1}
	};
	int d, row, col;
	for (d = 0; d < 8; d++) {
		unsigned nib = (v >> ((7 - d) * 4)) & 0xF;
		int dx = x0 + d * 8;
		for (row = 0; row < 5; row++)
			for (col = 0; col < 3; col++)
				if (f[nib][row] & (1 << col))
					xbox_dx8_clear_rect(dx + col * 2, y0 + row * 2, 2, 2, 0xffffffff);
	}
}

/* ============== Method 1: aliased VRAM render target (Phase 1) ==============
 * gpu.vram is now physically-contiguous WC memory (xbox_vram_alloc, called from
 * gpulib's map_vram). We wrap gpu.vram's phys addr in an X1R5G5B5 render target,
 * so the SAME 1MB is gpu.vram + framebuffer + texture source (proven in the RTT
 * spike, see ps1-dx8-rtt-spike). xbox_dx8_vram_attach is called by the glue once
 * gpu.vram exists. Phase 1 stands it up; Phase 2 redirects geometry/display. */
extern "C" void *xbox_vram_alloc(unsigned int size)
{
	/* contiguous + write-combined. MUST zero it: gpulib's old calloc path zeroed
	 * VRAM, so unwritten regions were black; MmAllocateContiguousMemoryEx returns
	 * UNINITIALIZED memory -> 2D screens that don't fully paint the framebuffer
	 * showed that garbage (texture-noise bands on load screens). */
	void *p = MmAllocateContiguousMemoryEx(size, 0x00001000, 0x07FFFFFF, 0x1000,
	                                       PAGE_READWRITE | PAGE_WRITECOMBINE);
	if (p) ZeroMemory(p, size);
	return p;
}

static IDirect3DTexture8   g_vram_rt;        /* header storage (we own it) */
static IDirect3DSurface8  *g_vram_rt_surf;   /* RT surface == the gpu.vram region */
static unsigned int g_vram_rt_phys;          /* phys addr of gpu.vram (0 = not attached) */

/* wrap gpu.vram's (post-guard/align) phys address in an X1R5G5B5 render target +
 * texture, so the GPU can render into and sample the very bytes gpulib uses. */
extern "C" void xbox_dx8_vram_attach(void *vram_ptr)
{
	if (g_vram_rt_surf || !vram_ptr) return;
	g_vram_rt_phys = (unsigned)MmGetPhysicalAddress(vram_ptr);
	XGSetTextureHeader(1024, 512, 1, 0, D3DFMT_LIN_X1R5G5B5, D3DPOOL_DEFAULT,
	                   &g_vram_rt, (UINT)g_vram_rt_phys, 1024 * 2);
	g_vram_rt.GetSurfaceLevel(0, &g_vram_rt_surf);
}
extern "C" unsigned int xbox_dx8_vram_rt_phys(void) { return g_vram_rt_phys; }  /* DIAG */

/* Phase-1 sanity: blit the aliased RT (= gpu.vram) into a bottom-right corner so
 * we can SEE that the alias holds the game's uploaded VRAM. Colors are R/B-swapped
 * here (RT samples as Xbox ARGB-order, gpu.vram is PS1 BGR) -- fixed in Phase 2. */
extern "C" void xbox_dx8_vram_preview(void)
{
	DXVT q[6];
	float L = 0, T = 0, R = 640, B = 320;   /* DIAG: full VRAM (1024x512) across the top */
	if (!g_vram_rt_surf) return;
	make_blit_quad(q, L, T, R, B, 0, 0, 1024, 512);
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetTexture(0, &g_vram_rt);
	g_dev->SetVertexShader(FVF_TEX);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
	g_dev->SetTexture(0, NULL);
}

/* ============================ DIAGNOSTIC OVERLAY ============================
 * A batched on-screen panel of per-frame counters for tuning the fast path. All
 * dots accumulate into one vertex buffer -> ONE DrawPrimitiveUP (so the overlay
 * itself costs ~1 draw call, not hundreds of Clears, and barely perturbs the FPS
 * it reports). Per-frame glue stats arrive via xbox_dx8_set_diag(); FPS, draw-call
 * count and limiter spin are measured here. */
extern "C" unsigned int xbox_fl_spin_ms;   /* cumulative busy-spin ms (xbox_frametime.c) */

static int g_diag_prims, g_diag_tex, g_diag_hit, g_diag_miss, g_diag_upl, g_diag_gpu, g_diag_pms;
static unsigned g_prs_us, g_flp_us;   /* DIAG: present-copy (comp->bb quad) + Present()/flip times, microseconds */
static unsigned g_cpu_us;             /* DIAG: CPU work between presents (emu + GP0 render), idle removed, us */
/* DIAG: the per-frame timings jitter at 60Hz and are unreadable; show 500ms AVERAGES instead. */
static unsigned g_cpu_avg, g_prs_avg, g_flp_avg, g_gpu_avg, g_spu_avg;
static unsigned g_lrc_avg, g_geo_avg, g_rtf_avg, g_pad_avg;   /* checkpoint breakdown: lightrec / geometry / 2nd-pass / pad-reads */
static unsigned g_rtf_us;                     /* rt_flush (2nd VRAM-RT pass) us this frame */
extern "C" unsigned int xbox_spu_us_frame;   /* SPU-mix us/frame (dfsound do_samples), read+reset here */
extern "C" unsigned g_geom_us;               /* renderer/geometry us this frame (xbox_gpu_dx8_glue.c) */
extern "C" unsigned g_pad_reads;             /* PAD1_readPort calls this frame (xbox_input.c) */
extern "C" void xbox_dx8_set_diag(int prims, int tex, int hit, int miss, int upl, int gpu_pct, int palmiss)
{ g_diag_prims = prims; g_diag_tex = tex; g_diag_hit = hit; g_diag_miss = miss; g_diag_upl = upl; g_diag_gpu = gpu_pct; g_diag_pms = palmiss; }

/* While debugging, L3 selects status alone, performance or memory. */
static int g_overlay_mode;
extern "C" void xbox_dx8_overlay(int mode) { g_overlay_mode = (mode < 0 || mode > 2) ? 0 : mode; }
extern "C" void xbox_dx8_overlay_cycle(void)
{
	if (xbox_debug_overlay_enabled()) g_overlay_mode = (g_overlay_mode + 1) % 3;
}

static PaceMeter g_pace;

/* 3x5 dot font. bit0=left column, bit1=mid, bit2=right; 5 rows top->bottom. */
static const char DFONT_CHARS[] = "0123456789FPSRMTEXHIDWULNCAO:/%VYGBJ.K-";
static const unsigned char DFONT[][5] = {
	{7,5,5,5,7},{2,3,2,2,7},{7,4,7,1,7},{7,4,7,4,7},{5,5,7,4,4}, /* 0-4 */
	{7,1,7,4,7},{7,1,7,5,7},{7,4,4,4,4},{7,5,7,5,7},{7,5,7,4,7}, /* 5-9 */
	{7,1,7,1,1}, /* F */ {7,5,7,1,1}, /* P */ {7,1,7,4,7}, /* S */
	{7,5,7,3,5}, /* R */ {5,7,5,5,5}, /* M */ {7,2,2,2,2}, /* T */
	{7,1,7,1,7}, /* E */ {5,5,2,5,5}, /* X */ {5,5,7,5,5}, /* H */
	{7,2,2,2,7}, /* I */ {3,5,5,5,3}, /* D */ {5,5,5,7,5}, /* W */
	{5,5,5,5,7}, /* U */ {1,1,1,1,7}, /* L */ {5,7,7,7,5}, /* N */
	{7,1,1,1,7}, /* C */ {7,5,7,5,5}, /* A */ {7,5,5,5,7}, /* O */
	{0,2,0,2,0}, /* : */ {4,4,2,1,1}, /* / */ {5,4,2,1,5}, /* % */
	{5,5,5,5,2}, /* V */ {5,5,2,2,2}, /* Y */ {7,1,5,5,7}, /* G */ {3,5,3,5,3}, /* B */
	{7,4,4,5,7}, /* J */ {0,0,0,0,2}, /* . */ {5,5,3,5,5}, /* K */ {0,0,7,0,0} /* - */
};

#ifdef PSX_PROFILE
/* Match the launcher's pre-transformed quads. Don't depend on the game's
 * projection or the VRAM replay shader when placing the HUD. */
struct OverlayVertex { float x, y, z, rhw; DWORD color; };
#define FVF_OVERLAY (D3DFVF_XYZRHW | D3DFVF_DIFFUSE)
#else
typedef DXV OverlayVertex;
#define FVF_OVERLAY FVF_GEOM
#endif
static OverlayVertex g_ov[8192];
static int  g_ov_n;
static void ov_rect(float x, float y, float w, float h, DWORD c)
{
	OverlayVertex *q;
	if (g_ov_n + 6 > 8192) return;
	q = &g_ov[g_ov_n];
#ifdef PSX_PROFILE
	q[0].rhw = q[1].rhw = q[2].rhw = q[5].rhw = 1.0f;
#endif
	q[0].x = x;     q[0].y = y;     q[0].z = 0; q[0].color = c;
	q[1].x = x + w; q[1].y = y;     q[1].z = 0; q[1].color = c;
	q[2].x = x + w; q[2].y = y + h; q[2].z = 0; q[2].color = c;
	q[3] = q[0]; q[4] = q[2];
	q[5].x = x;     q[5].y = y + h; q[5].z = 0; q[5].color = c;
	g_ov_n += 6;
}
/* overlay pixel scale: 1 @ 480-line, 2 @ 720, 3 @ 1080 -> ~constant on-screen size
 * regardless of backbuffer resolution. All overlay metrics derive from this so the
 * panels scale + reposition with g_fb_w/g_fb_h (resolution + aspect aware). */
static int ov_scale(void) { int s = g_fb_h / 360; return s < 1 ? 1 : s; }
static void ov_text(int x, int y, const char *s, DWORD c, int size = 2)
{
	int i, j, row, col, cell = size * ov_scale(), adv = 4 * cell;
	for (i = 0; s[i]; i++) {
		int gi = (int)(sizeof(DFONT_CHARS) - 1);   /* default: past end -> blank */
		for (j = 0; DFONT_CHARS[j]; j++) if (DFONT_CHARS[j] == s[i]) { gi = j; break; }
		if (s[i] == ' ' || gi >= (int)(sizeof(DFONT_CHARS) - 1)) continue;
		for (row = 0; row < 5; row++)
			for (col = 0; col < 3; col++)
				if (DFONT[gi][row] & (1 << col))
					ov_rect((float)(x + i*adv + col*cell), (float)(y + row*cell),
					        (float)cell, (float)cell, c);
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
	int adv = 8 * ov_scale();
	ov_text(x, y, label, 0xffb0b0b0);
	ov_u2s(val, num);
	ov_text(x + 4*adv, y, num, c);   /* value after the 3-char label + 1 gap */
}
/* emit the accumulated overlay quads as one draw call. darken = multiply the
 * frame by the quad color (dest * color) instead of replacing it. */
static void ov_flush(int darken = 0)
{
	if (g_ov_n <= 0) return;
#ifdef PSX_PROFILE
	/* Explicitly select diffuse on the flip surface, even after a textured quad. */
	g_dev->SetTexture(0, NULL);
	g_dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
#else
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_DISABLE);
#endif
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, darken ? TRUE : FALSE);
	if (darken) {
		g_dev->SetRenderState(D3DRS_BLENDOP,   D3DBLENDOP_ADD);
		g_dev->SetRenderState(D3DRS_SRCBLEND,  D3DBLEND_ZERO);
		g_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
	}
	g_dev->SetVertexShader(FVF_OVERLAY);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_ov_n / 3, g_ov, sizeof(OverlayVertex));
	if (darken) g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_ov_n = 0;
	g_bmode = -1; g_bslot = -1; g_bblend = 0;   /* force next batch to re-apply states */
	invalidate_state_cache();
}

/* ---- atlas on expanded consoles, resident 3x5 font on stock ----
 * Legible proportional text for the memory page. Glyph quads (DXVT = XYZRHW textured,
 * same as the GUI texvert) batch into g_otv[], flushed once via oflush() with the atlas
 * bound + standard alpha blend. NO float->int casts (RXDK has no __ftol2_sse). */
extern "C" IDirect3DTexture8    *xbox_gui_font_tex(void);
extern "C" const unsigned short *xbox_gui_font_adv(void);
#define AF_CELL  64
#define AF_COLS  16
#define AF_EM    36
#define AF_MID   33
#define AF_TRACK 105
static DXVT g_otv[3072];   /* textured glyph verts (6/glyph) */
static int  g_otn;
static void otext(int x, int y, const char *s, int height, DWORD c)
{
	if (!xbox_gui_font_tex()) {
		/* Longest field is MEMORY 128M. Reserve a full 12 glyphs
		 * before starting a field so a batch never clips its tail. */
		if (g_ov_n + 12 * 15 * 6 > (int)(sizeof(g_ov)/sizeof(g_ov[0]))) ov_flush();
		ov_text(x, y, s, c, 2);
		return;
	}
	const unsigned short *adv = xbox_gui_font_adv();
	float scale = (float)height / (float)AF_EM;
	float cell  = (float)AF_CELL * scale;
	float penX  = (float)x;
	float topY  = (float)y + (float)height * 0.5f - (float)AF_MID * scale;
	if (!adv) return;
	for (; *s; s++) {
		int ci = (int)(unsigned char)*s - 32;
		if (ci < 0 || ci > 94) ci = '?' - 32;
		if (*s != ' ' && g_otn + 6 <= (int)(sizeof(g_otv)/sizeof(g_otv[0]))) {
			int col = ci % AF_COLS, row = ci / AF_COLS;
			float u0 = (float)(col * AF_CELL), v0 = (float)(row * AF_CELL);
			float L = penX - 0.5f, R = penX + cell - 0.5f, T = topY - 0.5f, B = topY + cell - 0.5f;
			DXVT *q = &g_otv[g_otn];
			q[0].x=L; q[0].y=T; q[0].z=0; q[0].rhw=1; q[0].color=c; q[0].u=u0;           q[0].v=v0;
			q[1].x=R; q[1].y=T; q[1].z=0; q[1].rhw=1; q[1].color=c; q[1].u=u0+AF_CELL;   q[1].v=v0;
			q[2].x=R; q[2].y=B; q[2].z=0; q[2].rhw=1; q[2].color=c; q[2].u=u0+AF_CELL;   q[2].v=v0+AF_CELL;
			q[3]=q[0]; q[4]=q[2];
			q[5].x=L; q[5].y=B; q[5].z=0; q[5].rhw=1; q[5].color=c; q[5].u=u0;           q[5].v=v0+AF_CELL;
			g_otn += 6;
		}
		penX += (float)adv[ci] / 16.0f * scale * (float)AF_TRACK / 100.0f;
	}
}
static void oflush(void)
{
	IDirect3DTexture8 *font = xbox_gui_font_tex();
	if (!font) { g_otn = 0; ov_flush(); return; }
	if (g_otn <= 0) return;
	g_dev->SetTexture(0, font);
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP,   D3DTOP_MODULATE);   /* glyph * tint */
	g_dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
	g_dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAOP,   D3DTOP_MODULATE);
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
	g_dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_LINEAR);
	g_dev->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_LINEAR);
	g_dev->SetTextureStageState(0, D3DTSS_ADDRESSU,  D3DTADDRESS_CLAMP);
	g_dev->SetTextureStageState(0, D3DTSS_ADDRESSV,  D3DTADDRESS_CLAMP);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	g_dev->SetRenderState(D3DRS_SRCBLEND,  D3DBLEND_SRCALPHA);     /* font is straight (non-premul) alpha */
	g_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
	g_dev->SetVertexShader(FVF_TEX);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_otn / 3, g_otv, sizeof(DXVT));
	g_otn = 0;
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetTexture(0, NULL);
	g_bmode = -1; g_bslot = -1; g_bblend = 0;   /* force next batch to re-apply states */
	invalidate_state_cache();
}

/* Status stays visible across panel changes while Debug Overlay is on. */
extern "C" int g_reset_hold_ms;   /* DIAG (xbox_input.c): reset-combo hold in ms */

static void draw_corner(void)
{
	MEMORYSTATUS ms;
	int S = ov_scale();
	unsigned usedmb;
#ifdef PSX_PROFILE
	/* Keep controls inside the title-safe region on a CRT. */
	int px = g_img_x + g_img_w - g_img_w/14 - 180*S;
	int py = g_img_y + g_img_h/14;
	int tx = px + 6*S, ty = py + 6*S;
#else
	int dy = 12 * S, adv = 8 * S;
	int mx = g_img_w / 40, my = g_img_h / 40;
	int pw = 11 * adv;
	int px = xbox_dx8_img_x() + g_img_w - mx - pw;
	int py = g_img_y + my;
	int tx = px + 3 * S, ty = py + 3 * S;
#endif
	GlobalMemoryStatus(&ms);
	usedmb = (unsigned)((ms.dwTotalPhys - ms.dwAvailPhys) >> 20);
#ifdef XP_PROBE
	if (xp_recording) xp_note_memory((unsigned)(ms.dwAvailPhys >> 10));
#endif
	g_ov_n = 0;
#ifdef PSX_PROFILE
	{
		char num[12];
		DWORD accent = xp_error ? 0xffff6753 : xp_recording ? 0xffffbf47 : 0xff55f0bf;
		unsigned progress = xp_done > XP_CAPACITY ? XP_CAPACITY : xp_done;
		ov_rect((float)px, (float)py, (float)(180*S), (float)(63*S), 0xff101824);
		ov_rect((float)px, (float)py, (float)(3*S), (float)(63*S), accent);
		ov_text(tx, ty, xp_error ? "ERROR" : xp_recording ? "REC" : xp_file ? "SAVED" : "READY", accent, 3);
		if (xp_recording) {
			int advance = xp_done < 10 ? 1 : xp_done < 100 ? 2 : 3;
			ov_u2s(xp_done, num);
			ov_text(tx + 5*12*S, ty, num, 0xffffffff, 3);
			ov_text(tx + (5+advance)*12*S, ty, "/", 0xffa9bed4, 3);
			ov_u2s(XP_CAPACITY, num);
			ov_text(tx + (6+advance)*12*S, ty, num, 0xffffffff, 3);
			ov_rect((float)tx, (float)(ty+18*S), (float)(168*S), (float)(3*S), 0xff465569);
			if (progress) ov_rect((float)tx, (float)(ty+18*S),
			                      (float)(168*S*progress/XP_CAPACITY), (float)(3*S), accent);
		} else if (xp_error) {
			ov_u2s(xp_error, num);
			ov_text(tx + 6*12*S, ty, num, 0xffffffff, 3);
		} else if (xp_file) {
			char drive[3] = {xp_drive, ':', 0};
			ov_text(tx + 6*12*S, ty, drive, 0xffffffff, 3);
			ov_u2s(10000 + xp_file, num);  /* retain the four digits on disk */
			ov_text(tx + 8*12*S, ty, num + 1, 0xffffffff, 3);
		}
		ov_text(tx, ty+25*S, g_overlay_mode == 1 ? "L3 PERF" : g_overlay_mode == 2 ? "L3 MEM" : "L3 INFO", 0xffffffff);
		ov_text(tx+72*S, ty+25*S, xp_recording ? "R3 STOP" : "R3 REC", 0xffffffff);
#ifdef XP_GENERAL
        ov_text(tx+143*S, ty+25*S, xp_run_mode==2 ? "WAIT" : xp_run_mode==1 ? "FAST" : "BASE", accent);
#elif defined(XP_COMBINED)
		ov_text(tx+143*S, ty+25*S, xp_small_pool ? "256" : "1024", accent);
#else
		ov_text(tx+148*S, ty+25*S, "V4", accent);
#endif
		if (xp_error && xp_io_stage) {
			char drive[3] = {xp_drive, ':', 0};
			ov_text(tx, ty+43*S, drive, accent);
			ov_text(tx+16*S, ty+43*S, xp_io_stage, 0xffffffff);
			ov_u2s(xp_io_error, num);
			ov_text(tx+64*S, ty+43*S, num, accent);
		} else {
			ov_row(tx, ty+43*S, "FPS", g_pace.fps, 0xff98daff);
			ov_row(tx+56*S, ty+43*S, "VBL", g_pace.vbl, 0xff98daff);
			ov_row(tx+112*S, ty+43*S, "RAM", usedmb, 0xff98daff);
		}
		if (g_overlay_mode == 1) {
#ifdef XP_PROBE
			ov_rect((float)px, (float)(py+63*S), (float)(180*S), (float)(41*S), 0xff101824);
#else
			ov_rect((float)px, (float)(py+63*S), (float)(180*S), (float)(29*S), 0xff101824);
#endif
			ov_row(tx, ty+59*S, "LRC", xp_lr_avg, 0xff70e0ff);
			ov_row(tx+88*S, ty+59*S, "CPU", xp_cpu_percent, 0xff70e0ff);
			ov_row(tx, ty+71*S, "CMP", xp_jit_avg, 0xffffb060);
#ifdef XP_PROBE
			ov_row(tx+88*S, ty+71*S, "RES", xp_bb_height ? xp_bb_height : g_fb_h, 0xff70e0ff);
			ov_row(tx, ty+83*S, "PGX", g_pgxp_mode, g_pgxp_mode == (int)xp_pgxp_requested ? 0xff98daff : 0xffff6753);
			ov_row(tx+88*S, ty+83*S, "FRE", (unsigned)(ms.dwAvailPhys >> 10), 0xff98daff);
#endif
		}
	}
#else
	ov_rect((float)px, (float)py, (float)pw, (float)(6*dy + 6*S), 0xff101018);
	ov_row(tx, ty + 0*dy, "FPS", g_pace.fps, g_pace.fps >= 55 ? 0xff00ff00 : 0xffffc000);
	ov_row(tx, ty + 1*dy, "RAM", usedmb,      0xff00ffff);   /* MB in use */
	ov_row(tx, ty + 2*dy, "RES", (unsigned)g_fb_w, 0xffffd040); /* backbuffer width: 640 SD / 1280 720p / 1920 1080i */
	ov_row(tx, ty + 3*dy, "VM",  (unsigned)g_req_vmode, 0xffff80ff); /* requested mode from cfg: 0 SD / 1 720p / 2 1080i */
	ov_row(tx, ty + 4*dy, "VF",  (unsigned)g_vf_bits, 0xff80c0ff);   /* HD support: 1=480p 2=720p 4=1080i 8=wide (0/1 = SD-only cable) */
	ov_row(tx, ty + 5*dy, "RST", (unsigned)g_reset_hold_ms, g_reset_hold_ms > 0 ? 0xff40ff40 : 0xff406040); /* reset-combo hold ms */
#endif
	ov_flush();
}
static void draw_overlay(int flush_count, unsigned spin_ms)
{
	int S = ov_scale(), dy = 12 * S, adv = 8 * S;
#ifdef PSX_PROFILE
	int mx = g_img_w / 14, my = g_img_h / 14;
#else
	int mx = g_img_w / 40, my = g_img_h / 40;
#endif
#ifdef PSX_PROFILE
	int px = g_img_x + mx, py = g_img_y + my;
#else
	int px = xbox_dx8_img_x() + mx, py = g_img_y + my;
#endif      /* top-left of the picture + inset */
	int x = px + 3 * S, y = py + 3 * S;
	g_ov_n = 0;
	ov_rect((float)px, (float)py, (float)(14*adv), (float)(20*dy + 6*S), 0xff101018);   /* panel backdrop */
	ov_row(x, y + 0*dy, "FPS", g_pace.fps,            g_pace.fps >= 55 ? 0xff00ff00 : 0xffffc000);
	ov_row(x, y + 1*dy, "CPU", g_cpu_avg,              0xff00ff90);   /* CPU work/frame us, 500ms avg (grows = bandwidth-bound) */
	ov_row(x, y + 2*dy, "RND", g_gpu_avg,              g_gpu_avg >= 50 ? 0xffff5050 : 0xff00ffff); /* renderer %% of frame, avg */
	ov_row(x, y + 3*dy, "PRS", g_prs_avg,              0xff60ffd0);   /* present copy (comp->bb quad) us, avg */
	ov_row(x, y + 4*dy, "FLP", g_flp_avg,              0xffb080ff);   /* Present()/flip us, avg (vblank wait) */
	ov_row(x, y + 5*dy, "PRM", (unsigned)g_diag_prims, 0xffffffff);
	ov_row(x, y + 6*dy, "TEX", (unsigned)g_diag_tex,   0xffffffff);
	ov_row(x, y + 7*dy, "HIT", (unsigned)g_diag_hit,   0xff80ff80);
	ov_row(x, y + 8*dy, "MIS", (unsigned)g_diag_miss,  0xffff5050);   /* index/decode misses */
	ov_row(x, y + 9*dy, "PMS", (unsigned)g_diag_pms,   0xffff50c0);   /* palette-refill misses */
	ov_row(x, y +10*dy, "DRW", (unsigned)flush_count,  0xffffff00);   /* GPU draw calls/frame */
	ov_row(x, y +11*dy, "UPL", (unsigned)g_diag_upl,   0xffff8000);   /* unified-feed blits */
	ov_row(x, y +12*dy, "SPN", spin_ms,                0xff40c0ff);   /* limiter headroom ms */
	ov_row(x, y +13*dy, "SLT", (unsigned)(g_idxpool_n > 0 ? g_idxpool_n : g_texpool_n), 0xffa0a0a0); /* cache slots (P8 if active) */
	ov_row(x, y +14*dy, "SPU", g_spu_avg, g_spu_avg >= 2000 ? 0xffff5050 : 0xffffa030); /* dfsound do_samples() mix us/frame, avg (red = heavy; hardware-SPU offload target) */
	/* ---- checkpoint breakdown: where the between-presents CPU goes (CPU = REM + GEO) + the 2nd pass + pad polls ---- */
	ov_row(x, y +15*dy, "REM", g_lrc_avg,             0xff00ff90);   /* residual us/frame including callbacks (cpu - geometry) */
	ov_row(x, y +16*dy, "GEO", g_geo_avg,             0xff60c0ff);   /* 1st-pass geometry/renderer us/frame */
	ov_row(x, y +17*dy, "RTF", g_rtf_avg, g_rtf_avg >= 2000 ? 0xffff5050 : 0xffc060ff); /* 2nd VRAM-RT pass us/frame (red = heavy) */
	ov_row(x, y +18*dy, "PAD", g_pad_avg,             0xffa0a0a0);   /* PAD1_readPort calls/frame (poll rate) */
	ov_row(x, y +19*dy, "VS",  (unsigned)((g_rt_vs_tex && g_rt_vs_flat) ? 1 : 0), (g_rt_vs_tex && g_rt_vs_flat) ? 0xff00ff00 : 0xffff5050); /* DIAG: 1 = both RT vertex shaders built */
	ov_flush();
}

/* ---- MEMORY PAGE (overlay mode 2): itemized readout (+ bank bar, step 3b) ----
 * A SIZE-proportional breakdown, NOT a physical address map (the OS exposes only
 * total/used/free, not per-allocation placement). Atlas font for legible labels;
 * values are MB to 1 decimal. SYS = used - sum(itemized) absorbs kernel/heap/etc. */

extern "C" unsigned xbox_gui_vram_bytes(void);

/* bytes -> "X.Y" MB string (integer math; RXDK has no __ftol2_sse) */
static void fmt_mb1(unsigned bytes, char *out)
{
	unsigned mb10 = (unsigned)(((unsigned long long)bytes * 10u) >> 20);   /* bytes*10 / 1MB */
	int n;
	ov_u2s(mb10 / 10u, out);
	for (n = 0; out[n]; n++) ;
	out[n++] = '.';
	out[n++] = (char)('0' + (mb10 % 10u));
	out[n]   = 0;
}

/* category band colours (number row + matching bar segment in step 3b) */
#define COL_PS1  0xff6090ff
#define COL_JIT  0xffff8040
#define COL_TEX  0xff40d0a0
#define COL_RT   0xffc060ff
#define COL_BUF  0xffd0d040
#define COL_PGXP 0xffff60a0
#define COL_GUI  0xff80c0ff
#define COL_SYS  0xff909090
#define COL_FREE 0xff40ff40

extern "C" unsigned xbox_page_retries, xbox_page_misses;
static void draw_mem_overlay(void)
{
	MEMORYSTATUS ms;
	int S = ov_scale();
	int h  = 9 * S;            /* body cap height */
	int rh = 12 * S;           /* row pitch */
	int th = 12 * S;           /* title height */
	int valoff = xbox_gui_font_tex() ? h * 4 : 48 * S;        /* value column offset from the label */
#ifdef PSX_PROFILE
	int mx = g_img_w / 14, my = g_img_h / 14;
#else
	int mx = g_img_w / 40, my = g_img_h / 40;
#endif
#ifdef PSX_PROFILE
	int px = g_img_x + mx, py = g_img_y + my;
#else
	int px = xbox_dx8_img_x() + mx, py = g_img_y + my;
#endif
	int x  = px + 4 * S, y;
	int lx = x + h + 3*S;      /* label column (leaves a swatch column at x) */
	int vx = lx + valoff;      /* value column */
	int bw = 12 * S;           /* bank-bar width */
	int bx = vx + (xbox_gui_font_tex() ? h*3 : 80*S) + 6*S;   /* bar column (right of the values) */
	int cat_y0 = py + 6*S + th + 4*S + 3*rh + 3*S;   /* first category row Y */
	int panel_w = (bx + bw + 4*S) - px, panel_h = th + 8*S + 22*rh;
	char num[16];
	unsigned total, freeb, used, sys, sum;
	int upper = g_tex_upper;
	unsigned ps1  = (8u<<20) + 0x80000u + 0x10000u + 0x10000u;   /* RAM window + BIOS + psxP + psxH */
	unsigned jit  = 8u << 20;                                     /* CODE_BUFFER_SIZE */
	unsigned idx  = (unsigned)g_idxpool_n * (256u*256u*1u);
	unsigned fb   = (unsigned)g_texpool_n * (256u*256u*2u);
	unsigned pal  = (unsigned)g_palpool_n * 128u;                 /* P32 data (obj overhead -> SYS) */
	unsigned comp = (unsigned)g_fb_w * (unsigned)g_fb_h * 4u;
	unsigned rts  = (1024u*512u*2u) * ((g_frt!=0) + (g_frt_copy!=0) + (g_vram_tex!=0))
	              + (unsigned)g_page_w * g_fb_h * 4u * ((g_comp!=0) + (g_dbuf1!=0));
	unsigned swap = g_flip_count * comp;
	unsigned pbuf = 2u << 20;
	unsigned cbuf = (unsigned)(sizeof(g_rtcmd)+sizeof(g_rt_upbuf)+RT_VTX*sizeof(DXV)+RT_VTX*sizeof(DXVT));
	unsigned pgxp = xbox_pgxp_bytes();
	unsigned gui  = xbox_gui_vram_bytes();

	GlobalMemoryStatus(&ms);
	total = (unsigned)ms.dwTotalPhys;
	freeb = (unsigned)ms.dwAvailPhys;
	used  = total - freeb;
	sum   = ps1+jit+idx+fb+pal+rts+swap+pbuf+cbuf+pgxp+gui;
	sys   = (used > sum) ? used - sum : 0u;

	g_ov_n = 0;
	ov_rect((float)px, (float)py, (float)panel_w, (float)panel_h, 0xff101018);
	/* vertical bank bar: SIZE-proportional stack of the categories + a FREE band
	 * (green) at the bottom, scaled to total RAM. NOT a physical address map. */
	{
		int by = py + th + 12*S;
		int bh = 15 * rh;
		int i, n = 12;
		unsigned acc = 0;
		struct { unsigned b; DWORD c; } seg[12];
		seg[0].b=ps1; seg[0].c=COL_PS1;  seg[1].b=jit;  seg[1].c=COL_JIT;
		seg[2].b=idx; seg[2].c=COL_TEX;  seg[3].b=fb;   seg[3].c=COL_TEX;
		seg[4].b=pal; seg[4].c=COL_TEX;  seg[5].b=rts;  seg[5].c=COL_RT;
		seg[6].b=swap;seg[6].c=COL_RT;   seg[7].b=pbuf; seg[7].c=COL_BUF;
		seg[8].b=cbuf;seg[8].c=COL_BUF;  seg[9].b=pgxp; seg[9].c=COL_PGXP;
		seg[10].b=gui;seg[10].c=COL_GUI; seg[11].b=sys; seg[11].c=COL_SYS;
		ov_rect((float)(bx-S), (float)(by-S), (float)(bw+2*S), (float)(bh+2*S), 0xff404048); /* frame */
		for (i = 0; i < n && total; i++) {
			int y0 = by + (int)(((unsigned long long)acc * (unsigned)bh) / total);
			int y1;
			acc += seg[i].b;
			y1 = by + (int)(((unsigned long long)acc * (unsigned)bh) / total);
			if (y1 > y0) ov_rect((float)bx, (float)y0, (float)bw, (float)(y1 - y0), seg[i].c);
		}
		if (total) {   /* FREE band: from the used mark down to the bar bottom */
			int y0 = by + (int)(((unsigned long long)used * (unsigned)bh) / total);
			if (by + bh > y0) ov_rect((float)bx, (float)y0, (float)bw, (float)(by + bh - y0), COL_FREE);
		}
		/* 64MB divider = the two theoretical banks (only on 128MB; on 64MB the bar IS one bank) */
		if (total > (96u<<20)) {
			int yd = by + (int)(((unsigned long long)(64u<<20) * (unsigned)bh) / total);
			ov_rect((float)(bx - 2*S), (float)yd, (float)(bw + 4*S), (float)S, 0xffffffff);
		}
		/* colour index: a swatch per category row, matching its bar segment */
		for (i = 0; i < n; i++)
			ov_rect((float)x, (float)(cat_y0 + i*rh), (float)h, (float)h, seg[i].c);
	}
	ov_flush();

	g_otn = 0;
	y = py + 6 * S;
	otext(x, y, upper ? "MEMORY 128M" : "MEMORY 64M", th, 0xffffffff);
	y += th + 4*S;
#define MROW(lbl, b, col) do { otext(lx, y, (lbl), h, 0xffb0b0b0); fmt_mb1((b), num); \
                               otext(vx, y, num, h, (col)); y += rh; } while (0)
	MROW("TOTAL", total, 0xffffd040);
	MROW("USED",  used,  0xff00ffff);
	MROW("FREE",  freeb, freeb < (3u<<20) ? 0xffff5050 : COL_FREE);
	y = cat_y0;
	MROW("PS1",   ps1,  COL_PS1);
	MROW("JIT",   jit,  COL_JIT);
	MROW("INDEX", idx,  COL_TEX);
	MROW("FB",    fb,   COL_TEX);
	MROW("PAL",   pal,  COL_TEX);
	MROW("RT",    rts,  COL_RT);
	MROW("SWAP",  swap, COL_RT);
	MROW("PUSH",  pbuf, COL_BUF);
	MROW("CMD",   cbuf, COL_BUF);
	MROW("PGXP",  pgxp, COL_PGXP);
	MROW("GUI",   gui,  COL_GUI);
	MROW("SYS",   sys,  COL_SYS);
#undef MROW
	/* Count complete renderable pages, plus display readback retries and
	 * copies where the CPU pixels could not be recovered. */
	unsigned pages = (g_comp != 0) + (g_dbuf1 != 0);
	otext(lx, y, "PAGES", h, 0xffb0b0b0);
	ov_u2s(pages, num);
	otext(vx, y, num, h, pages == 2 ? COL_FREE : 0xffffbf47);
	y += rh;
	otext(lx, y, "FLIP", h, 0xffb0b0b0);
	ov_u2s(g_flip_count, num);
	otext(vx, y, num, h, 0xff98daff);
	y += rh;
	otext(lx, y, "RETRY", h, 0xffb0b0b0);
	ov_u2s(xbox_page_retries, num);
	otext(vx, y, num, h, 0xff98daff);
	y += rh;
	otext(lx, y, "MISS", h, 0xffb0b0b0);
	ov_u2s(xbox_page_misses, num);
	otext(vx, y, num, h, xbox_page_misses ? 0xffffbf47 : COL_FREE);
	y += rh;
	otext(lx, y, "ROWS", h, 0xffb0b0b0);
	ov_u2s(row_completed, num);
	otext(vx, y, num, h, 0xff98daff);
	y += rh;
	otext(lx, y, "FAIL", h, 0xffb0b0b0);
	ov_u2s(row_attempts - row_completed, num);
	otext(vx, y, num, h, row_attempts != row_completed ? 0xffffbf47 : COL_FREE);
	oflush();
}

/* ===================== P8 + PALETTE MECHANISM SPIKE =====================
 * Validate swizzled D3DFMT_P8 + hardware palette + normalized UVs in isolation
 * before reworking the texture cache. Draws a 16x16 grid of distinct palette
 * colors (256 indices) as a quad on the right. Correct ordered grid = swizzle +
 * palette + UVs all work. Scrambled cells = swizzle wrong. Wrong colors = palette
 * format wrong. Toggle with g_p8_spike. */
static int g_p8_spike = 0;   /* validated -> off (real paletted cache below) */
static IDirect3DTexture8 *g_p8tex;
static D3DPalette        *g_p8pal;
static void p8_spike_init(void)
{
	D3DLOCKED_RECT lr; D3DCOLOR *pe; int x, y, i;
	static unsigned char lin[256 * 256];
	if (g_p8tex || !g_dev) return;
	if (FAILED(g_dev->CreateTexture(256, 256, 1, 0, D3DFMT_P8, D3DPOOL_DEFAULT, &g_p8tex))) { g_p8tex = 0; return; }
	if (FAILED(g_dev->CreatePalette(D3DPALETTE_256, &g_p8pal))) { g_p8pal = 0; return; }
	if (SUCCEEDED(g_p8pal->Lock(&pe, 0))) {
		for (i = 0; i < 256; i++)
			pe[i] = 0xff000000u | ((unsigned)((i & 15) * 17) << 16) | ((unsigned)((i >> 4) * 17) << 8) | 0x80u;
		g_p8pal->Unlock();
	}
	for (y = 0; y < 256; y++)
		for (x = 0; x < 256; x++)
			lin[y * 256 + x] = (unsigned char)(((x >> 4) & 15) | (((y >> 4) & 15) << 4));   /* 16x16 cells, index 0..255 */
	if (SUCCEEDED(g_p8tex->LockRect(0, &lr, NULL, 0))) {
		XGSwizzleRect(lin, 256, NULL, lr.pBits, 256, 256, NULL, 1);   /* linear -> swizzled, 1 byte/texel */
		g_p8tex->UnlockRect(0);
	}
}
static void p8_spike_draw(void)
{
	DXVT q[6];
	float L = 400, T = 40, R = 620, B = 260;
	if (!g_p8tex) p8_spike_init();
	if (!g_p8tex || !g_p8pal) return;
	make_blit_quad(q, L, T, R, B, 0, 0, 1, 1);
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetPalette(0, g_p8pal);
	g_dev->SetTexture(0, g_p8tex);
	g_dev->SetVertexShader(FVF_TEX);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
	g_dev->SetPalette(0, NULL);
	g_dev->SetTexture(0, NULL);
	invalidate_state_cache();
}

#include "xbox_fmv24.h"
/* Replay has finished with g_vram_tex. Convert directly into its locked
 * subregion before drawing the normal FMV quad, without a 1 MiB copy. */
static void present_fmv_quad(const unsigned short *vram, int sx, int sy, int w, int h)
{
	D3DLOCKED_RECT lr; DXVT q[6];
	if (!g_dev || !g_vram_tex || !vram || w <= 0 || h <= 0) return;
	if (w > 1024) w = 1024;
	if (h > 512)  h = 512;
	if (FAILED(g_vram_tex->LockRect(0, &lr, NULL, 0))) return;
#ifdef XP_PROBE
	XP_ADD(upload_bytes, w * h * 2);
#endif
	fmv24_unpack(vram, sx, sy, w, h, lr.pBits, lr.Pitch);
	g_vram_tex->UnlockRect(0);
	{
	float x0 = (float)g_img_x, x1 = (float)(g_img_x + g_img_w);
	float y0 = (float)g_img_y, y1 = (float)(g_img_y + g_img_h);
	make_blit_quad(q, x0, y0, x1, y1, 0, 0, (float)w, (float)h);
	}
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_LINEAR);
	g_dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_LINEAR);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetTexture(0, g_vram_tex);
	g_dev->SetVertexShader(FVF_TEX);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
	g_dev->SetTexture(0, NULL);
	invalidate_state_cache();
}

/* Copy a display page at 1:1 with integer texel coordinates. Center compact
 * pages on the physical flip surface only. This is the
 * present path (vs CopyRects, which can't involve the active render target on Xbox) and it
 * matches how the GUI reaches the screen (draw + flip), so interlaced 1080i behaves too. */
static void draw_band_quad(int band, int dest_x)
{
	DXVT q[6];
#ifdef XP_PROBE
    XP_ADD(band_pixels, g_page_w * g_fb_h);
#endif
	float W = (float)g_page_w, H = (float)g_fb_h;
	/* LIN texture -> TEXEL UVs (0..w, 0..h), not normalized. */
	make_blit_quad(q, (float)dest_x, 0, (float)dest_x + W, H, 0, 0, W, H);
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
	g_dev->SetTextureStageState(0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
	g_dev->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_POINT);
	g_dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_POINT);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetTexture(0, band_tex(band));
	g_dev->SetVertexShader(FVF_TEX);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
	g_dev->SetTexture(0, NULL);
	invalidate_state_cache();
}

static void present_comp_quad(void) { draw_band_quad(front_band(), page_dest_x()); }

/* Use a separate linear strip so overlapping spans never alias. CopyRects
 * must not touch the active target. Leave draw and present selection alone. */
extern "C" int xbox_dx8_move_row(int band, int sx, int dx, int y, int w, int h)
{
	++row_attempts;
	if (!g_dev || !g_scene || !g_comp || !g_dbuf1 || band < 0 || band > 1 ||
	    sx < 0 || dx < 0 || y < 0 || w <= 0 || h <= 0 || h > DX8_STRIP_ROWS ||
	    sx + w > g_page_w || dx + w > g_page_w || y + h > g_fb_h) return 0;
	if (!g_row_stage && FAILED(g_dev->CreateImageSurface(g_page_w, DX8_STRIP_ROWS,
	                              D3DFMT_LIN_A8R8G8B8, &g_row_stage))) return 0;
	RECT a = { sx, y, sx+w, y+h }, b = { 0, 0, w, h };
	POINT p = { 0, 0 }, q = { dx, y };
	flush_batch();
	g_dev->SetTexture(0, NULL);
	invalidate_state_cache();
	if (band == g_draw_band && FAILED(g_dev->SetRenderTarget(band_surf(1-band), NULL))) return 0;
	HRESULT hr = g_dev->CopyRects(band_surf(band), &a, 1, g_row_stage, &p);
	if (SUCCEEDED(hr)) hr = g_dev->CopyRects(g_row_stage, &b, 1, band_surf(band), &q);
	if (band == g_draw_band) g_dev->SetRenderTarget(band_surf(g_draw_band), NULL);
	if (SUCCEEDED(hr)) ++row_completed;
	return SUCCEEDED(hr);
}

/* Full-size copy between distinct, already allocated display textures.
 * Preserve the draw target and the front/back scheduling state. */
extern "C" int xbox_dx8_copy_band(int from, int to)
{
	if (!g_dev || !g_scene || !g_comp || !g_dbuf1 || from == to) return 0;
	flush_batch();
	g_dev->SetTexture(0, NULL);
	invalidate_state_cache();
	if (FAILED(g_dev->SetRenderTarget(band_surf(to), NULL))) return 0;
	draw_band_quad(from, 0);
	g_dev->SetRenderTarget(band_surf(g_draw_band), NULL);
	return 1;
}

/* DEBUG (NV-B2 validation): present the whole 1024x512 VRAM-RT instead of g_comp,
 * so we can SEE the rendered mirror on hardware (the PC F8 view's Xbox twin). */
static int g_show_rt = 0;   /* 1 = present the VRAM-RT (debug); 0 = normal display */
extern "C" void xbox_dx8_show_vram_rt(int on) { g_show_rt = on; }
static void present_rt_quad(void)
{
	DXVT q[6];
	float W = (float)g_fb_w, H = (float)g_fb_h;
	if (!g_frt) { present_comp_quad(); return; }
	make_blit_quad(q, 0, 0, W, H, 0, 0, 1024, 512);
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_POINT);
	g_dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_POINT);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetTexture(0, g_frt);
	g_dev->SetVertexShader(FVF_TEX);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
	g_dev->SetTexture(0, NULL);
	invalidate_state_cache();
}

/* GP0(80) VRAM-to-VRAM copy on the RENDERED content (the RT), since gpu.vram lacks
 * our rendered geometry. Two-step via g_frt_copy (a surface can't be both CopyRects
 * src and dst). Immediate -- neither g_frt nor g_frt_copy is the active RT here. */
extern "C" void xbox_dx8_rt_copy(int sx, int sy, int dx, int dy, int w, int h)
{
	RECT sr; POINT cp, dp;
	if (!g_frt_surf || !g_frt_copy_surf || w <= 0 || h <= 0) return;
	if (sx + w > 1024) w = 1024 - sx; if (sy + h > 512) h = 512 - sy;
	if (dx + w > 1024) w = 1024 - dx; if (dy + h > 512) h = 512 - dy;
	if (w <= 0 || h <= 0 || sx < 0 || sy < 0 || dx < 0 || dy < 0) return;
	sr.left = sx; sr.top = sy; sr.right = sx + w; sr.bottom = sy + h;
	cp.x = sx; cp.y = sy;   /* g_frt[src] -> g_frt_copy at the same location */
	if (FAILED(g_dev->CopyRects(g_frt_surf, &sr, 1, g_frt_copy_surf, &cp))) return;
	dp.x = dx; dp.y = dy;   /* g_frt_copy[src] -> g_frt[dst] */
	g_dev->CopyRects(g_frt_copy_surf, &sr, 1, g_frt_surf, &dp);
	rt_mark_dirty(dx, dy, dx + w, dy + h);
}

/* Cache only within a consecutive run of geometry in one native replay.
 * Uploads and feedback change the stage state independently. Never carry
 * pointers over a frame boundary, where slots may be released or reused. */
struct ReplayState {
	int textured;
	IDirect3DTexture8 *tex;
	D3DPalette *pal;
	ReplayState() { invalidate(); }
	void invalidate() { textured = -1; tex = NULL; pal = NULL; }
	void bind(int kind, IDirect3DTexture8 *next, D3DPalette *palette) {
		const int use_tex = kind != 0;
		if (textured != use_tex) {
			g_dev->SetTextureStageState(0, D3DTSS_COLOROP, use_tex ? D3DTOP_MODULATE2X : D3DTOP_DISABLE);
			g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, use_tex ? TRUE : FALSE);
		}
		if (kind == 2 && (!pal || pal != palette)) {
			g_dev->SetPalette(0, palette);
			pal = palette;
		}
		if (textured < 0 || tex != next) {
			g_dev->SetTexture(0, next);
			tex = next;
		}
		textured = use_tex;
	}
};

/* replay the frame's accumulated VRAM writes (geometry + fills + uploads) into the
 * persistent private VRAM-RT, in command order. */
static void rt_flush(int replay_geom)
{
	int i;
	DWORD cur_vs = 0;   /* track the bound RT shader to avoid redundant SetVertexShader */
    if (!g_frt_surf || replay_first(replay_geom) >= g_rtcmdn) {
        reset_replay();
        return;
    }
	/* pre-pass: stage all upload pixels into g_vram_tex once (avoids locking a DEFAULT
	 * texture mid render-loop). Overlapping same-region uploads resolve last-wins. */
	{
		if (g_rt_upn && g_vram_tex) {
			D3DLOCKED_RECT lr;
			if (SUCCEEDED(g_vram_tex->LockRect(0, &lr, NULL, 0))) {
				for (i = first_persist; i < g_rtcmdn; i = g_rtcmd[i].start) if (g_rtcmd[i].type == 2) {
					int r, uw = g_rtcmd[i].fw, uh = g_rtcmd[i].fh, ux = g_rtcmd[i].fx, uy = g_rtcmd[i].fy;
#ifdef XP_PROBE
					XP_ADD(upload_bytes, uw * uh * 2);
#endif
					for (r = 0; r < uh; r++)
						memcpy((char *)lr.pBits + (uy + r) * lr.Pitch + ux * 2,
						       g_rt_upbuf + g_rtcmd[i].bufoff + r * uw, uw * 2);
				}
				g_vram_tex->UnlockRect(0);
			}
		}
	}
	/* feedback write-back samples a SNAPSHOT of the RT (can't sample + render the same
	 * surface). CopyRects it now, while g_frt isn't the active render target. */
	if (replay_geom && g_frt_copy_surf) {
		FeedbackBounds fb;
		for (i = 0; i < g_rtcmdn && !fb.full; ++i) if (g_rtcmd[i].type == 4) {
			const DXVT *src = g_btex + g_rtcmd[i].start;
			for (int j = 0; j < g_rtcmd[i].count; ++j)
				fb.include(src[j].u, src[j].v);
		}
		/* Only type 4 samples the snapshot. Keep its UVs unchanged, even
		 * for disjoint sources. A failed region copy retries the full RT. */
		if (fb.any) {
			bool copied = false;
			if (fb.partial()) {
				RECT r = { fb.left, fb.top, fb.right, fb.bottom };
				POINT p = { fb.left, fb.top };
				copied = SUCCEEDED(g_dev->CopyRects(g_frt_surf, &r, 1, g_frt_copy_surf, &p));
			}
			if (!copied) g_dev->CopyRects(g_frt_surf, NULL, 0, g_frt_copy_surf, NULL);
		}
	}
	g_dev->SetRenderTarget(g_frt_surf, NULL);
	g_dev->BeginScene();
	/* persistent: NO per-frame clear -- the game's own fills (type 1) clear regions */
	/* unified RT replay: g_btex/g_bflat (the screen accumulators) ARE the geometry source
	 * -- no g_rtv. The shaders transform native nx,ny through the RT ortho (c0-c3); the vs
	 * is selected per command (flat = no-texcoord, textured/upload/feedback = textured). */
	{
		static const float rt_proj_T[16] = {
			2.0f/1024.0f, 0,            0, -1.0f,
			0,           -2.0f/512.0f,  0,  1.0f,
			0,            0,            1,  0.0f,
			0,            0,            0,  1.0f
		};
		g_dev->SetVertexShaderConstant(0, rt_proj_T, 4);
	}
	AreaState clip;
	ReplayState state;
	for (i = replay_first(replay_geom); i < g_rtcmdn; i = replay_next(i, replay_geom)) {
		if (!clip.replay(i)) continue;
		if (g_rtcmd[i].type != 0) state.invalidate();
		if (g_rtcmd[i].type == 1) {            /* fill: clear the VRAM rect */
			D3DRECT r;
			int x0 = g_rtcmd[i].fx, y0 = g_rtcmd[i].fy, x1 = x0 + g_rtcmd[i].fw, y1 = y0 + g_rtcmd[i].fh;
			if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
			if (x1 > 1024) x1 = 1024; if (y1 > 512) y1 = 512;
			if (x1 <= x0 || y1 <= y0) continue;
			r.x1 = x0; r.y1 = y0; r.x2 = x1; r.y2 = y1;
			g_dev->Clear(1, &r, D3DCLEAR_TARGET, g_rtcmd[i].fc, 1.0f, 0);
		} else if (g_rtcmd[i].type == 2) {     /* upload: blit staged g_vram_tex region (opaque) */
			int ux = g_rtcmd[i].fx, uy = g_rtcmd[i].fy, uw = g_rtcmd[i].fw, uh = g_rtcmd[i].fh, j;
			DXVT q[6];   /* native pos in nx,ny (the vs reads those); screen x,y,z,rhw are dummy */
			float x0 = (float)ux, y0 = (float)uy, x1 = (float)(ux + uw), y1 = (float)(uy + uh);
			q[0].nx = x0; q[0].ny = y0; q[0].u = (float)ux;        q[0].v = (float)uy;
			q[1].nx = x1; q[1].ny = y0; q[1].u = (float)(ux + uw); q[1].v = (float)uy;
			q[2].nx = x1; q[2].ny = y1; q[2].u = (float)(ux + uw); q[2].v = (float)(uy + uh);
			q[3] = q[0]; q[4] = q[2];
			q[5].nx = x0; q[5].ny = y1; q[5].u = (float)ux;        q[5].v = (float)(uy + uh);
			for (j = 0; j < 6; j++) { q[j].x = q[j].y = q[j].z = q[j].rhw = 0.0f; q[j].color = 0xffffffff; }
			if (cur_vs != g_rt_vs_tex) { g_dev->SetVertexShader(g_rt_vs_tex); cur_vs = g_rt_vs_tex; }
			apply_blend(0);
			g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
			g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
			g_dev->SetTexture(0, g_vram_tex);
			g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
		} else if (g_rtcmd[i].type == 4) {     /* feedback write-back: sample the RT snapshot -> RT dest */
			if (cur_vs != g_rt_vs_tex) { g_dev->SetVertexShader(g_rt_vs_tex); cur_vs = g_rt_vs_tex; }
			apply_blend(g_rtcmd[i].blend);
			g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
			g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
			if (g_rtcmd[i].blend <= 1) {
				g_dev->SetTextureStageState(0, D3DTSS_COLORKEYCOLOR, 0xff000000);
				g_dev->SetTextureStageState(0, D3DTSS_COLORKEYOP, D3DTCOLORKEYOP_KILL);
			}
			g_dev->SetTexture(0, g_frt_copy);
			g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_rtcmd[i].count / 3, g_btex + g_rtcmd[i].start, sizeof(DXVT));
			if (g_rtcmd[i].blend <= 1)
				g_dev->SetTextureStageState(0, D3DTSS_COLORKEYOP, D3DTCOLORKEYOP_DISABLE);
		} else {                               /* geometry: replay the screen accumulator at native coords */
			int tk = g_rtcmd[i].texkind;
			DWORD want = (tk == 0) ? g_rt_vs_flat : g_rt_vs_tex;
			if (cur_vs != want) { g_dev->SetVertexShader(want); cur_vs = want; }
			apply_blend(g_rtcmd[i].blend);
			if (tk == 0) {
				state.bind(0, NULL, NULL);
				g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_rtcmd[i].count / 3, g_bflat + g_rtcmd[i].start, sizeof(DXV));
			} else {
				if (tk == 2) state.bind(tk, g_idxpool[g_rtcmd[i].slot], g_palpool[g_rtcmd[i].palslot]);
				else         state.bind(tk, g_texpool[g_rtcmd[i].slot], NULL);
				g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_rtcmd[i].count / 3, g_btex + g_rtcmd[i].start, sizeof(DXVT));
			}
		}
	}
	clip.reset();
	g_dev->EndScene();
	g_dev->SetRenderTarget(band_surf(g_draw_band), NULL);   /* restore display RT (current draw band) */
	set_ortho();                            /* restore screen projection (XYZ geometry next frame) */
	invalidate_state_cache();
	reset_replay();
}

/* Approach B (NV2A side of the glue's renderer_vram_copy): give the glue the composited frame so it
 * can sample on-screen pixels when a game SAVEs an on-screen region into an off-screen VRAM scratch
 * and later restores it (Driver 2 menu-highlight). ZERO-COPY: a full-frame sysmem buffer can't be
 * malloc'd at the RAM edge, so we DON'T copy -- we flush + BlockUntilIdle, hold the g_comp lock, and
 * hand the glue the locked pointer + byte pitch to read directly; xbox_dx8_bb_snapshot_end() then
 * unlocks and reopens the scene. The scene is closed across the read (no GPU writing g_comp). Reopen
 * does NOT call begin_frame -- that would reset the frame's vertex accumulators that rt_flush replays.
 * On-demand (only on a qualifying VRAM->VRAM copy), so the GPU stall stays off the gameplay hot path. */
static int g_snap_locked, g_snap_reopen;
static void snap_reopen_scene(void)
{
	if (!g_snap_reopen) return;
	{ IDirect3DSurface8 *rt = band_surf(g_draw_band); if (rt) g_dev->SetRenderTarget(rt, NULL); }
	g_dev->BeginScene();
	g_scene = 1;
	set_states();
	invalidate_state_cache();
	g_snap_reopen = 0;
}
static IDirect3DTexture8 *g_snap_tex;   /* the band texture bb_snapshot locked */
extern "C" const unsigned int *xbox_dx8_snapshot_band(int band, int *w, int *h, int *pitch)
{
	D3DLOCKED_RECT lr;
	if (w) *w = 0;
	if (h) *h = 0;
	if (pitch) *pitch = 0;
	if (!g_dev || !g_comp_tex || !g_comp) return 0;
	band = dx8_snapshot_source(band, g_dbuf1_tex != NULL);
	if (band > 1 || (band == 1 && !g_dbuf1_tex)) return 0;
	flush_batch();                 /* commit any queued geometry into the draw band */
	if (g_scene) { g_dev->EndScene(); g_scene = 0; g_snap_reopen = 1; }
#ifdef XP_PROBE
    unsigned __int64 waiting = xp_recording ? xp_probe_start() : 0;
#endif
	g_dev->BlockUntilIdle();
#ifdef XP_PROBE
    if (waiting) xp_probe_end(XP_READBACK, waiting);
#endif
	if (band < 0) band = xbox_single_scanout() ? g_draw_band : front_band();
	g_snap_tex = band_tex(band);
	if (FAILED(g_snap_tex->LockRect(0, &lr, NULL, D3DLOCK_READONLY))) {
		g_snap_tex = 0;
		snap_reopen_scene();
		return 0;
	}
	g_snap_locked = 1;
	if (w) *w = g_page_w;
	if (h) *h = g_fb_h;
	if (pitch) *pitch = (int)lr.Pitch;
	return (const unsigned int *)lr.pBits;   /* CALLER MUST call xbox_dx8_bb_snapshot_end() when done */
}
extern "C" const unsigned int *xbox_dx8_bb_snapshot(int *w, int *h, int *pitch)
{
	return xbox_dx8_snapshot_band(-1, w, h, pitch);
}
extern "C" void xbox_dx8_bb_snapshot_end(void)
{
	if (g_snap_locked) { if (g_snap_tex) g_snap_tex->UnlockRect(0); g_snap_tex = 0; g_snap_locked = 0; }
	snap_reopen_scene();
}

/* Video > Scanlines and Video > Show FPS. Like the fan panel, these draw only
 * on the outgoing frame, never into the persistent PS1 pages (a darkening pass
 * there would compound every frame).
 *
 * Scanlines: one dark line at the bottom of each of 240 picture rows, as a
 * single multiply-blended batch. Skipped when a row is under 2 output lines
 * (16:9 letterbox on a 480-line output), where it would only dim the picture. */
#define SCAN_ROWS  240
#define SCAN_SHADE 0xff8c8c8c   /* dark lines keep ~55% brightness */
static void draw_scanlines(void)
{
	int i, thick = g_img_h / (SCAN_ROWS * 2);   /* 1 @ 480/720, 2 @ 1080 */
	if (g_img_h < SCAN_ROWS * 2) return;
	g_ov_n = 0;
	for (i = 0; i < SCAN_ROWS; i++) {
		int bottom = g_img_y + (i + 1) * g_img_h / SCAN_ROWS;
		ov_rect((float)g_img_x, (float)(bottom - thick), (float)g_img_w, (float)thick, SCAN_SHADE);
	}
	ov_flush(1);
}

/* Small frame-rate readout in the top-right of the picture, inset to stay
 * inside CRT overscan. The debug overlay has its own FPS row in that corner. */
static void draw_fps_counter(void)
{
	char num[12];
	int s = ov_scale(), cell = 2 * s, n = 0, w, h = 5 * cell;
	unsigned fps = g_pace.fps > 999 ? 999 : g_pace.fps;
	int x, y;
	ov_u2s(fps, num);
	while (num[n]) ++n;
	w = n * 4 * cell - cell;                    /* glyphs are 3 cells wide + 1 gap */
	x = g_img_x + g_img_w - g_img_w / 20 - w;
	y = g_img_y + g_img_h / 20;
	g_ov_n = 0;
	ov_rect((float)(x - 2*s), (float)(y - 2*s), (float)(w + 4*s), (float)(h + 4*s), 0xff101824);
	ov_text(x, y, num, 0xfff3f7ff);
	ov_flush();
}

/* Short message near the bottom of the picture for about two seconds, e.g. the
 * controller's analog mode changing. text must stay valid (a string literal)
 * and use only glyphs in DFONT_CHARS. */
static const char *g_notice;
static DWORD g_notice_start;
extern "C" void xbox_dx8_notice(const char *text)
{
	g_notice = text;
	g_notice_start = GetTickCount();
}
static void draw_notice(void)
{
	int s = ov_scale(), cell = 2 * s, n = 0, w, h = 5 * cell, x, y;
	while (g_notice[n]) ++n;
	w = n * 4 * cell - cell;
	x = g_img_x + (g_img_w - w) / 2;
	y = g_img_y + g_img_h - g_img_h / 8 - h;
	g_ov_n = 0;
	ov_rect((float)(x - 3*s), (float)(y - 3*s), (float)(w + 6*s), (float)(h + 6*s), 0xff101824);
	ov_text(x, y, g_notice, 0xfff3f7ff);
	ov_flush();
}

/* scanlines = 0 where the target is not a fresh copy of the picture. */
static void draw_user_overlays(int scanlines)
{
	int scan = scanlines && g_gui_settings.scanlines;
	int fps  = g_gui_settings.show_fps && !xbox_debug_overlay_enabled();
	int note = 0;
	if (g_notice) {
		if (GetTickCount() - g_notice_start < 2000u) note = 1;
		else g_notice = 0;
	}
	if (!scan && !fps && !note) return;
	set_states();
	g_dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
	if (scan) draw_scanlines();
	if (fps)  draw_fps_counter();
	if (note) draw_notice();
}

/* Draw only on the outgoing frame, never into persistent PS1 pages.
 * Use the diagnostic bitmap font so this works without the debug overlay
 * or launcher textures. Sizes below are in 360-line design units. */
static void fan_number(int x, int y, int value, const char *unit, DWORD color, int size)
{
	char text[12];
	int n = 0;
	if (value < 0) {
		ov_text(x, y, "--", color, size);
		return;
	}
	ov_u2s((unsigned)value, text);
	while (text[n]) ++n;
	text[n] = unit[0]; text[n+1] = 0;
	ov_text(x, y, text, color, size);
}

static void draw_fan_panel()
{
	xbox_fan_view v;
	if (!xbox_fan_snapshot(&v)) return;
	const int s = ov_scale(), x = (g_fb_w - 300*s)/2;
	const int y = v.open ? (g_fb_h - 136*s)/2 : g_fb_h - 56*s;
	const int left = x + 14*s;
	const DWORD white = 0xfff3f7ff, muted = 0xffacc3df, amber = 0xffffbb59;
	const bool low = v.selected >= 0 && v.selected < 20;
	const DWORD accent = low ? amber : 0xff55f0bf;
	set_states();
	g_dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
	g_ov_n = 0;
	ov_rect((float)x, (float)y, (float)(300*s), (float)((v.open ? 136 : 28)*s), 0xff101824);
	ov_rect((float)x, (float)y, (float)(3*s), (float)((v.open ? 136 : 28)*s), v.open ? accent : amber);
	if (!v.open) {
		ov_text(left, y+9*s, v.notice, amber);
		ov_flush();
		return;
	}
	ov_text(left, y+11*s, "FAN OVERRIDE", white, 3);
	if (v.selected < 0) ov_text(x+238*s, y+11*s, "AUTO", accent, 3);
	else fan_number(x+(v.selected==100 ? 238 : v.selected ? 250 : 262)*s, y+11*s, v.selected, "%", accent, 3);
	for (int i = 0; i < 10; ++i)
		ov_rect((float)(left+i*27*s), (float)(y+35*s), (float)(25*s), (float)(8*s),
		        v.selected >= (i+1)*10 ? accent : 0xff3b4e65);
	ov_text(left, y+52*s, "ACTIVE", muted);
	if (v.active == FAN_AUTO) ov_text(left+56*s, y+52*s, "AUTO", white);
	else fan_number(left+56*s, y+52*s, v.active, "%", white, 2);
	ov_text(left+101*s, y+52*s, "CPU", muted);
	fan_number(left+134*s, y+52*s, v.cpu, "C", white, 2);
	ov_text(left+185*s, y+52*s, "BOARD", muted);
	fan_number(left+233*s, y+52*s, v.board, "C", white, 2);
	ov_flush();
	ov_text(left, y+74*s, v.confirm ? "LOW SPEED CAN STOP FAN / A CONFIRM" :
	        v.notice ? v.notice : low ? "LOW SPEED MAY STOP FAN" : "LEFT / RIGHT   10% STEPS",
	        v.confirm || v.notice || low ? amber : muted);
	ov_rect((float)left, (float)(y+94*s), (float)(268*s), (float)s, 0xff34465b);
	ov_text(left, y+107*s, "A APPLY", white);
	ov_text(left+68*s, y+107*s, "X AUTO", white);
	ov_text(left+130*s, y+107*s, "B CLOSE", white);
	ov_text(left+204*s, y+107*s, "SMC", muted);
	fan_number(left+236*s, y+107*s, v.drive, "%", muted, 2);
	ov_flush();
}

#ifdef PSX_PROFILE
static void draw_profile_overlays(int flush, unsigned spin_d)
{
	if (!xbox_debug_overlay_enabled()) return;
	set_states();
	g_dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
	if (g_overlay_mode == 1)      draw_overlay(flush, spin_d);
	else if (g_overlay_mode == 2) draw_mem_overlay();
	draw_corner();
}
#endif

extern "C" void xbox_dx8_present_vram(int src_x, int src_y, int w, int h,
                                       const unsigned short *rgb24_vram)
{
	int flush;
	unsigned spin_d, cpu_raw;
	static unsigned last_spin;
	static LONGLONG s_qpf, s_pend;       /* QPF + QPC at the END of the previous present */
	LARGE_INTEGER tnow_qpc;
	if (!g_dev) return;
	XP_BEGIN(display);
	/* Keep the history for ambiguous layouts, but never wait for two
	 * more presents on a static screen that already occupies both bands. */
	{ static int last_sy = -0x7fffffff, srun;
	  if (src_y == last_sy && !xbox_scanout_pingpong()) { if (srun < 8) srun++; } else srun = 0;
	  last_sy = src_y;
	  g_single_buf = xbox_dx8_show_draw_band(srun); }
	if (!s_qpf) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qpf = f.QuadPart ? f.QuadPart : 1; }
	/* CPU work since the last present ended = emulation + GP0 rendering (resolution-INDEPENDENT
	 * in instructions). If this grows at 1080i it's UMA bandwidth contention (the larger scanout
	 * starves the bus); if it stays flat the 1080i cost is purely GPU fill. Idle (limiter spin)
	 * is subtracted below. */
	QueryPerformanceCounter(&tnow_qpc);
	cpu_raw = s_pend ? (unsigned)((tnow_qpc.QuadPart - s_pend) * 1000000 / s_qpf) : 0;

	flush_batch();   /* drain any queued geometry before closing the scene */
	flush = g_flush_count; g_flush_count = 0;
	XP_ADD(flushes, flush);       /* draw calls this frame */
	spin_d = xbox_fl_spin_ms - last_spin; last_spin = xbox_fl_spin_ms;  /* spin ms this frame */
	g_cpu_us = (cpu_raw > spin_d * 1000u) ? cpu_raw - spin_d * 1000u : 0;  /* remove limiter idle */

	/* FPS over ~500ms windows (steady readout) */
#ifdef PSX_PROFILE
	g_pace.present(GetTickCount(), xp_vblank_count());
#else
	g_pace.present(GetTickCount(), 0);
#endif

#ifndef PSX_PROFILE
	/* overlays draw on the FRONT band (the one being presented) so they stay visible
	 * while a double-buffered game rebuilds the back band (band 0 = g_comp: no-op). */
	if (front_band() != g_draw_band) {
		IDirect3DSurface8 *fr = band_surf(front_band());
		if (fr) { g_dev->SetRenderTarget(fr, NULL); invalidate_state_cache(); }
	}
	if (g_p8_spike) p8_spike_draw();          /* SPIKE: validate P8+palette+swizzle */
	if (xbox_debug_overlay_enabled()) {
		if (g_overlay_mode == 1)      draw_overlay(flush, spin_d);
		else if (g_overlay_mode == 2) draw_mem_overlay();
		draw_corner();
	}
#else
	if (g_p8_spike) p8_spike_draw();
	if (!g_comp_tex) draw_profile_overlays(flush, spin_d);  /* direct back buffer */
#endif
	if (!g_comp_tex) { draw_user_overlays(0); draw_fan_panel(); }
	if (g_page_w == g_fb_w) clear_pillarbox_bars();

	if (g_scene) { g_dev->EndScene(); g_scene = 0; }
	{   /* time the 2nd VRAM-RT geometry pass (RTF) -- the ungated cost we're profiling */
		LARGE_INTEGER ra, rb;
		QueryPerformanceCounter(&ra);
		XP_ADD(feedback, !!g_frame_feedback);
		XP_BEGIN(replay);
		rt_flush(g_frame_feedback);   /* RTF gate: replay geometry into the RT only on feedback frames */
		XP_END(replay);
		QueryPerformanceCounter(&rb);
		g_rtf_us = (unsigned)((rb.QuadPart - ra.QuadPart) * 1000000 / s_qpf);
	}
	g_frame_feedback = 0;   /* reset for the next frame */
	/* Present the composited frame: bind the rotating FLIP back buffer and draw g_comp_tex
	 * onto it as a fullscreen quad, then flip. With triple buffering this Present queues
	 * ahead instead of stalling a whole vblank when a frame overruns one refresh.
	 * PROFILING: time the comp->bb copy (PRS) and the Present()/flip (FLP) separately -- these
	 * are the resolution-dependent costs that grow at 1080i. (3 QPC reads/frame, not a spin.) */
	{
		LARGE_INTEGER tp0, tp1, tp2;
		QueryPerformanceCounter(&tp0);
		XP_BEGIN(blit);
		if (g_comp_tex) {
			IDirect3DSurface8 *bb = 0;
			if (SUCCEEDED(g_dev->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
				g_dev->SetRenderTarget(bb, NULL);
				g_dev->BeginScene();
				/* Compact pages have no bars to clear. Clear the newly
				 * acquired flip surface, including on the RGB24 path. */
				if (g_page_w != g_fb_w) clear_pillarbox_bars();
				if (rgb24_vram)     present_fmv_quad(rgb24_vram, src_x, src_y, w, h);
				else if (g_show_rt) present_rt_quad();   /* NV-B2 validation: show the VRAM-RT */
				else                present_comp_quad();
				draw_user_overlays(1);   /* scanlines + FPS, under the debug/fan panels */
#ifdef PSX_PROFILE
				/* Draw last, onto the rotating flip surface. The off-screen PS1
				 * bands remain clean and the FMV/RT paths also get the HUD.
				 * Charge the overlay to display, outside the final blit. */
				XP_END(blit);
				draw_profile_overlays(flush, spin_d);
				draw_fan_panel();
				XP_BEGIN(blit);
#else
				draw_fan_panel();
#endif
				g_dev->EndScene();
				bb->Release();
			}
		}
		XP_END(blit);
#ifdef XP_PROBE
        if (xp_recording) marker.close_frame();
#endif
		QueryPerformanceCounter(&tp1);
		XP_BEGIN(present);
		g_dev->Present(NULL, NULL, NULL, NULL);
		XP_END(present);
		XP_INC(flips);
#ifdef XP_PROBE
        if (!xp_recording) ++xp_quiet_flips;
#endif
		QueryPerformanceCounter(&tp2);
		g_prs_us = (unsigned)((tp1.QuadPart - tp0.QuadPart) * 1000000 / s_qpf);
		g_flp_us = (unsigned)((tp2.QuadPart - tp1.QuadPart) * 1000000 / s_qpf);
	}
	begin_frame();   /* re-bind g_comp + open the next frame's scene (no clear) */
	QueryPerformanceCounter(&tnow_qpc);   /* mark present END for next frame's CPU-work timer */
	s_pend = tnow_qpc.QuadPart;
	XP_END(display);

	/* Smooth the jittery per-frame timings into 500ms averages so they're readable. */
	{
		static unsigned w_frames, w_t0;
		static unsigned long long w_cpu, w_prs, w_flp, w_gpu, w_spu, w_lrc, w_geo, w_rtf, w_pad;
		unsigned twin = GetTickCount();
		w_cpu += g_cpu_us; w_prs += g_prs_us; w_flp += g_flp_us; w_gpu += (unsigned)g_diag_gpu;
		w_spu += xbox_spu_us_frame; xbox_spu_us_frame = 0;   /* SPU mix us this frame */
		w_lrc += (g_cpu_us > g_geom_us) ? (g_cpu_us - g_geom_us) : 0;  /* residual = cpu - geometry */
		w_geo += g_geom_us;                                            /* geometry (1st-pass renderer) */
		w_rtf += g_rtf_us;                                            /* 2nd VRAM-RT pass */
		w_pad += g_pad_reads; g_pad_reads = 0;                         /* pad-reads this frame */
		w_frames++;
		if (w_t0 == 0) w_t0 = twin;
		else if (twin - w_t0 >= 500) {
			if (w_frames) {
				g_cpu_avg = (unsigned)(w_cpu / w_frames);
				g_prs_avg = (unsigned)(w_prs / w_frames);
				g_flp_avg = (unsigned)(w_flp / w_frames);
				g_gpu_avg = (unsigned)(w_gpu / w_frames);
				g_spu_avg = (unsigned)(w_spu / w_frames);
				g_lrc_avg = (unsigned)(w_lrc / w_frames);
				g_geo_avg = (unsigned)(w_geo / w_frames);
				g_rtf_avg = (unsigned)(w_rtf / w_frames);
				g_pad_avg = (unsigned)(w_pad / w_frames);
			}
			w_cpu = w_prs = w_flp = w_gpu = w_spu = w_lrc = w_geo = w_rtf = w_pad = 0; w_frames = 0; w_t0 = twin;
		}
	}
}
