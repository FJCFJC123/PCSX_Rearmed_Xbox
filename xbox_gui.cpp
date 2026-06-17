/*
 * xbox_gui.cpp - front-end GUI for the PS1-Xbox emulator (RXDK / DX8).
 *
 * Self-contained 2D layer drawn straight to the D3D device (NOT the emulator's
 * batch renderer): flat-colored screen-space quads (DrawPrimitiveUP, XYZRHW +
 * DIFFUSE, alpha-blended) for panels/buttons, and the Xbox native XFONT for all
 * text. Layout is resolution-aware: every rect is computed from the backbuffer
 * W x H, so 640x480 (4:3 SD) and 1280x720 (16:9 HD) both lay out from the same
 * code.
 *
 * Layering: XFONT TextOut is immediate (drawn after its quads onto the surface),
 * so a pop-up that overlaps existing text would let that text bleed through. We
 * therefore render in stacked passes -- main, then (if open) the filter gutter,
 * then (if open) the settings overlay -- each its own quad+text pass on top of
 * the prior, WITHOUT clearing, so later quads cover earlier text.
 *
 * Scaffolding state:
 *   - main screen: 5 settings buttons, filter box, scrollable game list, cover.
 *   - settings buttons -> centered modal overlay (per-category option rows).
 *   - filter -> drop-down "gutter": short scrollable All/0-9/A..Z jump list.
 *   - game list -> scrollable container w/ scrollbar thumb, filtered by the gutter.
 * The game list is seeded with placeholder titles until the directory scan pass
 * replaces them; settings rows are visual/navigable but not yet wired to the core.
 */
#include <xtl.h>
#include <xfont.h>

extern "C" const char *xbox_gui_run(void *device);

/* ---- theme (ARGB) ---- */
#define COL_BG        0xff141a26   /* screen background */
#define COL_PANEL     0xff222b3d   /* panel fill */
#define COL_PANEL_BRD 0xff445273   /* panel border */
#define COL_BTN       0xff2a3650   /* button fill */
#define COL_BTN_BRD   0xff516088   /* button border */
#define COL_FOCUS     0xff35c0ff   /* focused element border/accent */
#define COL_FOCUS_FILL 0xff2d4f6b
#define COL_TEXT      0xffffffff
#define COL_TEXT_DIM  0xffaeb9cc
#define COL_LISTSEL   0xff263247   /* unfocused list selection */
#define COL_DIM       0xb0080c14   /* modal backdrop dim */

typedef struct { int x, y, w, h; } rect_t;

struct guivert { float x, y, z, rhw; D3DCOLOR color; };
#define GUIFVF (D3DFVF_XYZRHW | D3DFVF_DIFFUSE)

static IDirect3DDevice8 *g_dev;
static XFONT            *g_font;
static int               g_w = 640, g_h = 480;
static HANDLE            g_pad;
static int               g_pad_inited;

/* focusable elements on the main screen */
#define N_BTN   5
#define F_FILT  5
#define F_LIST  6
#define N_FOCUS 7
static const char *g_btn_label[N_BTN] =
	{ "System", "Video Settings", "Audio Settings", "Xbox Settings", "Directory Setup" };

/* layout rects, recomputed for the detected resolution */
static rect_t g_frame, g_btn[N_BTN], g_filter, g_list, g_cover, g_title;

/* ---- settings model (per-category option rows) ---- */
enum { ROW_CHOICE, ROW_SLIDER, ROW_ACTION };
struct setrow {
	const char *name;
	int         type;
	const char *const *choices; int nchoices;   /* ROW_CHOICE */
	int         val;                            /* CHOICE: index ; SLIDER: 0..100 */
	const char *disp;                           /* ROW_ACTION display value */
};

static const char *cpu_v[]    = { "Dynarec", "Interpreter" };
static const char *bios_v[]   = { "Real BIOS", "HLE" };
static const char *region_v[] = { "NTSC-U", "NTSC-J", "PAL" };
static const char *onoff_v[]  = { "Off", "On" };
static const char *aspect_v[] = { "4:3", "Stretch", "16:9" };
static const char *interp_v[] = { "None", "Simple", "Gaussian", "Cubic" };
static const char *mem_v[]    = { "64 MB", "128 MB" };
static const char *clock_v[]  = { "Wall-clock", "Audio-driven" };
static const char *sort_v[]   = { "Name", "Recent" };

static setrow sys_rows[] = {
	{ "CPU Core",   ROW_CHOICE, cpu_v,    2, 0, 0 },
	{ "BIOS",       ROW_CHOICE, bios_v,   2, 0, 0 },
	{ "Region",     ROW_CHOICE, region_v, 3, 0, 0 },
	{ "Fast Boot",  ROW_CHOICE, onoff_v,  2, 0, 0 },
};
static setrow vid_rows[] = {
	{ "Aspect Ratio", ROW_CHOICE, aspect_v, 3, 0, 0 },
	{ "Smoothing",    ROW_CHOICE, onoff_v,  2, 0, 0 },
	{ "Dithering",    ROW_CHOICE, onoff_v,  2, 1, 0 },
	{ "Scanlines",    ROW_CHOICE, onoff_v,  2, 0, 0 },
	{ "Show FPS",     ROW_CHOICE, onoff_v,  2, 0, 0 },
};
static setrow aud_rows[] = {
	{ "Volume",        ROW_SLIDER, 0, 0, 80, 0 },
	{ "Reverb",        ROW_CHOICE, onoff_v, 2, 1, 0 },
	{ "Interpolation", ROW_CHOICE, interp_v, 4, 2, 0 },
	{ "XA Audio",      ROW_CHOICE, onoff_v, 2, 1, 0 },
	{ "CD Audio",      ROW_CHOICE, onoff_v, 2, 1, 0 },
	{ "XA Pitch",      ROW_CHOICE, onoff_v, 2, 0, 0 },
};
static setrow xbox_rows[] = {
	{ "Memory Mode",    ROW_CHOICE, mem_v,   2, 1, 0 },
	{ "Master Clock",   ROW_CHOICE, clock_v, 2, 0, 0 },
	{ "Paletted Cache", ROW_CHOICE, onoff_v, 2, 1, 0 },
	{ "Diag Overlay",   ROW_CHOICE, onoff_v, 2, 0, 0 },
	{ "Overscan X",     ROW_SLIDER, 0, 0, 50, 0 },
	{ "Overscan Y",     ROW_SLIDER, 0, 0, 50, 0 },
};
static setrow dir_rows[] = {
	{ "Game Folder",    ROW_ACTION, 0, 0, 0, "D:\\Games" },
	{ "BIOS File",      ROW_ACTION, 0, 0, 0, "SCPH1001.BIN" },
	{ "Rescan Library", ROW_ACTION, 0, 0, 0, "Press A" },
	{ "Sort By",        ROW_CHOICE, sort_v, 2, 0, 0 },
};
struct setcat { const char *title; setrow *rows; int nrows; };
static setcat g_cats[N_BTN] = {
	{ "System Settings", sys_rows,  4 },
	{ "Video Settings",  vid_rows,  5 },
	{ "Audio Settings",  aud_rows,  6 },
	{ "Xbox Settings",   xbox_rows, 6 },
	{ "Directory Setup", dir_rows,  4 },
};

/* ---- game library (placeholder until the directory-scan pass) ---- */
static const char *g_games[] = {
	"Ape Escape", "Castlevania: SOTN", "Crash Bandicoot", "Crash Bandicoot 2",
	"Crash Bash", "Crash Team Racing", "Destruction Derby", "Driver",
	"Final Fantasy VII", "Final Fantasy IX", "Gran Turismo", "Gran Turismo 2",
	"Medievil", "Metal Gear Solid", "Need for Speed III", "Oddworld: Abe",
	"Parappa the Rapper", "Resident Evil 2", "Ridge Racer", "Silent Hill",
	"Spyro the Dragon", "Spyro 2: Ripto", "Tekken 3", "Test Drive Off-Road",
	"Tomb Raider", "Twisted Metal 2", "Vagrant Story", "Wipeout", "Wipeout XL",
	"Xenogears",
};
static const int g_ngames = (int)(sizeof(g_games) / sizeof(g_games[0]));

static int g_view[64];           /* filtered indices into g_games */
static int g_nview;
static int g_active_filter;      /* 0=All, 1=0-9, 2..27 = A..Z */
static int g_sel, g_top;         /* list selection + scroll window top */

/* filter gutter */
#define N_FILT  28               /* All + 0-9 + A..Z */
#define GUT_VIS 7                /* visible gutter rows (short, scrollable) */
static int g_gutter, g_gut_sel, g_gut_top;

/* settings overlay */
static int g_overlay, g_ov_cat, g_ov_sel, g_ov_top;

/* ---- small helpers ---- */
static rect_t R(int x, int y, int w, int h) { rect_t r; r.x = x; r.y = y; r.w = w; r.h = h; return r; }

static const char *uitoa(int v, char *b)         /* 0..999 -> string */
{
	char t[8]; int n = 0, i; char *p = b;
	if (v < 0) { *p++ = '-'; v = -v; }
	if (v == 0) { *p++ = '0'; *p = 0; return b; }
	while (v) { t[n++] = (char)('0' + v % 10); v /= 10; }
	for (i = 0; i < n; i++) p[i] = t[n - 1 - i];
	p[n] = 0;
	return b;
}

static const char *filt_name(int i, char *b)
{
	if (i == 0) return "All Games";
	if (i == 1) return "0 - 9";
	b[0] = (char)('A' + (i - 2)); b[1] = 0;
	return b;
}

static char up1(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

static void rebuild_view(void)
{
	int i;
	g_nview = 0;
	for (i = 0; i < g_ngames && g_nview < (int)(sizeof(g_view)/sizeof(g_view[0])); i++) {
		char c = up1(g_games[i][0]);
		int keep;
		if (g_active_filter == 0)      keep = 1;
		else if (g_active_filter == 1) keep = (c >= '0' && c <= '9');
		else                           keep = (c == (char)('A' + (g_active_filter - 2)));
		if (keep) g_view[g_nview++] = i;
	}
	if (g_sel >= g_nview) g_sel = g_nview > 0 ? g_nview - 1 : 0;
	if (g_top > g_sel)    g_top = g_sel;
}

/* list/overlay geometry shared by render + input so scrolling stays in sync */
static void list_metrics(int *pad, int *rowh, int *vis, int *sbw)
{
	int bb = g_w / 200; if (bb < 2) bb = 2;
	*pad = bb * 2; *rowh = g_h / 18;
	*sbw = g_w / 110; if (*sbw < 6) *sbw = 6;
	*vis = (g_list.h - *pad * 2) / *rowh; if (*vis < 1) *vis = 1;
}
static void ov_metrics(int *ox, int *oy, int *ow, int *oh, int *hh, int *rowh, int *vis)
{
	int w = g_w * 3 / 5, h = g_h * 7 / 10, foot;
	*ow = w; *oh = h; *ox = (g_w - w) / 2; *oy = (g_h - h) / 2;
	*hh = g_h / 9; *rowh = g_h / 15; foot = g_h / 14;
	*vis = (h - *hh - foot) / *rowh; if (*vis < 1) *vis = 1;
}

/* ---- layout (anchored, scales SD<->HD) ---- */
static void gui_layout(int W, int H)
{
	int m    = W / 32;
	g_frame  = R(m, m, W - 2*m, H - 2*m);

	int ins  = W / 24;
	int bgap = W / 36;
	int availw = g_frame.w - 2*ins;
	int bw   = (availw - 2*bgap) / 3;
	int bh   = H / 9;
	int top  = g_frame.y + H / 20;       /* row 1 moved up to free room for the title strip */
	int row2 = top + bh + H / 26;

	int colx0 = g_frame.x + ins;
	int colx1 = colx0 + bw + bgap;
	int colx2 = colx1 + bw + bgap;

	g_btn[0] = R(colx0, top,  bw, bh);       /* System */
	g_btn[1] = R(colx1, top,  bw, bh);       /* Video Settings */
	g_btn[2] = R(colx2, top,  bw, bh);       /* Audio Settings */
	g_btn[3] = R(colx1, row2, bw, bh);       /* Xbox Settings */
	g_btn[4] = R(colx2, row2, bw, bh);       /* Directory Setup */

	/* browser column (filter + list) extends left of the System button so longer
	 * game names have room; right edge stays aligned with System's right edge. */
	int browx = g_frame.x + ins / 2;
	int broww = (colx0 + bw) - browx;
	g_filter = R(browx, row2, broww, H / 14);
	int listy = g_filter.y + g_filter.h + H / 18;
	g_list   = R(browx, listy, broww, g_frame.y + g_frame.h - listy - H/40);

	/* right column: a title strip (full highlighted game name) above the cover */
	int covx = colx1;
	int covw = (colx2 + bw) - colx1;
	int th     = H / 16;
	int titley = row2 + bh + H / 40;
	g_title  = R(covx, titley, covw, th);
	int covy = titley + th + H / 60;
	g_cover  = R(covx, covy, covw, g_frame.y + g_frame.h - covy - H/40);
}

/* spatial neighbors per focus: [0]=Up [1]=Down [2]=Left [3]=Right, -1 = none */
static const int g_nbr[N_FOCUS][4] = {
	/*0 System    */ { -1, F_FILT, -1, 1 },
	/*1 Video     */ { -1, 3,       0, 2 },
	/*2 Audio     */ { -1, 4,       1, -1 },
	/*3 Xbox      */ {  1, -1,  F_FILT, 4 },
	/*4 Directory */ {  2, -1,      3, -1 },
	/*5 filter    */ {  0, F_LIST, -1, 3 },
	/*6 list      */ { F_FILT, -1, -1, -1 },
};

/* ---- primitives ---- */
static void quad(int x, int y, int w, int h, D3DCOLOR c)
{
	if (w <= 0 || h <= 0) return;
	guivert v[4] = {
		{ (float)x,     (float)y,     0.0f, 1.0f, c },
		{ (float)(x+w), (float)y,     0.0f, 1.0f, c },
		{ (float)x,     (float)(y+h), 0.0f, 1.0f, c },
		{ (float)(x+w), (float)(y+h), 0.0f, 1.0f, c },
	};
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(guivert));
}
static void panel(rect_t r, D3DCOLOR fill, D3DCOLOR border, int bw)
{
	quad(r.x, r.y, r.w, r.h, border);
	quad(r.x + bw, r.y + bw, r.w - 2*bw, r.h - 2*bw, fill);
}
static void scrollbar(int x, int y, int w, int h, int total, int vis, int top)
{
	quad(x, y, w, h, COL_BTN);                       /* track */
	if (total <= vis || total <= 0) return;
	int th = h * vis / total; if (th < h / 8) th = h / 8;
	int ty = y + (h - th) * top / (total - vis);
	quad(x, ty, w, th, COL_FOCUS);                   /* thumb */
}
static void label(int x, int y, const char *s, unsigned height, D3DCOLOR c, int center_w)
{
	wchar_t w[160]; int i;
	for (i = 0; s[i] && i < 159; i++) w[i] = (wchar_t)(unsigned char)s[i];
	w[i] = 0;
	g_font->SetTextHeight(height);
	g_font->SetTextColor(c);
	g_font->SetBkColor(0x00000000);
	if (center_w > 0) {
		unsigned tw = 0;
		g_font->GetTextExtent(w, i, &tw);
		x += (center_w - (int)tw) / 2;
	}
	IDirect3DSurface8 *surf = 0;
	if (SUCCEEDED(g_dev->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &surf)) && surf) {
		g_font->TextOut(surf, w, (unsigned)i, x, y);
		surf->Release();
	}
}

/* like label() but truncates with ".." when the text would exceed max_w. Uses a
 * char-count estimate (GetTextExtent under-reports on this font, can't trust it). */
static void label_clip(int x, int y, const char *s, unsigned height, D3DCOLOR c, int max_w)
{
	int charw = (int)height * 72 / 100; if (charw < 1) charw = 1;
	int maxch = max_w / charw; if (maxch < 1) maxch = 1;
	int n = 0; while (s[n]) n++;
	if (n <= maxch) { label(x, y, s, height, c, 0); return; }
	{
		char buf[80]; int k = maxch - 2, i;
		if (k < 1) k = 1; if (k > 76) k = 76;
		for (i = 0; i < k; i++) buf[i] = s[i];
		buf[k] = '.'; buf[k+1] = '.'; buf[k+2] = 0;
		label(x, y, buf, height, c, 0);
	}
}

/* ---- input (edge-detected) ---- */
static void pad_open(void)
{
	if (!g_pad_inited) { XInitDevices(0, NULL); g_pad_inited = 1; }
	if (g_pad == NULL) {
		DWORD present = XGetDevices(XDEVICE_TYPE_GAMEPAD);
		if (present & XDEVICE_PORT0_MASK)
			g_pad = XInputOpen(XDEVICE_TYPE_GAMEPAD, XDEVICE_PORT0, XDEVICE_NO_SLOT, NULL);
	}
}
static void pad_read(WORD *buttons, BYTE *a_btn)
{
	XINPUT_STATE st;
	*buttons = 0; if (a_btn) { int k; for (k = 0; k < 8; k++) a_btn[k] = 0; }
	pad_open();
	if (g_pad == NULL) return;
	if (XInputGetState(g_pad, &st) != ERROR_SUCCESS) { XInputClose(g_pad); g_pad = NULL; return; }
	*buttons = st.Gamepad.wButtons;
	if (a_btn) { a_btn[0] = st.Gamepad.bAnalogButtons[XINPUT_GAMEPAD_A];
	             a_btn[1] = st.Gamepad.bAnalogButtons[XINPUT_GAMEPAD_B]; }
}

/* ===================== render passes ===================== */

/* pass 1: main screen (quads then text), no Present */
static void render_main(int focus)
{
	unsigned fh   = (unsigned)(g_h / 28);
	unsigned fhsm = (unsigned)(g_h / 32);
	int bb = g_w / 200; if (bb < 2) bb = 2;
	int navh = g_cover.h / 5;
	int divy = g_cover.y + g_cover.h - navh;
	int pad, rowh, vis, sbw;
	list_metrics(&pad, &rowh, &vis, &sbw);

	g_dev->Clear(0, NULL, D3DCLEAR_TARGET, COL_BG, 1.0f, 0);
	g_dev->BeginScene();
	g_dev->SetVertexShader(GUIFVF);

	/* outer frame */
	quad(g_frame.x, g_frame.y, g_frame.w, bb, COL_PANEL_BRD);
	quad(g_frame.x, g_frame.y + g_frame.h - bb, g_frame.w, bb, COL_PANEL_BRD);
	quad(g_frame.x, g_frame.y, bb, g_frame.h, COL_PANEL_BRD);
	quad(g_frame.x + g_frame.w - bb, g_frame.y, bb, g_frame.h, COL_PANEL_BRD);

	for (int i = 0; i < N_BTN; i++) {
		int f = (focus == i);
		panel(g_btn[i], f ? COL_FOCUS_FILL : COL_BTN, f ? COL_FOCUS : COL_BTN_BRD, bb);
	}
	panel(g_filter, COL_PANEL, focus == F_FILT ? COL_FOCUS : COL_PANEL_BRD, bb);
	panel(g_list,   COL_PANEL, focus == F_LIST ? COL_FOCUS : COL_PANEL_BRD, bb);
	panel(g_cover,  COL_PANEL, COL_PANEL_BRD, bb);

	/* list selection highlight + scrollbar */
	{
		int lx = g_list.x + pad, ly = g_list.y + pad;
		int lw = g_list.w - pad * 2 - sbw - pad;
		if (g_nview > 0 && g_sel >= g_top && g_sel < g_top + vis)
			quad(lx, ly + (g_sel - g_top) * rowh, lw, rowh,
			     focus == F_LIST ? COL_FOCUS_FILL : COL_LISTSEL);
		scrollbar(g_list.x + g_list.w - pad - sbw, ly, sbw, vis * rowh, g_nview, vis, g_top);
	}

	/* cover cross-bar */
	quad(g_cover.x + bb*2, divy, g_cover.w - bb*4, (bb > 1 ? bb - 1 : 1), COL_PANEL_BRD);

	g_dev->EndScene();

	/* ---- text ---- */
	for (int i = 0; i < N_BTN; i++)
		label(g_btn[i].x, g_btn[i].y + (g_btn[i].h - (int)fh) / 2, g_btn_label[i], fh, COL_TEXT, g_btn[i].w);

	label(g_list.x, g_filter.y + g_filter.h + g_h/120, "Game Directory",
	      (unsigned)(g_h/30), COL_TEXT_DIM, 0);

	/* filter box shows the active filter (or the prompt) */
	{
		char b[16];
		if (g_active_filter == 0)
			label(g_filter.x + g_w/160, g_filter.y + (g_filter.h - (int)fhsm)/2, "Filter...", fhsm, COL_TEXT_DIM, 0);
		else {
			char line[24]; int j = 0; const char *fn = filt_name(g_active_filter, b);
			const char *p = "Filter: "; while (*p) line[j++] = *p++;
			while (*fn) line[j++] = *fn++; line[j] = 0;
			label(g_filter.x + g_w/160, g_filter.y + (g_filter.h - (int)fhsm)/2, line, fhsm, COL_TEXT, 0);
		}
	}

	/* list items (truncated to the box width so long names never bleed) */
	{
		unsigned flist = (unsigned)(g_h / 34);
		int lx = g_list.x + pad + g_w/120, ly = g_list.y + pad;
		int maxw = (g_list.x + g_list.w - pad - sbw - pad) - lx;
		for (int r = 0; r < vis; r++) {
			int vi = g_top + r; if (vi >= g_nview) break;
			D3DCOLOR c = (vi == g_sel && focus == F_LIST) ? COL_TEXT : COL_TEXT_DIM;
			label_clip(lx, ly + r * rowh + (rowh - (int)flist)/2, g_games[g_view[vi]], flist, c, maxw);
		}
		if (g_nview == 0)
			label(lx, ly + (rowh - (int)flist)/2, "(no games)", flist, COL_TEXT_DIM, 0);
	}

	/* full highlighted game name above the cover (so list truncation hides nothing) */
	if (g_nview > 0) {
		const char *gn = g_games[g_view[g_sel]];
		int tfh = g_h / 24, cw = tfh * 3 / 4;
		int n = 0; while (gn[n]) n++;
		int est = n * cw;
		int tx = g_title.x + (g_title.w - est) / 2; if (tx < g_title.x) tx = g_title.x;
		label(tx, g_title.y + (g_title.h - tfh)/2, gn, (unsigned)tfh, COL_TEXT, 0);
	}

	/* cover-art placeholder */
	int arth = g_cover.h - navh;
	label(g_cover.x, g_cover.y + arth/2 - g_h/20, "Cover Art", (unsigned)(g_h/18), COL_TEXT_DIM, g_cover.w);
	label(g_cover.x, g_cover.y + arth/2 + g_h/40, "(stock image when none supplied)", fhsm, COL_TEXT_DIM, g_cover.w);

	/* nav hints: wrapped to two estimate-centered lines (XFONT ~16px floor) */
	{
		int nfh = g_h / 30, cw = nfh * 3 / 4;
		const char *L[2] = { "D-pad: Navigate    A: Select",
		                     "START: Launch    B: Back" };
		int liney = divy + (navh - (2 * nfh + g_h/120)) / 2;
		for (int li = 0; li < 2; li++) {
			int n = 0; while (L[li][n]) n++;
			int est = n * cw;
			int nx = g_cover.x + (g_cover.w - est) / 2;
			if (nx < g_cover.x + g_w/40) nx = g_cover.x + g_w/40;
			label(nx, liney + li * (nfh + g_h/120), L[li], (unsigned)nfh, COL_TEXT_DIM, 0);
		}
	}
}

/* pass 2: filter gutter (dropdown under the filter box) */
static void render_gutter(void)
{
	unsigned fhsm = (unsigned)(g_h / 32);
	int bb = g_w / 200; if (bb < 2) bb = 2;
	int pad = bb * 2;
	int rowh = g_h / 18;
	int sbw = g_w / 110; if (sbw < 6) sbw = 6;
	rect_t gut = R(g_filter.x, g_filter.y + g_filter.h, g_filter.w, GUT_VIS * rowh + pad * 2);

	g_dev->BeginScene();
	g_dev->SetVertexShader(GUIFVF);
	panel(gut, COL_PANEL, COL_FOCUS, bb);
	{
		int gx = gut.x + pad, gy = gut.y + pad;
		int gw = gut.w - pad * 2 - sbw - pad;
		if (g_gut_sel >= g_gut_top && g_gut_sel < g_gut_top + GUT_VIS)
			quad(gx, gy + (g_gut_sel - g_gut_top) * rowh, gw, rowh, COL_FOCUS_FILL);
		scrollbar(gut.x + gut.w - pad - sbw, gy, sbw, GUT_VIS * rowh, N_FILT, GUT_VIS, g_gut_top);
	}
	g_dev->EndScene();

	{
		char b[16];
		int gx = gut.x + pad + g_w/120, gy = gut.y + pad;
		for (int r = 0; r < GUT_VIS; r++) {
			int idx = g_gut_top + r; if (idx >= N_FILT) break;
			D3DCOLOR c = (idx == g_gut_sel) ? COL_TEXT : COL_TEXT_DIM;
			label(gx, gy + r * rowh + (rowh - (int)fhsm)/2, filt_name(idx, b), fhsm, c, 0);
		}
	}
}

/* pass 3: settings overlay (centered modal) */
static void render_overlay(void)
{
	unsigned fhr = (unsigned)(g_h / 26);
	int bb = g_w / 200; if (bb < 2) bb = 2;
	int ox, oy, ow, oh, hh, rowh, vis;
	ov_metrics(&ox, &oy, &ow, &oh, &hh, &rowh, &vis);
	setcat *cat = &g_cats[g_ov_cat];
	int sbw = g_w / 110; if (sbw < 6) sbw = 6;
	int rx = ox + ow/14, rw = ow - ow/7 - sbw - bb*2;
	int ry = oy + hh;
	int vx = rx + rw/2, vw = rw/2;

	g_dev->BeginScene();
	g_dev->SetVertexShader(GUIFVF);
	quad(0, 0, g_w, g_h, COL_DIM);                       /* dim the main screen */
	panel(R(ox, oy, ow, oh), COL_PANEL, COL_FOCUS, bb);
	quad(ox + bb, oy + hh - bb, ow - bb*2, bb, COL_PANEL_BRD);   /* title underline */

	for (int r = 0; r < vis; r++) {
		int idx = g_ov_top + r; if (idx >= cat->nrows) break;
		setrow *row = &cat->rows[idx];
		int yy = ry + r * rowh;
		if (idx == g_ov_sel)
			quad(ox + bb, yy, ow - bb*2, rowh, COL_FOCUS_FILL);
		if (row->type == ROW_SLIDER) {                   /* bar in the value column */
			int bx = vx, by = yy + rowh/2 - rowh/12, bw_ = vw - g_w/24, bh_ = rowh/6;
			quad(bx, by, bw_, bh_, COL_BTN);
			quad(bx, by, bw_ * row->val / 100, bh_, COL_FOCUS);
		}
	}
	scrollbar(ox + ow - bb - sbw - bb, ry, sbw, vis * rowh, cat->nrows, vis, g_ov_top);
	g_dev->EndScene();

	/* ---- text ---- */
	label(ox + ow/14, oy + (hh - (int)fhr)/2, cat->title, fhr, COL_TEXT, 0);
	for (int r = 0; r < vis; r++) {
		int idx = g_ov_top + r; if (idx >= cat->nrows) break;
		setrow *row = &cat->rows[idx];
		int yy = ry + r * rowh + (rowh - (int)fhr)/2;
		D3DCOLOR nc = (idx == g_ov_sel) ? COL_TEXT : COL_TEXT_DIM;
		label(rx, yy, row->name, fhr, nc, 0);
		if (row->type == ROW_CHOICE) {
			char line[48]; int j = 0; const char *v = row->choices[row->val];
			line[j++] = '<'; line[j++] = ' ';
			while (*v && j < 44) line[j++] = *v++;
			line[j++] = ' '; line[j++] = '>'; line[j] = 0;
			label(vx, yy, line, fhr, COL_TEXT, vw);
		} else if (row->type == ROW_ACTION) {
			label(vx, yy, row->disp ? row->disp : "Press A", fhr, COL_TEXT, vw);
		} else { /* slider value number, to the right of the bar */
			char num[8]; uitoa(row->val, num);
			label(vx + vw - g_w/20, yy, num, fhr, COL_TEXT, 0);
		}
	}

	/* footer hint: concise + estimate-centered so it stays inside the panel (the
	 * XFONT floor makes the full legend wider than the overlay otherwise). */
	{
		int ffh = g_h / 32, cw = ffh * 3 / 4;
		const char *f = "Left/Right: Change      B: Back";
		int n = 0; while (f[n]) n++;
		int est = n * cw;
		int fx = ox + (ow - est) / 2; if (fx < ox + ow/20) fx = ox + ow/20;
		label(fx, oy + oh - g_h/15, f, (unsigned)ffh, COL_TEXT_DIM, 0);
	}
}

/* ===================== run loop ===================== */
extern "C" const char *xbox_gui_run(void *device)
{
	g_dev = (IDirect3DDevice8 *)device;
	if (!g_dev) return 0;

	{
		D3DSURFACE_DESC d; IDirect3DSurface8 *bb = 0;
		if (SUCCEEDED(g_dev->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
			bb->GetDesc(&d); g_w = d.Width; g_h = d.Height; bb->Release();
		}
	}
	gui_layout(g_w, g_h);
	rebuild_view();

	if (!g_font) XFONT_OpenDefaultFont(&g_font);

	g_dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	g_dev->SetRenderState(D3DRS_LIGHTING, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	g_dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
	g_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
	g_dev->SetTexture(0, NULL);

	int focus = F_LIST;
	WORD prev = 0xffff;
	BYTE prev_a = 0, prev_b = 0;

	for (;;) {
		WORD btn; BYTE a[8];
		pad_read(&btn, a);
		WORD pressed = (WORD)(btn & ~prev);
		int  up    = (pressed & XINPUT_GAMEPAD_DPAD_UP)    != 0;
		int  down  = (pressed & XINPUT_GAMEPAD_DPAD_DOWN)  != 0;
		int  left  = (pressed & XINPUT_GAMEPAD_DPAD_LEFT)  != 0;
		int  right = (pressed & XINPUT_GAMEPAD_DPAD_RIGHT) != 0;
		int  a_press = (a[0] > 30 && prev_a <= 30);
		int  b_press = (a[1] > 30 && prev_b <= 30) || (pressed & XINPUT_GAMEPAD_BACK);

		if (g_overlay) {
			setcat *cat = &g_cats[g_ov_cat];
			int dummy_o, dummy_y, dummy_w, dummy_h, dummy_hh, dummy_rh, vis;
			ov_metrics(&dummy_o, &dummy_y, &dummy_w, &dummy_h, &dummy_hh, &dummy_rh, &vis);
			if (up   && g_ov_sel > 0)             { g_ov_sel--; if (g_ov_sel < g_ov_top) g_ov_top = g_ov_sel; }
			if (down && g_ov_sel < cat->nrows-1)  { g_ov_sel++; if (g_ov_sel >= g_ov_top + vis) g_ov_top = g_ov_sel - vis + 1; }
			setrow *row = &cat->rows[g_ov_sel];
			if (left) {
				if (row->type == ROW_CHOICE) row->val = (row->val + row->nchoices - 1) % row->nchoices;
				else if (row->type == ROW_SLIDER) { row->val -= 5; if (row->val < 0) row->val = 0; }
			}
			if (right) {
				if (row->type == ROW_CHOICE) row->val = (row->val + 1) % row->nchoices;
				else if (row->type == ROW_SLIDER) { row->val += 5; if (row->val > 100) row->val = 100; }
			}
			if (b_press) g_overlay = 0;
		} else if (g_gutter) {
			if (up   && g_gut_sel > 0)         { g_gut_sel--; if (g_gut_sel < g_gut_top) g_gut_top = g_gut_sel; }
			if (down && g_gut_sel < N_FILT-1)  { g_gut_sel++; if (g_gut_sel >= g_gut_top + GUT_VIS) g_gut_top = g_gut_sel - GUT_VIS + 1; }
			if (a_press) { g_active_filter = g_gut_sel; rebuild_view(); g_gutter = 0; focus = F_LIST; }
			if (b_press) g_gutter = 0;
		} else {
			if (focus == F_LIST) {
				int pad, rowh, vis, sbw; list_metrics(&pad, &rowh, &vis, &sbw);
				if (up)   { if (g_sel > 0) { g_sel--; if (g_sel < g_top) g_top = g_sel; } else focus = F_FILT; }
				if (down) { if (g_sel < g_nview-1) { g_sel++; if (g_sel >= g_top + vis) g_top = g_sel - vis + 1; } }
				if (a_press || (pressed & XINPUT_GAMEPAD_START)) return 0;  /* launch */
			} else if (focus == F_FILT) {
				if (a_press) { g_gutter = 1; g_gut_sel = g_active_filter; g_gut_top = g_gut_sel > GUT_VIS-1 ? g_gut_sel - GUT_VIS + 1 : 0; }
				else {
					int dir = up ? 0 : down ? 1 : left ? 2 : right ? 3 : -1;
					if (dir >= 0 && g_nbr[F_FILT][dir] >= 0) focus = g_nbr[F_FILT][dir];
				}
				if (pressed & XINPUT_GAMEPAD_START) return 0;
			} else { /* settings buttons */
				if (a_press) { g_overlay = 1; g_ov_cat = focus; g_ov_sel = 0; g_ov_top = 0; }
				else {
					int dir = up ? 0 : down ? 1 : left ? 2 : right ? 3 : -1;
					if (dir >= 0 && g_nbr[focus][dir] >= 0) focus = g_nbr[focus][dir];
				}
				if (pressed & XINPUT_GAMEPAD_START) return 0;
			}
		}

		render_main(focus);
		if (g_gutter)  render_gutter();
		if (g_overlay) render_overlay();
		g_dev->Present(NULL, NULL, NULL, NULL);

		prev = btn; prev_a = a[0]; prev_b = a[1];
	}
}
