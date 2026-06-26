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

#include <xtl.h>
#include <xgraphics.h>   /* XGSetTextureHeader */

#include "xbox_dx8.h"

/* kernel imports (linked from xboxkrnl, not declared in the RXDK headers) */
extern "C" PVOID WINAPI MmAllocateContiguousMemoryEx(ULONG Bytes, ULONG Lowest,
                        ULONG Highest, ULONG Alignment, ULONG Protect);
extern "C" PVOID WINAPI MmGetPhysicalAddress(PVOID Base);
extern "C" VOID  WINAPI MmFreeContiguousMemory(PVOID Base);
/* SMBus access to the TV encoder (Conexant 0x8A / Focus 0xD4). The kernel's SMB_WR
 * is HalWriteSMBusByte(TV_ENCODER_ID, reg, val); retail exposes the *Value form. */
extern "C" LONG WINAPI HalWriteSMBusValue(UCHAR Addr, UCHAR Cmd, BOOLEAN Word, ULONG Val);
extern "C" LONG WINAPI HalReadSMBusValue (UCHAR Addr, UCHAR Cmd, BOOLEAN Word, ULONG *Val);
/* TV encoder option (flicker filter, query encoder type) -- kernel export, not in headers */
extern "C" VOID WINAPI AvSendTVEncoderOption(PVOID RegisterBase, ULONG Option, ULONG Param, PULONG Result);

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
static IDirect3DTexture8 *g_comp_tex;
static IDirect3DSurface8 *g_comp;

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

/* 32px dirty-region grid over the 1024x512 RT: a cell is "rendered" once geometry
 * or a fill wrote it -> the glue tells framebuffer-feedback reads from plain
 * uploaded-texture reads. */
#define RT_CW 32
#define RT_CH 16
static unsigned char g_rt_dirty[RT_CW * RT_CH];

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

/* push a geometry run into the RT command stream (merge contiguous same-state runs) */
static void rt_push_cmd(int texkind, int slot, int palslot, int blend, int start, int count)
{
	if (g_rtcmdn > 0) {
		int k = g_rtcmdn - 1;
		if (g_rtcmd[k].type == 0 && g_rtcmd[k].texkind == texkind && g_rtcmd[k].slot == slot &&
		    g_rtcmd[k].palslot == palslot && g_rtcmd[k].blend == blend &&
		    g_rtcmd[k].start + g_rtcmd[k].count == start) { g_rtcmd[k].count += count; return; }
	}
	if (g_rtcmdn < RT_CMD) {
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
	g_fb_w = fb_w; g_fb_h = fb_h;
	xbox_dx8_set_aspect(g_aspect);  /* derive the image area (defaults to 4:3) */
}
extern "C" int xbox_dx8_img_w(void) { return g_img_w; }
extern "C" int xbox_dx8_img_h(void) { return g_img_h; }
extern "C" int xbox_dx8_img_x(void) { return g_img_x; }
extern "C" int xbox_dx8_img_y(void) { return g_img_y; }

static int g_req_vmode;   /* DIAG: video_mode main() loaded from cfg (what was REQUESTED) */
extern "C" void xbox_dx8_set_req_mode(int vm) { g_req_vmode = vm; }
static int g_vf_bits;     /* DIAG: XGetVideoFlags HD support bits */
extern "C" void xbox_dx8_set_vf(int bits) { g_vf_bits = bits; }

/* xbox_dx8_shutdown is defined further down, after the texture-pool statics. */

/* map backbuffer pixels [0,g_fb_w]x[0,g_fb_h] -> clip space; identity world/view.
 * The glue bakes the pillarbox offset/scale into the vertex coords, so this is a
 * plain full-backbuffer ortho (and XYZRHW textured prims use these pixels directly). */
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
 * texpages and absorbs paletted overflow. Sized at runtime from the RAM the kernel
 * reports -- ~104 slots (13MB) on a 64MB console, ~296 in the upper bank (37MB) on
 * a 128MB console. TEX_POOL_N is the hard ceiling. */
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
	if (g_comp_tex) { g_comp_tex->Release(); g_comp_tex = 0; }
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
static DXV  *g_bflat;                  /* per-FRAME accumulators (WRITE-COMBINED, alloc'd in create_tex_pool): */
static DXVT *g_btex;                   /* drawn per-batch immediately but kept whole-frame for the RT replay. */
static int  g_bn   = 0;                /* WC so the fat 36B/vert writes bypass L2 (no thrash) + GPU reads direct */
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
	g_flush_count++;
	apply_blend(g_bblend);                       /* cached: no-op if blend unchanged */
	if (cfg != g_applied_mode) {                 /* flat/textured/feedback config: set once per run */
		if (cfg == 0) {
			g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_DISABLE);   /* -> diffuse */
			g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
			g_dev->SetVertexShader(FVF_GEOM);
		} else {
			g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE2X); /* texel*diffuse*2 = PS1 texel*color/128 */
			g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, cfg == 2 ? FALSE : TRUE); /* feedback = full copy */
			g_dev->SetVertexShader(FVF_TEX);
		}
		g_applied_mode = cfg;
	}
	if (mode == 0) {
		g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, n / 3, g_bflat + g_batch_start, sizeof(DXV));
	} else if (g_btexkind == 0) {                /* 16bpp expanded texture */
		IDirect3DTexture8 *t = g_texpool[g_bslot];
		if (t != g_applied_tex) { g_dev->SetTexture(0, t); g_applied_tex = t; }  /* slot usually changes */
		g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, n / 3, g_btex + g_batch_start, sizeof(DXVT));
	} else if (g_btexkind == 2) {                /* framebuffer feedback: sample the VRAM-RT */
		if (g_frt != g_applied_tex) { g_dev->SetTexture(0, g_frt); g_applied_tex = g_frt; }
		g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, n / 3, g_btex + g_batch_start, sizeof(DXVT));
	} else {                                     /* paletted: P8 index texture + CLUT palette */
		IDirect3DTexture8 *t = g_idxpool[g_bslot];
		D3DPalette *pal = g_palpool[g_bpal];
		if (pal != g_applied_pal) { g_dev->SetPalette(0, pal); g_applied_pal = pal; }
		if (t != g_applied_tex)   { g_dev->SetTexture(0, t);  g_applied_tex = t; }
		g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, n / 3, g_btex + g_batch_start, sizeof(DXVT));
	}
	g_batch_start = g_bn;   /* accumulate: don't reset g_bn -- keep the frame's verts for the RT replay */
	g_bmode = -1;
}

extern "C" void xbox_dx8_set_clear_next(int v) { (void)v; }   /* (reverted; kept for link compat) */

static void begin_frame(void)
{
	/* Composite into the persistent off-screen RT (g_comp), not the back buffer: the FLIP
	 * chain rotates back buffers and does NOT preserve contents, so the persistence we
	 * rely on (a PS1 double-buffer flip re-showing an already-presented page, and mid-frame
	 * 2D uploads) lives in g_comp. We DON'T clear it -- the game's own fill-rects clear
	 * where it intends a fresh frame. present() copies g_comp to the back buffer and flips. */
	if (g_comp) g_dev->SetRenderTarget(g_comp, NULL);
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

/* Create the persistent compositing RT as a render-target TEXTURE (full backbuffer size,
 * back-buffer format) so present() can sample it for the fullscreen-quad blit. g_comp is
 * its surface level 0 (the SetRenderTarget target). Cleared once so the bars start black.
 * Phase 1 is plain; Phase 2 swaps in a tiled surface for faster fill. */
static void ensure_comp_rt(void)
{
	if (!g_dev || g_comp_tex) return;
	/* LINEAR format: the backbuffer sizes (640x480/1280x720/1920x1080) are all non-power-
	 * of-2, which the NV2A can't store swizzled -- a tiled/swizzled RT texture samples back
	 * as tile-sized blocks. A LIN target renders and samples row-major (sampled with texel
	 * UVs, like g_vram_tex), so the present quad is an exact copy. */
	if (SUCCEEDED(g_dev->CreateTexture(g_fb_w, g_fb_h, 1, D3DUSAGE_RENDERTARGET,
	                                   D3DFMT_LIN_X8R8G8B8, D3DPOOL_DEFAULT, &g_comp_tex)) && g_comp_tex
	    && SUCCEEDED(g_comp_tex->GetSurfaceLevel(0, &g_comp)) && g_comp) {
		g_dev->SetRenderTarget(g_comp, NULL);
		g_dev->Clear(0, 0, D3DCLEAR_TARGET, 0, 1.0f, 0);
	}
}

extern "C" int xbox_dx8_init(void)
{
	if (!g_dev) return -1;
	create_tex_pool();   /* allocate the texture slots ONCE, outside any scene */
	ensure_comp_rt();    /* persistent compositing RT (the FLIP chain loses back-buffer contents) */
	set_ortho();         /* screen-pixel -> clip space (proper HW clipping) */
	begin_frame();
	return 0;
}

extern "C" void xbox_dx8_finish(void) { }
extern "C" void xbox_dx8_frame_begin(void) { }   /* scene handled by init/present */

extern "C" void xbox_dx8_draw_tris(const dx8_vert *v, int ntris, int blend)
{
	int i, nv = ntris * 3, start;
	float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
	if (!g_dev || !g_scene || ntris <= 0) return;
	if (nv > BATCH_VTX) nv = BATCH_VTX;
	if (g_bmode != 0 || g_bblend != blend) flush_batch();   /* mode/blend change */
	if (g_bn + nv > RT_VTX) return;                  /* frame accumulator full -> drop (matches the RT cap) */
	g_bmode = 0; g_bblend = blend;
	start = g_bn;   /* the RT replays g_bflat[start..start+nv) at native coords (no separate g_rtv) */
	for (i = 0; i < nv; i++) {
		DXV *o = &g_bflat[g_bn++];
		float nx = v[i].nx, ny = v[i].ny;
		o->x = v[i].x; o->y = v[i].y; o->z = 0.0f;
		o->color = v[i].color;
		o->nx = nx; o->ny = ny;   /* native VRAM pos for the RT pass */
		if (nx < minx) minx = nx; if (nx > maxx) maxx = nx;
		if (ny < miny) miny = ny; if (ny > maxy) maxy = ny;
	}
	rt_push_cmd(0, -1, -1, blend, start, nv);
	rt_mark_dirty((int)minx, (int)miny, (int)maxx + 1, (int)maxy + 1);
}

static void create_low_pool(int n)   /* normal D3D textures (low RAM) */
{
	int i;
	for (i = 0; i < n; i++) {
		if (FAILED(g_dev->CreateTexture(256, 256, 1, 0, D3DFMT_LIN_A1R5G5B5,
		                                D3DPOOL_DEFAULT, &g_texpool[i])))
			break;   /* graceful: if the heap can't fit them all, use what we got */
		g_texpool_n = i + 1;
	}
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
	/* WRITE-COMBINED frame accumulators: the CPU streams the fat verts in (writes bypass the
	 * PIII 128KB L2 -> no thrash) and the GPU reads them directly at draw (no cache coherency),
	 * for BOTH the immediate screen draw and the RT replay. Fallback: cached malloc. */
	if (!g_btex) {
		g_btex  = (DXVT *)MmAllocateContiguousMemoryEx(RT_VTX * sizeof(DXVT), 0, 0x7FFFFFFF, 0x1000, PAGE_READWRITE | PAGE_WRITECOMBINE);
		g_bflat = (DXV  *)MmAllocateContiguousMemoryEx(RT_VTX * sizeof(DXV),  0, 0x7FFFFFFF, 0x1000, PAGE_READWRITE | PAGE_WRITECOMBINE);
		if (!g_btex)  g_btex  = (DXVT *)malloc(RT_VTX * sizeof(DXVT));
		if (!g_bflat) g_bflat = (DXV  *)malloc(RT_VTX * sizeof(DXV));
	}
	build_rt_vs();   /* RT-pass vertex shaders (unified renderer): the RT replays g_btex/g_bflat */
	/* On a 128MB console we lift the kernel's 64MB contiguous-alloc cap, then put
	 * the WHOLE cache in the upper bank (NV2A samples it fine) so the low 64MB --
	 * the audio DMA's only reach -- stays free. Stock console: 256 D3D textures. */
	GlobalMemoryStatus(&ms);
	g_ram_mb = (int)(ms.dwTotalPhys >> 20);
	if (ms.dwTotalPhys > (80u << 20)) {
		patch_kernel_128mb();   /* lift the 64MB contiguous-alloc cap (CR0.WP-safe) */
		g_tex_upper = 1;
		/* 128MB now ALSO uses the paletted cache (same decoupled index+palette as 64MB).
		 * The 16bpp pool is just the 15-bit-direct + paletted-OVERFLOW fallback. 128MB has
		 * masses of free upper bank, so we give it a generous 296 slots (37MB) for ~zero
		 * fallback miss; the P8 index + palettes go in low RAM. Cuts the 16bpp (texpage,clut)
		 * re-decode thrash the old all-16bpp 128MB path suffered (MIS ~40 -> ~5). */
		for (i = 0; i < 208; i++) {   /* 16bpp fallback, upper bank: 296->208 (37MB->26MB), frees 11MB; index grows in low RAM */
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
			create_low_pool(256);
		} else {
			g_upper_ok = 1;
			create_idx_pool(IDX_POOL_N);   /* P8 index (texpage-keyed) + CLUT palettes, low RAM */
			create_pal_pool(PAL_POOL_N);
		}
	} else {
		/* 64MB (memory-tight). The 16bpp pool is only the FALLBACK (15-bit-direct +
		 * paletted-overflow sink); the idx pool is the primary cache. Trimmed 104 -> 48
		 * (-7MB, 56*128KB) to restore booting after the VRAM-RT pushed init past 64MB.
		 * The eviction guard keeps overflow safe (skip prim, never freeze); watch MIS if a
		 * heavy-CLUT scene thrashes -- can nudge back up once headroom allows. */
		create_low_pool(16);            /* 16bpp fallback: 48->16 (6MB->2MB); keeps the 15-bit-direct working set */
		create_idx_pool(IDX_POOL_64);   /* P8 index: 192->208 (+1MB), funded by the trim above */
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

/* upload the displayed VRAM region (already A1R5G5B5) and draw it as a full-screen
 * background quad. Called at the start of a frame for image-only screens. */
extern "C" void xbox_dx8_blit_vram_bg(const unsigned short *src, int w, int h)
{
	D3DLOCKED_RECT lr;
	int y, i;
	DXVT q[6];
	if (!g_dev || !g_scene || !g_vram_tex || w <= 0 || h <= 0) return;
	if (w > 1024) w = 1024;
	if (h > 512) h = 512;
	flush_batch();
	if (SUCCEEDED(g_vram_tex->LockRect(0, &lr, NULL, 0))) {
		for (y = 0; y < h; y++)
			memcpy((char *)lr.pBits + y * lr.Pitch, src + y * w, w * 2);
		g_vram_tex->UnlockRect(0);
	}
	/* fill the image area (pillar/letterboxed); LIN textures use texel (not normalized) UVs */
	{
	float x0 = (float)g_img_x, x1 = (float)(g_img_x + g_img_w);
	float y0 = (float)g_img_y, y1 = (float)(g_img_y + g_img_h);
	q[0].x = x0; q[0].y = y0; q[0].u = 0;        q[0].v = 0;
	q[1].x = x1; q[1].y = y0; q[1].u = (float)w; q[1].v = 0;
	q[2].x = x1; q[2].y = y1; q[2].u = (float)w; q[2].v = (float)h;
	q[3] = q[0];      q[4] = q[2];
	q[5].x = x0; q[5].y = y1; q[5].u = 0;        q[5].v = (float)h;
	}
	for (i = 0; i < 6; i++) { q[i].z = 0.0f; q[i].color = 0xffffffff; }
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetTexture(0, g_vram_tex);
	g_dev->SetVertexShader(FVF_TEX);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
	/* force the next geometry batch to re-apply mode/texture states */
	g_bmode = -1; g_bslot = -1; g_bblend = 0;
	invalidate_state_cache();
}

/* UNIFIED FEED SPIKE: draw a VRAM sub-rect (already BGR->A1R5G5B5 swapped by the
 * caller) onto the backbuffer at screen rect [dx,dy,dw,dh]. Same surface geometry
 * draws into, so uploaded 2D images composite with 3D -- no separate display feed,
 * no per-frame full-screen copy. Called mid-frame from renderer_update_caches when
 * an upload lands in the display area; persists because the backbuffer isn't cleared. */
extern "C" void xbox_dx8_blit_vram_rect(const unsigned short *src, int sw, int sh,
                                        int dx, int dy, int dw, int dh)
{
	D3DLOCKED_RECT lr;
	int y, i;
	DXVT q[6];
	float fx0, fy0, fx1, fy1;
	if (!g_dev || !g_scene || !g_vram_tex) return;
	if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
	if (sw > 1024) sw = 1024;
	if (sh > 512)  sh = 512;
	flush_batch();   /* preserve ordering: pending geometry draws before this blit */
	if (SUCCEEDED(g_vram_tex->LockRect(0, &lr, NULL, 0))) {
		for (y = 0; y < sh; y++)
			memcpy((char *)lr.pBits + y * lr.Pitch, src + y * sw, sw * 2);
		g_vram_tex->UnlockRect(0);
	}
	fx0 = (float)dx; fy0 = (float)dy; fx1 = (float)(dx + dw); fy1 = (float)(dy + dh);
	/* LIN texture -> texel (not normalized) UVs on the NV2A */
	q[0].x = fx0; q[0].y = fy0; q[0].u = 0;         q[0].v = 0;
	q[1].x = fx1; q[1].y = fy0; q[1].u = (float)sw; q[1].v = 0;
	q[2].x = fx1; q[2].y = fy1; q[2].u = (float)sw; q[2].v = (float)sh;
	q[3] = q[0];  q[4] = q[2];
	q[5].x = fx0; q[5].y = fy1; q[5].u = 0;         q[5].v = (float)sh;
	for (i = 0; i < 6; i++) { q[i].z = 0.0f; q[i].color = 0xffffffff; }
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetTexture(0, g_vram_tex);
	g_dev->SetVertexShader(FVF_TEX);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
	g_bmode = -1; g_bslot = -1; g_bblend = 0;   /* force next geom batch to re-apply states */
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
	} else if (SUCCEEDED(g_texpool[slot]->LockRect(0, &lr, NULL, 0))) {
		for (y = 0; y < 256; y++)
			memcpy((char *)lr.pBits + y * lr.Pitch, texels + y * 256, 256 * 2);
		g_texpool[slot]->UnlockRect(0);
	}
}

extern "C" void xbox_dx8_draw_tris_tex(const dx8_tvert *v, int ntris, int slot, int blend)
{
	int i, nv = ntris * 3;
	if (!g_dev || !g_scene || ntris <= 0 || slot < 0 || slot >= g_texpool_n) return;
	if (nv > BATCH_VTX) nv = BATCH_VTX;
	if (g_bmode != 1 || g_btexkind != 0 || g_bslot != slot || g_bblend != blend) flush_batch();
	if (g_bn + nv > RT_VTX) return;                       /* frame accumulator full -> drop (matches the RT cap) */
	g_bmode = 1; g_btexkind = 0; g_bslot = slot; g_bblend = blend;
	{
		/* one pass: write the fat screen vert (screen x,y,rhw + native nx,ny) and the
		 * dirty bbox. The RT replays g_btex[start..] at native coords (no separate g_rtv). */
		int start = g_bn; float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
		for (i = 0; i < nv; i++) {
			DXVT *o = &g_btex[g_bn++];
			float nx = v[i].nx, ny = v[i].ny;
			o->x = v[i].x; o->y = v[i].y; o->z = 0.0f;
			o->rhw = (v[i].w > 0.0f) ? (1.0f / v[i].w) : 1.0f;   /* PGXP depth -> perspective */
			o->color = v[i].color; o->u = v[i].u; o->v = v[i].v;
			o->nx = nx; o->ny = ny;   /* native VRAM pos for the RT pass */
			if (nx < minx) minx = nx; if (nx > maxx) maxx = nx;
			if (ny < miny) miny = ny; if (ny > maxy) maxy = ny;
		}
		rt_push_cmd(1, slot, -1, blend, start, nv);
		rt_mark_dirty((int)minx, (int)miny, (int)maxx + 1, (int)maxy + 1);
	}
}

extern "C" int xbox_dx8_idx_slots(void) { return g_idxpool_n; }
extern "C" int xbox_dx8_pal_slots(void) { return g_palpool_n; }

/* swizzle a 256x256 8-bit INDEX map into a P8 index slot (keyed on texpage). */
extern "C" void xbox_dx8_idx_update(int slot, const unsigned char *idx)
{
	D3DLOCKED_RECT lr;
	if (slot < 0 || slot >= g_idxpool_n) return;
	if (g_bmode == 1 && g_btexkind == 1 && g_bslot == slot) flush_batch();  /* slot in flight */
	if (SUCCEEDED(g_idxpool[slot]->LockRect(0, &lr, NULL, 0))) {
		XGSwizzleRect(idx, 256, NULL, lr.pBits, 256, 256, NULL, 1);   /* linear -> swizzled, 1 byte/texel */
		g_idxpool[slot]->UnlockRect(0);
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
	}
}

extern "C" void xbox_dx8_draw_tris_pal(const dx8_tvert *v, int ntris, int idxslot, int palslot, int blend)
{
	int i, nv = ntris * 3;
	if (!g_dev || !g_scene || ntris <= 0) return;
	if (idxslot < 0 || idxslot >= g_idxpool_n || palslot < 0 || palslot >= g_palpool_n) return;
	if (nv > BATCH_VTX) nv = BATCH_VTX;
	if (g_bmode != 1 || g_btexkind != 1 || g_bslot != idxslot || g_bpal != palslot || g_bblend != blend) flush_batch();
	if (g_bn + nv > RT_VTX) return;                       /* frame accumulator full -> drop (matches the RT cap) */
	g_bmode = 1; g_btexkind = 1; g_bslot = idxslot; g_bpal = palslot; g_bblend = blend;
	{
		/* one pass: fat screen vert + native nx,ny + dirty bbox. RT replays g_btex[start..]. */
		int start = g_bn; float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
		for (i = 0; i < nv; i++) {
			DXVT *o = &g_btex[g_bn++];
			float nx = v[i].nx, ny = v[i].ny;
			o->x = v[i].x; o->y = v[i].y; o->z = 0.0f;
			o->rhw = (v[i].w > 0.0f) ? (1.0f / v[i].w) : 1.0f;   /* PGXP depth -> perspective */
			o->color = v[i].color; o->u = v[i].u; o->v = v[i].v;
			o->nx = nx; o->ny = ny;   /* native VRAM pos for the RT pass */
			if (nx < minx) minx = nx; if (nx > maxx) maxx = nx;
			if (ny < miny) miny = ny; if (ny > maxy) maxy = ny;
		}
		rt_push_cmd(2, idxslot, palslot, blend, start, nv);
		rt_mark_dirty((int)minx, (int)miny, (int)maxx + 1, (int)maxy + 1);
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
		int start = g_bn; float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
		for (i = 0; i < nv; i++) {
			DXVT *o = &g_btex[g_bn++];
			float nx = v[i].nx, ny = v[i].ny;
			o->x = v[i].x; o->y = v[i].y; o->z = 0.0f;
			o->rhw = (v[i].w > 0.0f) ? (1.0f / v[i].w) : 1.0f;
			o->color = v[i].color;
			o->u = v[i].u * 1024.0f; o->v = v[i].v * 512.0f;   /* normalized -> RT texel */
			o->nx = nx; o->ny = ny;
			if (nx < minx) minx = nx; if (nx > maxx) maxx = nx;
			if (ny < miny) miny = ny; if (ny > maxy) maxy = ny;
		}
		if (g_rtcmdn < RT_CMD) {
			g_rtcmd[g_rtcmdn].type = 4; g_rtcmd[g_rtcmdn].start = start;
			g_rtcmd[g_rtcmdn].count = nv; g_rtcmd[g_rtcmdn].blend = blend; g_rtcmdn++;
			rt_mark_dirty((int)minx, (int)miny, (int)maxx + 1, (int)maxy + 1);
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
	if (x + w > g_fb_w) w = g_fb_w - x;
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
	int i;
	float L = 0, T = 0, R = 640, B = 320;   /* DIAG: full VRAM (1024x512) across the top */
	if (!g_vram_rt_surf) return;
	q[0].x=L; q[0].y=T; q[0].u=0;    q[0].v=0;
	q[1].x=R; q[1].y=T; q[1].u=1024; q[1].v=0;
	q[2].x=R; q[2].y=B; q[2].u=1024; q[2].v=512;
	q[3]=q[0]; q[4]=q[2];
	q[5].x=L; q[5].y=B; q[5].u=0;    q[5].v=512;
	for (i = 0; i < 6; i++) { q[i].z = 0.0f; q[i].color = 0xffffffff; }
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

/* overlay mode: 0 = off, 1 = perf panel, 2 = memory page. Cycled in-game (xbox_input.c)
 * or set initially from the diag config. draw_corner (FPS/RAM) is always drawn regardless. */
static int g_overlay_mode = 1;
extern "C" void xbox_dx8_overlay(int mode) { g_overlay_mode = (mode < 0 || mode > 2) ? 0 : mode; }
extern "C" void xbox_dx8_overlay_cycle(void) { g_overlay_mode = (g_overlay_mode + 1) % 3; }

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
/* overlay pixel scale: 1 @ 480-line, 2 @ 720, 3 @ 1080 -> ~constant on-screen size
 * regardless of backbuffer resolution. All overlay metrics derive from this so the
 * panels scale + reposition with g_fb_w/g_fb_h (resolution + aspect aware). */
static int ov_scale(void) { int s = g_fb_h / 360; return s < 1 ? 1 : s; }
static void ov_text(int x, int y, const char *s, DWORD c)
{
	int i, j, row, col, S = ov_scale(), cell = 2 * S, adv = 8 * S;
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
static void ov_flush(void)   /* emit the accumulated overlay quads as one draw call */
{
	if (g_ov_n <= 0) return;
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_DISABLE);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetVertexShader(FVF_GEOM);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_ov_n / 3, g_ov, sizeof(DXV));
	g_ov_n = 0;
	g_bmode = -1; g_bslot = -1; g_bblend = 0;   /* force next batch to re-apply states */
	invalidate_state_cache();
}

/* ---- atlas-font overlay text (reuses the GUI font g_tx_font, 0 extra MB) -----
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
	if (g_otn <= 0 || !font) { g_otn = 0; return; }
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

/* PERMANENT (not part of the toggle-able debug panel): FPS + total RAM used (MB),
 * top-right. Always drawn. */
extern "C" int g_reset_hold_ms;   /* DIAG (xbox_input.c): reset-combo hold in ms */

/* TV encoder type for the corner readout (AV_QUERY_ENCODER_TYPE=16): 0=Conexant CX2587x,
 * 1=Focus FS45x, (2=Xcalibur if the kernel reports it). Tells us whether the analog 240p
 * NI_OUT path even applies to this console. Queried once, cached; safe read-only call. */
static int g_enc_type = -1;
static unsigned enc_type(void)
{
	if (g_enc_type < 0) {
		unsigned long t = 0xff;
		AvSendTVEncoderOption(NULL, 16, 0, &t);
		g_enc_type = (int)t;
	}
	return (unsigned)g_enc_type;
}

static void draw_corner(void)
{
	MEMORYSTATUS ms;
	int S = ov_scale(), dy = 12 * S, adv = 8 * S;
	int mx = g_img_w / 40, my = g_img_h / 40;      /* inset within the visible PICTURE (aspect-aware) */
	int pw = 11 * adv;                             /* label(3) + gap + ~6-digit value */
	int px = g_img_x + g_img_w - mx - pw;          /* right edge of the picture, not the framebuffer */
	int py = g_img_y + my;                         /* top of the picture + inset (clears letterbox bar) */
	int tx = px + 3 * S, ty = py + 3 * S;
	unsigned usedmb;
	GlobalMemoryStatus(&ms);
	usedmb = (unsigned)((ms.dwTotalPhys - ms.dwAvailPhys) >> 20);
	g_ov_n = 0;
	ov_rect((float)px, (float)py, (float)pw, (float)(7*dy + 6*S), 0xff101018);
	ov_row(tx, ty + 0*dy, "FPS", g_fps_value, g_fps_value >= 55 ? 0xff00ff00 : 0xffffc000);
	ov_row(tx, ty + 1*dy, "RAM", usedmb,      0xff00ffff);   /* MB in use */
	ov_row(tx, ty + 2*dy, "RES", (unsigned)g_fb_w, 0xffffd040); /* backbuffer width: 640 SD / 1280 720p / 1920 1080i */
	ov_row(tx, ty + 3*dy, "VM",  (unsigned)g_req_vmode, 0xffff80ff); /* requested mode from cfg: 0 SD / 1 720p / 2 1080i */
	ov_row(tx, ty + 4*dy, "VF",  (unsigned)g_vf_bits, 0xff80c0ff);   /* HD support: 1=480p 2=720p 4=1080i 8=wide (0/1 = SD-only cable) */
	ov_row(tx, ty + 5*dy, "ENC", enc_type(), 0xffffa0ff);    /* TV encoder: 0=Conexant 1=Focus 2=Xcalibur (240p NI_OUT = Conexant only) */
	ov_row(tx, ty + 6*dy, "RST", (unsigned)g_reset_hold_ms, g_reset_hold_ms > 0 ? 0xff40ff40 : 0xff406040); /* reset-combo hold ms */
	ov_flush();
}
static void draw_overlay(int flush_count, unsigned spin_ms)
{
	int S = ov_scale(), dy = 12 * S, adv = 8 * S;
	int mx = g_img_w / 40, my = g_img_h / 40;      /* inset within the visible PICTURE (aspect-aware) */
	int px = g_img_x + mx, py = g_img_y + my;      /* top-left of the picture + inset */
	int x = px + 3 * S, y = py + 3 * S;
	g_ov_n = 0;
	ov_rect((float)px, (float)py, (float)(14*adv), (float)(20*dy + 6*S), 0xff101018);   /* panel backdrop */
	ov_row(x, y + 0*dy, "FPS", g_fps_value,            g_fps_value >= 55 ? 0xff00ff00 : 0xffffc000);
	ov_row(x, y + 1*dy, "CPU", g_cpu_avg,              0xff00ff90);   /* CPU work/frame us, 500ms avg (grows = bandwidth-bound) */
	ov_row(x, y + 2*dy, "GPU", g_gpu_avg,              g_gpu_avg >= 50 ? 0xffff5050 : 0xff00ffff); /* renderer %% of frame, avg */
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
	/* ---- checkpoint breakdown: where the between-presents CPU goes (CPU = LRC + GEO) + the 2nd pass + pad polls ---- */
	ov_row(x, y +15*dy, "LRC", g_lrc_avg,             0xff00ff90);   /* lightrec emulation us/frame (cpu - geometry) */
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
extern "C" unsigned xbox_pgxp_bytes(void);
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

static void draw_mem_overlay(void)
{
	MEMORYSTATUS ms;
	int S = ov_scale();
	int h  = 9 * S;            /* body cap height */
	int rh = 12 * S;           /* row pitch */
	int th = 12 * S;           /* title height */
	int valoff = h * 4;        /* value column offset from the label */
	int mx = g_img_w / 40, my = g_img_h / 40;
	int px = g_img_x + mx, py = g_img_y + my;
	int x  = px + 4 * S, y;
	int lx = x + h + 3*S;      /* label column (leaves a swatch column at x) */
	int vx = lx + valoff;      /* value column */
	int bw = 12 * S;           /* bank-bar width */
	int bx = vx + h*3 + 6*S;   /* bar column (right of the values) */
	int cat_y0 = py + 6*S + th + 4*S + 3*rh + 3*S;   /* first category row Y */
	int panel_w = (bx + bw + 4*S) - px, panel_h = th + 8*S + 16*rh;
	char num[16];
	unsigned total, freeb, used, sys, sum;
	int upper = g_tex_upper;
	unsigned ps1  = (8u<<20) + 0x80000u + 0x10000u + 0x10000u;   /* RAM window + BIOS + psxP + psxH */
	unsigned jit  = 8u << 20;                                     /* CODE_BUFFER_SIZE */
	unsigned idx  = (unsigned)g_idxpool_n * (256u*256u*1u);
	unsigned fb   = (unsigned)g_texpool_n * (256u*256u*2u);
	unsigned pal  = (unsigned)g_palpool_n * 128u;                 /* P32 data (obj overhead -> SYS) */
	unsigned comp = (unsigned)g_fb_w * (unsigned)g_fb_h * 4u;
	unsigned rts  = 3u*(1024u*512u*2u) + comp;                    /* frt + frt_copy + vram_tex + comp */
	unsigned swap = 3u * comp;                                    /* triple-buffered FLIP */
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
	DXVT q[6]; int i;
	float L = 400, T = 40, R = 620, B = 260;
	if (!g_p8tex) p8_spike_init();
	if (!g_p8tex || !g_p8pal) return;
	q[0].x=L; q[0].y=T; q[0].u=0; q[0].v=0;          /* swizzled -> NORMALIZED UVs */
	q[1].x=R; q[1].y=T; q[1].u=1; q[1].v=0;
	q[2].x=R; q[2].y=B; q[2].u=1; q[2].v=1;
	q[3]=q[0]; q[4]=q[2];
	q[5].x=L; q[5].y=B; q[5].u=0; q[5].v=1;
	for (i = 0; i < 6; i++) { q[i].z = 0.0f; q[i].color = 0xffffffff; }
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

/* Draw the composited frame (g_comp_tex) onto the CURRENT render target as a 1:1 fullscreen
 * quad. Same size as the back buffer, so point-sampled clamp = an exact copy. This is the
 * present path (vs CopyRects, which can't involve the active render target on Xbox) and it
 * matches how the GUI reaches the screen (draw + flip), so interlaced 1080i behaves too. */
static void present_comp_quad(void)
{
	DXVT q[6];
	float W = (float)g_fb_w, H = (float)g_fb_h;
	int i;
	/* LIN texture -> TEXEL UVs (0..w, 0..h), not normalized. */
	q[0].x = 0; q[0].y = 0; q[0].u = 0; q[0].v = 0;
	q[1].x = W; q[1].y = 0; q[1].u = W; q[1].v = 0;
	q[2].x = W; q[2].y = H; q[2].u = W; q[2].v = H;
	q[3] = q[0]; q[4] = q[2];
	q[5].x = 0; q[5].y = H; q[5].u = 0; q[5].v = H;
	for (i = 0; i < 6; i++) { q[i].z = 0.0f; q[i].rhw = 1.0f; q[i].color = 0xffffffff; }
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
	g_dev->SetTextureStageState(0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
	g_dev->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_POINT);
	g_dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_POINT);
	g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	g_dev->SetTexture(0, g_comp_tex);
	g_dev->SetVertexShader(FVF_TEX);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(DXVT));
	g_dev->SetTexture(0, NULL);
	invalidate_state_cache();
}

/* DEBUG (NV-B2 validation): present the whole 1024x512 VRAM-RT instead of g_comp,
 * so we can SEE the rendered mirror on hardware (the PC F8 view's Xbox twin). */
static int g_show_rt = 0;   /* 1 = present the VRAM-RT (debug); 0 = normal display */
extern "C" void xbox_dx8_show_vram_rt(int on) { g_show_rt = on; }
static void present_rt_quad(void)
{
	DXVT q[6];
	float W = (float)g_fb_w, H = (float)g_fb_h;
	int i;
	if (!g_frt) { present_comp_quad(); return; }
	q[0].x = 0; q[0].y = 0; q[0].u = 0;    q[0].v = 0;       /* LIN -> texel UVs over the full RT */
	q[1].x = W; q[1].y = 0; q[1].u = 1024; q[1].v = 0;
	q[2].x = W; q[2].y = H; q[2].u = 1024; q[2].v = 512;
	q[3] = q[0]; q[4] = q[2];
	q[5].x = 0; q[5].y = H; q[5].u = 0;    q[5].v = 512;
	for (i = 0; i < 6; i++) { q[i].z = 0.0f; q[i].rhw = 1.0f; q[i].color = 0xffffffff; }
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

/* replay the frame's accumulated VRAM writes (geometry + fills + uploads) into the
 * persistent private VRAM-RT, in command order. */
static void rt_flush(int replay_geom)
{
	int i;
	DWORD cur_vs = 0;   /* track the bound RT shader to avoid redundant SetVertexShader */
	if (!g_frt_surf || g_rtcmdn == 0) { g_rtcmdn = 0; g_rt_upn = 0; return; }
	/* RTF gate: when this frame did no VRAM read-back, the geometry replay (the expensive 2nd
	 * render = the FPS lever) is unneeded. Still apply fills/uploads (persistent VRAM content
	 * that a LATER frame may read); if there are none either, skip the whole pass + RT switch. */
	if (!replay_geom) {
		int has_persist = 0;
		for (i = 0; i < g_rtcmdn; i++) if (g_rtcmd[i].type == 1 || g_rtcmd[i].type == 2) { has_persist = 1; break; }
		if (!has_persist) { g_rtcmdn = 0; g_rt_upn = 0; return; }
	}
	/* pre-pass: stage all upload pixels into g_vram_tex once (avoids locking a DEFAULT
	 * texture mid render-loop). Overlapping same-region uploads resolve last-wins. */
	{
		int any_up = 0;
		for (i = 0; i < g_rtcmdn; i++) if (g_rtcmd[i].type == 2) { any_up = 1; break; }
		if (any_up && g_vram_tex) {
			D3DLOCKED_RECT lr;
			if (SUCCEEDED(g_vram_tex->LockRect(0, &lr, NULL, 0))) {
				for (i = 0; i < g_rtcmdn; i++) if (g_rtcmd[i].type == 2) {
					int r, uw = g_rtcmd[i].fw, uh = g_rtcmd[i].fh, ux = g_rtcmd[i].fx, uy = g_rtcmd[i].fy;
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
	{
		int any_fb = 0;
		for (i = 0; i < g_rtcmdn; i++) if (g_rtcmd[i].type == 4) { any_fb = 1; break; }
		if (any_fb && g_frt_copy_surf) g_dev->CopyRects(g_frt_surf, NULL, 0, g_frt_copy_surf, NULL);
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
	for (i = 0; i < g_rtcmdn; i++) {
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
			g_dev->SetTexture(0, g_frt_copy);
			g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_rtcmd[i].count / 3, g_btex + g_rtcmd[i].start, sizeof(DXVT));
		} else {                               /* geometry: replay the screen accumulator at native coords */
			int tk = g_rtcmd[i].texkind;
			DWORD want = (tk == 0) ? g_rt_vs_flat : g_rt_vs_tex;
			if (!replay_geom) continue;        /* RTF gate: gameplay frame -> skip the geometry replay */
			if (cur_vs != want) { g_dev->SetVertexShader(want); cur_vs = want; }
			apply_blend(g_rtcmd[i].blend);
			if (tk == 0) {
				g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_DISABLE);
				g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
				g_dev->SetTexture(0, NULL);
				g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_rtcmd[i].count / 3, g_bflat + g_rtcmd[i].start, sizeof(DXV));
			} else {
				g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
				g_dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
				if (tk == 2) { g_dev->SetPalette(0, g_palpool[g_rtcmd[i].palslot]); g_dev->SetTexture(0, g_idxpool[g_rtcmd[i].slot]); }
				else         { g_dev->SetTexture(0, g_texpool[g_rtcmd[i].slot]); }
				g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_rtcmd[i].count / 3, g_btex + g_rtcmd[i].start, sizeof(DXVT));
			}
		}
	}
	g_dev->EndScene();
	g_dev->SetRenderTarget(g_comp, NULL);   /* restore display RT */
	set_ortho();                            /* restore screen projection (XYZ geometry next frame) */
	invalidate_state_cache();
	g_rtcmdn = 0; g_rt_upn = 0;
}

/* ============================ EXPERIMENTAL: 240p output ============================
 * The OG Xbox has NO D3D-blessed sub-480 mode -- the XDK mode table bottoms out at
 * 640x480 (verified against a retail title's mode walker + the May-2020 kernel leak's
 * avmode.h). True 240p is therefore off-script: bring up a normal 480i NTSC device,
 * then reprogram the scanout to a PROGRESSIVE 240-line raster.
 *
 * Mechanism (from the leak's ntos/av/modeset.c + nv_ref_2a.h):
 *   - 480i NTSC = 525-line frame = two 262.5-line fields; the trailing HALF line is
 *     what slots field 2 between field 1. Make the vertical total an INTEGER (~262) and
 *     every field lands on the SAME lines -> the CRT redraws the same 240 lines 60x/s
 *     = progressive 240p.
 *   - NV2A CRTC vertical timing = PRAMDAC FP_* regs, MMIO at 0xFD000000 (Xbox has a
 *     flat address space, so the XBE can write GPU MMIO directly): FP_VDISPLAY_END
 *     0x680800, FP_VTOTAL 0x680804.
 *   - In SDTV the TV encoder (Conexant 0x8A / Focus 0xD4) is the timing MASTER (CRTC
 *     slaved, CR0x28=0x80) and synthesizes the field/burst, so we ALSO drop the flicker
 *     filter (a vertical blend -- pointless for progressive) and leave a best-effort raw
 *     encoder poke hook. The leak documents NO encoder interlace-off register, so the
 *     NV2A half-line removal is the GROUNDED lever; the raw encoder write is the unknown.
 *
 * CRT-ONLY and unverified. Gated behind video_mode==3 and applied only AFTER the GUI
 * (which stays 480i), so a no-signal result is recoverable by reboot. A wrong write just
 * blanks the signal -- it cannot damage hardware. */
#define NV2A_MMIO                   0xFD000000u
/* NV2A PRAMDAC flat-panel VERTICAL timing block (nv_ref_2a.h). All 7 must move together
 * or the raster is incoherent and the CRTC hangs. Horizontal/clock/encoder stay at 480i
 * (240p shares 480i's 15kHz hsync), so ONLY this block changes. */
#define NV_PRAMDAC_FP_VDISPLAY_END  0x680800u
#define NV_PRAMDAC_FP_VTOTAL        0x680804u
#define NV_PRAMDAC_FP_VCRTC         0x680808u
#define NV_PRAMDAC_FP_VSYNC_START   0x68080cu
#define NV_PRAMDAC_FP_VSYNC_END     0x680810u
#define NV_PRAMDAC_FP_VVALID_START  0x680814u
#define NV_PRAMDAC_FP_VVALID_END    0x680818u
#define NV_PRAMDAC_FP_DEBUG_0       0x680880u   /* pclk-stall control (modeset.c guard) */
#define NV_PRMCIO_INP0_COLOR        0x6013dau   /* VGA input-status byte; bit3 = vretrace */
#define NV_PRMCIO_CRX               0x6013d4u   /* VGA CRTC index port (modeset.c CRTC_WR) */
#define NV_PRMCIO_CR                0x6013d5u   /* VGA CRTC data port */

/* Timing rewrite control. The NAKED FP_VTOTAL/VDISPLAY write FROZE real NV2A on the bios
 * screen (2026-06-23; xemu was fine -- it doesn't model the CRTC) because rewriting CRTC
 * timing mid-scanout hangs the GPU. P240_DO_VTOTAL=1 uses a GUARDED sequence (disable
 * pclk stalling via FP_DEBUG_0 + sync to vblank + write + restore -- the minimal subset
 * of modeset.c's unlock/resync dance). Set 0 to ship flicker-off-only (boots, not 240p).
 * NOTE 2026-06-24: the NV2A is the timing MASTER (encoder SLAVER=1 follows its sync), so
 * its vertical timing DOES drive the output. The earlier FP-only halve black-screened
 * because NV2A vertical timing lives in TWO register sets (PRAMDAC FP + VGA CRTC).
 * OFF for the encoder-tuning session: the NV2A timing write is our most freeze-prone code
 * (intermittent hangs on HW) and we don't need it to tune the ENCODER. Pure encoder
 * (NI_OUT + the tunable input-timing regs) on the NV2A's native timing gives a stable,
 * readable rolling baseline to dial from. Re-enable once the encoder values are nailed. */
#define P240_DO_VTOTAL  0

/* Per-encoder vertical reprogram (the SDTV timing MASTER). The NV2A halve alone leaves
 * the encoder at 480i -> the frame paints twice. True 240p needs the encoder's vertical
 * line count halved too. Each encoder spreads vertical timing across MANY registers (no
 * single VTOTAL); the candidate sets in apply_240p_encoder() were found by diffing the
 * leak's AvpTVRegisters NTSC(525) vs PAL(625) rows. The 262-line VALUES + the interlace-
 * enable bit still need the datasheet + CRT validation. Conexant NI_OUT is wired
 * (datasheet-exact) but ONLY matters for ANALOG CRT output -- HDMI taps (Project
 * Stellar / XboxHD+) read the NV2A DIGITAL bus and bypass the encoder, and NI_OUT
 * changes the FIELD pin some taps sync on (-> black). So this is ANALOG-ONLY: it
 * applies to COMPONENT (YPbPr) and the AV port, NOT the HDMI tap. ON for a component
 * + CRT/240p-scaler test; turn OFF (and P240_DO_VTOTAL too) if outputting via HDMI. */
#define P240_DO_ENCODER 1

/* 1:1 native-240p encoder INPUT timing. The Conexant has a full input-timing + scaler +
 * output pipeline; we'd only flipped NI_OUT (output) while the INPUT regs still said
 * 525/480 interlaced -> mismatch -> roll. For pixel-exact 1:1 we tell it the input is now
 * 262/240 progressive (matching the halved NV2A) with UNITY vertical scale, then issue
 * TIMING_RST (reg 0x6C bit7) -- which the datasheet REQUIRES after a video-type change and
 * which we'd never done. V_SCALE[13:0]=(VSR-1)*4096; VSR=1 (1:1) -> 0 (prose says "4096 to
 * disable" but the formula gives 0 for unity; flip the #define if 0 doesn't lock). */
#define P240_DO_INPUT   1     /* reprogram encoder input timing for 1:1 (vs NI_OUT-only) */
#define P240_V_LINESI   262   /* total input lines (must match NV2A VTOTAL) */
#define P240_V_ACTIVEI  240   /* active input lines */
#define P240_V_SCALE    4096  /* datasheet: "set 4096 to disable scaling for noninterlaced input" (0 gave static) */

static volatile int g_240p_armed;    /* main() sets this after the GUI */
static int          g_240p_state;    /* 0 off, 1 armed, 2 applied */
static int          g_240p_enc = -1; /* encoder type: 0=Conexant 871, 1=Focus, -1 unknown */

extern "C" void xbox_dx8_arm_240p(void)
{
	g_240p_armed = 1;
	if (g_240p_state == 0) g_240p_state = 1;
}
extern "C" int xbox_dx8_240p_state(int *enc)
{
	if (enc) *enc = g_240p_enc;
	return g_240p_state;
}

#if P240_DO_ENCODER
/* ---- live 240p timing tuner (Conexant) --------------------------------------
 * Dialing analog 240p by rebuild-per-guess is too slow, so these Conexant timing
 * fields are tunable live on the CRT: D-pad Up/Down selects a field, the analog
 * triggers (L=dec, R=inc) nudge it, and each change is written to the encoder +
 * TIMING_RST immediately. Values shown on the 240p tuner overlay. Order/index used
 * by tune_apply() below -- keep in sync. Seeded from the datasheet 1:1 guess + the
 * kernel's live porch values (VBLANKI/VBLANKO/VACTIVEO) at first apply. */
/* step deliberately BIG so one tap = an obvious change (confirm the writes affect output;
 * dial finer later). D-pad L/R = 1 step, triggers = 4 steps. */
static struct { const char *nm; int val, lo, hi, step; } g_tune[] = {
	{ "VSCALE",   P240_V_SCALE,   0,   16383, 2048 }, /* 0: vertical scaler coeff   */
	{ "VLINESI",  P240_V_LINESI,  200, 600,   32   }, /* 1: total input lines       */
	{ "VACTIVEI", P240_V_ACTIVEI, 100, 540,   32   }, /* 2: active input lines      */
	{ "VBLANKI",  22,             0,   120,   16   }, /* 3: input blank lines       */
	{ "VBLANKO",  22,             0,   120,   16   }, /* 4: first active OUTPUT line */
	{ "VACTIVEO", 240,            100, 540,   32   }, /* 5: active output lines      */
};
#define TUNE_N ((int)(sizeof(g_tune)/sizeof(g_tune[0])))
static int g_tune_sel;
static int g_tune_rb = -1;   /* readback of the last-written field's primary reg (write-stuck check) */
static const UCHAR g_tune_prim[TUNE_N] = { 0x98, 0x90, 0x94, 0x92, 0x82, 0x84 };  /* [7:0] reg per field */

/* Write ONLY field `idx` to the Conexant (packed per the register map) + TIMING_RST.
 * Per-field (not all-at-once) so we can isolate which timing value fixes the roll vs.
 * which causes static -- change one variable at a time from the working baseline. */
static void tune_write(int idx)
{
	int val = g_tune[idx].val;
	ULONG r = 0, r2 = 0, t = 0;
	switch (idx) {
	case 0:  /* VSCALE: 0x98[7:0], 0x9A[5:0] */
		HalReadSMBusValue(0x8A, 0x9A, FALSE, &r);
		HalWriteSMBusValue(0x8A, 0x98, FALSE, val & 0xFF);
		HalWriteSMBusValue(0x8A, 0x9A, FALSE, (r & ~0x3Fu) | ((val >> 8) & 0x3F));
		break;
	case 1:  /* VLINESI: 0x90[7:0], 0x96[1:0], 0x38[1] */
		HalReadSMBusValue(0x8A, 0x96, FALSE, &r);
		HalReadSMBusValue(0x8A, 0x38, FALSE, &r2);
		HalWriteSMBusValue(0x8A, 0x90, FALSE, val & 0xFF);
		HalWriteSMBusValue(0x8A, 0x96, FALSE, (r & ~0x03u) | ((val >> 8) & 0x03));
		HalWriteSMBusValue(0x8A, 0x38, FALSE, (r2 & ~0x02u) | (((val >> 10) & 1) << 1));
		break;
	case 2:  /* VACTIVEI: 0x94[7:0], 0x96[3:2] */
		HalReadSMBusValue(0x8A, 0x96, FALSE, &r);
		HalWriteSMBusValue(0x8A, 0x94, FALSE, val & 0xFF);
		HalWriteSMBusValue(0x8A, 0x96, FALSE, (r & ~0x0Cu) | (((val >> 8) & 0x03) << 2));
		break;
	case 3:  /* VBLANKI: 0x92[7:0] */
		HalWriteSMBusValue(0x8A, 0x92, FALSE, val & 0xFF);
		break;
	case 4:  /* VBLANKO: 0x82[7:0] */
		HalWriteSMBusValue(0x8A, 0x82, FALSE, val & 0xFF);
		break;
	case 5:  /* VACTIVEO: 0x84[7:0], 0x86[7] */
		HalReadSMBusValue(0x8A, 0x86, FALSE, &r);
		HalWriteSMBusValue(0x8A, 0x84, FALSE, val & 0xFF);
		HalWriteSMBusValue(0x8A, 0x86, FALSE, (r & ~0x80u) | (((val >> 8) & 1) << 7));
		break;
	}
	Sleep(2);
	HalReadSMBusValue(0x8A, 0x6C, FALSE, &t);
	HalWriteSMBusValue(0x8A, 0x6C, FALSE, t | 0x80u);   /* TIMING_RST latches the change */
	/* read the primary register back so the overlay can confirm the SMBus write stuck */
	{ ULONG rb = 0; HalReadSMBusValue(0x8A, g_tune_prim[idx], FALSE, &rb); g_tune_rb = (int)(rb & 0xFF); }
}

/* Seed every tuner field from the Conexant's LIVE values (the kernel's working 480i set),
 * so we nudge from reality (you'll see VLINESI=525 etc., not a guess). */
static void tune_seed(void)
{
	ULONG r90=0, r92=0, r94=0, r96=0, r98=0, r9a=0, r82=0, r84=0, r86=0, r38=0;
	HalReadSMBusValue(0x8A, 0x90, FALSE, &r90); HalReadSMBusValue(0x8A, 0x92, FALSE, &r92);
	HalReadSMBusValue(0x8A, 0x94, FALSE, &r94); HalReadSMBusValue(0x8A, 0x96, FALSE, &r96);
	HalReadSMBusValue(0x8A, 0x98, FALSE, &r98); HalReadSMBusValue(0x8A, 0x9A, FALSE, &r9a);
	HalReadSMBusValue(0x8A, 0x82, FALSE, &r82); HalReadSMBusValue(0x8A, 0x84, FALSE, &r84);
	HalReadSMBusValue(0x8A, 0x86, FALSE, &r86); HalReadSMBusValue(0x8A, 0x38, FALSE, &r38);
	g_tune[0].val = (r98 & 0xFF) | ((r9a & 0x3F) << 8);                       /* VSCALE   */
	g_tune[1].val = (r90 & 0xFF) | ((r96 & 0x03) << 8) | (((r38 >> 1) & 1) << 10); /* VLINESI */
	g_tune[2].val = (r94 & 0xFF) | (((r96 >> 2) & 0x03) << 8);                /* VACTIVEI */
	g_tune[3].val = r92 & 0xFF;                                               /* VBLANKI  */
	g_tune[4].val = r82 & 0xFF;                                               /* VBLANKO  */
	g_tune[5].val = (r84 & 0xFF) | (((r86 >> 7) & 1) << 8);                   /* VACTIVEO */
}

/* Input hook (from xbox_input.c). sel_d: -1/+1 changes selected field; adj_d nudges the
 * selected field by adj_d*step and writes ONLY that field. No-op unless 240p is active. */
extern "C" void xbox_dx8_240p_tune(int sel_d, int adj_d)
{
	if (g_240p_state != 2) return;
	if (sel_d) g_tune_sel = (g_tune_sel + sel_d + TUNE_N) % TUNE_N;
	if (adj_d) {
		int *v = &g_tune[g_tune_sel].val;
		*v += adj_d * g_tune[g_tune_sel].step;
		if (*v < g_tune[g_tune_sel].lo) *v = g_tune[g_tune_sel].lo;
		if (*v > g_tune[g_tune_sel].hi) *v = g_tune[g_tune_sel].hi;
		tune_write(g_tune_sel);
	}
}

/* Tuner overlay: lists each field + value, selected one highlighted. Drawn in present. */
static void draw_tune_overlay(void)
{
	int S = ov_scale(), dy = 12 * S, i;
	int px = g_img_x + g_img_w / 40, py = g_img_y + g_img_h / 3;
	int tx = px + 3 * S, ty = py + 3 * S;
	if (g_240p_state != 2) return;
	g_ov_n = 0;
	ov_rect((float)px, (float)py, (float)(13 * 8 * S), (float)((TUNE_N + 1) * dy + 6 * S), 0xff101018);
	for (i = 0; i < TUNE_N; i++)
		ov_row(tx, ty + i * dy, g_tune[i].nm, (unsigned)g_tune[i].val,
		       i == g_tune_sel ? 0xff40ff40 : 0xffb0b0b0);
	/* readback row: should match the selected field's low byte (val & 0xFF) if the write
	 * stuck. Green = matches (write works), red = mismatch/frozen (SMBus write not landing). */
	if (g_tune_rb >= 0) {
		int want = g_tune[g_tune_sel].val & 0xFF;
		ov_row(tx, ty + TUNE_N * dy, "RB", (unsigned)g_tune_rb,
		       g_tune_rb == want ? 0xff40ff40 : 0xffff4040);
	}
	ov_flush();
}

/* Switch the encoder to noninterlaced (progressive) output so it stops emitting 480i
 * (which made the 262-line NV2A frame paint twice). enc: 0=Conexant CX25870/871 (0x8A),
 * 1=Focus FS453/4 (0xD4), else=Xcalibur (1.6). Datasheet-grounded per encoder. */
static void apply_240p_encoder(int enc)
{
	switch (enc) {
	case 0: {
		/* CONEXANT CX25870/871 @ 0x8A, register 0xA2 (datasheet 100381B):
		 *   bit 0 NI_OUT    = 1 -> noninterlaced 262-line output (sec 1.3.33, Fig 1-17)
		 *   bit 3 VSYNC_DUR = 1 -> 3-line INTEGER vsync (0 = 2.5-line half-line = the roll)
		 * VSYNC_DUR experiment: =1 (3-line) gave a clean image w/ a smooth vertical roll in
		 * master mode; trying =0 (2.5-line vsync WITH serration pulses = the standard NTSC
		 * vertical-sync the CRT's AFC locks to) to see if vertical catches. So write NI_OUT
		 * only (0x01), leaving VSYNC_DUR=0. RMW to keep PAL_MD/625LINE/SETUP/FM/DIS_SCRST.
		 * (Color refinement TODO: 30Hz subcarrier offset MSC[31:0] @ 0xB4/0xB2/0xB0/0xAE.) */
		ULONG v = 0;
		HalReadSMBusValue(0x8A, 0xA2, FALSE, &v);
		HalWriteSMBusValue(0x8A, 0xA2, FALSE, (v | 0x01) & ~0x08u);   /* NI_OUT on, VSYNC_DUR off */
#if P240_DO_INPUT
		/* Seed the tuner's PORCH fields (VBLANKI/VBLANKO/VACTIVEO) from the kernel's live
		 * 480i values (known-good NTSC vertical positioning), then write the whole 1:1 input-
		 * timing set via tune_apply (V_LINESI/V_ACTIVEI/V_SCALE come from the #define seeds).
		 * From here the live tuner adjusts any field on the CRT. */
		/* Seed the tuner from the encoder's LIVE 480i values; do NOT write anything yet.
		 * Boot stays in the readable NI_OUT rolling state (the full input-timing write gave
		 * static). The tuner then changes ONE field at a time from the real kernel values, so
		 * we always dial in from a picture we can see and can isolate each variable. */
		tune_seed();
#endif
		break;
	}
	case 1:
		/* FOCUS FS453/4 @ 0xD4: the HW reference (V3.0) documents SDTV output as ALWAYS
		 * interlaced (encode/interlace after vertical scaling) -- no NI_OUT-equivalent bit
		 * in this doc. True 240p on a Focus console needs the fuller register spec or an
		 * alternative (e.g. driving VTOTAL/VACTIVE/VSC so fields repeat). NOT wired yet. */
		break;
	default:
		/* XCALIBUR (Xbox 1.6) -- NVIDIA on-die, no public datasheet, not in the leak.
		 * SLOT RESERVED until a register source is found. */
		break;
	}
}
#endif

#if P240_DO_VTOTAL
/* VGA CRTC index/data access (NV2A MMIO), same as modeset.c's CRTC_WR/CRTC_RD. */
static UCHAR crtc_rd(UCHAR reg)
{
	*(volatile UCHAR *)(NV2A_MMIO + NV_PRMCIO_CRX) = reg;
	return *(volatile UCHAR *)(NV2A_MMIO + NV_PRMCIO_CR);
}
static void crtc_wr(UCHAR reg, UCHAR val)
{
	*(volatile UCHAR *)(NV2A_MMIO + NV_PRMCIO_CRX) = reg;
	*(volatile UCHAR *)(NV2A_MMIO + NV_PRMCIO_CR) = val;
}
/* Halve the NV2A's VGA-CRTC vertical timing (10-bit values packed across CR06/07/09/
 * 10/11/12/15/16). The NV2A defines vertical timing in BOTH the PRAMDAC FP regs AND
 * this VGA CRTC set; they must agree or the raster is incoherent -> black (that was the
 * earlier FP-only bug). Read-reconstruct-halve-repack so we scale whatever the kernel
 * set and preserve non-vertical bits. (<1024 lines so the NV extended overflow regs stay
 * zero -- only the standard VGA overflow matters.) Caller does this in the guarded window. */
static void crtc_halve_vertical(void)
{
	UCHAR cr07 = crtc_rd(0x07), cr09 = crtc_rd(0x09), cr11 = crtc_rd(0x11);
	int vt  = crtc_rd(0x06) | ((cr07 & 1) << 8)        | (((cr07 >> 5) & 1) << 9);
	int vd  = crtc_rd(0x12) | (((cr07 >> 1) & 1) << 8) | (((cr07 >> 6) & 1) << 9);
	int vrs = crtc_rd(0x10) | (((cr07 >> 2) & 1) << 8) | (((cr07 >> 7) & 1) << 9);
	int vbs = crtc_rd(0x15) | (((cr07 >> 3) & 1) << 8) | (((cr09 >> 5) & 1) << 9);
	int vrw = ((cr11 & 0x0F) - (vrs & 0x0F)) & 0x0F;      /* vsync width (lines) */
	int vbw = (crtc_rd(0x16) - (vbs & 0xFF)) & 0xFF;      /* vblank width (lines) */
	int nvt = vt >> 1, nvd = vd >> 1, nvrs = vrs >> 1, nvbs = vbs >> 1;
	int nvre = (nvrs + (vrw ? vrw : 2)) & 0x0F;
	int nvbe = (nvbs + (vbw >> 1)) & 0xFF;
	UCHAR ncr07 = (UCHAR)((cr07 & 0x10)                  /* keep line-compare bit8 */
		| ((nvt  >> 8) & 1)        | (((nvd  >> 8) & 1) << 1)
		| (((nvrs >> 8) & 1) << 2) | (((nvbs >> 8) & 1) << 3)
		| (((nvt  >> 9) & 1) << 5) | (((nvd  >> 9) & 1) << 6) | (((nvrs >> 9) & 1) << 7));
	UCHAR ncr09 = (UCHAR)((cr09 & ~0x20) | (((nvbs >> 9) & 1) << 5));
	crtc_wr(0x11, (UCHAR)(cr11 & 0x7F));                  /* clear CR0-7 write-protect */
	crtc_wr(0x06, (UCHAR)(nvt  & 0xFF));
	crtc_wr(0x07, ncr07);
	crtc_wr(0x09, ncr09);
	crtc_wr(0x10, (UCHAR)(nvrs & 0xFF));
	crtc_wr(0x12, (UCHAR)(nvd  & 0xFF));
	crtc_wr(0x15, (UCHAR)(nvbs & 0xFF));
	crtc_wr(0x16, (UCHAR)nvbe);
	crtc_wr(0x11, (UCHAR)((cr11 & 0x70) | (nvre & 0x0F)));/* CR11: vsync-end nibble, protect off */
}
#endif

static void apply_240p(void)
{
	unsigned long enc = 0;

	/* Detect/report the encoder (AV_QUERY_ENCODER_TYPE = 16): 0=Conexant 871, 1=Focus.
	 * Proven-safe: KFC's runtime makes these AvSendTVEncoderOption calls. */
	AvSendTVEncoderOption(NULL, 16, 0, &enc);
	g_240p_enc = (int)enc;

	/* Flicker filter off (AV_OPTION_FLICKER_FILTER = 11, param 0) -- the vertical blend
	 * only hides interline twitter, which progressive output doesn't have. */
	AvSendTVEncoderOption(NULL, 11, 0, NULL);

#if P240_DO_VTOTAL
	/* THE grounded lever: collapse the 480i frame to a progressive 240-line raster.
	 * COHERENT vertical-block rewrite -- the 2-register version froze because VSYNC/
	 * VVALID/VCRTC stayed at 480i values while VTOTAL/VDISPLAY halved (vsync landed past
	 * the end of a 262-line frame -> impossible timing -> NV2A hang). 240p shares 480i's
	 * 15kHz hsync, so only the VERTICAL block moves: read the live kernel-programmed 480i
	 * values and halve the whole group together (frame 525 -> 262, etc.). GUARDED: pclk
	 * stalling off + vblank sync + restore (modeset.c); bounded spins can't deadlock. */
	{
		static const unsigned int vreg[7] = {
			NV_PRAMDAC_FP_VDISPLAY_END, NV_PRAMDAC_FP_VTOTAL, NV_PRAMDAC_FP_VCRTC,
			NV_PRAMDAC_FP_VSYNC_START,  NV_PRAMDAC_FP_VSYNC_END,
			NV_PRAMDAC_FP_VVALID_START, NV_PRAMDAC_FP_VVALID_END
		};
		volatile unsigned long *dbg0 = (volatile unsigned long *)(NV2A_MMIO + NV_PRAMDAC_FP_DEBUG_0);
		volatile unsigned char *inp0 = (volatile unsigned char *)(NV2A_MMIO + NV_PRMCIO_INP0_COLOR);
		unsigned long saved_dbg = *dbg0;
		unsigned long half[7];
		int i, s;
		for (i = 0; i < 7; i++)                                  /* snapshot 480i values, halve each */
			half[i] = (*(volatile unsigned long *)(NV2A_MMIO + vreg[i]) & 0xffff) >> 1;
		*dbg0 = 0x21121111;                                      /* disable pclk stalling (modeset.c) */
		for (s = 0; s < 2000000 &&  (*inp0 & 0x08); s++) ;       /* leave any current vblank */
		for (s = 0; s < 2000000 && !(*inp0 & 0x08); s++) ;       /* wait for vblank start */
		__asm sfence;
		for (i = 0; i < 7; i++)                                  /* write the FP block coherently */
			*(volatile unsigned long *)(NV2A_MMIO + vreg[i]) = half[i];
		crtc_halve_vertical();                                   /* AND the VGA CRTC set -- both must agree */
		for (s = 0; s < 2000000 &&  (*inp0 & 0x08); s++) ;
		for (s = 0; s < 2000000 && !(*inp0 & 0x08); s++) ;
		*dbg0 = saved_dbg;                                       /* restore pclk stalling */
	}
#endif

	/* Encoder vertical reprogram (the missing piece for true single-frame 240p).
	 * Gated off until the per-encoder {reg,val} tables are filled from datasheets. */
#if P240_DO_ENCODER
	apply_240p_encoder((int)enc);   /* NI_OUT is sticky (survives soft reset) -> apply once */
#endif

	g_240p_state = 2;
}
/* ================================================================================ */

extern "C" void xbox_dx8_present(int src_x, int src_y, int w, int h)
{
	int flush;
	unsigned spin_d, cpu_raw;
	static unsigned last_spin;
	static LONGLONG s_qpf, s_pend;       /* QPF + QPC at the END of the previous present */
	LARGE_INTEGER tnow_qpc;
	(void)src_x; (void)src_y; (void)w; (void)h;
	if (!g_dev) return;
	if (g_240p_armed) { g_240p_armed = 0; apply_240p(); }   /* EXPERIMENTAL 240p: once, post-GUI (NI_OUT is sticky) */
	if (!s_qpf) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qpf = f.QuadPart ? f.QuadPart : 1; }
	/* CPU work since the last present ended = emulation + GP0 rendering (resolution-INDEPENDENT
	 * in instructions). If this grows at 1080i it's UMA bandwidth contention (the larger scanout
	 * starves the bus); if it stays flat the 1080i cost is purely GPU fill. Idle (limiter spin)
	 * is subtracted below. */
	QueryPerformanceCounter(&tnow_qpc);
	cpu_raw = s_pend ? (unsigned)((tnow_qpc.QuadPart - s_pend) * 1000000 / s_qpf) : 0;

	flush_batch();   /* drain any queued geometry before closing the scene */
	flush = g_flush_count; g_flush_count = 0;       /* draw calls this frame */
	spin_d = xbox_fl_spin_ms - last_spin; last_spin = xbox_fl_spin_ms;  /* spin ms this frame */
	g_cpu_us = (cpu_raw > spin_d * 1000u) ? cpu_raw - spin_d * 1000u : 0;  /* remove limiter idle */

	/* FPS over ~500ms windows (steady readout) */
	g_fps_frames++;
	{ unsigned int tnow = GetTickCount();
	  if (g_fps_t0 == 0) g_fps_t0 = tnow;
	  else if (tnow - g_fps_t0 >= 500) {
	      g_fps_value = (g_fps_frames * 1000u) / (tnow - g_fps_t0);
	      g_fps_frames = 0; g_fps_t0 = tnow; } }

	if (g_p8_spike) p8_spike_draw();          /* SPIKE: validate P8+palette+swizzle */
	if (g_overlay_mode == 1)      draw_overlay(flush, spin_d);   /* perf counters */
	else if (g_overlay_mode == 2) draw_mem_overlay();            /* memory page */
	draw_corner();                            /* PERMANENT: FPS + RAM (top-right) */
#if P240_DO_ENCODER
	draw_tune_overlay();                      /* 240p live timing tuner (no-op unless 240p) */
#endif
	clear_pillarbox_bars();                   /* keep HD side bars black (no-op in SD) */

	if (g_scene) { g_dev->EndScene(); g_scene = 0; }
	{   /* time the 2nd VRAM-RT geometry pass (RTF) -- the ungated cost we're profiling */
		LARGE_INTEGER ra, rb;
		QueryPerformanceCounter(&ra);
		rt_flush(g_frame_feedback);   /* RTF gate: replay geometry into the RT only on feedback frames */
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
		if (g_comp_tex) {
			IDirect3DSurface8 *bb = 0;
			if (SUCCEEDED(g_dev->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
				g_dev->SetRenderTarget(bb, NULL);
				g_dev->BeginScene();
				if (g_show_rt) present_rt_quad();   /* NV-B2 validation: show the VRAM-RT */
				else           present_comp_quad();
				g_dev->EndScene();
				bb->Release();
			}
		}
		QueryPerformanceCounter(&tp1);
		g_dev->Present(NULL, NULL, NULL, NULL);
		QueryPerformanceCounter(&tp2);
		g_prs_us = (unsigned)((tp1.QuadPart - tp0.QuadPart) * 1000000 / s_qpf);
		g_flp_us = (unsigned)((tp2.QuadPart - tp1.QuadPart) * 1000000 / s_qpf);
	}
	begin_frame();   /* re-bind g_comp + open the next frame's scene (no clear) */
	QueryPerformanceCounter(&tnow_qpc);   /* mark present END for next frame's CPU-work timer */
	s_pend = tnow_qpc.QuadPart;

	/* Smooth the jittery per-frame timings into 500ms averages so they're readable. */
	{
		static unsigned w_frames, w_t0;
		static unsigned long long w_cpu, w_prs, w_flp, w_gpu, w_spu, w_lrc, w_geo, w_rtf, w_pad;
		unsigned twin = GetTickCount();
		w_cpu += g_cpu_us; w_prs += g_prs_us; w_flp += g_flp_us; w_gpu += (unsigned)g_diag_gpu;
		w_spu += xbox_spu_us_frame; xbox_spu_us_frame = 0;   /* SPU mix us this frame */
		w_lrc += (g_cpu_us > g_geom_us) ? (g_cpu_us - g_geom_us) : 0;  /* lightrec = cpu - geometry */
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
