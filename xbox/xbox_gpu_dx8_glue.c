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
#include "xbox_profile.h"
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
static const char *g_vram_dump_name = "vram_full.bmp";
static void dump_vram_full(void)
{
	const unsigned short *vram = (const unsigned short *)gpu.vram;
	FILE *f; int row, col, pad, imgsz, filesz; unsigned char hdr[54], *line;
	const int W = 1024, H = 512;
	if (!vram) return;
	f = fopen(g_vram_dump_name, "wb"); if (!f) return;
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
	printf("[feed] dumped %s (1024x512)\n", g_vram_dump_name); fflush(stdout);
}
/* tools/pc_harness.py: save PS1 VRAM beside a timed screenshot (PS1_VRAMSHOTS). */
void pc_dump_vram_named(const char *name)
{
	g_vram_dump_name = name;
	dump_vram_full();
	g_vram_dump_name = "vram_full.bmp";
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
static int g_mask_tile_run;        /* opaque triangles following an offscreen tile clear */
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
/* A game can start its scanout a few rows below the top of each
 * drawing buffer: Medal of Honor Underground draws 512 by 256 pages at
 * Y 0 and 256 and shows 240 rows of each from Y 8 and 264. A region
 * that starts just above a learned scanout base and reaches past that
 * scanout's last row is its buffer. bottom < 0: exact match only. */
#define PAGE_LEAD 16
static int g_page_rows = 240;
static int page_base_y(int off, int bottom)
{
	int exact = -1, lead = -1, i;
	for (i = 0; i < g_nbase_y; i++) {
		int b = g_base_y[i];
		if (b <= off) { if (b > exact) exact = b; }
		else if (b <= off + PAGE_LEAD && bottom >= b + g_page_rows - 1 && b > lead) lead = b;
	}
	if (lead >= 0) return lead;
	return exact < 0 ? 0 : exact;
}
static int   g_ox = 0,    g_oy = 0;      /* visible-region origin in VRAM (display) */
static int   g_crop = 0;                 /* overscan crop (screen-relative rows hidden top & bottom) */
/* Some progressive modes already remove overscan in GP1(07). A
 * centered active window that omits at least the usual overscan
 * allowance is intentional. Exclude small timing variations and
 * interlaced fields. Keep ordinary overscan for the other modes. */
#define OVERSCAN_CROP_DIV 18
static int inset_window(int h, int y, int nominal)
{
	return nominal > 0 && nominal <= 256 && h > 0 && y > 0 &&
	       h + 2 * y == nominal && 2 * y >= nominal / OVERSCAN_CROP_DIV;
}

/* The hold is for a height that jitters from frame to frame, or drifts by a
 * few lines while an unchanged picture stays on screen (the BIOS logo, 478
 * to 472: rescaling would draw new text beside the old). A height at least
 * HEIGHT_STEP lines taller that stays is a real mode change: London Racer
 * and Autobahn Raser II go from 240-line menus to a 256-line PAL race, and
 * held at 240 the bottom 16 lines, the HUD, were scaled off the screen.
 * Only growth is taken this way. It can only show more of the picture; a
 * shorter height zooms in, and cut the last menu line in Medal of Honor
 * Underground. This is called twice a frame, so HEIGHT_SETTLE calls is a
 * few frames. */
#define HEIGHT_SETTLE 8
#define HEIGHT_STEP 16
static int mode_height(int h, int exact)
{
	static int stable_h, was_exact, new_h, new_run;
	int dh = h - stable_h;
	if (h == stable_h) new_run = 0;
	else if (h == new_h) new_run++;
	else { new_h = h; new_run = 1; }
	if (!stable_h || dh < -32 || dh > 32 || exact || was_exact ||
	    (new_run >= HEIGHT_SETTLE && dh >= HEIGHT_STEP)) {
		stable_h = h;
		new_run = 0;
	}
	was_exact = exact;
	return stable_h;
}

/* Rows hidden at the top and at the bottom of the picture. This used to be
 * h / OVERSCAN_CROP_DIV, imitating a TV's overscan: 13 of 240 rows each side,
 * with the rest stretched to fill the screen. That zoomed every game in by
 * 12% vertically only, and cut off anything a game draws near the edge (the
 * status bars in Alien Trilogy and Alien Resurrection). The whole display
 * area is shown now. */
static int g_overscan_rows_per = 0;   /* 0 = show everything; n = hide h/n rows each side */
static int overscan_crop(int h, int inset)
{
	return inset || h <= 0 || !g_overscan_rows_per ? 0 : h / g_overscan_rows_per;
}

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
static int   g_flip_mode_w = -1, g_flip_mode_h = -1, g_flip_inset;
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
#if defined(PSX_PROFILE) && !defined(PC_DX8)
/* Clock the tiny command lists with the same counter as the recorder.
 * Calibrate once per presentation against wall time so RND, REM and
 * GEO stay meaningful without assuming a particular Xbox CPU speed. */
static unsigned __int64 gp0_last, gp0_cycles;
static __forceinline unsigned __int64 gp0_stamp(void)
{
	unsigned lo, hi;
	__asm {
		rdtsc
		mov lo, eax
		mov hi, edx
	}
	return ((unsigned __int64)hi << 32) | lo;
}
#endif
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

static int sext11(unsigned int v) { return (int)((v & 0x7ffu) ^ 0x400u) - 1024; }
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
/* A wide, tall non-wrapping scanout cannot fit another full buffer
 * on either axis. During a switch to this mode the previous front,
 * scale, and learned low-resolution bases are stale. */
static int sole_scanout(void)
{
    return gpu.screen.w > 512 && gpu.screen.h > 256 &&
           gpu.screen.src_x >= 0 && gpu.screen.src_y >= 0 &&
           gpu.screen.src_x + gpu.screen.w <= 1024 &&
           gpu.screen.src_y + gpu.screen.h <= 512 &&
           !(gpu.status & PSX_GPU_STATUS_RGB24);
}
/* A drawing offset translates coordinates. It need not lie inside
 * the drawing area. Only choose a page when the complete clip fits
 * one of two non-overlapping scanouts observed in this video mode. */
static int page_y[2] = { -1, -1 };
static int area_page_y(const uint32_t *regs)
{
	int top, bottom, y;
	if (page_y[0] < 0 || page_y[1] < page_y[0] + g_disp_h ||
	    page_y[1] + g_disp_h > 512 || g_disp_h < 1 ||
	    gpu.screen.w != g_disp_w || gpu.screen.h != g_disp_h ||
	    (gpu.status & PSX_GPU_STATUS_RGB24)) return -1;
	top = (regs[3] >> 10) & 511;
	bottom = (regs[4] >> 10) & 511;
	y = page_y[top >= page_y[1] ||
	           (top + PAGE_LEAD >= page_y[1] && bottom >= page_y[1] + g_disp_h - 1)];
	if (top < y) {   /* buffer starts a few rows above its scanout and contains it */
		if (top < y - PAGE_LEAD || bottom < y + g_disp_h - 1 || bottom >= y + g_disp_h + PAGE_LEAD) return -1;
	} else if (bottom >= y + g_disp_h) return -1;
	if (bottom < top ||
	    (int)(regs[3] & 1023) < g_disp_x || (int)(regs[4] & 1023) >= g_disp_x + g_disp_w ||
	    (regs[3] & 1023) > (regs[4] & 1023)) return -1;
	return y;
}

/* A switch from one tall page to two smaller pages may precede
 * the first flip by several draws. Trust only an exact full drawing
 * area opposite a complete, disjoint scanout in the new mode. */
static int transition_page_y(const uint32_t *regs)
{
	int y = (regs[3] >> 10) & 511, other = gpu.screen.src_y;
	int w = gpu.screen.w, h = gpu.screen.h, x = gpu.screen.src_x;
	if ((gpu.status & PSX_GPU_STATUS_RGB24) || g_disp_h <= 256 ||
	    w <= 0 || h <= 0 || h > 256 || x < 0 || x + w > 1024 ||
	    other < 0 || other + h > 512 || y + h > 512 ||
	    (y >= 128) == (other >= 128) || (y < other + h && other < y + h) ||
	    (int)(regs[3] & 1023) != x || (int)(regs[4] & 1023) != x + w - 1 ||
	    (int)((regs[4] >> 10) & 511) != y + h - 1) return -1;
	return y;
}

static int g_geo_x, g_geo_y, g_clip_page;
static void refresh_geo_base(const uint32_t *regs)
{
    g_clip_page = -1;
    if (sole_scanout()) {
        g_geo_x=gpu.screen.src_x;
        g_geo_y=gpu.screen.src_y;
    } else if (g_scale_refreshed && (g_clip_page = transition_page_y(regs)) >= 0) {
        g_geo_x=gpu.screen.src_x;
        g_geo_y=g_clip_page;
    } else if (g_geo_singlebuf) {
        g_geo_x=g_disp_base_x;
        g_geo_y=g_disp_base_y;
    } else {
        g_geo_x=disp_base_of(g_base_x,g_nbase_x,g_off_x);
        g_geo_y=g_clip_page=area_page_y(regs);
        if (g_geo_y < 0) g_geo_y=page_base_y(g_off_y, (int)((gpu.ex_regs[3] >> 10) & 511) == g_off_y ? (int)((gpu.ex_regs[4] >> 10) & 511) : -1);
    }
}
static __inline int geo_base_x(void) { return g_geo_x; }
static __inline int geo_base_y(void) { return g_geo_y; }

/* PGXP returns the original position with fractional bits. The same E5
 * and draw-buffer translation applies on a hit and on an integer miss. */
static __inline float precise_x(float x)
{
    return (x + (float)(g_off_x - geo_base_x())) * g_sx + (float)g_px_off;
}
static __inline float precise_y(float y)
{
    return (y + (float)(g_off_y - geo_base_y() - g_crop)) * g_sy + (float)g_py_off;
}
static float vx(uint32_t w) {
	int rx = sext11(w) + g_off_x - geo_base_x();
#ifdef PC_DX8
	if (g_feedlog) {
		if (rx < g_geo_minx) g_geo_minx = rx;   /* DIAG: corrected-X span */
		if (rx > g_geo_maxx) g_geo_maxx = rx;
	}
#endif
	return (float)rx * g_sx + (float)g_px_off;
}

/* The real PS1 GPU silently DROPS any primitive whose bbox exceeds 1023 wide or
 * 511 tall. Games rely on it -- they fire garbage offscreen verts and trust the
 * GPU to discard them. We must do the same or those rejects rasterize as giant
 * fullscreen shards (Ape Escape's "explosions"). Size is offset-invariant, so
 * the raw 11-bit coords suffice. */
static int prim_too_big_3(uint32_t v0, uint32_t v1, uint32_t v2)
{
	/* Equal sign bits on X and equal top two bits on Y put all
	 * three coordinates inside one 1024 by 512 cell. Across a
	 * boundary, measure the actual extent below as before. */
	if (!(((v0 ^ v1) | (v0 ^ v2)) & 0x06000400u)) return 0;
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
#ifdef PC_DX8
	if (g_feedlog) {
		if (r < g_geo_miny) g_geo_miny = r;
		if (r > g_geo_maxy) g_geo_maxy = r;
	}
#endif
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

/* Only Memory mode can supply a perspective W. Off, Geometry and
 * copied GP0 packets can all use the same affine vertex path. */
static __forceinline void affine_position(uint32_t vw, float *x, float *y,
                                          const pgxp_screen *hit)
{
	if (hit) {
		*x = precise_x(hit->x);
		*y = precise_y(hit->y);
	} else {
		*x = vx(vw);
		*y = vy(vw);
	}
}

/* Keep address validation out of each inlined affine vertex. */
#ifdef _MSC_VER
__declspec(noinline)
#endif
static int memory_position(dx8_tvert *o, uint32_t vw, unsigned int addr,
                           const pgxp_screen *hit)
{
	float ax, ay, aw;
	int ah = pgxp_get_vertex_at(addr, vw, &ax, &ay, &aw);
	/* Shared SXY positions keep adjacent edges together. Only the
	 * address-matched shadow supplies unambiguous depth. */
	if (hit)     { o->x = precise_x(hit->x); o->y = precise_y(hit->y); }
	else if (ah) { o->x = precise_x(ax); o->y = precise_y(ay); }
	else         { o->x = vx(vw); o->y = vy(vw); }
	o->w = (ah && aw < 0.999f) ? aw : 1.0f;
	return ah && aw < 0.999f;
}

static __forceinline int tvert(dx8_tvert *o, uint32_t vw, unsigned long c, float u, float v, unsigned int addr,
                               const pgxp_screen *hit)
{
	o->color = c; o->u = u; o->v = v;
	o->nx = (float)(sext11(vw) + g_off_x);
	o->ny = (float)(sext11(vw >> 16) + g_off_y);
	if (addr != PGXP_NOADDR) return memory_position(o, vw, addr, hit);
	affine_position(vw, &o->x, &o->y, hit);
	o->w = 1.0f;
	return 0;
}

static __forceinline void fvert(dx8_vert *o, uint32_t vw, unsigned long c,
                                const pgxp_screen *hit)
{
	affine_position(vw, &o->x, &o->y, hit);
	o->color = c;
	o->nx = (float)(sext11(vw) + g_off_x);
	o->ny = (float)(sext11(vw >> 16) + g_off_y);
}

/* ----------------------------- textures -------------------------------- */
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
/* Preserve the low E6 bits independently of the batch being flushed.
 * Arm palette classification only once a game has actually used masking. */
unsigned int xbox_gpu_mask_mode;
static int g_cur_blend;             /* semi-transparency of the primitive being drawn
                                     * (0 opaque; 1-4 = PS1 ST mode+1). Set per-cmd. */

/* ABE bit (cmd bit 25) + texpage ST mode (bits 5-6) -> blend code for the backend */
static int blend_of(uint32_t cmd, uint32_t tpage)
{
	if (!(cmd & 0x02000000)) return 0;        /* opaque */
	return (int)((tpage >> 5) & 3) + 1;       /* 1=avg 2=add 3=sub 4=quarter */
}

/* A textured polygon writes TPAGE bits 0..8 even when clipped. Keep
 * E1 as the single source of truth. gpulib skips an incoming E1 if it
 * matches ex_regs[1], so a private page can lose a blend-mode restore
 * at a DMA boundary. Preserve dither, draw-to-display and sprite flags. */
static __inline void polygon_page(uint32_t *ex_regs, uint32_t page)
{
	ex_regs[1] = (ex_regs[1] & ~0x1ffu) | (page & 0x1ffu);
}

/* ABE on a paletted sprite only blends entries with STP set. Index
 * zero need not be transparent. Test the complete CLUT word for zero,
 * so 0x8000 remains a visible black texel. These tags are internal to
 * the palette and expanded texture caches, above the GP0 CLUT field. */
#define CLUT_SOLID 0x10000u
#define CLUT_BLEND 0x20000u
#define CLUT_PARTS (CLUT_SOLID | CLUT_BLEND)

static unsigned short palette_word(const unsigned short *vram, uint32_t clut, int i)
{
	int x = (clut & 63) * 16, y = (clut >> 6) & 511;
	unsigned short word = vram[y * 1024 + ((x + i) & 1023)];
	if (clut & ((word & 0x8000) ? CLUT_SOLID : CLUT_BLEND)) return 0;
	return word;
}

static uint32_t sprite_parts(uint32_t page, uint32_t clut)
{
	int i, n = (page & 0x80) ? 256 : 16;
	uint32_t parts = 0;
	if (!gpu.vram || (page & 0x100)) return 0;  /* direct / feedback */
	for (i = 0; i < n; i++) {
		unsigned short word = palette_word(gpu.vram, clut, i);
		if (word) parts |= (word & 0x8000) ? CLUT_BLEND : CLUT_SOLID;
		if (parts == CLUT_PARTS) break;
	}
	return parts;
}

/* Unfiltered palette classification for the mask path. Never reuse
 * across a VRAM write, even if it only touches a wrapped CLUT tail. */
static uint32_t mask_parts[128];
static __inline uint32_t mask_palette_parts(uint32_t page, uint32_t clut)
{
	uint32_t key = 0x80000000u | (clut & 0xffffu) | ((page & 128u) << 12);
	unsigned h = (key * 2654435761u) >> 25;
	uint32_t entry = mask_parts[h];
	if ((entry & ~CLUT_PARTS) != key) {
		entry = key | sprite_parts(page, clut);
		mask_parts[h] = entry;
	}
	return entry & CLUT_PARTS;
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
                            * not a palette-HW wall; cheap P32 loads make it free. */
#define TEX_PALETTED 0x40000000
#define TEX_FROMRT   0x20000000   /* PC hybrid VRAM-RT: framebuffer-feedback read -> sample the RT.
                                   * low 5 bits carry the texpage base (tpage & 0x1f) for UV remap. */
static struct { uint64_t key; int valid; unsigned lru; } g_tc[TCACHE_MAX];   /* key: low32 = (tpage<<16)|clut, high32 = texwin */
static struct { uint32_t key; int valid; unsigned lru; } g_idxc[ICACHE_MAX];
static struct { uint32_t key; int valid; unsigned lru; int fill; } g_palc[PCACHE_MAX];  /* fill = entries filled (16 or 256) */
#ifdef PSX_PROFILE
#include "xbox_cache_probe.h"
#endif
static unsigned g_lru_clock;
static unsigned g_frame_lru0;   /* g_lru_clock at the start of the current frame */
static int g_pal_binds;         /* distinct palettes bound THIS frame (reset per frame) */

/* A page or palette hit must still validate its full key and current slot.
 * These hints may collide or outlive invalidation. A miss always follows the
 * original first-free/LRU order, including in-flight and bind limits. */
static unsigned short idx_hint[256], pal_hint[2048];

/* No valid slot can exist above the highest one ever filled. Include
 * the next free slot on misses, and keep the real hardware capacity
 * for the profiler. The cold part of the pool need not be visited. */
static int tc_used, idx_used, pal_used;

/* 16bpp expansion: decode the 256x256 texpage (4/8/15-bit + CLUT) into a pool slot. */
static int get_texture_16(uint32_t tpage, uint32_t clut, uint64_t key, int mode)
{
	static unsigned short rgba[256 * 256];   /* A1R5G5B5 texels */
	unsigned short pal[256];
	const unsigned short *vram = gpu.vram;
	int i, texX, texY, tu, tv, slot = -1, freeslot = -1;
	unsigned best = 0xffffffffu;
	int ncache = xbox_dx8_tex_slots();
	if (ncache > TCACHE_MAX) ncache = TCACHE_MAX;
	if (ncache <= 0) return -1;
	for (i = 0; i < ncache && i <= tc_used; i++) {
		if (g_tc[i].valid && g_tc[i].key == key) { g_tc_hit++; XP_INC(tex_hits); g_tc[i].lru = ++g_lru_clock; return i; }
		if (!g_tc[i].valid) { if (freeslot < 0) freeslot = i; }
		else if (g_tc[i].lru < best) { best = g_tc[i].lru; slot = i; }
	}
#ifndef PC_DX8
	/* Stock HD growth occurs after a complete key search. If allocation
	 * fails, retain the normal LRU and the in-flight eviction guard. */
	if (freeslot < 0 && ncache < 16 && xbox_dx8_grow_direct())
		freeslot = ncache;
#endif
	/* in-frame eviction guard (see get_pal_slot): never overwrite a slot already used
	 * this frame -- it may be referenced by an in-flight draw -> NV2A deadlock. Pool
	 * full of this-frame entries -> skip the prim this frame (transient, self-corrects). */
	if (freeslot >= 0) slot = freeslot;
	else if (slot < 0 || g_tc[slot].lru > g_frame_lru0) return -1;
	if (freeslot < 0) XP_INC(tex16_evict);
	XP_INC(tex16_miss);
	XP_BEGIN(texture);
	g_tc_miss++;
	if (slot >= tc_used) tc_used = slot + 1;
	g_tc[slot].key = key; g_tc[slot].valid = 1; g_tc[slot].lru = ++g_lru_clock;
	texX = (tpage & 0xf) * 64; texY = ((tpage >> 4) & 1) * 256;
	if (mode == 0) for (i = 0; i < 16;  i++) pal[i] = conv15(palette_word(vram, clut, i));
	else if (mode == 1) for (i = 0; i < 256; i++) pal[i] = conv15(palette_word(vram, clut, i));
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
	XP_END(texture);
	return slot;
}

/* The write starts at a page-relative offset on a circular VRAM axis.
 * E2 fixes the masked bits, so the smallest reachable offset is "bits".
 * A wrapped tail reaches the page iff it includes that first offset. */
static int index_axis_written(unsigned start, unsigned length, unsigned period,
                              unsigned span, unsigned mask, unsigned bits)
{
	unsigned end = start + length, i;
	if (end > period + bits) return 1;
	if (start >= span || end <= bits) return 0;
	if (!mask || start <= bits) return 1;
	if (end > span) end = span;
	for (i = start; i < end; ++i)
		if ((i & mask) == bits) return 1;
	return 0;
}

/* Compare the VRAM words read by get_idx_slot, using the cached window
 * rather than the current draw state. 256 texels occupy 64 (4-bit) or
 * 128 (8-bit) words. Both the write and an 8-bit page can wrap. */
static int index_page_written(uint32_t key, int x, int y, int w, int h)
{
	unsigned win = key >> 9, shift = (key & 0x80u) ? 1 : 2;
	unsigned dx = ((unsigned)x - (key & 15u) * 64u) & 1023u;
	unsigned dy = ((unsigned)y - (key & 16u) * 16u) & 511u;
	if (w <= 0 || h <= 0) return 0;
	return index_axis_written(dx, w, 1024, 256u >> shift,
	                          TEXWIN_MX(win) >> shift, TEXWIN_OX(win) >> shift) &&
	       index_axis_written(dy, h, 512, 256, TEXWIN_MY(win), TEXWIN_OY(win));
}

/* get (or decode) the P8 INDEX texture for a texpage. Index data depends ONLY on the
 * texpage (base + bit depth), so it's shared across all CLUTs. */
static int get_idx_slot(uint32_t tpage, int mode)
{
	static unsigned char idx[256 * 256];
	const unsigned short *vram = gpu.vram;
	/* TPAGE bits 5 and 6 select blending, which is handled by blend_of()
	 * from the original command. Share the decoded indices across blends,
	 * keeping the page coordinates, depth and complete E2 window distinct. */
	uint32_t key = (tpage & 0x19fu) | (g_texwin << 9);
	int i, texX, texY, tu, tv, slot = -1, freeslot = -1;
	unsigned best = 0xffffffffu;
	unsigned hint = (key ^ (key >> 9) ^ (key >> 17)) & 255;
	int n = xbox_dx8_idx_slots();
	if (n > ICACHE_MAX) n = ICACHE_MAX;
	if (n <= 0) return -1;
	i = idx_hint[hint];
	if (i < n && g_idxc[i].valid && g_idxc[i].key == key) {
		g_tc_hit++; XP_INC(tex_hits); g_idxc[i].lru = ++g_lru_clock;
		return i;
	}
	for (i = 0; i < n && i <= idx_used; i++) {
		if (g_idxc[i].valid && g_idxc[i].key == key) {
			idx_hint[hint] = (unsigned short)i;
			g_tc_hit++; XP_INC(tex_hits); g_idxc[i].lru = ++g_lru_clock;
			return i;
		}
		if (!g_idxc[i].valid) { if (freeslot < 0) freeslot = i; }
		else if (g_idxc[i].lru < best) { best = g_idxc[i].lru; slot = i; }
	}
	if (freeslot >= 0) slot = freeslot;           /* in-frame eviction guard (see get_pal_slot) */
	else if (slot < 0 || g_idxc[slot].lru > g_frame_lru0) {
		XP_INC(idx_blocked);
		return -1;
	}
#ifdef PSX_PROFILE
	if (xp_recording) {
		XP_BEGIN(cache_probe);
		probe_refill(key, slot, n);
		XP_END(cache_probe);
	}
#endif
	XP_INC(index_miss);
	XP_BEGIN(texture);
	g_tc_miss++;
	idx_hint[hint] = (unsigned short)slot;
	if (slot >= idx_used) idx_used = slot + 1;
	g_idxc[slot].key = key; g_idxc[slot].valid = 1; g_idxc[slot].lru = ++g_lru_clock;
	texX = (tpage & 0xf) * 64; texY = ((tpage >> 4) & 1) * 256;
	XP_BEGIN(idx_decode);
	if (!(g_texwin & 1023u)) {
		/* No E2 masks. A 4-bit page fits in one row, even at x=960.
		 * Spread one little-endian PS1 word into four byte indices. */
		for (tv = 0; tv < 256; ++tv) {
			const unsigned short *row = vram + (texY + tv) * 1024;
			unsigned char *o = idx + tv * 256;
			if (!mode) {
				for (tu = 0; tu < 64; ++tu) {
					uint32_t v = row[texX + tu];
					v = (v | (v << 8)) & 0x00ff00ffu;
					v = (v | (v << 4)) & 0x0f0f0f0fu;
					memcpy(o + 4 * tu, &v, 4);
				}
			} else if (texX <= 896) {
				memcpy(o, row + texX, 256);
			} else {
				/* The last 8-bit page wraps to the start of the same row. */
				memcpy(o, row + texX, 128);
				memcpy(o + 128, row, 128);
			}
		}
	} else {	/* texture-window remap baked into the index slot */
		int mwx = TEXWIN_MX(g_texwin), mwy = TEXWIN_MY(g_texwin), owx = TEXWIN_OX(g_texwin), owy = TEXWIN_OY(g_texwin);
		for (tv = 0; tv < 256; tv++) {
			int sv = (tv & ~mwy) | owy;
			int row = ((texY + sv) & 511) * 1024;
			unsigned char *o = idx + tv * 256;
			if (mode == 0) for (tu = 0; tu < 256; tu++) { int su = (tu & ~mwx) | owx; o[tu] = (unsigned char)((vram[row + ((texX + (su >> 2)) & 1023)] >> ((su & 3) * 4)) & 0xf); }
			else           for (tu = 0; tu < 256; tu++) { int su = (tu & ~mwx) | owx; o[tu] = (unsigned char)((vram[row + ((texX + (su >> 1)) & 1023)] >> ((su & 1) * 8)) & 0xff); }
		}
	}
	XP_END(idx_decode);
	xbox_dx8_idx_update(slot, idx);
	XP_END(texture);
	return slot;
}

/* convert ncol CLUT entries (BGR555) to ARGB8888; entry 0x0000 = transparent. */
static void fill_pal(unsigned int *dst, uint32_t clut, int ncol)
{
	const unsigned short *vram = gpu.vram;
	int i;
	for (i = 0; i < ncol; i++) {
		unsigned short t = palette_word(vram, clut, i);
		unsigned R = t & 0x1f, G = (t >> 5) & 0x1f, B = (t >> 10) & 0x1f;
		dst[i] = t ? (0xff000000u | ((R << 3) << 16) | ((G << 3) << 8) | (B << 3)) : 0u;
	}
}

static unsigned int palargb[256];

static __inline int touch_palette(int i, uint32_t clut, int ncol)
{
	/* First use this frame consumes one bind, even on a hint hit. */
	if (g_palc[i].lru <= g_frame_lru0) {
		if (g_pal_binds >= PAL_MAX_BINDS) return -1;      /* -> 16bpp this frame */
		g_pal_binds++;
	}
	g_palc[i].lru = ++g_lru_clock;
	if (ncol > g_palc[i].fill) {                          /* cached as 16 but an 8-bit tex needs 256 -> upgrade */
		XP_INC(pal_upgrade);
		fill_pal(palargb, clut, ncol);
		xbox_dx8_pal_update(i, palargb, ncol);
		g_palc[i].fill = ncol;
	}
	return i;
}

static int get_pal_slot(uint32_t clut, int mode)
{
	uint32_t key = clut & (0xffffu | CLUT_PARTS);
	int i, slot = -1, freeslot = -1, ncol = (mode == 0) ? 16 : 256;  /* 4-bit needs 16; 8-bit needs 256 */
	unsigned best = 0xffffffffu;
	unsigned hint = (key * 2654435761u) >> 21;
	int n = xbox_dx8_pal_slots();
	if (n > PCACHE_MAX) n = PCACHE_MAX;
	if (n <= 0) return -1;
	i = pal_hint[hint];
	if (i < n && g_palc[i].valid && g_palc[i].key == key)
		return touch_palette(i, clut, ncol);
	for (i = 0; i < n && i <= pal_used; i++) {
		if (g_palc[i].valid && g_palc[i].key == key) {
			pal_hint[hint] = (unsigned short)i;
			return touch_palette(i, clut, ncol);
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
	if (freeslot < 0) XP_INC(pal_evict);
	XP_INC(pal_miss);
	XP_BEGIN(texture);
	XP_BEGIN(pal_fill);
	g_pal_miss++;   /* separate from index misses so the overlay distinguishes them */
	pal_hint[hint] = (unsigned short)slot;
	if (slot >= pal_used) pal_used = slot + 1;
	g_palc[slot].key = key; g_palc[slot].valid = 1; g_palc[slot].lru = ++g_lru_clock; g_palc[slot].fill = ncol;
	fill_pal(palargb, clut, ncol);
	xbox_dx8_pal_update(slot, palargb, ncol);
	XP_END(pal_fill);
	XP_END(texture);
	return slot;
}

static int g_pal_enable = 1;   /* paletted rendering on */

/* dispatch: 4/8-bit -> decoupled index+palette pools; else 16bpp expansion. */
static int get_texture(uint32_t tpage, uint32_t clut)
{
	int mode = (tpage >> 7) & 3;
	g_tex_draws++;
	if (!gpu.vram) return -1;
	/* An all-solid palette clears bit 15 on every visible texel, while
	 * one with all STP entries leaves it set. Zero texels do not write. */
	if (xbox_gpu_mask_mode && !(xbox_gpu_mask_mode & 1) && mode < 2 &&
	    ((clut & CLUT_SOLID) || (!(clut & CLUT_BLEND) && mask_palette_parts(tpage, clut) == CLUT_SOLID)))
		xbox_gpu_mask_mode |= DX8_MASK_SOLID;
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
		XP_INC(pal_fallback);
	}
	{ uint64_t key = ((uint64_t)g_texwin << 32) | ((tpage & 0x1ff) << 16) | (clut & 0xffff)
	                 | ((clut & CLUT_PARTS) << 9);  /* bits 25 and 26 are free above tpage */
	  return get_texture_16(tpage, clut, key, mode); }
}

#define UVU(w) ((int)((w) & 0xff))
#define UVV(w) ((int)(((w) >> 8) & 0xff))

/* A flat 1:1 rectangle may end exactly at the first row of its own
 * palette. At native resolution the bottom edge is excluded. With
 * scaling, the last sample can cross into the CLUT because both UVs
 * are biased half a texel. Keep that edge on the last image texel. */
static int palette_edge(const uint32_t *p)
{
	int page = p[4] >> 16, clut = p[2] >> 16;
	int v = UVV(p[6]), u = UVU(p[2]);
	int left, right, pal, shift;
	if ((page & 0x100) || g_texwin || v <= UVV(p[2]) ||
	    v + ((page & 16) << 4) != ((clut >> 6) & 511)) return 0;
	if (UVV(p[8]) != v || UVV(p[4]) != UVV(p[2]) ||
	    UVU(p[6]) != u || UVU(p[4]) != UVU(p[8]) || UVU(p[4]) <= u ||
	    sext11(p[3]) - sext11(p[1]) != UVU(p[4]) - u ||
	    sext11(p[5] >> 16) - sext11(p[1] >> 16) != v - UVV(p[2]) ||
	    ((p[1] ^ p[3]) & 0x07ff0000) || ((p[5] ^ p[7]) & 0x07ff0000) ||
	    ((p[1] ^ p[5]) & 0x7ff) || ((p[3] ^ p[7]) & 0x7ff)) return 0;
	shift = (page & 128) ? 1 : 2;
	left = (page & 15) * 64 + (u >> shift);
	right = (page & 15) * 64 + ((UVU(p[4]) - 1) >> shift);
	pal = (clut & 63) * 16;
	return left < pal + ((page & 128) ? 256 : 16) && right >= pal;
}

/* DIAGNOSTIC: draw textured prims as FLAT MAGENTA (decode/upload still runs via
 * get_texture in the caller). If we sail past the SCE text, the hang is the
 * textured DRAW; if it still freezes, it's the decode/LockRect. */
#define DX8_TEX_DIAG 0   /* normal textured rendering (E5-applied test) */

/* GP0 opcode bit 0 on textured primitives requests the raw texture. The
 * packet RGB bytes may be garbage. Use neutral diffuse for MODULATE2X so
 * raw and modulated draws can still share batches. */
#define RAW_TEX_RGB 0x00808080u

/* Polygon UVs are byte indices. palette_edge can subtract one
 * only from a strictly positive V. Cache the half-texel centers to
 * avoid six integer-to-float conversions per textured triangle. */
#define UV4(i) (i)+0.5f, (i)+1.5f, (i)+2.5f, (i)+3.5f
#define UV16(i) UV4(i), UV4((i)+4), UV4((i)+8), UV4((i)+12)
#define UV64(i) UV16(i), UV16((i)+16), UV16((i)+32), UV16((i)+48)
static const float texel_center[256] = { UV64(0), UV64(64), UV64(128), UV64(192) };
#undef UV64
#undef UV16
#undef UV4

/* c0/c1/c2 = PS1 per-vertex modulation colors (flat prims pass the same color 3x).
 * The texture stage does MODULATE2X (texel * diffuse * 2), so a PS1 color of 0x80
 * per channel is neutral (1.0x) and 0xff doubles -- matching texel*color/128. */
static void tri_tex(int tex, int cmd, uint32_t c0, uint32_t v0, int u0, int t0,
                    uint32_t c1, uint32_t v1, int u1, int t1,
                    uint32_t c2, uint32_t v2, int u2, int t2,
                    unsigned int a0, unsigned int a1, unsigned int a2)
{
	if (prim_too_big_3(v0, v1, v2)) return;   /* GPU drops oversized prims */
	g_prim_count++; XP_INC(prims);
#if DX8_TEX_DIAG
	dx8_vert t[3];
	(void)tex; (void)u0; (void)t0; (void)u1; (void)t1; (void)u2; (void)t2;
	(void)c0; (void)c1; (void)c2;
	t[0].x = vx(v0); t[0].y = vy(v0); t[0].color = 0xffff00ff;
	t[1].x = vx(v1); t[1].y = vy(v1); t[1].color = 0xffff00ff;
	t[2].x = vx(v2); t[2].y = vy(v2); t[2].color = 0xffff00ff;
	xbox_dx8_draw_tris(t, 1, g_cur_blend);
#else
	const pgxp_screen *hit[3];
	dx8_tvert t[3];
	int paletted, slot, palslot; float sc;
	if (tex < 0) { XP_INC(tex_skips); return; }
	/* Both halves of a Gouraud quad use the original command, even when
	 * the first color of the second triangle comes from another word. */
	pgxp_lookup_triangle(v0, v1, v2, hit);
	if (cmd & 1) c0 = c1 = c2 = RAW_TEX_RGB;
	if (tex & TEX_FROMRT) {   /* framebuffer feedback: sample the VRAM-RT (normalized UV; backend scales) */
		extern void xbox_dx8_draw_tris_fb(const dx8_tvert *, int, int);
		int bx = (int)(tex & 0xf) * 64, by = (int)((tex >> 4) & 1) * 256;
		tvert(&t[0], v0, col(c0), (bx + u0 + 0.5f) * (1.0f/1024.0f), (by + t0 + 0.5f) * (1.0f/512.0f), a0, hit[0]);
		tvert(&t[1], v1, col(c1), (bx + u1 + 0.5f) * (1.0f/1024.0f), (by + t1 + 0.5f) * (1.0f/512.0f), a1, hit[1]);
		tvert(&t[2], v2, col(c2), (bx + u2 + 0.5f) * (1.0f/1024.0f), (by + t2 + 0.5f) * (1.0f/512.0f), a2, hit[2]);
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
	/* The PS1 UV is the texel INDEX of the first pixel. Output pixel i of a 1:1
	 * mapped edge samples u + bias + i / scale, so the bias must be half an OUTPUT
	 * pixel: 0.5 texel at native size, 0.25 at 2x. It keeps point filtering from
	 * rounding to the neighbour at the first edge (atlas bleed -- Crash font). A
	 * full half texel at 2x put the last pixel exactly on the next texel, which
	 * showed a line of the neighbouring glyph (Alien Trilogy menu text). */
	{
		static float for_sx, for_sy, cut_u, cut_v;   /* 0.5 - bias, in texels */
		float du, dv;
		int p0, p1, p2;
		if (g_sx != for_sx) { for_sx = g_sx; cut_u = g_sx > 1.0f ? 0.5f - 0.5f / g_sx : 0.0f; }
		if (g_sy != for_sy) { for_sy = g_sy; cut_v = g_sy > 1.0f ? 0.5f - 0.5f / g_sy : 0.0f; }
		du = cut_u * sc; dv = cut_v * sc;
		p0 = tvert(&t[0], v0, col(c0), texel_center[u0] * sc - du, texel_center[t0] * sc - dv, a0, hit[0]);
		p1 = tvert(&t[1], v1, col(c1), texel_center[u1] * sc - du, texel_center[t1] * sc - dv, a1, hit[1]);
		p2 = tvert(&t[2], v2, col(c2), texel_center[u2] * sc - du, texel_center[t2] * sc - dv, a2, hit[2]);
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
	unsigned long d = col((mc & 0x01000000u) ? RAW_TEX_RGB : mc);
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
	if (tex < 0) { XP_INC(tex_skips); return; }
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

/* Split mixed palettes in packet order. A later sprite may overlap
 * both parts of this one. Reuse the same index page on the Xbox and
 * let the existing alpha test discard texels outside each pass. */
static void sprite_packet(uint32_t page, uint32_t clut, uint32_t mc, int x, int y, int w, int h, int u, int v)
{
	int blend = g_cur_blend;
	/* Sprites and the mask path ask the same question about the same
	 * unmodified palette. Reuse its classification until the next VRAM
	 * write. Direct-color pages have no CLUT and cannot share this key. */
	uint32_t parts = blend && gpu.vram && !(page & 256u) ?
	                 mask_palette_parts(page, clut) : 0;
	g_prim_count++; XP_INC(prims);
	if (parts == CLUT_PARTS) {
		int solid = get_texture(page, clut | CLUT_SOLID);
		int translucent = get_texture(page, clut | CLUT_BLEND);
		g_cur_blend = 0;
		sprite_tex(solid, mc, x, y, w, h, u, v);
		g_cur_blend = blend;
		sprite_tex(translucent, mc, x, y, w, h, u, v);
	} else {
		if (parts == CLUT_SOLID) g_cur_blend = 0;
		sprite_tex(get_texture(page, clut), mc, x, y, w, h, u, v);
		g_cur_blend = blend;
	}
}

/* The same rule for textured polygons: with semi-transparency on, only
 * texels whose colour has bit 15 set are blended and the rest are drawn
 * solid. Alien Trilogy draws its gun and hand as a semi-transparent quad
 * with an all-solid palette, which must come out opaque. A palette with
 * both kinds is drawn in two passes, solid part first. */
struct poly_pass { int n, tex[2], blend[2]; };
static void poly_passes(struct poly_pass *pp, uint32_t c, uint32_t page, uint32_t clut)
{
	int blend = blend_of(c, page);
	uint32_t parts = blend && gpu.vram && !(page & 256u) ?
	                 mask_palette_parts(page, clut) : 0;
	pp->n = 1;
	if (parts == CLUT_PARTS) {
		pp->n = 2;
		pp->tex[0] = get_texture(page, clut | CLUT_SOLID); pp->blend[0] = 0;
		pp->tex[1] = get_texture(page, clut | CLUT_BLEND); pp->blend[1] = blend;
		/* texture pool full this frame: draw it the old way, all blended */
		if (pp->tex[0] < 0 || pp->tex[1] < 0) {
			pp->n = 1;
			pp->tex[0] = get_texture(page, clut); pp->blend[0] = blend;
		}
	} else {
		pp->tex[0] = get_texture(page, clut);
		pp->blend[0] = parts == CLUT_SOLID ? 0 : blend;
	}
}

/* ------------------------------- renderer API --------------------------- */

/* Preserve one reversible display -> scratch -> display transfer. Reusing
 * the normal upload staging area costs no second framebuffer. The upper
 * part holds the exact PS1 words, so changes to scratch by any path force
 * a native restore. All guest reads still use the ordinary PS1 image. */
#define UPLOAD_WORDS (1024 * 512)
static unsigned short upload_pixels[UPLOAD_WORDS];
static struct {
	int valid, sx, sy, dx, dy, w, h;
	int left, top, width, height;
	int rgb_offset;
} saved_rect;

/* Include the final partially covered output pixel. Truncating the
 * exclusive end leaves a strip of highlight after a fractional scale. */
static int display_end(int end, int pixels, int units)
{
	return (end * pixels + units - 1) / units;
}

static void invalidate_saved_rect(int x, int y, int w, int h)
{
	if (!saved_rect.valid) return;
	if (x < 0 || y < 0 || x + w > 1024 || y + h > 512 ||
	    (x < saved_rect.dx + saved_rect.w && x + w > saved_rect.dx &&
	     y < saved_rect.dy + saved_rect.h && y + h > saved_rect.dy))
		saved_rect.valid = 0;
}

static void save_display_rect(const unsigned int *bb, int bw, int bh, int pitch,
                              const unsigned short *vram, int sx, int sy, int dx, int dy,
                              int w, int h, int left, int top, int width, int height)
{
	int x, y;
	saved_rect.valid = 0;
	if (left < 0 || top < 0 || width < 1 || height < 1 ||
	    width > 1024 || height > 512 || left + width > bw || top + height > bh ||
	    dx < 0 || dy < 0 || w < 1 || h < 1 || dx + w > 1024 || dy + h > 512 ||
	    width * height + w * h > UPLOAD_WORDS)
		return;
	for (y = 0; y < height; y++) {
		const unsigned int *row = (const unsigned int *)((const char *)bb + (top + y) * pitch) + left;
		unsigned short *dst = upload_pixels + y * width;
		for (x = 0; x < width; x++) {
			unsigned int p = row[x];   /* X8R8G8B8 -> A1R5G5B5 */
			dst[x] = (unsigned short)(0x8000 | ((p >> 9) & 0x7c00) |
			                          ((p >> 6) & 0x03e0) | ((p >> 3) & 0x1f));
		}
	}
	for (y = 0; y < h; y++)
		memcpy(upload_pixels + width * height + y * w, vram + (dy + y) * 1024 + dx, w * 2);
	/* A one-row save can expose 5-bit rounding as a moving seam over
	 * a smooth gradient. Preserve a full-color copy when there is room
	 * after both the standard 1555 fallback and the native comparison. */
	saved_rect.rgb_offset = 0;
	if (height <= DX8_STRIP_ROWS && 3 * width * height + w * h <= UPLOAD_WORDS) {
		int offset = width * height + w * h;
		for (y = 0; y < height; y++)
			memcpy(upload_pixels + offset + 2 * y * width,
			       (const char *)bb + (top + y) * pitch + 4 * left, 4 * width);
		saved_rect.rgb_offset = offset;
	}
	saved_rect.sx = sx; saved_rect.sy = sy;
	saved_rect.dx = dx; saved_rect.dy = dy;
	saved_rect.w = w; saved_rect.h = h;
	saved_rect.left = left; saved_rect.top = top;
	saved_rect.width = width; saved_rect.height = height;
	saved_rect.valid = 1;
}

/* Called after gpulib copied the native words. Only an exact reverse
 * transfer at the original output coordinates can use the saved image. */
static int matches_saved_rect(const unsigned short *vram, int sx, int sy, int dx, int dy,
                              int w, int h, int left, int top, int width, int height)
{
	int y;
	if (!saved_rect.valid || sx != saved_rect.dx || sy != saved_rect.dy ||
	    dx != saved_rect.sx || dy != saved_rect.sy || w != saved_rect.w || h != saved_rect.h ||
	    left != saved_rect.left || top != saved_rect.top ||
	    width != saved_rect.width || height != saved_rect.height)
		return 0;
	for (y = 0; y < h; y++)
		if (memcmp(upload_pixels + width * height + y * w, vram + (dy + y) * 1024 + dx, w * 2))
			return 0;
	return 1;
}

/* A full erase following an image upload must also evict that
 * image from the CPU copy used by direct textures and scratch reads. */
static int uploaded_display;
/* Which 64-pixel columns of each VRAM row hold data written by an
 * upload or copy that no GP0(02) clear has reached in the CPU copy.
 * The movie path reads that copy, so a clear over such data must
 * land there too, on every page and not only the one on screen
 * (Dino Crisis clears both pages before a letterboxed movie). */
static unsigned short written_cols[512];
static unsigned column_mask(int x, int w)
{
	int a = x >> 6, b = (x + w - 1) >> 6;
	if (w <= 0) return 0;
	if (a < 0) a = 0;
	if (b > 15) b = 15;
	return a > b ? 0 : ((2u << b) - 1) & ~((1u << a) - 1);
}
static void note_written(int x, int y, int w, int h)
{
	unsigned m = column_mask(x, w);
	int row;
	if (!m || h <= 0 || h > 512) return;
	for (row = 0; row < h; row++) written_cols[(y + row) & 511] |= (unsigned short)m;
}
/* x and w are the rounded fill extent. Returns 1 if the fill overlaps
 * written data, and forgets the columns it covers in full. */
static int clears_written(int x, int y, int w, int h)
{
	unsigned touch = column_mask(x, w), full = 0;
	int a = (x + 63) >> 6, b = ((x + w) >> 6) - 1, row, hit = 0;
	if (b > 15) b = 15;
	if (a <= b) full = ((2u << b) - 1) & ~((1u << a) - 1);
	for (row = 0; row < h; row++) {
		unsigned short *c = &written_cols[(y + row) & 511];
		if (*c & touch) { hit = 1; *c &= (unsigned short)~full; }
	}
	return hit;
}
static void update_vram(int x, int y, int w, int h, int source_x, int source_y);

/* Track a consecutive run of full-width CPU uploads. A page built in
 * strips may never have been scanned out or mirrored into a display
 * target. Do not read stale geometry over those pixels on GP0(80).
 * The VRAM words themselves stay in gpulib. */
static struct { int y, rows; } page_upload;

static void note_page_upload(int x, int y, int w, int h)
{
	if (x != g_disp_x || w != g_disp_w || w <= 0 || h <= 0 ||
	    y < 0 || y + h > 512 || x < 0 || x + w > 1024 ||
	    gpu.screen.w != w || gpu.screen.h != g_disp_h ||
	    g_disp_h <= 0 || g_disp_h > 256 || h > g_disp_h ||
	    (gpu.status & (PSX_GPU_STATUS_RGB24 | PSX_GPU_STATUS_BLANKING)) ||
	    (gpu.ex_regs[6] & 3)) {
		page_upload.rows = 0;
		return;
	}
	if (!page_upload.rows || y != page_upload.y + page_upload.rows ||
	    page_upload.rows + h > g_disp_h) {
		page_upload.y = y;
		page_upload.rows = 0;
	}
	page_upload.rows += h;
}

/* The same for a page built from small blocks in any order: Alien Trilogy
 * decodes its briefing background into the displayed page as 300 blocks of
 * 16 by 16, column by column, then copies the page to the other buffer.
 * One flag per 8 by 8 cell of VRAM that a CPU upload has covered completely
 * since the last primitive. */
static struct { int cells; unsigned char cell[64][128]; } tile_upload;

static void forget_tile_uploads(void)
{
	if (!tile_upload.cells) return;
	memset(tile_upload.cell, 0, sizeof(tile_upload.cell));
	tile_upload.cells = 0;
}

static void note_tile_upload(int x, int y, int w, int h)
{
	int cx, cy;
	if (w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > 1024 || y + h > 512 ||
	    (gpu.status & PSX_GPU_STATUS_RGB24) || (gpu.ex_regs[6] & 3)) {
		forget_tile_uploads();
		return;
	}
	for (cy = (y + 7) >> 3; cy < ((y + h) >> 3); cy++)
		for (cx = (x + 7) >> 3; cx < ((x + w) >> 3); cx++)
			if (!tile_upload.cell[cy][cx]) { tile_upload.cell[cy][cx] = 1; tile_upload.cells++; }
}

static int tile_uploads_cover(int x, int y, int w, int h)
{
	int cx, cy;
	if (!tile_upload.cells || ((x | y | w | h) & 7) || w <= 0 || h <= 0 ||
	    x < 0 || y < 0 || x + w > 1024 || y + h > 512) return 0;
	for (cy = y >> 3; cy < ((y + h) >> 3); cy++)
		for (cx = x >> 3; cx < ((x + w) >> 3); cx++)
			if (!tile_upload.cell[cy][cx]) return 0;
	return 1;
}

static void observe_page(int x, int y, int w, int h, int rgb24)
{
	if (rgb24 || x != g_disp_x || w != g_disp_w || h != g_disp_h) {
		page_y[0] = page_y[1] = -1;
		page_upload.rows = 0;
		forget_tile_uploads();
	}
	if (!rgb24) page_y[y >= 128] = y;
}

/* A page copy needs a known destination and either a known source
 * in this mode or a complete fresh upload. Reject wrapping, masking
 * and overlap. Only rendered copies can include DMA row padding. */
static int display_pair(int sx, int sy, int dx, int dy, int w, int h, int uploaded)
{
	return !(gpu.status & PSX_GPU_STATUS_RGB24) && !(gpu.ex_regs[6] & 3) &&
	       sx == g_disp_x && dx == sx && sx >= 0 && sy >= 0 && dy >= 0 &&
	       w >= g_disp_w && w <= ((g_disp_w + 15) & ~15) && sx + w <= 1024 &&
	       h == g_disp_h && h > 0 && sy + h <= 512 && dy + h <= 512 &&
	       (sy + h <= dy || dy + h <= sy) && (sy >= 128) != (dy >= 128) &&
	       (uploaded || page_y[sy >= 128] == sy) && page_y[dy >= 128] == dy;
}

/* Two consecutive CPU uploads can initialize both buffers before the
 * second page has ever been displayed. Check against the committed
 * scanout and the live mode. Never infer a pair from one offscreen
 * write, a partial image, or a write crossing a page boundary. */
static int upload_pair(int first_y, int x, int y, int w, int h)
{
	return first_y >= 0 && page_upload.rows == h && page_upload.y == y &&
	       h > 0 && h == g_disp_h && w == g_disp_w && x == g_disp_x &&
	       (first_y == g_disp_y || y == g_disp_y) &&
	       (first_y >= 128) != (y >= 128) &&
	       (first_y + h <= y || y + h <= first_y) &&
	       g_flip_scr_w == w && g_flip_scr_h > 0 && g_flip_scr_h + 2*g_flip_crop == h &&
	       gpu.screen.src_x == x && gpu.screen.src_y == g_disp_y;
}

/* A whole screen uploaded to a page that is not on screen, with the game
 * then pointing the display at it: Alien Resurrection's level loading
 * picture goes to (0,0) while (512,0) is shown, and is displayed next. An
 * upload that misses the display is otherwise taken for texture data and
 * never drawn. Remember the last such upload until a primitive or fill
 * comes, and draw it when the display moves exactly onto it. */
static struct { int valid, x, y, w, h; } hidden_page;

static void blit_uploaded_page(int x, int y)
{
	extern void xbox_dx8_vram_blit_band(const unsigned short *, int, int, int, int, int, int, int, int, int);
	xbox_dx8_vram_blit_band(gpu.vram, x, y + g_flip_crop, g_flip_scr_w, g_flip_scr_h,
	                        y >= 128, g_px_off, g_py_off, g_img_w_px, g_img_h_px);
}

/* A 15-bit movie arrives as full-height column slices, left to right
 * (Dino Crisis 2's title background: twenty 16 by 240 slices). Slices
 * written to the page on screen are drawn as they come. The rest go
 * to the hidden page, often after a flip in mid-picture, and nothing
 * else copies them to that page's target. Draw the page once its
 * last slice is in. */
static struct { int y, next_x; } slice_run;
static void note_slice(int x, int y, int w, int h)
{
	int right = g_disp_x + g_disp_w;
	if (w <= 0 || w >= g_disp_w || h != g_disp_h || h <= 0 || h > 256 ||
	    x < g_disp_x || x + w > ((right + 15) & ~15) || y < 0 || y + h > 512 ||
	    page_y[y >= 128] != y || gpu.screen.w != g_disp_w || gpu.screen.h != h ||
	    g_flip_scr_w != g_disp_w || g_flip_scr_h <= 0 || g_flip_scr_h + 2 * g_flip_crop != h ||
	    (gpu.status & (PSX_GPU_STATUS_RGB24 | PSX_GPU_STATUS_BLANKING)) ||
	    (gpu.ex_regs[6] & 3)) {
		slice_run.next_x = -1;
		return;
	}
	if (x == g_disp_x) { slice_run.y = y; slice_run.next_x = x + w; }
	else if (slice_run.next_x == x && slice_run.y == y) slice_run.next_x = x + w;
	else { slice_run.next_x = -1; return; }
	if (slice_run.next_x >= right) {
		slice_run.next_x = -1;
		if (y != gpu.screen.src_y) {
			blit_uploaded_page(g_disp_x, y);
			g_upl_count++; XP_INC(uploads);
		}
	}
}

/* While the display is disabled the old scanout can become texture
 * storage. A page switch can do this even at unchanged resolution.
 * Keep VRAM writes and cache invalidation immediate. Only defer their
 * display until the new page is known. Store bounds, never a second image. */
#define PENDING_LIMIT 64
static dx8_area pending_uploads[PENDING_LIMIT];
static unsigned pending_count;

/* An unblanked mode change can also start with a complete new image
 * (Extreme 500's region selector and interlaced menu). Until the next
 * draw, gpulib already has the final pixels, including GP0(80) edits.
 * Do not clip them to the previous mode or read the old band back. */
static int pending_screen(void)
{
	const dx8_area *r = pending_uploads;
	return pending_count == 1 && !(gpu.status & (PSX_GPU_STATUS_BLANKING | PSX_GPU_STATUS_RGB24)) &&
	       (gpu.screen.w != g_flip_mode_w || gpu.screen.h != g_flip_mode_h) &&
	       r->left == gpu.screen.src_x && r->top == gpu.screen.src_y &&
	       r->right == r->left + gpu.screen.w && r->bottom == r->top + gpu.screen.h;
}

static void present_uploads(int ox, int oy, int width, int height)
{
	unsigned i;
	int top = oy + g_crop, bottom = oy + height - g_crop;
	extern void xbox_dx8_vram_blit_band(const unsigned short *, int, int, int, int, int, int, int, int, int);
	if (gpu.vram && !(gpu.status & PSX_GPU_STATUS_RGB24) && width > 0 && bottom > top &&
	    ox >= 0 && oy >= 0 && ox + width <= 1024 && oy + height <= 512) {
		for (i = 0; i < pending_count; ++i) {
			dx8_area r = pending_uploads[i];
			int left, right, y0, y1;
			if (r.left < ox) r.left = ox;
			if (r.top < top) r.top = top;
			if (r.right > ox + width) r.right = ox + width;
			if (r.bottom > bottom) r.bottom = bottom;
			if (r.left >= r.right || r.top >= r.bottom) continue;
			left  = (r.left - ox) * g_img_w_px / width;
			right = (r.right - ox) * g_img_w_px / width;
			y0 = (r.top - top) * g_img_h_px / (bottom - top);
			y1 = (r.bottom - top) * g_img_h_px / (bottom - top);
			xbox_dx8_vram_blit_band(gpu.vram, r.left, r.top, r.right - r.left, r.bottom - r.top,
			                        oy >= 128, g_px_off + left, g_py_off + y0, right - left, y1 - y0);
			g_upl_count++; XP_INC(uploads);
		}
	}
	pending_count = 0;
}

static int defer_upload(int x, int y, int w, int h)
{
	dx8_area *r;
	if ((gpu.status & PSX_GPU_STATUS_RGB24) ||
	    g_flip_mode_w <= 0 ||
	    (gpu.screen.w == g_flip_mode_w && gpu.screen.h == g_flip_mode_h &&
	     gpu.screen.src_x == g_disp_x && gpu.screen.src_y == g_disp_y) ||
	    x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > 1024 || y + h > 512)
		return 0;
	if (!(gpu.status & PSX_GPU_STATUS_BLANKING)) {
		if (pending_count || (gpu.ex_regs[6] & 3) ||
		    (w == g_flip_mode_w && h == g_flip_mode_h) ||
		    x != gpu.screen.src_x || y != gpu.screen.src_y ||
		    w != gpu.screen.w || h != gpu.screen.h)
			return 0;
		uploaded_display = 1;
	}
	if (pending_count == PENDING_LIMIT)
		present_uploads(gpu.screen.src_x, gpu.screen.src_y, gpu.screen.w, gpu.screen.h);
	r = &pending_uploads[pending_count++];
	r->left = x; r->top = y; r->right = x + w; r->bottom = y + h;
	return 1;
}

int  renderer_init(void)
{
	memset(mask_parts, 0, sizeof(mask_parts));
	xbox_gpu_mask_mode = 0;
	g_mask_tile_run = 0;
	page_upload.rows = 0;
	forget_tile_uploads();
	hidden_page.valid = 0;
	uploaded_display = 0;
	memset(written_cols, 0, sizeof(written_cols));
	pending_count = 0;
	page_y[0] = page_y[1] = -1;
	saved_rect.valid = 0;
	return xbox_dx8_init();
}
void renderer_finish(void)  { xbox_dx8_finish(); }
/* Scanout moves seen since the last present. A game that flips to its other
 * buffer and back between two presents shows the same src_y at both, which
 * looked like a single-buffered screen and sent its geometry to the wrong
 * band (black picture: Calcolo and others). Two or more moves = ping-pong. */
static int g_scanout_moves, g_scanout_last_y = -1, g_scanout_pingpong;
int xbox_scanout_pingpong(void) { return g_scanout_pingpong; }

void renderer_notify_screen_change(const struct psx_gpu_screen *s)
{
	saved_rect.valid = 0;
	if (s && s->src_y != g_scanout_last_y) {
		g_scanout_last_y = s->src_y;
		if (g_scanout_moves < 255) g_scanout_moves++;
	}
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
void renderer_sync_ecmds(uint32_t *ecmds) { (void)ecmds; g_mask_tile_run = 0; }
/* debug accessor: raw PS1 VRAM pointer for the backend's F12 gpu.vram view (PC). */
const unsigned short *xbox_glue_gpu_vram(void) { return (const unsigned short *)gpu.vram; }
/* Sample a rendered 15-bit display at native pixel centers. Leave
 * overscan and transfer padding in CPU VRAM unchanged. */
static void invalidate_texture_pages(int x, int y, int w, int h);
static unsigned short read_bgr555(unsigned int p)
{
	return (unsigned short)(((p >> 19) & 31) | ((p >> 6) & 0x3e0) | ((p << 7) & 0x7c00));
}

/* 1 = captured, 0 = incompatible mapping, -1 = readback unavailable.
 * Only an unavailable readback may retry a verified display copy on GPU. */
static int capture_page(int y, int target_y)
{
	int bw = 0, bh = 0, pitch = 0, row, col;
	int width = g_flip_scr_w, height = g_flip_scr_h;
	const unsigned int *bb;
	int u[1024], target = target_y + g_flip_crop;
	if (!gpu.vram || (gpu.status & PSX_GPU_STATUS_RGB24) ||
	    g_flip_mode_w <= 0 || g_flip_mode_h <= 0 ||
	    g_disp_x < 0 || g_disp_x + width > 1024 || target < 0 || target + height > 512 ||
	    width != g_disp_w ||
	    height + 2 * g_flip_crop != g_disp_h ||
	    width <= 0 || height <= 0 || g_img_w_px <= 0 || g_img_h_px <= 0 ||
	    g_ox != g_disp_x || g_oy != g_disp_y + g_flip_crop) return 0;

	/* Use the addressed page even if the display register has advanced
	 * already. The backend flushes the last batch before locking it. */
	bb = xbox_dx8_snapshot_band(y >= 128, &bw, &bh, &pitch);
	if (!bb) return -1;
	if (g_px_off < 0 || g_py_off < 0 || g_px_off + g_img_w_px > bw ||
	    g_py_off + g_img_h_px > bh || pitch < bw * 4) {
		xbox_dx8_bb_snapshot_end();
		return -1;
	}
	for (col = 0; col < width; col++)
		u[col] = g_px_off + (2 * col + 1) * g_img_w_px / (2 * width);
	for (row = 0; row < height; row++) {
		int v = g_py_off + (2 * row + 1) * g_img_h_px / (2 * height);
		const unsigned int *src = (const unsigned int *)((const char *)bb + v * pitch);
		unsigned short *dst = (unsigned short *)gpu.vram + (target + row) * 1024 + g_ox;
		for (col = 0; col < width; col++) dst[col] = read_bgr555(src[u[col]]);
	}
	xbox_dx8_bb_snapshot_end();
	return 1;
}

void renderer_read_display(int x, int y, int w, int h)
{
	page_upload.rows = 0;
	if (x != g_disp_x || y != g_disp_y || w < g_disp_w || h < g_disp_h ||
	    x + w > 1024 || y + h > 512 || capture_page(y, y) != 1) return;
	invalidate_saved_rect(g_ox, g_oy, g_flip_scr_w, g_flip_scr_h);
	invalidate_texture_pages(g_ox, g_oy, g_flip_scr_w, g_flip_scr_h);
}

/* A missing CPU lock does not mean the rendered surface is unusable.
 * The CPU copy in gpulib can still be an old upload (no 3D geometry).
 * Try a direct copy and read the destination back after the target switch.
 * Never stamp those stale CPU pixels over a successful display copy. */
unsigned xbox_page_retries, xbox_page_misses;
static int copy_display_page(int sx, int sy, int dx, int dy, int w, int h)
{
	extern void xbox_dx8_rt_upload(int, int, int, int, const unsigned short *);
	extern void xbox_dx8_vram_blit_band(const unsigned short *, int, int, int, int, int, int, int, int, int);
	int captured, copied = 0;
	/* Strips are only trusted with the display on. A page built from
	 * blocks is complete by construction, and Alien Trilogy builds and
	 * copies it with the display off. */
	int whole = (page_upload.rows == h && page_upload.y == sy &&
	             !(gpu.status & PSX_GPU_STATUS_BLANKING)) ||
	            tile_uploads_cover(sx, sy, w, h);
	int uploaded = whole &&
	               gpu.vram && w == g_disp_w && gpu.screen.w == w && gpu.screen.h == h &&
	               g_flip_scr_w == w && g_flip_scr_h > 0 && g_flip_scr_h + 2*g_flip_crop == h;
#ifdef PC_DX8
	if (g_feedlog) { printf("[feed]   PAGECOPY whole=%d uploaded=%d pair=%d page_y=(%d,%d) disp=(%d,%d %dx%d) scr=%dx%d flip=%dx%d crop=%d cells=%d\n", whole, uploaded,
	    display_pair(sx, sy, dx, dy, w, h, uploaded), page_y[0], page_y[1], g_disp_x, g_disp_y, g_disp_w, g_disp_h, gpu.screen.w, gpu.screen.h, g_flip_scr_w, g_flip_scr_h, g_flip_crop, tile_upload.cells); fflush(stdout); }
#endif
	page_upload.rows = 0;
	forget_tile_uploads();
	if (!display_pair(sx, sy, dx, dy, w, h, uploaded)) return 0;
	/* gpulib already copied the complete image. Use that copy for
	 * both targets, even on the first flip to the new source page. */
	if (uploaded) {
		xbox_dx8_vram_blit_band(gpu.vram, sx, sy + g_flip_crop, g_flip_scr_w, g_flip_scr_h,
		                        sy >= 128, g_px_off, g_py_off, g_img_w_px, g_img_h_px);
		captured = 1;
	} else captured = capture_page(sy, dy);
	if (!captured) return 0;
	if (captured < 0) {
		xbox_page_retries++;
		copied = xbox_dx8_copy_band(sy >= 128, dy >= 128);
		if (!copied) { xbox_page_misses++; return 0; }
		captured = capture_page(dy, dy);
		if (captured != 1) xbox_page_misses++;
	}
	XP_BEGIN(vram);
	invalidate_saved_rect(dx, dy, w, h);
	if (captured == 1)
		xbox_dx8_rt_upload(dx, dy, w, h, (const unsigned short *)gpu.vram + dy * 1024 + dx);
	invalidate_texture_pages(dx, dy, w, h);
	if (uploaded || (!copied && !xbox_dx8_copy_band(sy >= 128, dy >= 128)))
		xbox_dx8_vram_blit_band(gpu.vram, dx, dy + g_flip_crop, g_flip_scr_w, g_flip_scr_h,
		                        dy >= 128, g_px_off, g_py_off, g_img_w_px, g_img_h_px);
	XP_END(vram);
	return 1;
}

/* A game can shuffle a padded row via an offscreen scratch line. Keep
 * the hardware copy at output resolution, even when the row lives on
 * the draw page instead of the previous scanout. Only join adjacent
 * transfers of the same row. Unrelated uploads keep their normal path. */
static struct { int valid, x, y, w, line, page, top, height, left, width; } row_copy;

static int display_row(int sx, int sy, int dx, int dy, int w, int h)
{
	int page, row, top, bottom, shift, saved = row_copy.valid;
	row_copy.valid = 0;
	if (h != 1 || w <= 0 || sx < 0 || dx < 0 || sx + w > 1024 || dx + w > 1024 ||
	    sy < 0 || dy < 0 || sy >= 512 || dy >= 512 ||
	    (gpu.status & PSX_GPU_STATUS_RGB24) || (gpu.ex_regs[6] & 3) ||
	    g_flip_scr_w != g_disp_w || g_flip_scr_w <= 0 || g_flip_scr_h <= 0 ||
	    g_flip_scr_h + 2 * g_flip_crop != g_disp_h ||
	    gpu.screen.w != g_disp_w || gpu.screen.h != g_disp_h ||
	    page_y[0] < 0 || page_y[1] < page_y[0] + g_disp_h || page_y[1] + g_disp_h > 512)
		return 0;
	if (saved && sy == row_copy.y && sx == row_copy.x && dy == row_copy.line &&
	    dx > g_disp_x && dx < g_disp_x + g_disp_w && dx + w == g_disp_x + row_copy.w &&
	    g_img_w_px == row_copy.width && g_px_off == row_copy.left) {
		shift = ((dx - g_disp_x) * g_img_w_px + g_disp_w / 2) / g_disp_w;
		if (shift > 0 && shift < g_img_w_px &&
		    xbox_dx8_move_row(row_copy.page, g_px_off, g_px_off + shift, row_copy.top,
		                      g_img_w_px - shift, row_copy.height)) {
			invalidate_saved_rect(dx, dy, w, h);
			invalidate_texture_pages(dx, dy, w, h);
			return 1;
		}
		return 0;
	}
	if (sx != g_disp_x || w < g_disp_w || w > ((g_disp_w + 15) & ~15) ||
	    (dy >= page_y[0] && dy < page_y[0] + g_disp_h) ||
	    (dy >= page_y[1] && dy < page_y[1] + g_disp_h)) return 0;
	page = sy >= page_y[1];
	row = sy - page_y[page] - g_flip_crop;
	if (row < 0 || row >= g_flip_scr_h) return 0;
	top = g_py_off + row * g_img_h_px / g_flip_scr_h;
	bottom = g_py_off + (row + 1) * g_img_h_px / g_flip_scr_h;
	if (bottom <= top || bottom - top > DX8_STRIP_ROWS) return 0;
	row_copy.valid = 1;
	row_copy.x = dx; row_copy.y = dy; row_copy.w = w; row_copy.line = sy;
	row_copy.page = page; row_copy.top = top; row_copy.height = bottom - top;
	row_copy.left = g_px_off; row_copy.width = g_img_w_px;
	return 0; /* keep the normal CPU scratch save for other readers */
}

/* Permit a double-buffered save only when all four coordinates refer
 * to the current draw page and its projection matches the last flip. */
static int drawing_display_page(void)
{
	return !(gpu.status & PSX_GPU_STATUS_RGB24) && g_flip_mode_w > 0 &&
	       g_scr_w == g_flip_scr_w && g_scr_h == g_flip_scr_h &&
	       g_crop == g_flip_crop && geo_base_x() == g_disp_x &&
	       geo_base_y() == g_disp_y && g_disp_x + g_disp_w <= 1024 &&
	       g_disp_y + g_disp_h <= 512;
}

/* When a tall menu gives way to a smaller image at the same origin,
 * scratch space just below it is no longer part of the display. The
 * first copy may save a loading banner before the new mode flips. */
static int shrinking_display(void)
{
	return g_disp_h > 256 && gpu.screen.h <= 256 && gpu.screen.h > 0 &&
	       g_scale_refreshed && g_scr_w == gpu.screen.w && g_scr_h + 2*g_crop == gpu.screen.h &&
	       g_disp_x == gpu.screen.src_x && g_disp_y == gpu.screen.src_y &&
	       geo_base_x() == g_disp_x && geo_base_y() == g_disp_y &&
	       !(gpu.status & (PSX_GPU_STATUS_BLANKING | PSX_GPU_STATUS_RGB24));
}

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
	unsigned short *vram = (unsigned short *)gpu.vram;
	const unsigned int *bb; int bw = 0, bh = 0, pitch = 0, px, py;
	/* A resolved E3/E4 page describes the image being rendered even
	 * if the last flip still describes the previous resolution. Only
	 * use it for sources contained in that page, and never treat the
	 * other visible page as scratch. */
	int current = g_clip_page >= 0 && g_scr_w == gpu.screen.w &&
	              g_scr_h + 2 * g_crop == gpu.screen.h &&
	              sx >= geo_base_x() && sx + w <= geo_base_x() + g_scr_w &&
	              sy >= g_clip_page && sy + h <= g_clip_page + gpu.screen.h &&
	              (dx + w <= gpu.screen.src_x || dx >= gpu.screen.src_x + g_scr_w ||
	               dy + h <= gpu.screen.src_y || dy >= gpu.screen.src_y + gpu.screen.h);
	int addressed = current || drawing_display_page();
	int live = shrinking_display() ||
	           (sole_scanout() && g_scr_w == gpu.screen.w && g_scr_h == gpu.screen.h - 2*g_crop);
	int originX = current ? geo_base_x() : (live ? gpu.screen.src_x : g_disp_x);
	int originY = current ? g_clip_page : (live ? gpu.screen.src_y : g_disp_y);
	int dispR = originX + ((current || live) ? gpu.screen.w : g_disp_w);
	int dispB = originY + ((current || live) ? gpu.screen.h : g_disp_h);
	int mapX = (current || live) ? originX : g_ox;
	int mapY = (current || live) ? originY + g_crop : g_oy;
	int mapW = (current || live) ? g_scr_w : g_flip_scr_w;
	int mapH = (current || live) ? g_scr_h : g_flip_scr_h;
	int src_on  =  (sx < dispR && sx + w > originX && sy < dispB && sy + h > originY);
	int dst_off = !(dx < dispR && dx + w > originX && dy < dispB && dy + h > originY);
#ifdef PC_DX8
	if (g_feedlog) { printf("[feed] COPY src=(%d,%d) -> dst=(%d,%d) %dx%d disp=(%d,%d %dx%d) pending=%d\n",
	                        sx, sy, dx, dy, w, h, g_disp_x, g_disp_y, g_disp_w, g_disp_h, pending_screen()); fflush(stdout); }
#endif
	if (pending_screen()) {
		update_vram(dx, dy, w, h, sx, sy);
		return;
	}
	/* gpulib has copied CPU words, but the source may have newer GPU
	 * geometry. Synchronize the destination before any upload. A normal
	 * display upload here could also overwrite the source draw target. */
	if (display_row(sx, sy, dx, dy, w, h)) { page_upload.rows = 0; return; }
	if (copy_display_page(sx, sy, dx, dy, w, h)) return;
	/* One update per copy, with source provenance for the display blit. */
	update_vram(dx, dy, w, h, sx, sy);
	/* A display-buffer-SIZED VRAM->VRAM copy whose DST lands on a display band = the game
	 * compositing a parked background into a back/front buffer (Test Drive menu: bg at off-screen
	 * 640,256 copied into both display buffers 0,0 and 0,256 every frame). gpulib performs this in
	 * gpu.vram but our geometry-only g_dbuf misses it -> mirror the source region into the band.
	 * Maps the dst relative to ITS OWN buffer base (like the fill in case 0x02), not the display.
	 * Shared PC + NV2A (both backends implement xbox_dx8_vram_blit_band). */
	if (vram && w > 0 && h > 0 && g_disp_w > 0 && g_disp_h > 0 && g_scr_w > 0 && g_scr_h > 0 &&
	    w >= g_disp_w / 2 && h >= g_disp_h / 2 && sx >= 0 && sy >= 0 && sx + w <= 1024 && sy + h <= 512) {
		int ddbx = disp_base_of(g_base_x, g_nbase_x, dx);
		int ddby = page_base_y(dy, -1);
		int dband = (ddby >= 128) ? 1 : 0;
		int scx = (dx - ddbx) * g_img_w_px / g_scr_w + g_px_off;
		int scy = (dy - ddby - g_crop) * g_img_h_px / g_scr_h + g_py_off;
		int scw = w * g_img_w_px / g_scr_w;
		int sch = h * g_img_h_px / g_scr_h;
		extern void xbox_dx8_vram_blit_band(const unsigned short *, int, int, int, int, int, int, int, int, int);
		xbox_dx8_vram_blit_band(vram, sx, sy, w, h, dband, scx, scy, scw, sch);
	}
	if (!vram || w <= 0 || h <= 0 || !src_on || !dst_off || mapW <= 0 || mapH <= 0) return;
	if (addressed && !live)
		bb = xbox_dx8_snapshot_band(originY >= 128 ? DX8_RENDERED_BAND1 : 0, &bw, &bh, &pitch);
	else bb = xbox_dx8_bb_snapshot(&bw, &bh, &pitch);
	if (!bb || bw <= 0 || bh <= 0 || pitch <= 0) { xbox_dx8_bb_snapshot_end(); return; }
#ifdef PC_DX8
	printf("[vramsave] SAVE copy src=(%d,%d) -> scratch=(%d,%d) %dx%d (filling from backbuffer)\n",
	       sx, sy, dx, dy, w, h); fflush(stdout);
#endif
	/* Match capture_page's native pixel centers. Don't pull from the
	 * side bars or round a negative cropped row into the first row. */
	for (py = 0; py < h; py++) {
		int y = sy + py - mapY, scy;
		const unsigned int *row;
		if ((unsigned)y >= (unsigned)mapH) continue;
		scy = (2*y + 1) * g_img_h_px / (2*mapH) + g_py_off;
		if ((unsigned)scy >= (unsigned)bh) continue;
		row = (const unsigned int *)((const char *)bb + (size_t)scy * pitch);
		for (px = 0; px < w; px++) {
			int x = sx + px - mapX, scx;
			if ((unsigned)x >= (unsigned)mapW) continue;
			scx = (2*x + 1) * g_img_w_px / (2*mapW) + g_px_off;
			if ((unsigned)scx < (unsigned)bw)
				vram[((dy + py) & 511) * 1024 + ((dx + px) & 1023)] = read_bgr555(row[scx]);
		}
	}
	if ((live || addressed) && !(gpu.ex_regs[6] & 3) && sx >= mapX && sy >= mapY &&
	    sx + w <= mapX + mapW && sy + h <= mapY + mapH) {
		int left = (sx - mapX) * g_img_w_px / mapW;
		int top = (sy - mapY) * g_img_h_px / mapH;
		int right = display_end(sx + w - mapX, g_img_w_px, mapW);
		int bottom = display_end(sy + h - mapY, g_img_h_px, mapH);
		save_display_rect(bb, bw, bh, pitch, vram, sx, sy, dx, dy, w, h,
		                  left + g_px_off, top + g_py_off, right - left, bottom - top);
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
	(void)sc;
	g_mask_tile_run = 0;
	row_copy.valid = 0;
	update_vram(x, y, w, h, -1, -1);
}

static void update_vram(int x, int y, int w, int h, int source_x, int source_y)
{
	int x2 = x + w, y2 = y + h;
	int right = g_disp_x + g_disp_w, bottom = g_disp_y + g_disp_h;
	int first_y = -1;
	if (shrinking_display()) {
		right = g_disp_x + gpu.screen.w;
		bottom = g_disp_y + gpu.screen.h;
	}
	if (source_x < 0) {
		if (page_upload.rows == g_disp_h) first_y = page_upload.y;
		note_page_upload(x, y, w, h);
		note_tile_upload(x, y, w, h);
	}
	XP_BEGIN(vram);
	note_written(x, y, w, h);
	if (source_x < 0) note_slice(x, y, w, h);
	invalidate_saved_rect(x, y, w, h);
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
		           x < right && x2 > g_disp_x && y < bottom && y2 > g_disp_y);
		if (g_feedlog || hit) {
			printf("[feed] upd wr=(%d,%d %dx%d) disp=(%d,%d %dx%d) hit=%d cells=%d st=%08x e6=%x\n",
			       x, y, w, h, g_disp_x, g_disp_y, g_disp_w, g_disp_h, hit, tile_upload.cells, (unsigned)gpu.status, (unsigned)gpu.ex_regs[6]);
			fflush(stdout);
		}
	}
#endif
	if (source_x < 0 && !(gpu.status & PSX_GPU_STATUS_RGB24) &&
	    x < right && x2 > g_disp_x && y < bottom && y2 > g_disp_y)
		uploaded_display = 1;
	if (source_x < 0 && gpu.vram && !(gpu.status & PSX_GPU_STATUS_RGB24) && !(gpu.ex_regs[6] & 3) &&
	    w == gpu.screen.w && h == gpu.screen.h && x >= 0 && y >= 0 && x + w <= 1024 && y + h <= 512 &&
	    !(x < right && x2 > g_disp_x && y < bottom && y2 > g_disp_y)) {
		hidden_page.valid = 1;
		hidden_page.x = x; hidden_page.y = y; hidden_page.w = w; hidden_page.h = h;
	}
	if (pending_screen() || (source_x < 0 && defer_upload(x, y, w, h))) {
		invalidate_texture_pages(x, y, w, h);
		XP_END(vram);
		return;
	}
	if (pending_count && !(gpu.status & PSX_GPU_STATUS_BLANKING))
		present_uploads(gpu.screen.src_x, gpu.screen.src_y, gpu.screen.w, gpu.screen.h);
	if (first_y >= 0 && gpu.vram && upload_pair(first_y, x, y, w, h)) {
		/* Each source has its own pixels. Keep draw and front selection
		 * unchanged, even when the game immediately starts flipping. */
		blit_uploaded_page(x, first_y);
		blit_uploaded_page(x, y);
		g_upl_count += 2;
		XP_ADD(uploads, 2);
		invalidate_texture_pages(x, y, w, h);
		XP_END(vram);
		return;
	}
	/* UNIFIED FEED SPIKE: an upload/blit that lands in the display region is 2D image
	 * content the game wants to show -> draw it STRAIGHT onto the backbuffer (the same
	 * surface 3D geometry uses), at its mapped screen position. Uploads to off-screen
	 * VRAM (texture pages/CLUTs) don't intersect the display -> skipped here, they stay
	 * as texture-cache source. This is a GEOMETRIC routing (does the write touch the
	 * scanout rect?), not a 2D-vs-3D guess -> no feed switch, no stale-VRAM bleed. */
	if (gpu.vram && g_scr_w > 0 && g_scr_h > 0 &&
	    !(gpu.status & PSX_GPU_STATUS_RGB24) &&   /* 24-bit FMV: handled wholesale in vout_update, not per-write (this path reads BGR555 -> garbage) */
	    x < right && x2 > g_disp_x && y < bottom && y2 > g_disp_y) {
		const unsigned short *vram = gpu.vram;
		int ix0 = x  > g_disp_x ? x  : g_disp_x;
		int iy0 = y  > g_disp_y ? y  : g_disp_y;
		int ix1 = x2 < right ? x2 : right;
		int iy1 = y2 < bottom ? y2 : bottom;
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
			int lcrop = overscan_crop(lsh, inset_window(lsh, gpu.screen.y, gpu.screen.vres));
			int lscr_w = lsw, lscr_h = lsh - 2 * lcrop;
			int bx = disp_base_of(g_base_x, g_nbase_x, ix0);
			int by = page_base_y(iy0, -1);
			int dx, dy, dx2, dy2;
			int rgb_offset = 0;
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
			if (sole_scanout() && g_scr_w == lsw && g_scr_h == lscr_h) {
                /* A previous list might have left g_scale_refreshed set.
                 * Use the same origin as the source snapshot and geometry. */
                int ox = gpu.screen.src_x, oy = gpu.screen.src_y + g_crop;
                dx  = (ix0 - ox) * g_img_w_px / g_scr_w + g_px_off;
                dy  = (iy0 - oy) * g_img_h_px / g_scr_h + g_py_off;
                dx2 = (ix1 - ox) * g_img_w_px / g_scr_w + g_px_off;
                dy2 = (iy1 - oy) * g_img_h_px / g_scr_h + g_py_off;
            } else if (stale || lscr_w <= 0 || lscr_h <= 0) {   /* flip-origin cached mapping (stable frames) */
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
			if (saved_rect.valid && (sole_scanout() || drawing_display_page()) && !(gpu.ex_regs[6] & 3) &&
			    g_scr_w == lsw && g_scr_h == lscr_h && sw == w && sh == h &&
			    matches_saved_rect(vram, source_x, source_y, x, y, w, h,
			                       dx, dy,
			                       display_end(ix1 - (sole_scanout() ? gpu.screen.src_x : g_ox), g_img_w_px, g_scr_w) + g_px_off - dx,
			                       display_end(iy1 - (sole_scanout() ? gpu.screen.src_y + g_crop : g_oy), g_img_h_px, g_scr_h) + g_py_off - dy)) {
				/* Upload at 1:1 so a subsequent save cannot compound resampling. */
				sw = saved_rect.width;
				sh = saved_rect.height;
				rgb_offset = saved_rect.rgb_offset;
				dx2 = dx + sw;
				dy2 = dy + sh;
			} else {
				if (sw > 1024) sw = 1024;
				if (sh > 512)  sh = 512;
				for (row = 0; row < sh; row++) {
					const unsigned short *s = vram + ((iy0 + row) & 511) * 1024;
					unsigned short *d = upload_pixels + row * sw;
					for (col = 0; col < sw; col++) {
						unsigned short t = s[(ix0 + col) & 1023];   /* PS1 BGR555 */
						d[col] = (unsigned short)(0x8000 | ((t & 0x1f) << 10)
						                                 | (t & 0x3e0)
						                                 | ((t >> 10) & 0x1f));  /* -> A1R5G5B5 */
					}
				}
			}
			saved_rect.valid = 0;  /* consumed, or upload_pixels was reused */
			{ extern void xbox_dx8_blit_vram_rect(const unsigned short *, int, int, int, int, int, int);
			  if (!rgb_offset || !xbox_dx8_restore_strip(upload_pixels + rgb_offset, sw, sh, dx, dy))
				  xbox_dx8_blit_vram_rect(upload_pixels, sw, sh, dx, dy, dx2 - dx, dy2 - dy); }
			g_upl_count++; XP_INC(uploads);
		}
	}
	invalidate_texture_pages(x, y, w, h);
	XP_END(vram);
}

/* Readback updates CPU VRAM without a second draw or a mirror upload. */
static void invalidate_texture_pages(int x, int y, int w, int h)
{
	int i, x2 = x + w, y2 = y + h;
	memset(mask_parts, 0, sizeof(mask_parts));
	for (i = 0; i < tc_used; i++) {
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
			{ g_tc[i].valid = 0; XP_INC(tex_invalid); }   /* force re-decode on next use */
	}
#ifdef PSX_PROFILE
	if (xp_recording) {
		XP_BEGIN(cache_probe);
		probe_write(x, y, w, h);
		XP_END(cache_probe);
	}
#endif
	for (i = 0; i < idx_used; i++) {
		if (!g_idxc[i].valid) continue;
		if (index_page_written(g_idxc[i].key, x, y, w, h)) {
#ifdef PSX_PROFILE
			if (xp_recording) {
				XP_BEGIN(cache_probe);
				probe_invalidate(g_idxc[i].key, x, y, w, h);
				XP_END(cache_probe);
			}
#endif
			g_idxc[i].valid = 0; XP_INC(tex_invalid);
		}
#ifdef PSX_PROFILE
		else if (xp_recording && (x2 > 1024 || y2 > 512 || (g_idxc[i].key & 0x8f) == 0x8f)) {
			XP_BEGIN(cache_probe);
			if (probe_page(g_idxc[i].key, x, y, w, h) == PROBE_TOUCHED)
				XP_INC(idx_wrap_missed);
			XP_END(cache_probe);
		}
#endif
	}
	/* Match palette_word exactly. A 4-bit palette reads just 16 words,
	 * a promoted one reads all 256. Both the palette and a rectangular
	 * VRAM write can wrap. A later promotion rebuilds the whole row. */
	if (w <= 0 || h <= 0) return;
	for (i = 0; i < pal_used; i++) {
		uint32_t clut;
		unsigned dx, dy;
		if (!g_palc[i].valid) continue;
		clut = g_palc[i].key;
		dy = (((clut >> 6) & 511u) - (unsigned)y) & 511u;
		if (dy >= (unsigned)h) continue;
		dx = ((unsigned)x - (clut & 63u) * 16u) & 1023u;
		if (dx < (unsigned)g_palc[i].fill || (unsigned)w > 1024u - dx) {
			g_palc[i].valid = 0; XP_INC(pal_invalid);
		}
	}
}
void renderer_flush_queues(void) { }
void renderer_set_interlace(int e, int o) { (void)e; (void)o; }
void renderer_set_config(const struct rearmed_cbs *cbs) { (void)cbs; }

static void tri(uint32_t c0, uint32_t v0, uint32_t c1, uint32_t v1, uint32_t c2, uint32_t v2)
{
	dx8_vert t[3];
	if (prim_too_big_3(v0, v1, v2)) return;   /* GPU drops oversized prims */
	g_prim_count++; XP_INC(prims);
	const pgxp_screen *hit[3];
	pgxp_lookup_triangle(v0, v1, v2, hit);
	fvert(&t[0], v0, col(c0), hit[0]);
	fvert(&t[1], v1, col(c1), hit[1]);
	fvert(&t[2], v2, col(c2), hit[2]);
	xbox_dx8_draw_tris(t, 1, g_cur_blend);
}

static void quad_rect(int x, int y, int w, int h, unsigned long argb)
{
	dx8_vert q[6];
	float x0 = tx(x), y0 = ty(y), x1 = tx(x + w), y1 = ty(y + h);
	float nx0 = (float)(x + g_off_x), ny0 = (float)(y + g_off_y);       /* native VRAM corners */
	float nx1 = (float)(x + w + g_off_x), ny1 = (float)(y + h + g_off_y);
	g_prim_count++; XP_INC(prims);
	q[0].x = x0; q[0].y = y0; q[0].color = argb; q[0].nx = nx0; q[0].ny = ny0;
	q[1].x = x1; q[1].y = y0; q[1].color = argb; q[1].nx = nx1; q[1].ny = ny0;
	q[2].x = x1; q[2].y = y1; q[2].color = argb; q[2].nx = nx1; q[2].ny = ny1;
	q[3] = q[0]; q[4] = q[2];
	q[5].x = x0; q[5].y = y1; q[5].color = argb; q[5].nx = nx0; q[5].ny = ny1;
	xbox_dx8_draw_tris(q, 2, g_cur_blend);
}

/* GP0 E3/E4 are inclusive VRAM coordinates. Project the two edges
 * once for a run of primitives, after E5 selected its actual band.
 * Copy, fill, present and overlay commands do not use the drawing area. */
static int clip_edge(int p, int extent, int units)
{
	if (p <= 0) return 0;
	if (p >= units) return extent;
	return (p * extent + units - 1) / units;
}

static int draw_area_valid;
static void update_draw_area(const uint32_t *regs)
{
	static uint32_t last_start, last_end;
	static int last_ox, last_oy;
	int ox = geo_base_x(), oy = geo_base_y() + g_crop;
	/* A DMA chain often has hundreds of one-primitive lists with
	 * unchanged registers. refresh_scale invalidates the projection. */
	if (draw_area_valid && last_start == regs[3] && last_end == regs[4] &&
	    ox == last_ox && oy == last_oy) return;
	last_start = regs[3]; last_end = regs[4];
	last_ox = ox; last_oy = oy; draw_area_valid = 1;
	int left = regs[3] & 1023, top = (regs[3] >> 10) & 511;
	int right = (regs[4] & 1023) + 1, bottom = ((regs[4] >> 10) & 511) + 1;
	int x0 = clip_edge(left - ox, g_img_w_px, g_scr_w);
	int y0 = clip_edge(top - oy, g_img_h_px, g_scr_h);
	int x1 = clip_edge(right - ox, g_img_w_px, g_scr_w);
	int y1 = clip_edge(bottom - oy, g_img_h_px, g_scr_h);
	dx8_area screen = { x0 + g_px_off, y0 + g_py_off, x1 + g_px_off, y1 + g_py_off };
	dx8_area native = { left, top, right, bottom };
	xbox_dx8_draw_area(&screen, &native);
}

/* Expand a one-pixel PS1 line in native space, before scaling. A
 * connected segment omits its last pixel to avoid blending a joint
 * twice. Work stays bounded at two triangles even for long lines. */
static void line_vertex(dx8_vert *v, float x, float y, unsigned long rgb)
{
	v->nx = x + g_off_x; v->ny = y + g_off_y;
	v->x = precise_x(x); v->y = precise_y(y);
	v->color = rgb;
}

static void draw_line(uint32_t a, uint32_t b, uint32_t ca, uint32_t cb, int last)
{
	int x = sext11(a), y = sext11(a >> 16);
	int dx = sext11(b) - x, dy = sext11(b >> 16) - y;
	int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
	int horizontal = ax >= ay;
	int length = horizontal ? ax : ay;
	int count = length + last;
	float x0, y0, x1, y1, wx, wy;
	unsigned long c0 = col(ca), c1 = col(cb);
	dx8_vert q[6];
	if (!count || ax > 1023 || ay > 511) return;
	if (!length || ((!dx || !dy) && c0 == c1)) {
		quad_rect(dx < 0 ? x - count + 1 : x, dy < 0 ? y - count + 1 : y,
		          horizontal ? count : 1, horizontal ? 1 : count, c0);
		return;
	}
	{
		float stepx = (float)dx / length, stepy = (float)dy / length;
		wx = horizontal ? 0.0f : 1.0f;
		wy = horizontal ? 1.0f : 0.0f;
		x0 = x + 0.5f - (stepx + wx) * 0.5f;
		y0 = y + 0.5f - (stepy + wy) * 0.5f;
		x1 = x0 + stepx * count;
		y1 = y0 + stepy * count;
	}
	line_vertex(&q[0], x0, y0, c0);
	line_vertex(&q[1], x1, y1, c1);
	line_vertex(&q[2], x1 + wx, y1 + wy, c1);
	q[3] = q[0]; q[4] = q[2];
	line_vertex(&q[5], x0 + wx, y0 + wy, c0);
	g_prim_count++; XP_INC(prims);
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
	int crop, inset;
	if (w <= 0 || h <= 0) return h;
	inset = inset_window(h, gpu.screen.y, gpu.screen.vres);
	/* A complete image in a new mode confirms the new height, even
	 * for a 240 to 256 line change inside the normal jitter range. */
	h = mode_height(h, inset || pending_screen());
	crop = overscan_crop(h, inset);
	if (h - 2 * crop <= 0) return h;   /* degenerate mode: leave scale as-is */
	draw_area_valid = 0;
	g_crop = crop;
	g_img_w_px = xbox_dx8_img_w(); g_img_h_px = xbox_dx8_img_h();
	g_px_off = xbox_dx8_img_x();   g_py_off = xbox_dx8_img_y();
	g_sx = (float)g_img_w_px / w; g_sy = (float)g_img_h_px / (float)(h - 2 * crop);
	g_scr_w = w; g_scr_h = h - 2 * crop;
	return h;
}

/* Crash 3 draws silhouettes into 64x64 VRAM tiles and samples each
 * 0x1111 word as four 4-bit indices. Both P8 and expanded textures
 * read CPU VRAM. Match an aligned, offscreen black clear with the
 * same drawing area and origin, so the following vertices are local. */
static int mask_tile_clear(int x, int y, int w, int h, uint32_t c, const uint32_t *regs)
{
	if (w != 64 || h != 64 || ((x | y) & 63) || (c & 0xffffff) ||
	    (unsigned)x > 1024 - 64 || (unsigned)y > 512 - 64 ||
	    !gpu.vram || (regs[6] & 3) || x != g_off_x || y != g_off_y) return 0;
	if ((regs[3] & 0x7ffff) != (unsigned)(y * 1024 + x) ||
	    (regs[4] & 0x7ffff) != (unsigned)((y + 63) * 1024 + x + 63)) return 0;
	return x >= gpu.screen.src_x + gpu.screen.w || x + 64 <= gpu.screen.src_x ||
	       y >= gpu.screen.src_y + gpu.screen.h || y + 64 <= gpu.screen.src_y;
}

/* Native integer samples with inclusive top/left edges. Keep the
 * original GPU draws for direct feedback. The clear already invalidated
 * the tile, and any texture lookup ends the run before it can be reused. */
static void mask_tile_triangle(const uint32_t *p)
{
	int x[3], y[3], dx[3], dy[3], edge[3], i, j, area, sign;
	int left = 64, top = 64, right = 0, bottom = 0;
	unsigned short color = read_bgr555(col(p[0]));
	if (prim_too_big_3(p[1], p[2], p[3])) return;
	for (i = 0; i < 3; ++i) {
		x[i] = sext11(p[i + 1]); y[i] = sext11(p[i + 1] >> 16);
		if (x[i] < left) left = x[i];
		if (x[i] > right) right = x[i];
		if (y[i] < top) top = y[i];
		if (y[i] > bottom) bottom = y[i];
	}
	if (left < 0) left = 0;
	if (top < 0) top = 0;
	if (right > 64) right = 64;
	if (bottom > 64) bottom = 64;
	if (left >= right || top >= bottom) return;
	area = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);
	if (!area) return;
	sign = area < 0 ? -1 : 1;
	for (i = 0; i < 3; ++i) {
		j = i == 2 ? 0 : i + 1;
		dx[i] = sign * (y[i] - y[j]);
		dy[i] = sign * (x[j] - x[i]);
		edge[i] = dx[i] * (left - x[i]) + dy[i] * (top - y[i]);
		if (dx[i] < 0 || (!dx[i] && dy[i] < 0)) --edge[i];
	}
	for (j = top; j < bottom; ++j) {
		unsigned short *row = gpu.vram + (g_off_y + j) * 1024 + g_off_x;
		int a = edge[0], b = edge[1], c = edge[2];
		for (i = left; i < right; ++i) {
			if ((a | b | c) >= 0) row[i] = color;
			a += dx[0]; b += dx[1]; c += dx[2];
		}
		for (i = 0; i < 3; ++i) edge[i] += dy[i];
	}
}

/* The movie path unpacks CPU VRAM. During display blanking and RGB24
 * playback, keep GP0(02) clears there too, including letterbox rows
 * that will never receive a decoded slice. Leave ordinary 3D frame
 * clears on the GPU. The transfer ignores the polygon drawing area. */
static void fill_vram_words(int x, int y, int w, int h, uint32_t color)
{
	int row, col;
	unsigned short value = (unsigned short)(((color >> 3) & 31) |
	                       ((color >> 6) & 0x3e0) | ((color >> 9) & 0x7c00));
	if (!gpu.vram || !w || !h) return;
	for (row = 0; row < h; row++) {
		unsigned short *line = gpu.vram + ((y + row) & 511) * 1024;
		if (!value && x + w <= 1024) memset(line + x, 0, w * 2);
		else for (col = 0; col < w; col++) line[(x + col) & 1023] = value;
	}
	/* A wrapped axis spans both edges. Conservatively invalidate that
	 * axis in full without queuing a second GPU upload. */
	if (x + w > 1024) { x = 0; w = 1024; }
	if (y + h > 512) { y = 0; h = 512; }
	invalidate_saved_rect(x, y, w, h);
	invalidate_texture_pages(x, y, w, h);
}

/* GP0(02) rounds X down, rounds width up and masks height to
 * nine bits. Require an actual erase of every displayed row. */
static int covers_scanout(int x, int y, int w, int h)
{
	x &= 0x3f0;
	y &= 511;
	w = ((w & 1023) + 15) & ~15;
	h &= 511;
	return x <= g_disp_x && y <= g_disp_y && x + w >= g_disp_x + g_disp_w &&
	       y + h >= g_disp_y + g_disp_h;
}

static int render_packets(uint32_t *list, int list_len, uint32_t *ex_regs,
                          int *last_cmd, uint32_t *const *more, int remaining)
{
	uint32_t *p = list, *end = list + list_len;
	int area_dirty = 1;
	uint32_t cmd = 0, len, c;
#if defined(PSX_PROFILE) && !defined(PC_DX8)
	unsigned __int64 gp0_start;
	int measure_gp0 = xp_recording;
#else
	LARGE_INTEGER _t0, _t1;
#endif
	XP_ADD(lists, remaining + 1);
#if defined(PSX_PROFILE) && !defined(PC_DX8)
	if (measure_gp0) XP_BEGIN(gp0);
	gp0_start = gp0_stamp();
#else
	XP_BEGIN(gp0);
	QueryPerformanceCounter(&_t0);
#endif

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
		if (dh && !mode_changed)
			mode_changed = g_flip_inset || inset_window(gpu.screen.h, gpu.screen.y, gpu.screen.vres);
		g_scale_refreshed = (on && mode_changed) ? 1 : 0;   /* also selects the blit's origin below */
		if (g_scale_refreshed) refresh_scale(gpu.screen.w, gpu.screen.h);
		refresh_geo_base(ex_regs);
	}

next_packet:
	for (; p < end; p += 1 + len) {
		c = p[0];
		cmd = c >> 24;
		len = cmd_lengths[cmd];
		if (p + 1 + len > end) { cmd = -1; break; }

		/* default semi-transparency from ABE bit + current texpage ST mode;
		 * textured polys override below with their own texpage word. */
		g_cur_blend = blend_of(c, ex_regs[1]);
		if (xbox_gpu_mask_mode || (ex_regs[6] & 3))
			xbox_gpu_mask_mode = DX8_MASK_ACTIVE | (ex_regs[6] & 3);
		if ((row_copy.valid || page_upload.rows || tile_upload.cells || hidden_page.valid) && (cmd == 2 || (cmd >= 0x20 && cmd < 0x80))) {
			row_copy.valid = 0;
			hidden_page.valid = 0;
			page_upload.rows = 0;
			forget_tile_uploads();
		}
		if (pending_count && (cmd == 2 || (cmd >= 0x20 && cmd < 0x80)))
			present_uploads(gpu.screen.src_x, gpu.screen.src_y, gpu.screen.w, gpu.screen.h);
		if (area_dirty && cmd >= 0x20 && cmd < 0x80) {
			/* E3/E4 may change without a new E5. List entry and E5
			 * have already resolved the base for other runs. */
			if (area_dirty == 2) refresh_geo_base(ex_regs);
			/* Extreme 500 draws the legal screen while blanked, before
			 * restoring the wide display mode. Its full-width sprite
			 * area still matches the previous interlaced page. */
			if ((gpu.status & PSX_GPU_STATUS_BLANKING) && cmd >= 0x64 && cmd <= 0x67 &&
			    g_flip_mode_h > 256 && g_flip_mode_w > gpu.screen.w && gpu.screen.h <= 256 &&
			    !(ex_regs[3] & 0x7ffff) && (int)(ex_regs[4] & 1023) + 1 == g_flip_mode_w &&
			    ((ex_regs[4] >> 10) & 511) == 255 && !g_off_x && !g_off_y) {
				refresh_scale(g_flip_mode_w, gpu.screen.h);
				g_geo_x = g_geo_y = 0;
			}
			if (g_clip_page >= 0) {
				extern void xbox_dx8_set_draw_band(int);
				xbox_dx8_set_draw_band(g_clip_page >= 128);
			}
			update_draw_area(ex_regs);
			area_dirty = 0;
		}
		if (cmd == 0xe3 || cmd == 0xe4) area_dirty = 2;
		if (cmd == 0xe5) area_dirty = 1;
		/* A tile can span many DMA lists. Stop at the first other command. */
		if (g_mask_tile_run && cmd != 0x20) g_mask_tile_run = 0;

		switch (cmd) {
		case 0x02: {  /* fill rect: color, xy, wh (raw VRAM coords) -> screen */
			int fx = p[1] & 0xffff, fy = (p[1] >> 16) & 0x1ff;
			int fw = p[2] & 0xffff, fh = (p[2] >> 16) & 0x1ff;
#ifdef PC_DX8
			if (g_feedlog) { printf("[feed] FILL raw=(%d,%d %dx%d) color=%06x disp=(%d,%d %dx%d)\n",
			                        fx, fy, fw, fh, c & 0xffffff, g_disp_x, g_disp_y, g_disp_w, g_disp_h); fflush(stdout); }
#endif
			/* The erase may precede both the display disable and the
			 * next mode change. Only pay for one CPU clear per upload. */
			int erase = uploaded_display && covers_scanout(fx, fy, fw, fh);
			g_mask_tile_run = mask_tile_clear(fx, fy, fw, fh, c, ex_regs);
			int stale = clears_written(fx & 0x3f0, fy, ((fw & 1023) + 15) & ~15, fh);
			if (g_mask_tile_run || erase || stale || (gpu.status & (PSX_GPU_STATUS_BLANKING | PSX_GPU_STATUS_RGB24)) || gpu.state.blanked)
				fill_vram_words(fx & 0x3f0, fy, ((fw & 1023) + 15) & ~15, fh, c);
			if (erase) uploaded_display = 0;
			{ extern void xbox_dx8_rt_fill(int, int, int, int, unsigned long);
			  xbox_dx8_rt_fill(fx, fy, fw, fh, col(c)); }   /* mirror the fill into the VRAM-RT (shared) */
			/* Route the clear to the band the FILL itself targets (from fy), not a stale
			 * draw-band -- the fill often precedes the E5 offset, and clearing the wrong band
			 * wipes the persistent background of the displayed front. Map relative to that
			 * band's own base so it lands aligned with the geometry. (Shared PC + NV2A.) */
			{ /* A tall, wide scanout has only one page. Extreme 500 clears
			   * its 640x512 menu as 511 rows plus one. An old movie base
			   * at Y=256 must not send row 511 to a second render target. */
			  int single = sole_scanout() && fx >= gpu.screen.src_x && fy >= gpu.screen.src_y &&
			               fx + fw <= gpu.screen.src_x + gpu.screen.w &&
			               fy + fh <= gpu.screen.src_y + gpu.screen.h;
			  int fdbx = single ? gpu.screen.src_x : disp_base_of(g_base_x, g_nbase_x, fx);
			  int fdby = single ? gpu.screen.src_y : page_base_y(fy, fy + fh - 1);
			  extern void xbox_dx8_set_draw_band(int);
			  xbox_dx8_set_draw_band(fdby >= 128 ? 1 : 0);
			  xbox_dx8_clear_rect((fx - fdbx) * g_img_w_px / g_scr_w + g_px_off,
			                      (fy - fdby - g_crop) * g_img_h_px / g_scr_h + g_py_off,
			                      fw * g_img_w_px / g_scr_w, fh * g_img_h_px / g_scr_h, col(c) & 0xffffffu); }
		} break;

		/* flat poly (3pt). textured (0x24-0x27) drawn flat for now. */
		case 0x20: case 0x21: case 0x22: case 0x23:
			if (g_mask_tile_run) mask_tile_triangle(p);
			tri(c, p[1], c, p[2], c, p[3]);
			break;
		case 0x24: case 0x25: case 0x26: case 0x27: {  /* textured 3pt */
			struct poly_pass pp; int i;
			poly_passes(&pp, c, p[4] >> 16, p[2] >> 16);
			polygon_page(ex_regs, p[4] >> 16);
			for (i = 0; i < pp.n; i++) {
				g_cur_blend = pp.blend[i];
				tri_tex(pp.tex[i], cmd, c, p[1], UVU(p[2]), UVV(p[2]),
				             c, p[3], UVU(p[4]), UVV(p[4]),
				             c, p[5], UVU(p[6]), UVV(p[6]),
				             pgxp_addr_of(&p[1]), pgxp_addr_of(&p[3]), pgxp_addr_of(&p[5]));
			}
		} break;
		/* flat quad (4pt) */
		case 0x28: case 0x29: case 0x2a: case 0x2b:
			tri(c, p[1], c, p[2], c, p[3]);
			tri(c, p[2], c, p[3], c, p[4]);
			break;
		case 0x2c: case 0x2d: case 0x2e: case 0x2f: {  /* textured quad */
			struct poly_pass pp; int i;
			int inset = palette_edge(p);
			poly_passes(&pp, c, p[4] >> 16, p[2] >> 16);
			polygon_page(ex_regs, p[4] >> 16);
			for (i = 0; i < pp.n; i++) {
				int tex = pp.tex[i];
				g_cur_blend = pp.blend[i];
				tri_tex(tex, cmd, c, p[1], UVU(p[2]), UVV(p[2]), c, p[3], UVU(p[4]), UVV(p[4]), c, p[5], UVU(p[6]), UVV(p[6]) - inset,
				        pgxp_addr_of(&p[1]), pgxp_addr_of(&p[3]), pgxp_addr_of(&p[5]));
				tri_tex(tex, cmd, c, p[3], UVU(p[4]), UVV(p[4]), c, p[5], UVU(p[6]), UVV(p[6]) - inset, c, p[7], UVU(p[8]), UVV(p[8]) - inset,
				        pgxp_addr_of(&p[3]), pgxp_addr_of(&p[5]), pgxp_addr_of(&p[7]));
			}
		} break;

		/* gouraud poly (3pt): c0,v0, c1,v1, c2,v2 */
		case 0x30: case 0x31: case 0x32: case 0x33:
			tri(p[0], p[1], p[2], p[3], p[4], p[5]);
			break;
		case 0x34: case 0x35: case 0x36: case 0x37: {  /* gouraud-textured 3pt */
			struct poly_pass pp; int i;
			poly_passes(&pp, c, p[5] >> 16, p[2] >> 16);
			polygon_page(ex_regs, p[5] >> 16);
			for (i = 0; i < pp.n; i++) {
				g_cur_blend = pp.blend[i];
				tri_tex(pp.tex[i], cmd, p[0], p[1], UVU(p[2]), UVV(p[2]), p[3], p[4], UVU(p[5]), UVV(p[5]), p[6], p[7], UVU(p[8]), UVV(p[8]),
				        pgxp_addr_of(&p[1]), pgxp_addr_of(&p[4]), pgxp_addr_of(&p[7]));
			}
		} break;
		/* gouraud quad (4pt): c0,v0,c1,v1,c2,v2,c3,v3 */
		case 0x38: case 0x39: case 0x3a: case 0x3b:
			tri(p[0], p[1], p[2], p[3], p[4], p[5]);
			tri(p[2], p[3], p[4], p[5], p[6], p[7]);
			break;
		case 0x3c: case 0x3d: case 0x3e: case 0x3f: {  /* gouraud-textured quad */
			struct poly_pass pp; int i;
			poly_passes(&pp, c, p[5] >> 16, p[2] >> 16);
			polygon_page(ex_regs, p[5] >> 16);
			for (i = 0; i < pp.n; i++) {
				int tex = pp.tex[i];
				g_cur_blend = pp.blend[i];
				tri_tex(tex, cmd, p[0], p[1], UVU(p[2]), UVV(p[2]), p[3], p[4], UVU(p[5]), UVV(p[5]), p[6], p[7], UVU(p[8]), UVV(p[8]),
				        pgxp_addr_of(&p[1]), pgxp_addr_of(&p[4]), pgxp_addr_of(&p[7]));
				tri_tex(tex, cmd, p[3], p[4], UVU(p[5]), UVV(p[5]), p[6], p[7], UVU(p[8]), UVV(p[8]), p[9], p[10], UVU(p[11]), UVV(p[11]),
				        pgxp_addr_of(&p[4]), pgxp_addr_of(&p[7]), pgxp_addr_of(&p[10]));
			}
		} break;

		/* Lines and polylines. Verify a whole variable-length packet
		 * before submitting any segment, including across DMA splits. */
		case 0x40: case 0x41: case 0x42: case 0x43:
		case 0x44: case 0x45: case 0x46: case 0x47:
			draw_line(p[1], p[2], c, c, 1);
			break;
		case 0x50: case 0x51: case 0x52: case 0x53:
		case 0x54: case 0x55: case 0x56: case 0x57:
			draw_line(p[1], p[3], c, p[2], 1);
			break;
		case 0x48: case 0x49: case 0x4a: case 0x4b:
		case 0x4c: case 0x4d: case 0x4e: case 0x4f: {
			int nv;
			for (nv = 2; ; nv++) {
				if (nv + 1 >= end - p) { cmd = -1; goto done; }
				if ((p[nv + 1] & 0xf000f000) == 0x50005000) break;
			}
			len += (nv - 2);
			for (int j = 1; j < nv; j++)
				draw_line(p[j], p[j + 1], c, c, j + 1 == nv);
		} break;
		case 0x58: case 0x59: case 0x5a: case 0x5b:
		case 0x5c: case 0x5d: case 0x5e: case 0x5f: {
			int nv;
			for (nv = 2; ; nv++) {
				if (nv * 2 >= end - p) { cmd = -1; goto done; }
				if ((p[nv * 2] & 0xf000f000) == 0x50005000) break;
			}
			len += (nv - 2) * 2;
			for (int j = 1; j < nv; j++)
				draw_line(p[2*j - 1], p[2*j + 1], p[2*j - 2], p[2*j], j + 1 == nv);
		} break;

		/* mono rectangles (flat color) */
		case 0x60: case 0x61: case 0x62: case 0x63:  /* variable */
			/* The PS1 library clears an area that is not a multiple of
			 * its fill unit with an opaque tile, after opening the drawing
			 * area to all of VRAM and zeroing the offset and mask. Games
			 * do this before a movie, whose 24-bit rows are wider in words
			 * than the screen before them: Extreme 500 clears 1023 by 511,
			 * Dino Crisis 480 by 511 over its briefing textures. The movie
			 * path reads CPU VRAM, so mirror the exact tile there, without
			 * the width rounding of a GP0(02) fill. */
			if ((c >> 24) == 0x60 && !g_off_x && !g_off_y && !(ex_regs[3] & 0x7ffff) &&
			    (ex_regs[4] & 0x7ffff) == 0x7ffff && !(ex_regs[6] & 3)) {
				int tx = sext11(p[1]), ty0 = sext11(p[1] >> 16);
				int tw = p[2] & 0xffff, th = (p[2] >> 16) & 0xffff;
				if (tx < 0) { tw += tx; tx = 0; }
				if (ty0 < 0) { th += ty0; ty0 = 0; }
				if (tw > 1024 - tx) tw = 1024 - tx;
				if (th > 512 - ty0) th = 512 - ty0;
				if (tw > 0 && th > 0) {
					fill_vram_words(tx, ty0, tw, th, c);
					clears_written(tx, ty0, tw, th);
					if (tx <= g_disp_x && ty0 <= g_disp_y && tx + tw >= g_disp_x + g_disp_w &&
					    ty0 + th >= g_disp_y + g_disp_h) uploaded_display = 0;
				}
			}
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
			sprite_packet(ex_regs[1] & 0x1ffu, p[2] >> 16, c, sext11(p[1]), sext11(p[1] >> 16),
			           p[3] & 0xffff, (p[3] >> 16) & 0xffff, UVU(p[2]), UVV(p[2]));
			break;
		case 0x6c: case 0x6d: case 0x6e: case 0x6f:  /* 1x1 */
			sprite_packet(ex_regs[1] & 0x1ffu, p[2] >> 16, c, sext11(p[1]), sext11(p[1] >> 16),
			           1, 1, UVU(p[2]), UVV(p[2]));
			break;
		case 0x74: case 0x75: case 0x76: case 0x77:  /* 8x8 */
			sprite_packet(ex_regs[1] & 0x1ffu, p[2] >> 16, c, sext11(p[1]), sext11(p[1] >> 16),
			           8, 8, UVU(p[2]), UVV(p[2]));
			break;
		case 0x7c: case 0x7d: case 0x7e: case 0x7f:  /* 16x16 */
			sprite_packet(ex_regs[1] & 0x1ffu, p[2] >> 16, c, sext11(p[1]), sext11(p[1] >> 16),
			           16, 16, UVU(p[2]), UVV(p[2]));
			break;

		case 0xe5:  /* drawing offset (signed 11-bit x, y) */
			g_off_x = sext11(c);
			g_off_y = sext11(c >> 11);
			refresh_geo_base(ex_regs);
			ex_regs[5] = c;
			/* route subsequent draws to the RT for the VRAM buffer they target (the draw
			 * band = the buffer base vy() uses) so the back buffer builds independently of
			 * the displayed front -> double-buffered games stop strobing. (Shared PC + NV2A.) */
			{ extern void xbox_dx8_set_draw_band(int);
			  int by = g_clip_page >= 0 ? g_clip_page : page_base_y(g_off_y, (int)((gpu.ex_regs[3] >> 10) & 511) == g_off_y ? (int)((gpu.ex_regs[4] >> 10) & 511) : -1);
			  xbox_dx8_set_draw_band(by >= 128); }
			break;
		case 0xe1:  /* texpage (used by textured sprites) */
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
			ex_regs[(c >> 24) & 7] = c;   /* E4 ends the drawing area. E6 is mask state. */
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
	XP_ADD(words, p - list);
	/* Only GPUdmaChain supplies more packets. They are complete polygons
	 * with stable screen mode, area and offset. The loop still processes
	 * each texture page, blend mode, mask and vertex in submission order. */
	if (remaining) {
		--remaining;
		list = p = *more++;
		end = list + 1 + cmd_lengths[*list >> 24];
		/* A mode switch before the next flip reapplies scale and
		 * clipping at every list boundary, even for identical polygons. */
		if (g_scale_refreshed) {
			refresh_scale(gpu.screen.w, gpu.screen.h);
			refresh_geo_base(ex_regs);
			area_dirty = 1;
		}
		goto next_packet;
	}
#if defined(PSX_PROFILE) && !defined(PC_DX8)
	gp0_cycles += gp0_stamp() - gp0_start;
#else
	QueryPerformanceCounter(&_t1);
	g_rtime += _t1.QuadPart - _t0.QuadPart;   /* accumulate renderer CPU ticks this frame */
#endif
	*last_cmd = cmd;
#if defined(PSX_PROFILE) && !defined(PC_DX8)
	if (measure_gp0) XP_END(gp0);
#else
	XP_END(gp0);
#endif
	return p - list;
}

int renderer_do_cmd_list(uint32_t *list, int list_len, uint32_t *ex_regs,
                         int *cycles_sum, int *cycles_last, int *last_cmd)
{
	(void)cycles_sum; (void)cycles_last;
	return render_packets(list, list_len, ex_regs, last_cmd, NULL, 0);
}

void renderer_do_polygons(uint32_t *const *packets, int count, uint32_t *ex_regs)
{
	int last_cmd;
	render_packets(packets[0], 1 + cmd_lengths[*packets[0] >> 24], ex_regs,
	               &last_cmd, packets + 1, count - 1);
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
#ifdef PC_DX8
#include "xbox_fmv24.h"
/* The desktop backend still accepts a linear, preconverted image. */
static unsigned short g_fmv24[1024 * 512];
#endif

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
	 * baselines. Centered progressive windows that already omit overscan also re-baseline.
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
	/* tools/pc_harness.py: PS1_TRACE="from-to" turns the flip and primitive traces on
	 * for those emulated frames. */
	{ extern unsigned int pc_frame_tick; static int t0 = -1, t1;
	  if (t0 < 0) { const char *e = getenv("PS1_TRACE"); t0 = t1 = 0; if (e) sscanf(e, "%d-%d", &t0, &t1); }
	  if (t1) g_feedlog = g_primlog = ((int)pc_frame_tick >= t0 && (int)pc_frame_tick <= t1); }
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
	row_copy.valid = 0;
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
	g_flip_inset = inset_window(gpu->screen.h, gpu->screen.y, gpu->screen.vres);
	/* publish the display area (renderer_update_caches uses it to detect 2D writes) */
	if (pending_count) present_uploads(src_x, src_y, w, h);
	observe_page(src_x, src_y, w, h, is_fmv);
	g_disp_x = src_x; g_disp_y = src_y; g_disp_w = w; g_disp_h = h;
	g_page_rows = h;
	if (hidden_page.valid) {
		if (!is_fmv && hidden_page.x == src_x && hidden_page.y == src_y &&
		    hidden_page.w == w && hidden_page.h == gpu->screen.h && gpu->vram) {
			blit_uploaded_page(src_x, src_y);
			hidden_page.valid = 0;
		} else if (is_fmv || hidden_page.w != w || hidden_page.h != gpu->screen.h)
			hidden_page.valid = 0;
	}
	disp_base_add(g_base_x, &g_nbase_x, src_x);   /* learn the framebuffer bases for the screen origin */
	disp_base_add(g_base_y, &g_nbase_y, src_y);
	/* Single-buffer detection: if the display source Y holds steady for a few frames the game
	 * is NOT ping-ponging buffers, so it draws into the buffer it displays -> base the geometry
	 * on the display source (fixes Driver 1's absolute-positioned menu at src_y=256 that off_y=0
	 * mis-maps off-screen). A ping-ponging src (double buffer: Test Drive/Crash/Ape) keeps
	 * singlebuf=0 and the draw-offset base. PS1_DISPBASE=0 reverts for A/B. */
	{
		static int last_sy = -0x7fffffff, srun;
		g_scanout_pingpong = g_scanout_moves >= 2;   /* flipped away and back since the last present */
		g_scanout_moves = 0;
		if (src_y == last_sy && !g_scanout_pingpong) { if (srun < 8) srun++; } else srun = 0;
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
#if defined(PSX_PROFILE) && !defined(PC_DX8)
		{
			unsigned __int64 stop = gp0_stamp();
			if (gp0_last && stop > gp0_last && now.QuadPart > g_frame_t0) {
				unsigned __int64 span = stop - gp0_last;
				double share = gp0_cycles < span ? (double)gp0_cycles / (double)span : 1.0;
				g_rtime = (LONGLONG)(share * (now.QuadPart - g_frame_t0));
			}
			gp0_last = stop;
			gp0_cycles = 0;
		}
#endif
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
			printf("[feed] FLIP src=(%d,%d) %dx%d status=%08x prims=%d crop=%d sy=%.3f img=%dx%d off=(%d,%d) upl=%d raw_h=%d y=%d vres=%d y1=%d y2=%d%s\n",
			       src_x, src_y, w, h, gpu->status, prims, crop, g_sy, g_img_w_px, g_img_h_px, g_px_off, g_py_off, g_upl_count, gpu->screen.h, gpu->screen.y, gpu->screen.vres, gpu->screen.y1, gpu->screen.y2,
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
#ifdef PC_DX8
	/* 24-bit FMV: unpack the displayed RGB24 region and hand it to the backend to present as a
	 * fullscreen image, BYPASSING the band double-buffer (FMVs are pure framebuffer; the band
	 * present would show the wrong/empty band -> black). Registered before present; present draws
	 * it straight to the backbuffer. w is the pixel width; 24-bit data is w*3 bytes/line. */
	if (is_fmv) {
		/* gpulib derives screen.w from display clocks and the dot divisor.
		 * It is already a pixel count. Only src_x is measured in words. */
		int fw = w, fh = h;
		if (fw > 1024) fw = 1024;
		if (fh > 512)  fh = 512;
		fmv24_unpack(gpu->vram, src_x, src_y, fw, fh, g_fmv24, fw * 2);
		{ extern void xbox_dx8_set_fmv(const unsigned short *, int, int);
		  xbox_dx8_set_fmv(g_fmv24, fw, fh); }
	}
	xbox_dx8_present(src_x, src_y, w, h);   /* present this frame, open the next */
#else
	/* CPU VRAM stays stable through the synchronous presentation call. */
	xbox_dx8_present_vram(src_x, src_y, w, h, is_fmv ? gpu->vram : NULL);
#endif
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

int xbox_single_scanout(void) { return sole_scanout(); }
