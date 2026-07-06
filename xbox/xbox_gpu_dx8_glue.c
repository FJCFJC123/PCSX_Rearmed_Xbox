/*
 * xbox_gpu_dx8_glue.c - gpulib renderer backend (DX8). Replaces gpu_unai.
 *
 * Implements the renderer_* interface gpu.c calls, parses the PS1 GP0 command
 * stream (model: gpu_unai/gpulib_if.cpp), and drives the NV2A via xbox_dx8.cpp.
 * Also provides the vout_* present path (-> xbox_dx8_present) and GPUopen.
 *
 * PHASE 1: untextured geometry (flat/gouraud polys+quads, mono sprites) + fill.
 * Textured primitives are drawn FLAT (base color) for now; textures are Phase 2.
 */
#include "plugins/gpulib/gpu.h"   /* struct psx_gpu gpu; renderer_*; PSX_GPU_STATUS_* */
#include "xbox_dx8.h"
#include "xbox_pgxp.h"            /* PGXP precise-vertex lookup ("anti-wobble") */
/* QueryPerformanceCounter (renderer time-share metric): xtl.h on Xbox (RXDK),
 * windows.h on the PC D3D9 debug build (PC_DX8). The renderer logic below is
 * identical on both; only the device backend (xbox_gpu_dx8.cpp vs pc_gpu_d3d9.cpp)
 * differs. RXDK builds don't define PC_DX8 -> they take <xtl.h>, unchanged. */
#ifdef PC_DX8
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int g_feedlog;   /* unified-feed path trace, toggled by F11 (PC debug build only) */
static int g_primlog;   /* log textured prims for one frame (armed by F10 with the bb dump) */

/* Dump the raw gpu.vram (1024x512 BGR555) to a 24-bit BMP. Shows what the CORE has in
 * VRAM vs what the DX8 texture cache decoded -> distinguishes a stale-VRAM (render-to-
 * VRAM/RTT) bug from a stale texture-cache bug. */
static void dump_vram_full(void)
{
	const unsigned short *vram = (const unsigned short *)gpu.vram;
	FILE *f; int row, col, pad, imgsz, filesz; unsigned char hdr[54], *line;
	const int W = 1024, H = 512;
	if (!vram) return;
	f = fopen("vram_full.bmp", "wb"); if (!f) return;
	pad = (4 - (W * 3) % 4) % 4; imgsz = (W * 3 + pad) * H; filesz = 54 + imgsz;
	memset(hdr, 0, 54); hdr[0] = 'B'; hdr[1] = 'M';
	*(int *)(hdr + 2) = filesz; *(int *)(hdr + 10) = 54;
	*(int *)(hdr + 14) = 40; *(int *)(hdr + 18) = W; *(int *)(hdr + 22) = H;
	hdr[26] = 1; hdr[28] = 24; *(int *)(hdr + 34) = imgsz;
	fwrite(hdr, 1, 54, f);
	line = (unsigned char *)malloc(W * 3 + pad);
	for (row = H - 1; row >= 0; row--) {
		const unsigned short *s = vram + row * 1024;
		memset(line, 0, W * 3 + pad);
		for (col = 0; col < W; col++) {
			unsigned short t = s[col];
			line[col*3+0] = (unsigned char)(((t >> 10) & 0x1f) << 3);
			line[col*3+1] = (unsigned char)(((t >>  5) & 0x1f) << 3);
			line[col*3+2] = (unsigned char)(( t        & 0x1f) << 3);
		}
		fwrite(line, 1, W * 3 + pad, f);
	}
	free(line); fclose(f);
	printf("[feed] dumped vram_full.bmp (1024x512)\n"); fflush(stdout);
}
#else
#include <xtl.h>
#endif

/* ---- PERF DIAGNOSTIC: texture-cache hits/misses per frame -> on-screen bars
 * (the clean stock xemu doesn't surface guest OutputDebugStringA). Read the bar
 * WIDTH in pixels:  GREEN = cache misses (1px each, capped 640),
 *                   BLUE  = textured draws/4 (1px each).
 * A green bar that fills the screen every frame == the cache is thrashing. */
static int g_off_x, g_off_y;       /* GP0(E5) drawing offset */
/* ACCURATE screen origin: PS1 has no explicit "buffer origin"; the set of DISPLAY-src values
 * (GP1 05) reveals the framebuffer bases. The buffer a primitive lands in = the largest base
 * <= its E5 offset. screen = vertex + off - base: == vertex for screen-relative games (off ==
 * base, e.g. Spyro/Ape Escape -> no regression), and recentres buffer-centered geometry whose
 * vertices straddle 0 (Crash: off = base + 256 -> +256). Replaces the wrong draw-area origin
 * (E3 can be a clip sub-region, not the buffer top -- that broke the BIOS logo). */
#define DISP_BASE_MAX 8
static int g_base_x[DISP_BASE_MAX], g_base_y[DISP_BASE_MAX], g_nbase_x, g_nbase_y;
static void disp_base_add(int *set, int *n, int v) {
	int i; for (i = 0; i < *n; i++) if (set[i] == v) return;
	if (*n < DISP_BASE_MAX) set[(*n)++] = v;
}
static int disp_base_of(const int *set, int n, int off) {  /* largest base <= off, else 0 */
	int i, best = 0, found = 0;
	for (i = 0; i < n; i++) if (set[i] <= off && (!found || set[i] > best)) { best = set[i]; found = 1; }
	return found ? best : 0;
}
/* framebuffer -> output-image transform (updated from gpu.screen each frame). The
 * image area is g_img_w_px x g_img_h_px pixels, offset g_px_off from the left for
 * the 4:3 pillarbox in HD modes. SD: img == 640x480, offset 0 (unchanged). */
static float g_sx = 2.0f, g_sy = 2.0f;   /* img_w/w, img_h/h  (default 320x240) */
static int   g_px_off = 0;               /* pillarbox X offset baked into every vertex */
static int   g_py_off = 0;               /* letterbox Y offset (16:9 on a 4:3 backbuffer); 0 otherwise */
static int   g_img_w_px = 640, g_img_h_px = 480; /* output image area (pixels) */
static int   g_ox = 0,    g_oy = 0;      /* visible-region origin in VRAM (display) */
static int   g_crop = 0;                 /* overscan crop (screen-relative rows hidden top & bottom) */
/* overscan crop divisor -- defined here (not just above vout_update) so the display-blit in
 * renderer_update_caches, earlier in the file, can derive the same per-frame crop. */
#define OVERSCAN_CROP_DIV 18   /* crop h/18 lines top & bottom (~13 of 240) */
static int   g_draw_x = 0, g_draw_y = 0; /* GP0(E3) drawing-area top-left = the buffer
                                          * being DRAWN. Geometry is positioned relative
                                          * to this, not the display origin -- else
                                          * double-buffered games shift geometry off-screen
                                          * on alternate frames -> black-frame flicker. */
static int   g_scr_w = 320, g_scr_h = 240; /* visible-region size (integer fill) -- LIVE (cmd-list) */
/* Flip-owned snapshot of the scale the backbuffer was actually PRESENTED with. g_scr_* is now
 * refreshed live at cmd-list start (so geometry/fills track a mid-frame mode change), but
 * renderer_vram_copy reads the LAST-PRESENTED backbuffer, so it must pair g_ox/g_oy (flip-owned)
 * with the FLIP's scale, not the live one -- else the crop delta shifts the read a few px per
 * menu save/restore round-trip and the text creeps/doubles (Driver 2 menu). Set only in vout_update. */
static int   g_flip_scr_w = 320, g_flip_scr_h = 240, g_flip_crop = 0;
/* the raw PS1 display mode (gpu.screen.w/h) the last flip committed -- the cmd-list scale
 * refresh only fires when THIS frame's mode differs from it (a real mode change, like Test
 * Drive's loader), so a stable mode leaves the scale entirely to the flip (Driver 2 menu). */
static int   g_flip_mode_w = -1, g_flip_mode_h = -1;
/* set for THIS frame when the cmd-list detected a display-mode change and refreshed the live
 * scale (Test Drive loader). The 2D blit then uses the self-consistent disp_base_of origin +
 * live scale; on a STABLE frame (0) it uses the flip's g_ox/g_oy origin -- which is the SAME
 * mapping renderer_vram_copy's save/restore uses, so Driver 2's menu save/restore stays clean. */
static int   g_scale_refreshed;

static int g_tc_hit, g_tc_miss, g_tex_draws;
static int g_pal_miss;     /* palette-refill misses this frame (separate from index misses) */
static int g_prim_count;   /* primitives drawn this frame (gates the VRAM-bg blit) */
static int g_upl_count;    /* unified-feed upload->backbuffer blits this frame (diag) */
/* renderer CPU time-share: ticks in renderer_do_cmd_list this frame vs wall time per
 * frame -> "GPU" overlay row (% of frame in OUR renderer). High = renderer-bound
 * (optimize transform/batch/cache); low = emulation-bound (Lightrec is the wall). */
static LONGLONG g_qpf;       /* perf-counter frequency (0 until inited) */
static LONGLONG g_rtime;     /* renderer ticks accumulated this frame */
static LONGLONG g_frame_t0;  /* QPC at last frame boundary */
unsigned g_geom_us;          /* renderer (geometry) us this frame -> backend GEO overlay row */
/* DIAG (drawn by the present overlay) for the VRAM-bg/display path */
unsigned int g_dbg_prims, g_dbg_sxsy, g_dbg_wh, g_dbg_bg, g_dbg_pix;

/* Sticky display source: which surface holds the frame to show.
 *  g_vram_display = 1 -> the picture lives in gpu.vram (a 2D image the game uploaded
 *                        to the display area) -> blit it (VRAM-bg path).
 *  g_vram_display = 0 -> the picture was drawn as geometry to the backbuffer (3D) ->
 *                        keep the backbuffer.
 * Set to 1 by renderer_update_caches when a VRAM write lands in the display area;
 * cleared to 0 when a frame draws real geometry. This replaces the old per-frame
 * "prims < 100" guess, which flickered stale gpu.vram into low-poly 3D frames
 * (Spyro cutscenes flashing the Insomniac logo). */
static int g_disp_x, g_disp_y, g_disp_w = 320, g_disp_h = 240;
static int g_vram_display = 1;
static float g_geo_miny = 1e9f, g_geo_maxy = -1e9f;  /* DIAG: 3D geometry screen-Y span */
static float g_geo_minx = 1e9f, g_geo_maxx = -1e9f;  /* DIAG: 3D geometry RAW-X span (pre-scale) */
static void dbg_frame_counts(void)
{
	int mw = g_tc_miss;       if (mw > 640) mw = 640;
	int dw = g_tex_draws / 4; if (dw > 640) dw = 640;
	/* WHITE tick @ x=600: proves the diagnostic ran this frame */
	xbox_dx8_clear_rect(600, 0, 30, 14, 0xffffffff);
	/* YELLOW reference bar = 64px wide */
	xbox_dx8_clear_rect(0, 16, 64, 14, 0xffffff00);
	/* GREEN = misses (1px each) */
	if (mw > 0) xbox_dx8_clear_rect(0, 0, mw, 14, 0xff00ff00);
	/* BLUE = textured draws/4 */
	if (dw > 0) xbox_dx8_clear_rect(0, 32, dw, 14, 0xff0080ff);

	/* --- geometry vertical-span readout (compare widths to the 64px yellow) ---
	 * CYAN  @ y=48: screen height value (g_scr_h px)
	 * RED   @ y=64: top    of geometry span (min screen-Y) -- want ~0
	 * PURPLE@ y=80: bottom of geometry span (max screen-Y) -- want ~480 */
	{
		int sh  = g_scr_h;                         if (sh  > 640) sh  = 640;
		int top = (int)g_geo_miny; if (top < 0) top = 0; if (top > 640) top = 640;
		int bot = (int)g_geo_maxy; if (bot < 0) bot = 0; if (bot > 640) bot = 640;
		xbox_dx8_clear_rect(0, 48, sh,  14, 0xff00ffff);
		xbox_dx8_clear_rect(0, 64, top + 1, 14, 0xffff0000);
		xbox_dx8_clear_rect(0, 80, bot, 14, 0xffff00ff);
		/* ORANGE @ y=96: texture-cache slots / 4 (64px==256 slots, 128px==512) */
		xbox_dx8_clear_rect(0, 96, xbox_dx8_tex_slots() / 4, 14, 0xffff8000);
		/* WHITE @ y=112: total RAM the kernel reports, in MB (64px==64MB, 128px==128MB) */
		xbox_dx8_clear_rect(0, 112, xbox_dx8_ram_mb(), 14, 0xffffffff);
		/* texture-pool physical-address range, in MB (compare to 64px yellow):
		 * GREEN @ y=128 = lowest, RED @ y=144 = highest. <64==low bank, >64==upper. */
		if (xbox_dx8_phys_lo_mb() >= 0) {
			xbox_dx8_clear_rect(0, 128, xbox_dx8_phys_lo_mb(), 14, 0xff00ff00);
			xbox_dx8_clear_rect(0, 144, xbox_dx8_phys_hi_mb(), 14, 0xffff0000);
		}
		/* PINK @ y=160: 100px wide if the kernel 128MB cap was lifted, else absent */
		if (xbox_dx8_pfn_patched())
			xbox_dx8_clear_rect(0, 160, 100, 14, 0xffff60c0);
		/* GREY @ y=176: first byte of the resolved kernel code (0x55 prologue==85px) */
		xbox_dx8_clear_rect(0, 176, xbox_dx8_kfn_b0(), 14, 0xff909090);
		/* TEAL @ y=192: 40px if we followed an import thunk to reach kernel code */
		if (xbox_dx8_kfn_thunk())
			xbox_dx8_clear_rect(0, 192, 40, 14, 0xff00c0c0);
		/* ORANGE2 @ y=208: (register index + 1) * 20px of the located cap mov
		 * (eax=20 ecx=40 edx=60 ebx=80 ...); absent if no cap immediate found */
		if (xbox_dx8_pfn_reg() >= 0)
			xbox_dx8_clear_rect(0, 208, (xbox_dx8_pfn_reg() + 1) * 20, 14, 0xffffa000);
		/* BRIGHT-GREEN @ y=224: 150px == the post-patch probe REACHED the upper bank
		 * (the cap lift worked). Absent == still capped at 64MB. */
		if (xbox_dx8_upper_ok())
			xbox_dx8_clear_rect(0, 224, 150, 14, 0xff00ff40);
	}
	g_geo_miny = 1e9f; g_geo_maxy = -1e9f;
	g_geo_minx = 1e9f; g_geo_maxx = -1e9f;
	g_tc_hit = g_tc_miss = g_tex_draws = 0;
}

extern const unsigned char cmd_lengths[256];   /* gpulib */

static int sext11(unsigned int v) { int x = (int)(v & 0x7ff); return (x & 0x400) ? x - 0x800 : x; }
/* The GTE emits screen-relative vertex coords; the drawing offset (E5) just places
 * them in the current VRAM buffer (= the buffer top), so offset and buffer-origin
 * cancel and the screen position is simply the raw coordinate. This is identical to
 * the old "coord + E5 - display" for single-buffered content (BIOS) AND maps BOTH
 * pages on-screen for double-buffered content (Ape Escape). */
/* ACCURATE screen transform: PS1 vertices are relative to the E5 drawing offset; actual VRAM
 * X = vertex + off_x. We draw the active buffer and present it, so its display origin is the
 * draw-area X (the buffer's left edge). Screen X = vertex + off_x - draw_x. For screen-relative
 * games off_x == draw_x so this is a no-op (== old "raw" path); for centered-vertex / horizontal
 * double-buffered games (Crash: off_x = draw_x + 256) it re-centers content that was off-left. */
/* The band base geometry maps relative to. Normally it's derived from the E5 draw offset
 * (disp_base_of(g_off_x/y)) -- correct for double-buffered games that draw into the BACK buffer
 * (their off_y indicates which buffer). But some single-buffered games (Driver 1 menu) draw at an
 * absolute VRAM position (y=256) with off_y=0 while displaying from that same position (src_y=256);
 * disp_base_of(off_y=0) then gives 0 and the geometry maps ~545px down, off-screen (black menu).
 * When the display src is STABLE (not ping-ponging = single-buffered), use the display source as
 * the base instead, so absolute-positioned content lands on-screen. Set per-flip in vout_update. */
static int g_geo_singlebuf;               /* display src stable -> draw buffer == display buffer */
static int g_disp_base_x, g_disp_base_y;  /* the displayed buffer's VRAM origin (src_x/src_y) */
static int geo_base_x(void) { return g_geo_singlebuf ? g_disp_base_x : disp_base_of(g_base_x, g_nbase_x, g_off_x); }
static int geo_base_y(void) { return g_geo_singlebuf ? g_disp_base_y : disp_base_of(g_base_y, g_nbase_y, g_off_y); }

static float vx(uint32_t w) {
	int rx = sext11(w) + g_off_x - geo_base_x();
	if (rx < g_geo_minx) g_geo_minx = rx;   /* DIAG: corrected-X span */
	if (rx > g_geo_maxx) g_geo_maxx = rx;
	return (float)rx * g_sx + (float)g_px_off;
}

/* The real PS1 GPU silently DROPS any primitive whose bbox exceeds 1023 wide or
 * 511 tall. Games rely on it -- they fire garbage offscreen verts and trust the
 * GPU to discard them. We must do the same or those rejects rasterize as giant
 * fullscreen shards (Ape Escape's "explosions"). Size is offset-invariant, so
 * the raw 11-bit coords suffice. */
static int prim_too_big_3(uint32_t v0, uint32_t v1, uint32_t v2)
{
	int x0 = sext11(v0), x1 = sext11(v1), x2 = sext11(v2);
	int y0 = sext11(v0 >> 16), y1 = sext11(v1 >> 16), y2 = sext11(v2 >> 16);
	int xlo = x0, xhi = x0, ylo = y0, yhi = y0;
	if (x1 < xlo) xlo = x1; if (x1 > xhi) xhi = x1;
	if (x2 < xlo) xlo = x2; if (x2 > xhi) xhi = x2;
	if (y1 < ylo) ylo = y1; if (y1 > yhi) yhi = y1;
	if (y2 < ylo) ylo = y2; if (y2 > yhi) yhi = y2;
	return (xhi - xlo) > 1023 || (yhi - ylo) > 511;
}
/* DIAG: track the vertical screen span the 3D geometry actually reaches */
static float vy(uint32_t w)
{
	/* screen-relative coord, shifted up by the overscan crop then zoomed:
	 * the visible band [crop, h-crop] maps to [0,480] (hides top+bottom overscan) */
	float r = (float)(sext11(w >> 16) + g_off_y - geo_base_y() - g_crop) * g_sy + (float)g_py_off;
	if (r < g_geo_miny) g_geo_miny = r;
	if (r > g_geo_maxy) g_geo_maxy = r;
	return r;
}
/* sprite x/y: same accurate origin as polygons (vx/vy) -- PS1 sprite coords are relative to the
 * E5 offset too. screen = coord + off - buffer base (== coord for screen-relative games). */
static float tx(int fx) { return (float)(fx + g_off_x - geo_base_x()) * g_sx + (float)g_px_off; }
static float ty(int fy) { return (float)(fy + g_off_y - geo_base_y() - g_crop) * g_sy + (float)g_py_off; }
static unsigned long col(uint32_t c) /* PS1 0x00BBGGRR -> 0xAARRGGBB */
{ return 0xff000000ul | ((c & 0xff) << 16) | (c & 0xff00) | ((c >> 16) & 0xff); }

/* PS1 RAM address of a command-list word, or NOADDR if the list is a copy (GP0
 * port path) rather than a DMA pointer into RAM. Lets the textured path use the
 * address-keyed shadow (reliable W) in MEMORY mode. */
#define PGXP_NOADDR 0xffffffffu
static unsigned int pgxp_addr_of(const uint32_t *word)
{
	const unsigned char *base;
	if (g_pgxp_mode < PGXP_MEMORY) return PGXP_NOADDR;
	base = (const unsigned char *)pgxp_ram_base();
	if (base) {
		long off = (long)((const unsigned char *)word - base);
		if (off >= 0 && off < 0x200000) return (unsigned int)off;
	}
	return PGXP_NOADDR;
}

/* PGXP: fill a textured vertex from a PS1 vertex word vw. In MEMORY mode and when
 * the word's RAM address is known, the address-keyed shadow gives a reliable
 * perspective W; otherwise the SXY cache gives de-wobble only (w=1); else affine. */
/* Returns 1 if this vertex got a real perspective W (< 1) -- the caller forces a
 * whole triangle affine unless ALL three did, since perspective-correct texturing
 * needs consistent W across the triangle (mixed W warps the UVs). */
static int tvert(dx8_tvert *o, uint32_t vw, unsigned long c, float u, float v, unsigned int addr)
{
	float gx, gy, gw, ax, ay, aw;
	int gh = 0, ah = 0;
	/* POSITION from the SXY-keyed cache: the same vertex word always maps to the
	 * same screen position across adjacent triangles -> shared edges line up, no
	 * sub-pixel cracks. (For a direct GTE vertex this equals the address shadow's
	 * position anyway, but the cache guarantees consistency.) */
	if (g_pgxp_mode >= PGXP_GEOMETRY)
		gh = pgxp_get_vertex(vw, &gx, &gy, &gw);
	/* PERSPECTIVE W from the address-keyed shadow (reliable, un-modified GTE depth). */
	if (g_pgxp_mode >= PGXP_MEMORY && addr != PGXP_NOADDR)
		ah = pgxp_get_vertex_at(addr, vw, &ax, &ay, &aw);

	if (gh)      { o->x = gx * g_sx + (float)g_px_off; o->y = (gy - (float)g_crop) * g_sy + (float)g_py_off; }
	else if (ah) { o->x = ax * g_sx + (float)g_px_off; o->y = (ay - (float)g_crop) * g_sy + (float)g_py_off; }
	else         { o->x = vx(vw);    o->y = vy(vw); }

	o->w = (ah && aw < 0.999f) ? aw : 1.0f;
	o->color = c; o->u = u; o->v = v;
	/* native VRAM position (raw GTE coord + E5 offset) for the hybrid VRAM-RT mirror */
	o->nx = (float)(sext11(vw) + g_off_x);
	o->ny = (float)(sext11(vw >> 16) + g_off_y);
	return (ah && aw < 0.999f);     /* perspective W applied? */
}

/* PGXP: flat (untextured) vertex -- precise position de-wobbles, no W needed. */
static void fvert(dx8_vert *o, uint32_t vw, unsigned long c)
{
	float px, py, pw;
	if (g_pgxp_mode >= PGXP_GEOMETRY && pgxp_get_vertex(vw, &px, &py, &pw)) {
		o->x = px * g_sx + (float)g_px_off;
		o->y = (py - (float)g_crop) * g_sy + (float)g_py_off;
	} else {
		o->x = vx(vw); o->y = vy(vw);
	}
	o->color = c;
	/* native VRAM position (raw GTE coord + E5 offset) for the hybrid VRAM-RT mirror */
	o->nx = (float)(sext11(vw) + g_off_x);
	o->ny = (float)(sext11(vw >> 16) + g_off_y);
}

/* ----------------------------- textures -------------------------------- */
static uint32_t g_texpage;          /* current GP0(E1) texpage (for sprites) */
static uint32_t g_texwin;           /* current GP0(E2) texture window: maskX/Y, offsX/Y (8-px units).
                                     * Remaps texel coords so a sub-texture tiles within the page;
                                     * baked into the decoded slot (get_idx_slot/get_texture_16) and
                                     * folded into the cache key so each window gets its own slot. */
/* PS1 texture-window remap of one texel coord (8-px units). win==0 -> identity (no-op). The mask
 * (m) is the bits to take from the offset; the rest come from the coord. Precompute m/o per decode. */
#define TEXWIN_MX(w)  (((int)((w) & 0x1f)) << 3)
#define TEXWIN_MY(w)  (((int)(((w) >> 5) & 0x1f)) << 3)
#define TEXWIN_OX(w)  ((((int)(((w) >> 10) & 0x1f)) << 3) & TEXWIN_MX(w))
#define TEXWIN_OY(w)  ((((int)(((w) >> 15) & 0x1f)) << 3) & TEXWIN_MY(w))
static int g_cur_blend;             /* semi-transparency of the primitive being drawn
                                     * (0 opaque; 1-4 = PS1 ST mode+1). Set per-cmd. */

/* ABE bit (cmd bit 25) + texpage ST mode (bits 5-6) -> blend code for the backend */
static int blend_of(uint32_t cmd, uint32_t tpage)
{
	if (!(cmd & 0x02000000)) return 0;        /* opaque */
	return (int)((tpage >> 5) & 3) + 1;       /* 1=avg 2=add 3=sub 4=quarter */
}

/* PS1 15-bit BGR555 texel -> D3D A1R5G5B5 (native, no expansion). 0 = transparent
 * (alpha bit 0 -> alpha-test discards it). PS1: t = bbbbb ggggg rrrrr (b high). */
static unsigned short conv15(unsigned short t)
{
	unsigned short r = t & 0x1f, g = (t >> 5) & 0x1f, b = (t >> 10) & 0x1f;
	if (t == 0) return 0;
	return (unsigned short)(0x8000u | (r << 10) | (g << 5) | b);
}

/* texture cache: index == pre-allocated DX8 pool slot (xbox_dx8_tex_update).
 * round-robin eviction. Sized at runtime to however many texture slots the
 * backend actually allocated (xbox_dx8_tex_slots) -- a 64-slot cache thrashed
 * (128+ misses/frame in menus -> re-decoding every page every frame -> ~4fps). */
/* Three caches, shared LRU clock:
 *  g_tc   -> 16bpp expanded pool (xbox_dx8_tex_slots), key=(tpage,clut): mode-2/3
 *            (15-bit direct), paletted overflow, and ALL modes if no P8 pool exists.
 *  g_idxc -> P8 INDEX pool (xbox_dx8_idx_slots), key=TEXPAGE: 4/8-bit index data.
 *  g_palc -> CLUT PALETTE pool (xbox_dx8_pal_slots), key=CLUT: shared across indexes.
 * Decoupling index (texpage) from palette (clut) means one index texture serves many
 * CLUTs -> far fewer unique decodes, and palettes (the scarce resource) stay few.
 * get_texture packs paletted results as TEX_PALETTED | idxslot | (palslot<<10);
 * 16bpp results are just the slot. -1 = no texture. */
#define TCACHE_MAX   512
#define ICACHE_MAX   384
#define PCACHE_MAX   1024  /* palette CACHE size. Raised 320->1024 (the 10-bit palslot field max) to
                            * kill PMS (palette-refill) thrash on big-CLUT-working-set scenes. Palettes
                            * are tiny (size-aware: P32=128B), so 1024 slots is only ~128KB-1MB. */
#define PAL_MAX_BINDS 1024 /* per-frame distinct-palette BIND ceiling = cache size, backed by the 2MB
                            * push-buffer (main.cpp). The old "~256 freeze" was push-buffer exhaustion,
                            * not a palette-HW wall (palette-research.md); cheap P32 loads make it free. */
#define TEX_PALETTED 0x40000000
#define TEX_FROMRT   0x20000000   /* PC hybrid VRAM-RT: framebuffer-feedback read -> sample the RT.
                                   * low 5 bits carry the texpage base (tpage & 0x1f) for UV remap. */
static struct { uint64_t key; int valid; unsigned lru; } g_tc[TCACHE_MAX];   /* key: low32 = (tpage<<16)|clut, high32 = texwin */
static struct { uint32_t key; int valid; unsigned lru; } g_idxc[ICACHE_MAX];
static struct { uint32_t key; int valid; unsigned lru; int fill; } g_palc[PCACHE_MAX];  /* fill = entries filled (16 or 256) */
static unsigned g_lru_clock;
static unsigned g_frame_lru0;   /* g_lru_clock at the start of the current frame */
static int g_pal_binds;         /* distinct palettes bound THIS frame (reset per frame) */

/* 16bpp expansion: decode the 256x256 texpage (4/8/15-bit + CLUT) into a pool slot. */
static int get_texture_16(uint32_t tpage, uint32_t clut, uint64_t key, int mode)
{
	static unsigned short rgba[256 * 256];   /* A1R5G5B5 texels */
	unsigned short pal[256];
	const unsigned short *vram = gpu.vram;
	int i, texX, texY, clutX, clutY, tu, tv, slot = -1, freeslot = -1;
	unsigned best = 0xffffffffu;
	int ncache = xbox_dx8_tex_slots();
	if (ncache > TCACHE_MAX) ncache = TCACHE_MAX;
	if (ncache <= 0) return -1;
	for (i = 0; i < ncache; i++) {
		if (g_tc[i].valid && g_tc[i].key == key) { g_tc_hit++; g_tc[i].lru = ++g_lru_clock; return i; }
		if (!g_tc[i].valid) { if (freeslot < 0) freeslot = i; }
		else if (g_tc[i].lru < best) { best = g_tc[i].lru; slot = i; }
	}
	/* in-frame eviction guard (see get_pal_slot): never overwrite a slot already used
	 * this frame -- it may be referenced by an in-flight draw -> NV2A deadlock. Pool
	 * full of this-frame entries -> skip the prim this frame (transient, self-corrects). */
	if (freeslot >= 0) slot = freeslot;
	else if (slot < 0 || g_tc[slot].lru > g_frame_lru0) return -1;
	g_tc_miss++;
	g_tc[slot].key = key; g_tc[slot].valid = 1; g_tc[slot].lru = ++g_lru_clock;
	texX = (tpage & 0xf) * 64; texY = ((tpage >> 4) & 1) * 256;
	clutX = (clut & 0x3f) * 16; clutY = (clut >> 6) & 0x1ff;
	if (mode == 0) for (i = 0; i < 16;  i++) pal[i] = conv15(vram[(clutY & 511) * 1024 + ((clutX + i) & 1023)]);
	else if (mode == 1) for (i = 0; i < 256; i++) pal[i] = conv15(vram[(clutY & 511) * 1024 + ((clutX + i) & 1023)]);
	{	/* texture-window remap baked into the slot: slot[tv][tu] = texpage[winV(tv)][winU(tu)] */
		uint32_t win = (uint32_t)(key >> 32);
		int mwx = TEXWIN_MX(win), mwy = TEXWIN_MY(win), owx = TEXWIN_OX(win), owy = TEXWIN_OY(win);
		for (tv = 0; tv < 256; tv++) {
			int sv = (tv & ~mwy) | owy;
			int row = ((texY + sv) & 511) * 1024;
			unsigned short *out = rgba + tv * 256;
			if (mode == 0)        for (tu = 0; tu < 256; tu++) { int su = (tu & ~mwx) | owx; out[tu] = pal[(vram[row + ((texX + (su >> 2)) & 1023)] >> ((su & 3) * 4)) & 0xf]; }
			else if (mode == 1)   for (tu = 0; tu < 256; tu++) { int su = (tu & ~mwx) | owx; out[tu] = pal[(vram[row + ((texX + (su >> 1)) & 1023)] >> ((su & 1) * 8)) & 0xff]; }
			else                  for (tu = 0; tu < 256; tu++) { int su = (tu & ~mwx) | owx; out[tu] = conv15(vram[row + ((texX + su) & 1023)]); }
		}
	}
	xbox_dx8_tex_update(slot, rgba);
	return slot;
}

/* get (or decode) the P8 INDEX texture for a texpage. Index data depends ONLY on the
 * texpage (base + bit depth), so it's shared across all CLUTs. */
static int get_idx_slot(uint32_t tpage, int mode)
{
	static unsigned char idx[256 * 256];
	const unsigned short *vram = gpu.vram;
	uint32_t key = (tpage & 0x1ff) | (g_texwin << 9);   /* window folded in: each window = own index slot */
	int i, texX, texY, tu, tv, slot = -1, freeslot = -1;
	unsigned best = 0xffffffffu;
	int n = xbox_dx8_idx_slots();
	if (n > ICACHE_MAX) n = ICACHE_MAX;
	if (n <= 0) return -1;
	for (i = 0; i < n; i++) {
		if (g_idxc[i].valid && g_idxc[i].key == key) { g_tc_hit++; g_idxc[i].lru = ++g_lru_clock; return i; }
		if (!g_idxc[i].valid) { if (freeslot < 0) freeslot = i; }
		else if (g_idxc[i].lru < best) { best = g_idxc[i].lru; slot = i; }
	}
	if (freeslot >= 0) slot = freeslot;           /* in-frame eviction guard (see get_pal_slot) */
	else if (slot < 0 || g_idxc[slot].lru > g_frame_lru0) return -1;
	g_tc_miss++;
	g_idxc[slot].key = key; g_idxc[slot].valid = 1; g_idxc[slot].lru = ++g_lru_clock;
	texX = (tpage & 0xf) * 64; texY = ((tpage >> 4) & 1) * 256;
	{	/* texture-window remap baked into the index slot (8-px units; win==0 -> identity) */
		int mwx = TEXWIN_MX(g_texwin), mwy = TEXWIN_MY(g_texwin), owx = TEXWIN_OX(g_texwin), owy = TEXWIN_OY(g_texwin);
		for (tv = 0; tv < 256; tv++) {
			int sv = (tv & ~mwy) | owy;
			int row = ((texY + sv) & 511) * 1024;
			unsigned char *o = idx + tv * 256;
			if (mode == 0) for (tu = 0; tu < 256; tu++) { int su = (tu & ~mwx) | owx; o[tu] = (unsigned char)((vram[row + ((texX + (su >> 2)) & 1023)] >> ((su & 3) * 4)) & 0xf); }
			else           for (tu = 0; tu < 256; tu++) { int su = (tu & ~mwx) | owx; o[tu] = (unsigned char)((vram[row + ((texX + (su >> 1)) & 1023)] >> ((su & 1) * 8)) & 0xff); }
		}
	}
	xbox_dx8_idx_update(slot, idx);
	return slot;
}

/* get (or build) the hardware palette for a CLUT. Always 256 entries (4-bit textures
 * only sample 0..15). BGR555 -> ARGB8888; CLUT entry 0x0000 = transparent. */
/* convert ncol CLUT entries (BGR555) to ARGB8888; entry 0x0000 = transparent. */
static void fill_pal(unsigned int *dst, uint32_t clut, int ncol)
{
	const unsigned short *vram = gpu.vram;
	int clutX = (clut & 0x3f) * 16, clutY = (clut >> 6) & 0x1ff, i;
	for (i = 0; i < ncol; i++) {
		unsigned short t = vram[(clutY & 511) * 1024 + ((clutX + i) & 1023)];
		unsigned R = t & 0x1f, G = (t >> 5) & 0x1f, B = (t >> 10) & 0x1f;
		dst[i] = t ? (0xff000000u | ((R << 3) << 16) | ((G << 3) << 8) | (B << 3)) : 0u;
	}
}

static int get_pal_slot(uint32_t clut, int mode)
{
	static unsigned int palargb[256];
	uint32_t key = clut & 0xffff;
	int i, slot = -1, freeslot = -1, ncol = (mode == 0) ? 16 : 256;  /* 4-bit needs 16; 8-bit needs 256 */
	unsigned best = 0xffffffffu;
	int n = xbox_dx8_pal_slots();
	if (n > PCACHE_MAX) n = PCACHE_MAX;
	if (n <= 0) return -1;
	for (i = 0; i < n; i++) {
		if (g_palc[i].valid && g_palc[i].key == key) {            /* hit */
			/* first use of this cached palette this frame = a new BIND. Cap binds at
			 * PAL_MAX_BINDS so we never SetPalette >192 distinct palettes/frame (the
			 * NV2A freeze) even though the cache holds more. */
			if (g_palc[i].lru <= g_frame_lru0) {
				if (g_pal_binds >= PAL_MAX_BINDS) return -1;      /* -> 16bpp this frame */
				g_pal_binds++;
			}
			g_palc[i].lru = ++g_lru_clock;
			if (ncol > g_palc[i].fill) {                          /* cached as 16 but an 8-bit tex needs 256 -> upgrade */
				fill_pal(palargb, clut, ncol);
				xbox_dx8_pal_update(i, palargb, ncol);
				g_palc[i].fill = ncol;
			}
			return i;
		}
		if (!g_palc[i].valid) { if (freeslot < 0) freeslot = i; }
		else if (g_palc[i].lru < best) { best = g_palc[i].lru; slot = i; }   /* LRU victim */
	}
	/* miss = a new distinct palette this frame -> a new BIND. Enforce the per-frame
	 * bind ceiling FIRST (independent of cache size: 193rd distinct/frame -> 16bpp). */
	if (g_pal_binds >= PAL_MAX_BINDS) return -1;
	/* prefer a free slot; else evict the LRU victim -- but never one used this frame
	 * (would corrupt an in-flight draw). With cache(320) >> binds(192) there's always
	 * a not-this-frame victim, so this -1 should not trigger in practice. */
	if (freeslot >= 0) slot = freeslot;
	else if (slot < 0 || g_palc[slot].lru > g_frame_lru0) return -1;
	g_pal_binds++;
	g_pal_miss++;   /* separate from index misses so the overlay distinguishes them */
	g_palc[slot].key = key; g_palc[slot].valid = 1; g_palc[slot].lru = ++g_lru_clock; g_palc[slot].fill = ncol;
	fill_pal(palargb, clut, ncol);
	xbox_dx8_pal_update(slot, palargb, ncol);
	return slot;
}

static int g_pal_enable = 1;   /* paletted rendering on */

/* dispatch: 4/8-bit -> decoupled index+palette pools; else 16bpp expansion. */
static int get_texture(uint32_t tpage, uint32_t clut)
{
	int mode = (tpage >> 7) & 3;
	g_tex_draws++;
	if (!gpu.vram) return -1;
#ifdef PC_DX8
	if (g_primlog) { printf("[prim]   TEXPAGE base=(%d,%d) mode=%d clut=(%d,%d) disp=(%d,%d %dx%d)\n",
	                        (int)(tpage & 0xf) * 64, (int)((tpage >> 4) & 1) * 256, mode,
	                        (int)(clut & 0x3f) * 16, (int)((clut >> 6) & 0x1ff),
	                        g_disp_x, g_disp_y, g_disp_w, g_disp_h); fflush(stdout); }
#endif
	/* framebuffer FEEDBACK: a 15-bit-direct (mode 2) read whose texpage sits over a
	 * region we've RENDERED into -> sample the VRAM-RT (rendered content) instead of the
	 * stale CPU cache. Fixes loader bleed. Conservative: only mode 2 + rendered region.
	 * Shared PC + NV2A. */
	if (mode == 2) {
		extern int xbox_dx8_region_rendered(int, int, int, int);
		int bx = (int)(tpage & 0xf) * 64, by = (int)((tpage >> 4) & 1) * 256;
		if (xbox_dx8_region_rendered(bx, by, 256, 256))
			return TEX_FROMRT | (tpage & 0x1f);
	}
	if (g_pal_enable && mode < 2 && xbox_dx8_idx_slots() > 0 && xbox_dx8_pal_slots() > 0) {
		int ps = get_pal_slot(clut, mode);    /* palette first: -1 = pool full this frame -> 16bpp */
		if (ps >= 0) {
			int is = get_idx_slot(tpage, mode);
			if (is >= 0)
				return TEX_PALETTED | (is & 0x3ff) | ((ps & 0x3ff) << 10);   /* idx:10 bits, pal:10 bits */
		}
	}
	{ uint64_t key = ((uint64_t)g_texwin << 32) | ((tpage & 0x1ff) << 16) | (clut & 0xffff);   /* 15-bit direct, or paletted overflow; +texwin */
	  return get_texture_16(tpage, clut, key, mode); }
}

#define UVU(w) ((int)((w) & 0xff))
#define UVV(w) ((int)(((w) >> 8) & 0xff))

/* DIAGNOSTIC: draw textured prims as FLAT MAGENTA (decode/upload still runs via
 * get_texture in the caller). If we sail past the SCE text, the hang is the
 * textured DRAW; if it still freezes, it's the decode/LockRect. */
#define DX8_TEX_DIAG 0   /* normal textured rendering (E5-applied test) */

/* c0/c1/c2 = PS1 per-vertex modulation colors (flat prims pass the same color 3x).
 * The texture stage does MODULATE2X (texel * diffuse * 2), so a PS1 color of 0x80
 * per channel is neutral (1.0x) and 0xff doubles -- matching texel*color/128. */
static void tri_tex(int tex, uint32_t c0, uint32_t v0, int u0, int t0,
                    uint32_t c1, uint32_t v1, int u1, int t1,
                    uint32_t c2, uint32_t v2, int u2, int t2,
                    unsigned int a0, unsigned int a1, unsigned int a2)
{
	if (prim_too_big_3(v0, v1, v2)) return;   /* GPU drops oversized prims */
	g_prim_count++;
#if DX8_TEX_DIAG
	dx8_vert t[3];
	(void)tex; (void)u0; (void)t0; (void)u1; (void)t1; (void)u2; (void)t2;
	(void)c0; (void)c1; (void)c2;
	t[0].x = vx(v0); t[0].y = vy(v0); t[0].color = 0xffff00ff;
	t[1].x = vx(v1); t[1].y = vy(v1); t[1].color = 0xffff00ff;
	t[2].x = vx(v2); t[2].y = vy(v2); t[2].color = 0xffff00ff;
	xbox_dx8_draw_tris(t, 1, g_cur_blend);
#else
	dx8_tvert t[3];
	int paletted, slot, palslot; float sc;
	if (tex < 0) return;
	if (tex & TEX_FROMRT) {   /* framebuffer feedback: sample the VRAM-RT (normalized UV; backend scales) */
		extern void xbox_dx8_draw_tris_fb(const dx8_tvert *, int, int);
		int bx = (int)(tex & 0xf) * 64, by = (int)((tex >> 4) & 1) * 256;
		tvert(&t[0], v0, col(c0), (bx + u0 + 0.5f) * (1.0f/1024.0f), (by + t0 + 0.5f) * (1.0f/512.0f), a0);
		tvert(&t[1], v1, col(c1), (bx + u1 + 0.5f) * (1.0f/1024.0f), (by + t1 + 0.5f) * (1.0f/512.0f), a1);
		tvert(&t[2], v2, col(c2), (bx + u2 + 0.5f) * (1.0f/1024.0f), (by + t2 + 0.5f) * (1.0f/512.0f), a2);
		t[0].w = t[1].w = t[2].w = 1.0f;   /* feedback is 2D -> affine */
#ifdef PC_DX8
		if (g_feedlog) { printf("[fb] TRI scr(%.0f,%.0f)(%.0f,%.0f)(%.0f,%.0f) rtUV(%.3f,%.3f)..(%.3f,%.3f) base=(%d,%d) blend=%d\n",
		                        t[0].x, t[0].y, t[1].x, t[1].y, t[2].x, t[2].y, t[0].u, t[0].v, t[2].u, t[2].v, bx, by, g_cur_blend); fflush(stdout); }
#endif
		xbox_dx8_draw_tris_fb(t, 1, g_cur_blend);
		return;
	}
	paletted = (tex & TEX_PALETTED) ? 1 : 0;          /* swizzled P8 -> normalized UVs */
	slot   = paletted ? (tex & 0x3ff) : tex;
	palslot = (tex >> 10) & 0x3ff;
	sc = paletted ? (1.0f / 256.0f) : 1.0f;
	/* +0.5 texel: the PS1 UV is the texel INDEX; sample texel CENTERS so GPU point-
	 * filtering can't round to the neighbour at edges (atlas bleed -- Crash font). */
	{
		int p0 = tvert(&t[0], v0, col(c0), (u0 + 0.5f) * sc, (t0 + 0.5f) * sc, a0);
		int p1 = tvert(&t[1], v1, col(c1), (u1 + 0.5f) * sc, (t1 + 0.5f) * sc, a1);
		int p2 = tvert(&t[2], v2, col(c2), (u2 + 0.5f) * sc, (t2 + 0.5f) * sc, a2);
		/* perspective-correct texturing needs consistent W -> all-or-nothing per tri */
		if (!(p0 && p1 && p2)) { t[0].w = t[1].w = t[2].w = 1.0f; }
	}
#ifdef PC_DX8
	if (g_primlog) { printf("[prim] TRI scr(%.0f,%.0f)(%.0f,%.0f)(%.0f,%.0f) raw(%d,%d) uv(%d,%d) tex=%08x drawA=(%d,%d) off=(%d,%d) blend=%d\n",
	                        t[0].x, t[0].y, t[1].x, t[1].y, t[2].x, t[2].y, sext11(v0), sext11(v0>>16), u0, t0, (unsigned)tex, g_draw_x, g_draw_y, g_off_x, g_off_y, g_cur_blend); fflush(stdout); }
#endif
	if (paletted) xbox_dx8_draw_tris_pal(t, 1, slot, palslot, g_cur_blend);
	else          xbox_dx8_draw_tris_tex(t, 1, slot, g_cur_blend);
#endif
}

static void sprite_tex(int tex, uint32_t mc, int x, int y, int w, int h, int u, int v)
{
	float x0 = tx(x), y0 = ty(y), x1 = tx(x + w), y1 = ty(y + h);
	unsigned long d = col(mc);   /* PS1 modulation color -> diffuse (MODULATE2X) */
	g_prim_count++;
#ifdef PC_DX8
	if (g_primlog) { printf("[prim] SPR scr=(%.0f,%.0f %.0fx%.0f) raw=(%d,%d %dx%d) uv=(%d,%d) tex=%08x blend=%d\n",
	                        x0, y0, x1 - x0, y1 - y0, x, y, w, h, u, v, (unsigned)tex, g_cur_blend); fflush(stdout); }
#endif
#if DX8_TEX_DIAG
	dx8_vert q[6];
	(void)tex; (void)u; (void)v; (void)d;
	q[0].x = x0; q[0].y = y0; q[0].color = 0xffff00ff;
	q[1].x = x1; q[1].y = y0; q[1].color = 0xffff00ff;
	q[2].x = x1; q[2].y = y1; q[2].color = 0xffff00ff;
	q[3] = q[0]; q[4] = q[2];
	q[5].x = x0; q[5].y = y1; q[5].color = 0xffff00ff;
	xbox_dx8_draw_tris(q, 2, g_cur_blend);
#else
	dx8_tvert q[6];
	int paletted, slot, palslot; float sc, u0, v0, u1, v1;
	if (tex < 0) return;
	if (tex & TEX_FROMRT) {   /* framebuffer feedback sprite: sample the VRAM-RT */
		extern void xbox_dx8_draw_tris_fb(const dx8_tvert *, int, int);
		int bx = (int)(tex & 0xf) * 64, by = (int)((tex >> 4) & 1) * 256;
		float ru0 = (bx + u + 0.5f) * (1.0f/1024.0f), rv0 = (by + v + 0.5f) * (1.0f/512.0f);
		float ru1 = (bx + u + w - 0.5f) * (1.0f/1024.0f), rv1 = (by + v + h - 0.5f) * (1.0f/512.0f);
		/* native dest corners (raw + E5 offset) so the feedback WRITE-BACK lands at the
		 * right VRAM page -- this is the bg composite that populates the back buffer. */
		float nx0 = (float)(x + g_off_x), ny0 = (float)(y + g_off_y);
		float nx1 = (float)(x + w + g_off_x), ny1 = (float)(y + h + g_off_y);
		int j;
		q[0].x = x0; q[0].y = y0; q[0].u = ru0; q[0].v = rv0; q[0].nx = nx0; q[0].ny = ny0;
		q[1].x = x1; q[1].y = y0; q[1].u = ru1; q[1].v = rv0; q[1].nx = nx1; q[1].ny = ny0;
		q[2].x = x1; q[2].y = y1; q[2].u = ru1; q[2].v = rv1; q[2].nx = nx1; q[2].ny = ny1;
		q[3] = q[0]; q[4] = q[2];
		q[5].x = x0; q[5].y = y1; q[5].u = ru0; q[5].v = rv1; q[5].nx = nx0; q[5].ny = ny1;
		for (j = 0; j < 6; j++) { q[j].color = d; q[j].w = 1.0f; }
#ifdef PC_DX8
		if (g_feedlog) { printf("[fb] SPR scr=(%.0f,%.0f %.0fx%.0f) rtUV(%.3f,%.3f)..(%.3f,%.3f) base=(%d,%d) blend=%d\n",
		                        x0, y0, x1 - x0, y1 - y0, ru0, rv0, ru1, rv1, bx, by, g_cur_blend); fflush(stdout); }
#endif
		xbox_dx8_draw_tris_fb(q, 2, g_cur_blend);
		return;
	}
	paletted = (tex & TEX_PALETTED) ? 1 : 0;
	slot   = paletted ? (tex & 0x3ff) : tex;
	palslot = (tex >> 10) & 0x3ff;
	sc = paletted ? (1.0f / 256.0f) : 1.0f;
	/* +0.5 / -0.5 texel: sample first/last texel CENTERS (avoid edge atlas bleed) */
	u0 = (u + 0.5f) * sc; v0 = (v + 0.5f) * sc; u1 = (u + w - 0.5f) * sc; v1 = (v + h - 0.5f) * sc;
	/* native VRAM corners (raw + E5 offset) for the VRAM-RT mirror */
	{
	float nx0 = (float)(x + g_off_x), ny0 = (float)(y + g_off_y);
	float nx1 = (float)(x + w + g_off_x), ny1 = (float)(y + h + g_off_y);
	/* sprites are 2D screen-aligned: no perspective, w = 1 (affine) */
	q[0].x = x0; q[0].y = y0; q[0].u = u0; q[0].v = v0; q[0].color = d; q[0].w = 1.0f; q[0].nx = nx0; q[0].ny = ny0;
	q[1].x = x1; q[1].y = y0; q[1].u = u1; q[1].v = v0; q[1].color = d; q[1].w = 1.0f; q[1].nx = nx1; q[1].ny = ny0;
	q[2].x = x1; q[2].y = y1; q[2].u = u1; q[2].v = v1; q[2].color = d; q[2].w = 1.0f; q[2].nx = nx1; q[2].ny = ny1;
	q[3] = q[0]; q[4] = q[2];
	q[5].x = x0; q[5].y = y1; q[5].u = u0; q[5].v = v1; q[5].color = d; q[5].w = 1.0f; q[5].nx = nx0; q[5].ny = ny1;
	}
	if (paletted) xbox_dx8_draw_tris_pal(q, 2, slot, palslot, g_cur_blend);
	else          xbox_dx8_draw_tris_tex(q, 2, slot, g_cur_blend);
#endif
}

/* ------------------------------- renderer API --------------------------- */

int  renderer_init(void)    { return xbox_dx8_init(); }
void renderer_finish(void)  { xbox_dx8_finish(); }
void renderer_notify_screen_change(const struct psx_gpu_screen *s)
{
#ifdef PC_DX8
	/* gpulib calls this on a GP1(08) display-mode change (before the frame's GP0 draws). On a
	 * display-WIDTH change, clear the backbuffer so stale content from the previous narrower
	 * mode doesn't linger in the newly-exposed area (Driver 2 new-game split: widens to 640 but
	 * only draws the left 320 this frame). The following draws then render onto black. */
	static int last_w = -1;
	if (s) {
		if (last_w != -1 && s->w != last_w) {
			extern void xbox_dx8_clear_backbuffer(void);
			xbox_dx8_clear_backbuffer();
		}
		last_w = s->w;
	}
#else
	(void)s;
#endif
}
void renderer_sync_ecmds(uint32_t *ecmds) { (void)ecmds; }
/* debug accessor: raw PS1 VRAM pointer for the backend's F12 gpu.vram view (PC). */
const unsigned short *xbox_glue_gpu_vram(void) { return (const unsigned short *)gpu.vram; }
/* Approach B (recovered from main 7a5e99c): gpulib calls this from do_vram_copy on a
 * VRAM->VRAM copy. Games that SAVE an on-screen region into an off-screen scratch and
 * RESTORE it (Driver 2's menu highlight: copy row -> scratch, draw highlight, copy
 * scratch -> row) got garbage, because our HW path draws to the backbuffer, not gpu.vram,
 * so the saved scratch never held real pixels. On a copy whose SRC is on-screen and DST is
 * off-screen, fill the scratch in gpu.vram from the actual backbuffer (mapped the same way
 * the display blit maps VRAM->screen); the restore then copies real content. No VRAM
 * replication, no accumulation. Backend-agnostic: xbox_dx8_bb_snapshot() returns the composited
 * frame as X8R8G8B8 on both the PC (D3D9 backbuffer) and Xbox NV2A (g_comp LIN RT) backends. */
void renderer_vram_copy(int sx, int sy, int dx, int dy, int w, int h)
{
	/* Zero-copy snapshot: returns the locked composited-frame pointer + byte pitch (no full-frame
	 * malloc -- that failed at the RAM edge). MUST pair with xbox_dx8_bb_snapshot_end(). */
	extern const unsigned int *xbox_dx8_bb_snapshot(int *, int *, int *);
	extern void xbox_dx8_bb_snapshot_end(void);
	unsigned short *vram = (unsigned short *)gpu.vram;
	const unsigned int *bb; int bw = 0, bh = 0, pitch = 0, px, py;
	int dispR = g_disp_x + g_disp_w, dispB = g_disp_y + g_disp_h;
	int src_on  =  (sx < dispR && sx + w > g_disp_x && sy < dispB && sy + h > g_disp_y);
	int dst_off = !(dx < dispR && dx + w > g_disp_x && dy < dispB && dy + h > g_disp_y);
	/* A display-buffer-SIZED VRAM->VRAM copy whose DST lands on a display band = the game
	 * compositing a parked background into a back/front buffer (Test Drive menu: bg at off-screen
	 * 640,256 copied into both display buffers 0,0 and 0,256 every frame). gpulib performs this in
	 * gpu.vram but our geometry-only g_dbuf misses it -> mirror the source region into the band.
	 * Maps the dst relative to ITS OWN buffer base (like the fill in case 0x02), not the display.
	 * Shared PC + NV2A (both backends implement xbox_dx8_vram_blit_band). */
	if (vram && w > 0 && h > 0 && g_disp_w > 0 && g_disp_h > 0 && g_scr_w > 0 && g_scr_h > 0 &&
	    w >= g_disp_w / 2 && h >= g_disp_h / 2 && sx >= 0 && sy >= 0 && sx + w <= 1024 && sy + h <= 512) {
		int ddbx = disp_base_of(g_base_x, g_nbase_x, dx);
		int ddby = disp_base_of(g_base_y, g_nbase_y, dy);
		int dband = (ddby >= 128) ? 1 : 0;
		int scx = (dx - ddbx) * g_img_w_px / g_scr_w + g_px_off;
		int scy = (dy - ddby - g_crop) * g_img_h_px / g_scr_h + g_py_off;
		int scw = w * g_img_w_px / g_scr_w;
		int sch = h * g_img_h_px / g_scr_h;
		extern void xbox_dx8_vram_blit_band(const unsigned short *, int, int, int, int, int, int, int, int, int);
		xbox_dx8_vram_blit_band(vram, sx, sy, w, h, dband, scx, scy, scw, sch);
	}
	if (!vram || w <= 0 || h <= 0 || !src_on || !dst_off || g_scr_w <= 0 || g_scr_h <= 0) return;
	bb = xbox_dx8_bb_snapshot(&bw, &bh, &pitch);
	if (!bb || bw <= 0 || bh <= 0 || pitch <= 0) { xbox_dx8_bb_snapshot_end(); return; }
#ifdef PC_DX8
	printf("[vramsave] SAVE copy src=(%d,%d) -> scratch=(%d,%d) %dx%d (filling from backbuffer)\n",
	       sx, sy, dx, dy, w, h); fflush(stdout);
#endif
	for (py = 0; py < h; py++) {
		for (px = 0; px < w; px++) {
			/* map the VRAM source pixel to backbuffer (screen) coords -- the mapping the
			 * backbuffer was PRESENTED with (flip snapshot, paired with g_ox/g_oy), NOT the
			 * live cmd-list scale; else the crop delta creeps the read per round-trip. */
			int scx = (sx + px - g_ox) * g_img_w_px / g_flip_scr_w + g_px_off;
			int scy = (sy + py - g_oy) * g_img_h_px / g_flip_scr_h + g_py_off;
			unsigned int p; unsigned R, G, B;
			if (scx < 0 || scy < 0 || scx >= bw || scy >= bh) continue;
			p = *(const unsigned int *)((const char *)bb + (size_t)scy * pitch + (size_t)scx * 4);  /* X8R8G8B8 */
			R = (p >> 16) & 0xff; G = (p >> 8) & 0xff; B = p & 0xff;
			vram[((dy + py) & 511) * 1024 + ((dx + px) & 1023)] =
				(unsigned short)(((B >> 3) << 10) | ((G >> 3) << 5) | (R >> 3));   /* -> BGR555 */
		}
	}
	xbox_dx8_bb_snapshot_end();
}
/* gpulib calls this when the game writes VRAM (image upload / VRAM-to-VRAM copy).
 * REGION-BASED invalidation: drop only cached textures whose source texpage/CLUT
 * overlaps the written rect, so the next get_texture re-decodes the new pixels.
 * (A blanket clear-every-write thrashed -- re-decoded everything each frame. This
 * only touches overlapping slots, and re-decode is lazy, so a loading screen that
 * uploads one image invalidates just those slots once.) Fixes 2D loaders showing a
 * stale earlier texture (e.g. Spyro cutscene loads stuck on the Insomniac logo). */
void renderer_update_caches(int x, int y, int w, int h, int sc)
{
	int i, x2 = x + w, y2 = y + h;
	(void)sc;
#ifdef PC_DX8
	/* DIAG: sample the first source pixels of menu-row-sized uploads (255x36) so we can tell
	 * whether the game uploads garbage (data bad at upload) or our blit mangles good data. */
	if (gpu.vram && w == 255 && h == 36 && x >= 0 && y >= 0 && x + w <= 1024 && y + h <= 512) {
		/* sample the TEXT region: mid-row (y+18), middle x (x+96..x+136) where glyphs sit */
		const unsigned short *s = (const unsigned short *)gpu.vram + (y + 18) * 1024 + x + 96;
		printf("[upldata] dst=(%d,%d) mid: %04x %04x %04x %04x %04x %04x %04x %04x\n",
		       x, y, s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7]);
		fflush(stdout);
	}
#endif
	/* mirror the VRAM write (upload / VRAM-to-VRAM copy) into the VRAM-RT so
	 * framebuffer-feedback reads of uploaded content are correct. Shared PC + NV2A. */
	if (gpu.vram && w > 0 && h > 0 && x >= 0 && y >= 0 && x + w <= 1024 && y + h <= 512) {
		extern void xbox_dx8_rt_upload(int, int, int, int, const unsigned short *);
		xbox_dx8_rt_upload(x, y, w, h, (const unsigned short *)gpu.vram + y * 1024 + x);
	}
#ifdef PC_DX8
	{
		/* display-region writes (the loader's 2D image upload) are rare and exactly
		 * what we're hunting -> always log them; the F11 toggle adds the verbose
		 * per-frame spam (all writes, FLIP geometry). */
		int hit = (gpu.vram && g_scr_w > 0 && g_scr_h > 0 &&
		           x < g_disp_x + g_disp_w && x2 > g_disp_x &&
		           y < g_disp_y + g_disp_h && y2 > g_disp_y);
		if (g_feedlog || hit) {
			printf("[feed] upd wr=(%d,%d %dx%d) disp=(%d,%d %dx%d) hit=%d\n",
			       x, y, w, h, g_disp_x, g_disp_y, g_disp_w, g_disp_h, hit);
			fflush(stdout);
		}
	}
#endif
	/* UNIFIED FEED SPIKE: an upload/blit that lands in the display region is 2D image
	 * content the game wants to show -> draw it STRAIGHT onto the backbuffer (the same
	 * surface 3D geometry uses), at its mapped screen position. Uploads to off-screen
	 * VRAM (texture pages/CLUTs) don't intersect the display -> skipped here, they stay
	 * as texture-cache source. This is a GEOMETRIC routing (does the write touch the
	 * scanout rect?), not a 2D-vs-3D guess -> no feed switch, no stale-VRAM bleed. */
	if (gpu.vram && g_scr_w > 0 && g_scr_h > 0 &&
	    !(gpu.status & PSX_GPU_STATUS_RGB24) &&   /* 24-bit FMV: handled wholesale in vout_update, not per-write (this path reads BGR555 -> garbage) */
	    x < g_disp_x + g_disp_w && x2 > g_disp_x &&
	    y < g_disp_y + g_disp_h && y2 > g_disp_y) {
		static unsigned short bg2[1024 * 512];
		const unsigned short *vram = gpu.vram;
		int ix0 = x  > g_disp_x ? x  : g_disp_x;
		int iy0 = y  > g_disp_y ? y  : g_disp_y;
		int ix1 = x2 < g_disp_x + g_disp_w ? x2 : g_disp_x + g_disp_w;
		int iy1 = y2 < g_disp_y + g_disp_h ? y2 : g_disp_y + g_disp_h;
		int sw = ix1 - ix0, sh = iy1 - iy0, row, col;
		if (sw > 0 && sh > 0) {
			/* SCALE from THIS FRAME's live display mode (gpu.screen), not the g_ox/g_scr_*
			 * cache -- vout_update refreshes that cache only AFTER the command list, so a game
			 * that switches mode and uploads its loader image in the SAME frame would blit at
			 * the PREVIOUS mode's scale (Test Drive legal screen: 320x240 mapped 1x -> top-left
			 * quadrant). ORIGIN from the write's own buffer base (disp_base_of), like the fill
			 * and E5 handlers, so it stays band-correct under double-buffering. Local vars only:
			 * the flip path's globals are untouched. PS1_STALEBLIT=1 reverts for A/B. */
			int lsw = gpu.screen.w, lsh = gpu.screen.h;
			int lcrop = lsh / OVERSCAN_CROP_DIV; if (lcrop * 2 >= lsh) lcrop = 0;
			int lscr_w = lsw, lscr_h = lsh - 2 * lcrop;
			int bx = disp_base_of(g_base_x, g_nbase_x, ix0);
			int by = disp_base_of(g_base_y, g_nbase_y, iy0);
			int dx, dy, dx2, dy2;
			/* Origin convention: on a mode-change frame use the self-consistent disp_base_of +
			 * live scale (fixes Test Drive's loader quadrant); on a STABLE frame fall back to the
			 * flip's g_ox/g_oy -- the SAME mapping renderer_vram_copy's save/restore uses, so
			 * Driver 2's menu save/restore stays aligned (no accumulating text). */
			int stale = !g_scale_refreshed;
#ifdef PC_DX8
			{ static int force = -1;
			  if (force < 0) { const char *e = getenv("PS1_STALEBLIT"); force = (e && *e == '1') ? 1 : 0; }
			  if (force) stale = 1; }   /* PS1_STALEBLIT=1: always the old path (full A/B revert) */
#endif
			if (stale || lscr_w <= 0 || lscr_h <= 0) {   /* flip-origin cached mapping (stable frames) */
				dx  = (ix0 - g_ox) * g_img_w_px / g_scr_w + g_px_off;
				dy  = (iy0 - g_oy) * g_img_h_px / g_scr_h + g_py_off;
				dx2 = (ix1 - g_ox) * g_img_w_px / g_scr_w + g_px_off;
				dy2 = (iy1 - g_oy) * g_img_h_px / g_scr_h + g_py_off;
			} else {                                     /* live per-frame mapping (the fix) */
				dx  = (ix0 - bx)          * g_img_w_px / lscr_w + g_px_off;
				dy  = (iy0 - by - lcrop)  * g_img_h_px / lscr_h + g_py_off;
				dx2 = (ix1 - bx)          * g_img_w_px / lscr_w + g_px_off;
				dy2 = (iy1 - by - lcrop)  * g_img_h_px / lscr_h + g_py_off;
			}
#ifdef PC_DX8
				printf("[feed]   BLIT src=(%d,%d %dx%d) -> dst=(%d,%d %dx%d)  base=(%d,%d) livescr=%dx%d stale=%d cachescr=%dx%d img=%dx%d off=(%d,%d)\n",
				       ix0, iy0, sw, sh, dx, dy, dx2 - dx, dy2 - dy,
				       bx, by, lscr_w, lscr_h, stale, g_scr_w, g_scr_h, g_img_w_px, g_img_h_px, g_px_off, g_py_off);
				fflush(stdout);
#endif
			if (sw > 1024) sw = 1024;
			if (sh > 512)  sh = 512;
			for (row = 0; row < sh; row++) {
				const unsigned short *s = vram + ((iy0 + row) & 511) * 1024;
				unsigned short *d = bg2 + row * sw;
				for (col = 0; col < sw; col++) {
					unsigned short t = s[(ix0 + col) & 1023];   /* PS1 BGR555 */
					d[col] = (unsigned short)(0x8000 | ((t & 0x1f) << 10)
					                                 | (t & 0x3e0)
					                                 | ((t >> 10) & 0x1f));  /* -> A1R5G5B5 */
				}
			}
			{ extern void xbox_dx8_blit_vram_rect(const unsigned short *, int, int, int, int, int, int);
			  xbox_dx8_blit_vram_rect(bg2, sw, sh, dx, dy, dx2 - dx, dy2 - dy); }
			g_upl_count++;
		}
	}
	for (i = 0; i < TCACHE_MAX; i++) {
		uint32_t key, tpage, clut;
		int tX, tY, cX, cY;
		if (!g_tc[i].valid) continue;
		key = g_tc[i].key;
		tpage = (key >> 16) & 0x1ff;
		clut  = key & 0xffff;
		tX = (int)(tpage & 0xf) * 64;  tY = (int)((tpage >> 4) & 1) * 256;
		cX = (int)(clut & 0x3f) * 16;  cY = (int)((clut >> 6) & 0x1ff);
		/* texpage region (256x256 overestimate) or the CLUT row overlaps the write? */
		if ((x < tX + 256 && x2 > tX && y < tY + 256 && y2 > tY) ||
		    (x < cX + 256 && x2 > cX && y <= cY && y2 > cY))
			g_tc[i].valid = 0;   /* force re-decode on next use */
	}
	for (i = 0; i < ICACHE_MAX; i++) {   /* index pool: invalidate if the texpage region was written */
		uint32_t tpage; int tX, tY;
		if (!g_idxc[i].valid) continue;
		tpage = g_idxc[i].key & 0x1ff;
		tX = (int)(tpage & 0xf) * 64;  tY = (int)((tpage >> 4) & 1) * 256;
		if (x < tX + 256 && x2 > tX && y < tY + 256 && y2 > tY)
			g_idxc[i].valid = 0;
	}
	for (i = 0; i < PCACHE_MAX; i++) {   /* palette pool: invalidate if the CLUT row was written */
		uint32_t clut; int cX, cY;
		if (!g_palc[i].valid) continue;
		clut = g_palc[i].key & 0xffff;
		cX = (int)(clut & 0x3f) * 16;  cY = (int)((clut >> 6) & 0x1ff);
		if (x < cX + 256 && x2 > cX && y <= cY && y2 > cY)
			g_palc[i].valid = 0;
	}
}
void renderer_flush_queues(void) { }
void renderer_set_interlace(int e, int o) { (void)e; (void)o; }
void renderer_set_config(const struct rearmed_cbs *cbs) { (void)cbs; }

static void tri(uint32_t c0, uint32_t v0, uint32_t c1, uint32_t v1, uint32_t c2, uint32_t v2)
{
	dx8_vert t[3];
	if (prim_too_big_3(v0, v1, v2)) return;   /* GPU drops oversized prims */
	g_prim_count++;
	fvert(&t[0], v0, col(c0));
	fvert(&t[1], v1, col(c1));
	fvert(&t[2], v2, col(c2));
	xbox_dx8_draw_tris(t, 1, g_cur_blend);
}

static void quad_rect(int x, int y, int w, int h, unsigned long argb)
{
	dx8_vert q[6];
	float x0 = tx(x), y0 = ty(y), x1 = tx(x + w), y1 = ty(y + h);
	float nx0 = (float)(x + g_off_x), ny0 = (float)(y + g_off_y);       /* native VRAM corners */
	float nx1 = (float)(x + w + g_off_x), ny1 = (float)(y + h + g_off_y);
	g_prim_count++;
	q[0].x = x0; q[0].y = y0; q[0].color = argb; q[0].nx = nx0; q[0].ny = ny0;
	q[1].x = x1; q[1].y = y0; q[1].color = argb; q[1].nx = nx1; q[1].ny = ny0;
	q[2].x = x1; q[2].y = y1; q[2].color = argb; q[2].nx = nx1; q[2].ny = ny1;
	q[3] = q[0]; q[4] = q[2];
	q[5].x = x0; q[5].y = y1; q[5].color = argb; q[5].nx = nx0; q[5].ny = ny1;
	xbox_dx8_draw_tris(q, 2, g_cur_blend);
}

/* Recompute the PS1->screen SCALE from a display mode (w,h). Called at the START of the
 * command list from the LIVE gpu.screen, so geometry (tx/ty), fills (GP0 0x02), and the 2D
 * blit all render at THIS frame's mode. vout_update set these only at flip -- one step too
 * late -- so a game that switches display mode and draws in the SAME frame (Test Drive legal
 * screen: 640->320) rendered at the previous mode's half-scale (top-left quadrant). The flip
 * calls this too, sharing one stable_h jitter-hold so both agree. Updates ONLY the scale
 * globals; the display ORIGIN (g_ox/g_oy/g_disp_*) stays owned by the flip. Returns held h. */
static int refresh_scale(int w, int h)
{
	static int stable_h;   /* shared by the cmd-list refresh and the flip */
	int crop;
	if (w <= 0 || h <= 0) return h;
	/* hold h steady across small 480i/loader jitter (<=32px) so alternate frames fuse; a real
	 * resolution change (>32px) re-baselines. (Same rule the flip used inline before.) */
	{ int dh = h - stable_h; if (dh < 0) dh = -dh;
	  if (stable_h == 0 || dh > 32) stable_h = h;
	  h = stable_h; }
	crop = h / OVERSCAN_CROP_DIV; if (crop * 2 >= h) crop = 0;
	if (h - 2 * crop <= 0) return h;   /* degenerate mode: leave scale as-is */
	g_crop = crop;
	g_img_w_px = xbox_dx8_img_w(); g_img_h_px = xbox_dx8_img_h();
	g_px_off = xbox_dx8_img_x();   g_py_off = xbox_dx8_img_y();
	g_sx = (float)g_img_w_px / w; g_sy = (float)g_img_h_px / (float)(h - 2 * crop);
	g_scr_w = w; g_scr_h = h - 2 * crop;
	return h;
}

int renderer_do_cmd_list(uint32_t *list, int list_len, uint32_t *ex_regs,
                         int *cycles_sum, int *cycles_last, int *last_cmd)
{
	uint32_t *p = list, *end = list + list_len;
	uint32_t cmd = 0, len, c;
	LARGE_INTEGER _t0, _t1;
	(void)cycles_sum; (void)cycles_last;
	QueryPerformanceCounter(&_t0);

	/* Refresh the scale from THIS frame's live mode BEFORE any draw, so geometry/fills/blit on
	 * a mode-change frame don't use the previous mode's scale (Test Drive loader 640->320).
	 * GATED to a genuine display-MODE change since the last flip: a stable mode leaves the scale
	 * to the flip untouched, so steady menus (Driver 2 save/restore) are byte-identical to the
	 * pre-change behavior -- the two fixes then coexist. PS1_STALEBLIT=1 reverts (PC A/B). */
	{
#ifdef PC_DX8
		static int on = -1;
		if (on < 0) { const char *e = getenv("PS1_STALEBLIT"); on = (e && *e == '1') ? 0 : 1; }
#else
		static const int on = 1;
#endif
		int dh = (int)gpu.screen.h - g_flip_mode_h; if (dh < 0) dh = -dh;
		int mode_changed = (g_flip_mode_w < 0) || (gpu.screen.w != g_flip_mode_w) || (dh > 32);
		g_scale_refreshed = (on && mode_changed) ? 1 : 0;   /* also selects the blit's origin below */
		if (g_scale_refreshed) refresh_scale(gpu.screen.w, gpu.screen.h);
	}

	for (; p < end; p += 1 + len) {
		c = p[0];
		cmd = c >> 24;
		len = cmd_lengths[cmd];
		if (p + 1 + len > end) { cmd = -1; break; }

		/* default semi-transparency from ABE bit + current texpage ST mode;
		 * textured polys override below with their own texpage word. */
		g_cur_blend = blend_of(c, g_texpage);

		switch (cmd) {
		case 0x02: {  /* fill rect: color, xy, wh (raw VRAM coords) -> screen */
			int fx = p[1] & 0xffff, fy = (p[1] >> 16) & 0x1ff;
			int fw = p[2] & 0xffff, fh = (p[2] >> 16) & 0x1ff;
#ifdef PC_DX8
			if (g_feedlog) { printf("[feed] FILL raw=(%d,%d %dx%d) color=%06x disp=(%d,%d %dx%d)\n",
			                        fx, fy, fw, fh, c & 0xffffff, g_disp_x, g_disp_y, g_disp_w, g_disp_h); fflush(stdout); }
#endif
			{ extern void xbox_dx8_rt_fill(int, int, int, int, unsigned long);
			  xbox_dx8_rt_fill(fx, fy, fw, fh, col(c)); }   /* mirror the fill into the VRAM-RT (shared) */
			/* Route the clear to the band the FILL itself targets (from fy), not a stale
			 * draw-band -- the fill often precedes the E5 offset, and clearing the wrong band
			 * wipes the persistent background of the displayed front. Map relative to that
			 * band's own base so it lands aligned with the geometry. (Shared PC + NV2A.) */
			{ int fdbx = disp_base_of(g_base_x, g_nbase_x, fx);
			  int fdby = disp_base_of(g_base_y, g_nbase_y, fy);
			  extern void xbox_dx8_set_draw_band(int);
			  xbox_dx8_set_draw_band(fdby >= 128 ? 1 : 0);
			  xbox_dx8_clear_rect((fx - fdbx) * g_img_w_px / g_scr_w + g_px_off,
			                      (fy - fdby - g_crop) * g_img_h_px / g_scr_h + g_py_off,
			                      fw * g_img_w_px / g_scr_w, fh * g_img_h_px / g_scr_h, col(c)); }
		} break;

		/* flat poly (3pt). textured (0x24-0x27) drawn flat for now. */
		case 0x20: case 0x21: case 0x22: case 0x23:
			tri(c, p[1], c, p[2], c, p[3]);
			break;
		case 0x24: case 0x25: case 0x26: case 0x27: {  /* textured 3pt */
			int tex = get_texture(p[4] >> 16, p[2] >> 16);
			g_cur_blend = blend_of(c, p[4] >> 16);
			g_texpage = (p[4] >> 16) & 0xffff;   /* HW: textured-poly texpage attr updates the GP0 texpage reg -> following sprites inherit it (Driver 2 sets tile pages via off-screen tex tris) */
			tri_tex(tex, c, p[1], UVU(p[2]), UVV(p[2]),
			             c, p[3], UVU(p[4]), UVV(p[4]),
			             c, p[5], UVU(p[6]), UVV(p[6]),
			             pgxp_addr_of(&p[1]), pgxp_addr_of(&p[3]), pgxp_addr_of(&p[5]));
		} break;
		/* flat quad (4pt) */
		case 0x28: case 0x29: case 0x2a: case 0x2b:
			tri(c, p[1], c, p[2], c, p[3]);
			tri(c, p[2], c, p[3], c, p[4]);
			break;
		case 0x2c: case 0x2d: case 0x2e: case 0x2f: {  /* textured quad */
			int tex = get_texture(p[4] >> 16, p[2] >> 16);
			g_cur_blend = blend_of(c, p[4] >> 16);
			g_texpage = (p[4] >> 16) & 0xffff;   /* HW: texpage attr updates GP0 texpage reg */
			tri_tex(tex, c, p[1], UVU(p[2]), UVV(p[2]), c, p[3], UVU(p[4]), UVV(p[4]), c, p[5], UVU(p[6]), UVV(p[6]),
			        pgxp_addr_of(&p[1]), pgxp_addr_of(&p[3]), pgxp_addr_of(&p[5]));
			tri_tex(tex, c, p[3], UVU(p[4]), UVV(p[4]), c, p[5], UVU(p[6]), UVV(p[6]), c, p[7], UVU(p[8]), UVV(p[8]),
			        pgxp_addr_of(&p[3]), pgxp_addr_of(&p[5]), pgxp_addr_of(&p[7]));
		} break;

		/* gouraud poly (3pt): c0,v0, c1,v1, c2,v2 */
		case 0x30: case 0x31: case 0x32: case 0x33:
			tri(p[0], p[1], p[2], p[3], p[4], p[5]);
			break;
		case 0x34: case 0x35: case 0x36: case 0x37: {  /* gouraud-textured 3pt */
			int tex = get_texture(p[5] >> 16, p[2] >> 16);
			g_cur_blend = blend_of(c, p[5] >> 16);
			g_texpage = (p[5] >> 16) & 0xffff;   /* HW: texpage attr updates GP0 texpage reg */
			tri_tex(tex, p[0], p[1], UVU(p[2]), UVV(p[2]), p[3], p[4], UVU(p[5]), UVV(p[5]), p[6], p[7], UVU(p[8]), UVV(p[8]),
			        pgxp_addr_of(&p[1]), pgxp_addr_of(&p[4]), pgxp_addr_of(&p[7]));
		} break;
		/* gouraud quad (4pt): c0,v0,c1,v1,c2,v2,c3,v3 */
		case 0x38: case 0x39: case 0x3a: case 0x3b:
			tri(p[0], p[1], p[2], p[3], p[4], p[5]);
			tri(p[2], p[3], p[4], p[5], p[6], p[7]);
			break;
		case 0x3c: case 0x3d: case 0x3e: case 0x3f: {  /* gouraud-textured quad */
			int tex = get_texture(p[5] >> 16, p[2] >> 16);
			g_cur_blend = blend_of(c, p[5] >> 16);
			g_texpage = (p[5] >> 16) & 0xffff;   /* HW: texpage attr updates GP0 texpage reg */
			tri_tex(tex, p[0], p[1], UVU(p[2]), UVV(p[2]), p[3], p[4], UVU(p[5]), UVV(p[5]), p[6], p[7], UVU(p[8]), UVV(p[8]),
			        pgxp_addr_of(&p[1]), pgxp_addr_of(&p[4]), pgxp_addr_of(&p[7]));
			tri_tex(tex, p[3], p[4], UVU(p[5]), UVV(p[5]), p[6], p[7], UVU(p[8]), UVV(p[8]), p[9], p[10], UVU(p[11]), UVV(p[11]),
			        pgxp_addr_of(&p[4]), pgxp_addr_of(&p[7]), pgxp_addr_of(&p[10]));
		} break;

		/* polylines (0x48-0x4f mono, 0x58-0x5f gouraud): VARIABLE length, ended by
		 * a 0x50005000 vertex. We don't draw lines, but we MUST advance the correct
		 * length or the rest of the GP0 stream desyncs -> garbage coords (exploding
		 * meshes). Ape Escape uses these; Spyro doesn't, which is why only it broke. */
		case 0x48: case 0x49: case 0x4a: case 0x4b:
		case 0x4c: case 0x4d: case 0x4e: case 0x4f: {
			int nv;
			for (nv = 2; ; nv++) {
				if (p + nv + 1 >= end) { cmd = -1; goto done; }
				if ((p[nv + 1] & 0xf000f000) == 0x50005000) break;
			}
			len += (nv - 2);
		} break;
		case 0x58: case 0x59: case 0x5a: case 0x5b:
		case 0x5c: case 0x5d: case 0x5e: case 0x5f: {
			int nv;
			for (nv = 2; ; nv++) {
				if (p + nv * 2 >= end) { cmd = -1; goto done; }
				if ((p[nv * 2] & 0xf000f000) == 0x50005000) break;
			}
			len += (nv - 2) * 2;
		} break;

		/* mono rectangles (flat color) */
		case 0x60: case 0x61: case 0x62: case 0x63:  /* variable */
			quad_rect(sext11(p[1]), sext11(p[1] >> 16), p[2] & 0xffff, (p[2] >> 16) & 0xffff, col(c));
			break;
		case 0x68: case 0x69: case 0x6a: case 0x6b:  /* 1x1 */
			quad_rect(sext11(p[1]), sext11(p[1] >> 16), 1, 1, col(c));
			break;
		case 0x70: case 0x71: case 0x72: case 0x73:  /* 8x8 */
			quad_rect(sext11(p[1]), sext11(p[1] >> 16), 8, 8, col(c));
			break;
		case 0x78: case 0x79: case 0x7a: case 0x7b:  /* 16x16 */
			quad_rect(sext11(p[1]), sext11(p[1] >> 16), 16, 16, col(c));
			break;
		/* textured rectangles: pos p[1], clut+uv p[2], (size p[3] if variable) */
		case 0x64: case 0x65: case 0x66: case 0x67:  /* variable */
			sprite_tex(get_texture(g_texpage, p[2] >> 16), c, sext11(p[1]), sext11(p[1] >> 16),
			           p[3] & 0xffff, (p[3] >> 16) & 0xffff, UVU(p[2]), UVV(p[2]));
			break;
		case 0x6c: case 0x6d: case 0x6e: case 0x6f:  /* 1x1 */
			sprite_tex(get_texture(g_texpage, p[2] >> 16), c, sext11(p[1]), sext11(p[1] >> 16),
			           1, 1, UVU(p[2]), UVV(p[2]));
			break;
		case 0x74: case 0x75: case 0x76: case 0x77:  /* 8x8 */
			sprite_tex(get_texture(g_texpage, p[2] >> 16), c, sext11(p[1]), sext11(p[1] >> 16),
			           8, 8, UVU(p[2]), UVV(p[2]));
			break;
		case 0x7c: case 0x7d: case 0x7e: case 0x7f:  /* 16x16 */
			sprite_tex(get_texture(g_texpage, p[2] >> 16), c, sext11(p[1]), sext11(p[1] >> 16),
			           16, 16, UVU(p[2]), UVV(p[2]));
			break;

		case 0xe5:  /* drawing offset (signed 11-bit x, y) */
			g_off_x = sext11(c);
			g_off_y = sext11(c >> 11);
			ex_regs[5] = c;
			/* route subsequent draws to the RT for the VRAM buffer they target (the draw
			 * band = the buffer base vy() uses) so the back buffer builds independently of
			 * the displayed front -> double-buffered games stop strobing. (Shared PC + NV2A.) */
			{ extern void xbox_dx8_set_draw_band(int);
			  xbox_dx8_set_draw_band(disp_base_of(g_base_y, g_nbase_y, g_off_y) >= 128 ? 1 : 0); }
			break;
		case 0xe1:  /* texpage (used by textured sprites) */
			g_texpage = c & 0xffff;
			ex_regs[1] = c;
			break;
		case 0xe3:  /* drawing-area top-left: X bits 0-9, Y bits 10-18. This is the
		             * origin of the buffer the game is currently drawing into. */
			g_draw_x = c & 0x3ff;
			g_draw_y = (c >> 10) & 0x1ff;
			ex_regs[3] = c;
			break;
		case 0xe2:   /* texture window: maskX/Y, offsX/Y (8-px units) -> baked into texture decode */
			ex_regs[2] = c;
			g_texwin = c & 0xfffff;
#ifdef PC_DX8
			{ static uint32_t last = 0xffffffffu;   /* deduped + gated on F11 trace (off by default) */
			  if (g_feedlog && (c & 0xfffff) != last) { last = c & 0xfffff;
				printf("[texwin] mask=(%u,%u) offs=(%u,%u) raw=%05x\n",
				       c & 0x1f, (c >> 5) & 0x1f, (c >> 10) & 0x1f, (c >> 15) & 0x1f, c & 0xfffff);
				fflush(stdout); } }
#endif
			break;
		case 0xe4: case 0xe6:
			ex_regs[(c >> 24) & 7] = c;   /* draw-area clip / mask-bit = later phases */
			break;

		default:
			if (cmd >= 0x80 && cmd <= 0x9f) {   /* VRAM-to-VRAM copy: mirror on the RT (rendered content) */
				extern void xbox_dx8_rt_copy(int, int, int, int, int, int);
				int csx = p[1] & 0x3ff, csy = (p[1] >> 16) & 0x1ff;
				int cdx = p[2] & 0x3ff, cdy = (p[2] >> 16) & 0x1ff;
				int cw = ((p[3] - 1) & 0x3ff) + 1, ch = (((p[3] >> 16) - 1) & 0x1ff) + 1;
#ifdef PC_DX8
				if (g_feedlog) { printf("[fb] COPY src=(%d,%d) dst=(%d,%d) %dx%d\n", csx, csy, cdx, cdy, cw, ch); fflush(stdout); }
#endif
				xbox_dx8_rt_copy(csx, csy, cdx, cdy, cw, ch);
				goto done;
			}
			if (cmd >= 0x80 && cmd <= 0xdf)   /* VRAM transfers: gpulib handles */
				goto done;
			break;   /* lines (0x40-0x5f) etc.: skipped in phase 1 */
		}
	}
done:
	QueryPerformanceCounter(&_t1);
	g_rtime += _t1.QuadPart - _t0.QuadPart;   /* accumulate renderer CPU ticks this frame */
	*last_cmd = cmd;
	return p - list;
}

/* --------------------------------- vout --------------------------------- */

int  vout_init(void)   { return 0; }
int  vout_finish(void) { xbox_dx8_finish(); return 0; }
void vout_set_config(const struct rearmed_cbs *cbs) { (void)cbs; }

/* an image-only frame (loading screen / logo): the game uploaded an image to
 * VRAM but drew (almost) no geometry. Below this many prims we present VRAM. */
#define VRAM_BG_PRIM_MAX 100

/* Spyro (like most PS1 games) culls whole sky/ground polys in the CRT overscan
 * margin -- rows a TV hid. Showing the full framebuffer razor-sharp exposes that
 * culling seam as polys popping at the top/bottom edge. Crop the overscan margin
 * (zoom the picture slightly) to push the seam off-screen, like a CRT did.
 * (OVERSCAN_CROP_DIV is defined up top now -- shared with the display-blit.) */
/* 2D loaders leave the old Insomniac credits in the bottom of the reused front
 * buffer; clear that bottom band (h/N) directly so it can't bleed through. Tune:
 * smaller divisor = clear MORE (if www still peeks), larger = clear LESS (if it
 * eats the loader's own caption text). */
#define VRAM_STALE_CLEAR_DIV 10   /* clear bottom h/10 (~24 of 240) of the front buffer */

/* 24-bit (RGB24) display -> A1R5G5B5 staging. PS1 FMV playback (MDEC video) switches the display
 * into 24-bit true colour: the framebuffer is packed 3 bytes/pixel (R,G,B), so it can't be read as
 * 16-bit BGR555 words (the whole renderer is 16bpp) -- that was why RGB24 frames were skipped (black
 * FMVs). Here we unpack the displayed region byte-wise into A1R5G5B5 so the existing 2D blit can show
 * it. src_x is a VRAM word coord -> byte start = src_x*2; each VRAM row is 1024 words = 2048 bytes. */
static unsigned short g_fmv24[1024 * 512];   /* one FMV frame, A1R5G5B5 */
static void fmv24_unpack(const struct psx_gpu *g, int src_x, int src_y, int w, int h)
{
	const unsigned char *vram8 = (const unsigned char *)g->vram;
	int px, py;
	if (!vram8) return;
	for (py = 0; py < h; py++) {
		const unsigned char *s = vram8 + ((src_y + py) & 511) * 2048 + src_x * 2;
		unsigned short *d = g_fmv24 + py * w;
		for (px = 0; px < w; px++) {
			unsigned R = s[px * 3 + 0], G = s[px * 3 + 1], B = s[px * 3 + 2];   /* PS1 24-bit: R,G,B bytes */
			d[px] = (unsigned short)(0x8000 | ((R >> 3) << 10) | ((G >> 3) << 5) | (B >> 3));   /* -> A1R5G5B5 */
		}
	}
}

int vout_update(struct psx_gpu *gpu, int src_x, int src_y)
{
	int w = gpu->screen.w, h = gpu->screen.h;
	int prims, crop;
	/* gpu.screen.h jitters between frames on some content and re-derives the overscan
	 * crop + vertical scale every frame, shifting all geometry; the same content drawn
	 * on alternate frames then flicker-fuses into DOUBLED text. Two cases seen:
	 *   - 480i fields, 478<->472 (BIOS disc "Sony Computer Entertainment")
	 *   - Spyro's double-buffered progressive loaders/gameplay, 240<->256 (the
	 *     "Insomniac/Universal" loader credits) -- confirmed: same raw Y 182 maps to
	 *     screen 354 (h=256) vs 379 (h=240).
	 * Hold h steady across small jitter (<=32px) so alternate frames map to the same
	 * screen position and fuse into one image. A real resolution change (>32px) re-
	 * baselines. Applies to ALL modes (a genuinely stable h is a no-op). Shared PC+Xbox.
	 * (The hold now lives in refresh_scale, called below + at cmd-list start, one shared state.) */
#ifdef PC_DX8
	/* DIAG: confirm the F-key poll runs (vout_update reached) and whether GetAsyncKeyState sees
	 * the keys. Prints ~every 64 presents; nonzero F## = key currently down at poll time. */
	{ static int hb;
	  if ((hb++ & 63) == 0) {
	      printf("[fkey] poll#%d F7=%d F8=%d F10=%d F11=%d F12=%d\n", hb,
	             (GetAsyncKeyState(VK_F7) & 0x8000) != 0, (GetAsyncKeyState(VK_F8) & 0x8000) != 0,
	             (GetAsyncKeyState(VK_F10) & 0x8000) != 0, (GetAsyncKeyState(VK_F11) & 0x8000) != 0,
	             (GetAsyncKeyState(VK_F12) & 0x8000) != 0);
	      fflush(stdout);
	  } }
	{ static int prev; int down = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
	  if (down && !prev) { g_feedlog = !g_feedlog;
	      printf("[feed] ==== TRACE %s (F11) ====\n", g_feedlog ? "ON" : "OFF"); fflush(stdout); }
	  prev = down; }
	{ static int prev8, st; int d8 = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
	  extern void xbox_dx8_show_vram_rt(int);
	  if (d8 && !prev8) { st = !st; xbox_dx8_show_vram_rt(st);
	      printf("[feed] ==== SHOW VRAM-RT %s (F8) ====\n", st ? "ON" : "OFF"); fflush(stdout); }
	  prev8 = d8; }
	{ static int prev9, st; int d9 = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
	  extern void xbox_dx8_clear_each(int);
	  if (d9 && !prev9) { st = !st; xbox_dx8_clear_each(st);
	      printf("[feed] ==== CLEAR-EACH-FRAME %s (F9) ====\n", st ? "ON" : "OFF"); fflush(stdout); }
	  prev9 = d9; }
	/* F7 = dump every populated texture-cache slot to tex_NN.bmp (decoded textures) */
	{ static int prev7; int d7 = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
	  extern void xbox_dx8_dump_tex_pool(void);
	  if (d7 && !prev7) { printf("[feed] ==== TEX-POOL DUMP (F7) ====\n"); fflush(stdout); xbox_dx8_dump_tex_pool(); }
	  prev7 = d7; }
	/* F12 = toggle a LIVE view of raw gpu.vram (PS1 VRAM) fullscreen, to compare against the
	 * VRAM-RT view (F8) and the actual display -- shows where menu content diverges. */
	{ static int prev12, st; int d12 = (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
	  extern void xbox_dx8_show_gpu_vram(int);
	  if (d12 && !prev12) { st = !st; xbox_dx8_show_gpu_vram(st);
	      printf("[feed] ==== SHOW gpu.vram %s (F12) ====\n", st ? "ON" : "OFF"); fflush(stdout); }
	  prev12 = d12; }
	/* F6 = ROLL CAPTURE: dump the backbuffer every frame for 90 frames -- catches brief
	 * transients (e.g. the new-game split frame) a single-shot F10 dump would miss. */
	{ static int prev6; int d6 = (GetAsyncKeyState(VK_F6) & 0x8000) != 0;
	  extern void xbox_dx8_roll_capture(int);
	  if (d6 && !prev6) { printf("[feed] ==== ROLL CAPTURE 90 frames (F6) ====\n"); fflush(stdout); xbox_dx8_roll_capture(90); }
	  prev6 = d6; }
#endif
	/* (RT alias removed: gpu.vram is plain cached heap now; geometry draws straight to
	 * the backbuffer and uploaded 2D images are blitted onto it -- no NV2A alias.) */
	int is_fmv = (gpu->status & PSX_GPU_STATUS_RGB24) != 0;   /* 24-bit true-colour = MDEC FMV */
	if (w <= 0 || h <= 0) return 0;
	/* Defer the flip while a SLOW-walked GPU DMA chain is still mid-frame: our single
	 * persistent backbuffer would otherwise present a just-cleared / half-drawn frame
	 * (extreme flicker). Wait for the chain to finish so we only flip complete frames.
	 * Returning 0 leaves fb_dirty set so gpulib retries next vblank. Safety cap stops a
	 * perpetually-busy chain from freezing the display. Only ever set for slow-list games. */
	{ extern int gpu_chain_busy; static int defer_skips;
	  if (gpu_chain_busy && defer_skips < 16) { defer_skips++; return 0; }   /* wait out long chains; only ever set for slow-list games */
	  defer_skips = 0; }

	/* present every call: the persistent framebuffer (CopyRects save/restore in the
	 * backend) keeps stale double-buffer flips from showing black. */
	prims = g_prim_count; g_prim_count = 0;   /* poly load for the frame being presented */
	/* scale globals + stable_h hold (shared with the cmd-list refresh so both agree). */
	h = refresh_scale(w, h);
	crop = g_crop;
	/* display ORIGIN stays owned here (refresh_scale deliberately doesn't touch it). */
	g_ox = src_x; g_oy = src_y + crop;
	/* snapshot the scale the backbuffer is presented with, paired with g_ox/g_oy, for
	 * renderer_vram_copy's backbuffer read (see g_flip_* decl). */
	g_flip_scr_w = g_scr_w; g_flip_scr_h = g_scr_h; g_flip_crop = crop;
	/* record the raw mode this flip committed -> the cmd-list refresh compares against it. */
	g_flip_mode_w = w; g_flip_mode_h = gpu->screen.h;
	/* publish the display area (renderer_update_caches uses it to detect 2D writes) */
	g_disp_x = src_x; g_disp_y = src_y; g_disp_w = w; g_disp_h = h;
	disp_base_add(g_base_x, &g_nbase_x, src_x);   /* learn the framebuffer bases for the screen origin */
	disp_base_add(g_base_y, &g_nbase_y, src_y);
	/* Single-buffer detection: if the display source Y holds steady for a few frames the game
	 * is NOT ping-ponging buffers, so it draws into the buffer it displays -> base the geometry
	 * on the display source (fixes Driver 1's absolute-positioned menu at src_y=256 that off_y=0
	 * mis-maps off-screen). A ping-ponging src (double buffer: Test Drive/Crash/Ape) keeps
	 * singlebuf=0 and the draw-offset base. PS1_DISPBASE=0 reverts for A/B. */
	{
		static int last_sy = -0x7fffffff, srun;
		if (src_y == last_sy) { if (srun < 8) srun++; } else srun = 0;
		last_sy = src_y;
#ifdef PC_DX8
		static int en = -1;
		if (en < 0) { const char *e = getenv("PS1_DISPBASE"); en = (e && *e == '0') ? 0 : 1; }
#else
		static const int en = 1;
#endif
		g_geo_singlebuf = en && (srun >= 2);   /* stable for >=2 consecutive flips */
		g_disp_base_x = src_x; g_disp_base_y = src_y;
	}
	/* UNIFIED FEED SPIKE: no display heuristic, no per-frame VRAM-bg blit. Uploaded 2D
	 * images were already drawn onto the backbuffer at upload time (renderer_update_caches),
	 * geometry draws on the same backbuffer, and it persists -> just present it. */
	(void)prims;
	g_dbg_prims = (unsigned)prims;
	g_dbg_sxsy  = ((unsigned)src_x << 16) | (src_y & 0xffff);
	g_dbg_wh    = ((unsigned)w << 16) | (h & 0xffff);
	g_dbg_bg    = (unsigned)g_vram_display;
	g_dbg_pix   = gpu->vram ? ((const unsigned short *)gpu->vram)[((src_y & 511) * 1024 + (src_x & 1023))] : 0;
	/* renderer time-share = renderer ticks / wall ticks this frame, as a percent */
	{
		LARGE_INTEGER now;
		int gpu_pct = 0;
		if (g_qpf == 0) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_qpf = f.QuadPart; }
		QueryPerformanceCounter(&now);
		if (g_frame_t0 != 0) {
			LONGLONG frame = now.QuadPart - g_frame_t0;
			if (frame > 0) gpu_pct = (int)((g_rtime * 100) / frame);
			if (gpu_pct > 999) gpu_pct = 999;
#ifdef PC_DX8
			/* DIAG: present cadence. Even dt with uneven prims => game render uneven (counter
			 * timing); bursty dt => our vblank/present timing uneven. */
			if (g_feedlog) { printf("[pace] dt=%uus prims=%d src=(%d,%d)\n",
			                        (g_qpf > 0) ? (unsigned)((frame * 1000000) / g_qpf) : 0,
			                        prims, src_x, src_y); fflush(stdout); }
#endif
		}
		g_frame_t0 = now.QuadPart;
		g_geom_us = (g_qpf > 0) ? (unsigned)((g_rtime * 1000000) / g_qpf) : 0;   /* geometry us this frame */
		g_rtime = 0;
		/* hand the per-frame counters to the backend overlay, then reset for next frame */
		{ extern void xbox_dx8_set_diag(int, int, int, int, int, int, int);
		  xbox_dx8_set_diag(prims, g_tex_draws, g_tc_hit, g_tc_miss, g_upl_count, gpu_pct, g_pal_miss); }
	}
#ifdef PC_DX8
	{
		/* log every DISPLAY-MODE change always (catches the transient disc screen
		 * without a keypress); the F11 toggle adds the per-frame firehose. status
		 * carries the interlace bit -> tells us if the disc screen is 480i. */
		static int psx = -1, psy = -1, pw = -1, ph = -1; static unsigned pst = 0;
		int changed = (src_x != psx || src_y != psy || w != pw || h != ph || gpu->status != pst);
		if (g_feedlog || changed) {
			printf("[feed] FLIP src=(%d,%d) %dx%d status=%08x prims=%d crop=%d sy=%.3f img=%dx%d off=(%d,%d) upl=%d%s\n",
			       src_x, src_y, w, h, gpu->status, prims, crop, g_sy, g_img_w_px, g_img_h_px, g_px_off, g_py_off, g_upl_count,
			       changed ? "  <== MODE CHANGE" : "");
			fflush(stdout);
			psx = src_x; psy = src_y; pw = w; ph = h; pst = gpu->status;
		}
		/* DIAG: per-frame geometry placement -- raw vertex X span vs the E5 offset and the
		 * display window. Tells us if content is drawn left (small raw X) and whether the
		 * offset/display should be folded into the screen transform (Crash left-render). */
		if (g_feedlog && g_geo_maxx > -1e8f)
			printf("[geo] rawX=[%d..%d] off=(%d,%d) draw=(%d,%d) disp src_x=%d w=%d\n",
			       (int)g_geo_minx, (int)g_geo_maxx, g_off_x, g_off_y, g_draw_x, g_draw_y, src_x, w);
		g_geo_miny = 1e9f; g_geo_maxy = -1e9f;   /* reset the DIAG geometry-span per frame */
		g_geo_minx = 1e9f; g_geo_maxx = -1e9f;
		if (g_feedlog) xbox_dx8_clear_rect(312, 6, 16, 16, 0xffff0000);   /* REC dot */
		if (g_primlog) xbox_dx8_clear_rect(286, 6, 16, 16, 0xff00ff00);   /* green dot: prim log on */
	}
	/* F10 = dump the rendered backbuffer NOW (manual, so you can grab the exact
	 * disc-recognized screen with the doubled text -> bb_dump_NN.bmp). */
	{ extern void xbox_dx8_dump_backbuffer(void); static int prev10;
	  int d10 = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
	  if (d10 && !prev10) {
	      g_primlog = !g_primlog; if (g_primlog) { xbox_dx8_dump_backbuffer(); dump_vram_full(); }
	      printf("[prim] ==== PRIMLOG %s (F10) ====\n", g_primlog ? "ON + bb/vram dump" : "OFF"); fflush(stdout); }
	  prev10 = d10; }
#endif
	g_tex_draws = g_tc_hit = g_tc_miss = g_upl_count = g_pal_miss = g_pal_binds = 0;
	g_frame_lru0 = g_lru_clock;   /* next frame's palettes get lru > this -> in-frame eviction guard */
	/* 24-bit FMV: unpack the displayed RGB24 region and hand it to the backend to present as a
	 * fullscreen image, BYPASSING the band double-buffer (FMVs are pure framebuffer; the band
	 * present would show the wrong/empty band -> black). Registered before present; present draws
	 * it straight to the backbuffer. w is the pixel width; 24-bit data is w*3 bytes/line. */
	if (is_fmv) {
		/* 24-bit displays 2/3 as many pixels as gpulib's 15-bit width (each pixel is 1.5 VRAM
		 * words), so the true pixel width = w*2/3. Reading the full w over-reads into the live
		 * MDEC-decode region -> flickering garbage strip on the right. */
		int fw = w * 2 / 3, fh = h;
		if (fw > 1024) fw = 1024;
		if (fh > 512)  fh = 512;
		fmv24_unpack(gpu, src_x, src_y, fw, fh);
		{ extern void xbox_dx8_set_fmv(const unsigned short *, int, int);
		  xbox_dx8_set_fmv(g_fmv24, fw, fh); }
	}
	xbox_dx8_present(src_x, src_y, w, h);   /* present this frame, open the next */
	return 1;
}

void vout_blank(struct psx_gpu *gpu) { (void)gpu; }

long GPUopen(unsigned long *disp, char *cap, char *cfg)
{
	(void)disp; (void)cap; (void)cfg;
	gpu.frameskip.active = 0;
	gpu.frameskip.frame_ready = 1;
	return 0;
}
long GPUclose(void) { return 0; }
