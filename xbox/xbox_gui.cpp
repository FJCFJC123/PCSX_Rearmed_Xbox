/*
 * xbox_gui.cpp - front-end GUI for the PS1-Xbox emulator (RXDK / DX8).
 *
 * Resolution-aware front end. Each layer draws its panels, buttons and
 * atlas text before the next layer. Warm relaunch reloads the textures.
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
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include "xbox_gui_settings.h"
#include "xbox_fan.h"
#include "xbox_ftp.h"
#include "xbox_paths.h"
#include "xbox_pgxp.h"          /* PGXP_GEOMETRY (mode-gating constants) */

extern "C" int  xbox_disc_serial(const char *path, char *out);   /* SLUS-00214 etc. */
extern "C" unsigned char *xbox_cover_decode(const char *path, int *w, int *h);  /* RGBA (stb) */
extern "C" void xbox_cover_free(unsigned char *px);
extern "C" int  xbox_dx8_ram_mb(void);   /* console RAM: gate PGXP Memory/Full to 128MB */

/* SPIKE (cd-loading): raw physical-disc probe; results shown in the list header */
extern "C" void xbox_physcd_run(void);
extern "C" unsigned int xbox_physcd_open, xbox_physcd_toc, xbox_physcd_ntrk,
                        xbox_physcd_read, xbox_physcd_xfer, xbox_physcd_sec0;

extern "C" const char *xbox_gui_run(void *device);

/* GUI audio (xbox_gui_audio.c) */
extern "C" void xbox_gui_audio_init(void);
extern "C" void xbox_gui_audio_sfx(int id);     /* 0 move, 1 confirm, 2 back */
extern "C" void xbox_gui_audio_pump(void);
extern "C" void xbox_gui_audio_shutdown(void);
#define SFX_MOVE 0
#define SFX_CONFIRM 1
#define SFX_BACK 2

/* settings the boot path / audio wire read; defaults match the old hardcoded config */
extern "C" { xbox_gui_settings_t g_gui_settings =
	{ 0, 0, 0, 0, 0, 100, 1, 1, 0, /*xa*/1, /*cdda*/1, /*hw_spu*/0,
	  /*clock: always wall-clock*/0, /*diag*/0, /*chd_live: always live*/1, /*gui_sfx*/0 }; }

/* ---- theme (ARGB) ---- */
#define COL_BG        0xff141a26   /* screen background */
#define COL_PANEL     0xff222b3d   /* panel fill */
#define COL_PANEL_BRD 0xff445273   /* panel border */
#define COL_BTN       0xff2a3650   /* button fill */
#define COL_BTN_BRD   0xff516088   /* button border */
#define COL_FOCUS     0xff35c0ff   /* focused element border/accent */
#define COL_FOCUS_FILL 0xff2d4f6b
#define COL_TEXT      0xffffffff
#define COL_TEXT_DIM  0xffffffff   /* unified: all GUI text is a single white */
#define COL_LISTSEL   0xff263247   /* unfocused list selection */
#define COL_GLOW      0xff7dff3a   /* Xbox-green focus halo on highlightable fields */
#define COL_DIM       0xb0080c14   /* modal backdrop dim */

typedef struct { int x, y, w, h; } rect_t;

struct guivert { float x, y, z, rhw; D3DCOLOR color; };
#define GUIFVF (D3DFVF_XYZRHW | D3DFVF_DIFFUSE)

static IDirect3DDevice8 *g_dev;
static XFONT            *g_font;
static long              g_font_hr = 1;   /* DIAG: XFONT_OpenDefaultFont result (1=not called yet) */
static int               g_w = 640, g_h = 480;
static HANDLE            g_pad;
static int               g_pad_inited;
#ifdef PSX_PROFILE
extern "C" void xbox_profile_take_pad(HANDLE pad);
#ifdef XP_COMBINED
#include "xbox_profile.h"
#endif
#endif

/* GUI textures (Xbox "blade" art): whole-element bitmaps; frames are hollow
 * (transparent center). Loaded from D:\gui\*.dds; flat-quad fallback if absent. */
struct guitex { IDirect3DTexture8 *t; int w, h; };
static guitex g_tx_outer, g_tx_filter, g_tx_cover, g_tx_dir, g_tx_title, g_tx_btn[3];
#define XBOX_EMU_VERSION "PCSXRearmedXbox V0.3 BETA 2"
static guitex g_tx_filter_h, g_tx_dir_h;   /* on-hover (focused) versions of filter + list */
static int    g_tex_loaded;

/* focusable elements on the main screen */
#define N_BTN   5
#define F_FILT  5
#define F_LIST  6
#define F_EXIT  7   /* small "Exit to Dashboard" button on the status line */
#define N_FOCUS 8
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

static const char *speed_v[]  = { "Normal", "1.25x", "1.5x", "1.67x", "PCSX 57%" };
static const char *cpu_v[]    = { "Dynarec", "Interpreter" };
static const char *bios_v[]   = { "Real BIOS", "HLE" };
static const char *region_v[] = { "NTSC-U", "NTSC-J", "PAL" };
static const char *onoff_v[]  = { "Off", "On" };
static const char *aspect_v[] = { "4:3", "Stretch", "16:9" };
static const char *interp_v[] = { "None", "Simple", "Gaussian", "Cubic" };
static const char *mem_v[]    = { "64 MB", "128 MB" };
static const char *sort_v[]   = { "Name", "Recent" };
static const char *pgxp_v[]   = { "Off", "Geometry", "Memory", "Full" };
static const char *res_v[]    = { "480 (SD)", "720p", "1080i" };  /* output resolution */
static const char *tap_v[]    = { "Off", "Port 1", "Port 2" };    /* PS1 port holding the multitap */

/* Row indices: keep in step with the vid_rows / xbox_rows tables below. */
enum { VID_ASPECT_ROW, VID_RES_ROW, VID_PGXP_ROW, VID_SCAN_ROW, VID_FPS_ROW, VID_DEBUG_ROW };
enum { XBOX_FTP_ROW, XBOX_FAN_ROW, XBOX_SFX_ROW };
static int g_is128;   /* set in xbox_gui_run from GlobalMemoryStatus */

static setrow sys_rows[] = {
	{ "CPU Core",   ROW_CHOICE, cpu_v,    2, 0, 0 },
	{ "BIOS",       ROW_CHOICE, bios_v,   2, 0, 0 },
	{ "Region",     ROW_CHOICE, region_v, 3, 0, 0 },
	{ "Fast Boot",  ROW_CHOICE, onoff_v,  2, 0, 0 },
	{ "PS1 CPU",    ROW_CHOICE, speed_v, sizeof(speed_v)/sizeof(speed_v[0]), 0, 0 },
	{ "Multitap",   ROW_CHOICE, tap_v,    3, 0, 0 },
};
static setrow vid_rows[] = {
	{ "Aspect Ratio", ROW_CHOICE, aspect_v, 3, 0, 0 },   /* VID_ASPECT_ROW */
	{ "Resolution",   ROW_CHOICE, res_v,    3, 0, 0 },   /* VID_RES_ROW */
	{ "PGXP",         ROW_CHOICE, pgxp_v,   4, 0, 0 },   /* VID_PGXP_ROW */
	{ "Scanlines",    ROW_CHOICE, onoff_v,  2, 0, 0 },   /* VID_SCAN_ROW */
	{ "Show FPS",     ROW_CHOICE, onoff_v,  2, 0, 0 },   /* VID_FPS_ROW */
	{ "Debug Overlay",ROW_CHOICE, onoff_v,  2, 0, 0 },   /* VID_DEBUG_ROW */
};
static setrow aud_rows[] = {
	{ "Volume",        ROW_SLIDER, 0, 0, 100, 0 },
	{ "Reverb",        ROW_CHOICE, onoff_v, 2, 1, 0 },
	{ "Interpolation", ROW_CHOICE, interp_v, 4, 1, 0 },
	{ "XA Audio",      ROW_CHOICE, onoff_v, 2, 1, 0 },
	{ "CD Audio",      ROW_CHOICE, onoff_v, 2, 1, 0 },
	{ "XA Pitch",      ROW_CHOICE, onoff_v, 2, 0, 0 },
	{ "HW SPU",        ROW_CHOICE, onoff_v, 2, 0, 0 },   /* hardware-SPU prototype (branch hard-spu) */
};
static setrow xbox_rows[] = {
	{ "FTP",          ROW_CHOICE, onoff_v, 2, 0, 0 },          /* XBOX_FTP_ROW */
	{ "Fan Override", ROW_SLIDER, 0, 0, FAN_AUTO, 0 },         /* XBOX_FAN_ROW */
	{ "GUI Sound",    ROW_CHOICE, onoff_v, 2, 1, 0 },          /* XBOX_SFX_ROW */
};

/* Intentionally unsaved. Each game starts under system control unless
 * a preset was chosen for that launch. */
extern "C" int xbox_gui_fan_target(void) { return xbox_rows[XBOX_FAN_ROW].val; }
static setrow dir_rows[] = {
	{ "Game Folder",    ROW_ACTION, 0, 0, 0, "D:" },
	{ "Cover Folder",   ROW_ACTION, 0, 0, 0, "D:\\covers" },
	{ "BIOS File",      ROW_ACTION, 0, 0, 0, "D:\\SCPH1001.BIN" },
	{ "Rescan Library", ROW_ACTION, 0, 0, 0, "Press A" },
	{ "Test Disc Drive",ROW_ACTION, 0, 0, 0, "Off" },   /* SPIKE: physical-CD probe toggle */
};
struct setcat { const char *title; setrow *rows; int nrows; };
static setcat g_cats[N_BTN] = {
	{ "System Settings", sys_rows,  sizeof(sys_rows)/sizeof(sys_rows[0]) },
	{ "Video Settings",  vid_rows,  sizeof(vid_rows)/sizeof(vid_rows[0]) },
	{ "Audio Settings",  aud_rows,  7 },
	{ "Xbox Settings",   xbox_rows, sizeof(xbox_rows)/sizeof(xbox_rows[0]) },
	{ "Directory Setup", dir_rows,  5 },
};

/* ---- game library (scanned from the configured ROM folder) ---- */
#define MAX_GAMES 512
static char g_game_name[MAX_GAMES][48];   /* display title (filename, no extension) */
static char g_game_path[MAX_GAMES][160];  /* full path passed to the boot path */
static int  g_ngames;

static int g_view[MAX_GAMES];    /* filtered indices into g_game_name */
static int g_nview;
static int g_active_filter;      /* 0=All, 1=0-9, 2..27 = A..Z */
static int g_sel, g_top;         /* list selection + scroll window top */
static char g_game_serial[MAX_GAMES][16];  /* disc serial, read lazily ("" = unread/none) */

/* cover art for the highlighted game (loaded via D3DX, debounced on scroll) */
static guitex g_cover_img;       /* declared after guitex; see below */
static int  g_cover_for  = -2;   /* game index the loaded cover belongs to */
static int  g_cover_want = -2;   /* selection we intend to load */
static int  g_cover_delay;       /* frames until we load (lets fast scroll settle) */

/* filter gutter */
#define N_FILT  28               /* All + 0-9 + A..Z */
#define GUT_VIS 7                /* visible gutter rows (short, scrollable) */
static int g_gutter, g_gut_sel, g_gut_top;

/* settings overlay */
static int g_overlay, g_ov_cat, g_ov_sel, g_ov_top;
static int g_dvd_diag;   /* SPIKE: physical-CD probe overlay on/off (Directory Setup > Test Disc Drive) */

/* folder/file picker (opened from Directory Setup rows) */
#define PICK_MAX 64
static int  g_pick, g_pick_target, g_pick_file;   /* target: 0 roms,1 covers,2 bios */
static char g_pick_dir[128];                        /* "" = drive-root list */
static char g_pick_names[PICK_MAX][43];
static int  g_pick_isdir[PICK_MAX];
static int  g_pick_n, g_pick_sel, g_pick_top;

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
	for (i = 0; i < g_ngames && g_nview < MAX_GAMES; i++) {
		char c = up1(g_game_name[i][0]);
		int keep;
		if (g_active_filter == 0)      keep = 1;
		else if (g_active_filter == 1) keep = (c >= '0' && c <= '9');
		else                           keep = (c == (char)('A' + (g_active_filter - 2)));
		if (keep) g_view[g_nview++] = i;
	}
	if (g_sel >= g_nview) g_sel = g_nview > 0 ? g_nview - 1 : 0;
	if (g_top > g_sel)    g_top = g_sel;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* seed the option rows from persisted config (g_gui_settings) + show live paths */
static void gui_load_settings(void)
{
	sys_rows[0].val = clampi(g_gui_settings.cpu_interp, 0, 1);
	sys_rows[1].val = clampi(g_gui_settings.use_hle,    0, 1);
	sys_rows[2].val = clampi(g_gui_settings.region,     0, 2);
	sys_rows[3].val = clampi(g_gui_settings.fast_boot,  0, 1);
	sys_rows[4].val = 0;   /* timing changes never carry over to a new launch */
	sys_rows[5].val = clampi(g_gui_settings.multitap,   0, 2);
	aud_rows[0].val = clampi(g_gui_settings.volume,     0, 100);
	aud_rows[1].val = clampi(g_gui_settings.reverb,     0, 1);
	aud_rows[2].val = clampi(g_gui_settings.interp,     0, 3);
	aud_rows[3].val = clampi(g_gui_settings.xa_audio,   0, 1);
	aud_rows[4].val = clampi(g_gui_settings.cd_audio,   0, 1);
	aud_rows[5].val = clampi(g_gui_settings.xa_pitch,   0, 1);
	aud_rows[6].val = clampi(g_gui_settings.hw_spu,     0, 1);
	vid_rows[VID_DEBUG_ROW].val = xbox_debug_overlay_enabled();
	xbox_rows[XBOX_SFX_ROW].val = clampi(g_gui_settings.gui_sfx, 0, 1);
	xbox_rows[XBOX_FTP_ROW].val = g_gui_settings.ftp_enabled == 1;
	vid_rows[VID_ASPECT_ROW].val = clampi(g_gui_settings.aspect, 0, 2);   /* aspect ratio */
	vid_rows[VID_PGXP_ROW].val   = clampi(g_gui_settings.pgxp,   0, 3);   /* PGXP mode */
	vid_rows[VID_SCAN_ROW].val   = g_gui_settings.scanlines == 1;
	vid_rows[VID_FPS_ROW].val    = g_gui_settings.show_fps == 1;
	vid_rows[VID_RES_ROW].val = clampi(g_gui_settings.video_mode, 0, g_is128 ? 2 : 1); /* 64MB: up to 720p */
	vid_rows[VID_RES_ROW].nchoices = g_is128 ? 3 : 2;   /* 64MB: 480/720p only (1080i needs 128MB) */
	/* Memory/Full need the 128MB upper-bank RAM shadow -> on a 64MB console only
	 * offer Off/Geometry (the boot path also clamps, this just hides the choices). */
	if (xbox_dx8_ram_mb() < 96) {
		vid_rows[VID_PGXP_ROW].nchoices = 2;
		if (vid_rows[VID_PGXP_ROW].val > PGXP_GEOMETRY) vid_rows[VID_PGXP_ROW].val = PGXP_GEOMETRY;
	} else {
		vid_rows[VID_PGXP_ROW].nchoices = 4;
	}
	dir_rows[0].disp = g_path_roms;
	dir_rows[1].disp = g_path_covers;
	dir_rows[2].disp = g_path_bios;
}

/* snapshot the chosen settings into g_gui_settings + persist to ps1emu.cfg */
static void gui_commit_settings(void)
{
	g_gui_settings.valid      = 1;
	g_gui_settings.cpu_interp = sys_rows[0].val;   /* CPU Core */
	g_gui_settings.use_hle    = sys_rows[1].val;   /* BIOS */
	g_gui_settings.region     = sys_rows[2].val;   /* Region */
	g_gui_settings.fast_boot  = sys_rows[3].val;   /* Fast Boot */
	g_gui_settings.cpu_speed  = sys_rows[0].val ? 0 : sys_rows[4].val;
	g_gui_settings.multitap   = sys_rows[5].val;   /* Multitap: off / port 1 / port 2 */
	g_gui_settings.volume     = aud_rows[0].val;   /* Volume 0..100 */
	g_gui_settings.reverb     = aud_rows[1].val;   /* Reverb */
	g_gui_settings.interp     = aud_rows[2].val;   /* Interpolation */
	g_gui_settings.xa_audio   = aud_rows[3].val;   /* XA Audio */
	g_gui_settings.cd_audio   = aud_rows[4].val;   /* CD Audio */
	g_gui_settings.xa_pitch   = aud_rows[5].val;   /* XA Pitch */
	g_gui_settings.hw_spu     = aud_rows[6].val;   /* HW SPU prototype */
	g_gui_settings.master_clock = 0;   /* always wall-clock (option removed) */
	g_gui_settings.diag_overlay = vid_rows[VID_DEBUG_ROW].val;
#ifdef XP_GENERAL
	/* A previous debug selection must not leave a hidden mode override. */
	if (!xbox_debug_overlay_enabled()) xp_run_mode = 2;
#endif
	g_gui_settings.chd_live     = 1;   /* always live decode (option removed) */
	g_gui_settings.gui_sfx      = xbox_rows[XBOX_SFX_ROW].val;
	g_gui_settings.aspect       = vid_rows[VID_ASPECT_ROW].val;   /* 4:3 / Stretch / 16:9 */
	g_gui_settings.pgxp         = vid_rows[VID_PGXP_ROW].val;
	g_gui_settings.scanlines    = vid_rows[VID_SCAN_ROW].val;
	g_gui_settings.show_fps     = vid_rows[VID_FPS_ROW].val;
	g_gui_settings.video_mode   = clampi(vid_rows[VID_RES_ROW].val, 0, g_is128 ? 2 : 1);  /* 64MB: up to 720p */
	xbox_config_save();
}

/* case-insensitive compare (<0,0,>0) for sorting/dedupe */
static int ci_cmp(const char *a, const char *b)
{
	for (; *a && *b; a++, b++) {
		char x = *a, y = *b;
		if (x >= 'a' && x <= 'z') x -= 32;
		if (y >= 'a' && y <= 'z') y -= 32;
		if (x != y) return (int)(unsigned char)x - (int)(unsigned char)y;
	}
	return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

/* case-insensitive compare of the first n chars (0 == equal prefix) */
static int ci_cmp_n(const char *a, const char *b, int n)
{
	int i;
	for (i = 0; i < n; i++) {
		char x = a[i], y = b[i];
		if (x >= 'a' && x <= 'z') x -= 32;
		if (y >= 'a' && y <= 'z') y -= 32;
		if (x != y) return (int)(unsigned char)x - (int)(unsigned char)y;
		if (!x) break;
	}
	return 0;
}

/* ---- multi-track .cue handling ----
 * A multi-track PS1 rip is one .cue plus several track image files
 * (e.g. "Game (Track 01).bin", "Game (Track 02).bin", ...). Only the .cue is
 * worth listing; the referenced tracks must not appear as separate games.
 * While scanning .cue files we record every FILE "..." they reference here,
 * then skip those names when scanning the raw image extensions. */
#define MAX_CLAIMED 1024
static char g_claimed[MAX_CLAIMED][96];
static int  g_nclaimed;

/* basename of a (possibly path-qualified) cue FILE entry into out[cap] */
static void path_basename(const char *p, char *out, int cap)
{
	const char *b = p, *s;
	for (s = p; *s; s++) if (*s == '/' || *s == '\\') b = s + 1;
	strncpy(out, b, cap - 1); out[cap - 1] = 0;
}

static int is_claimed(const char *fname)
{
	int i;
	for (i = 0; i < g_nclaimed; i++)
		if (!ci_cmp(g_claimed[i], fname)) return 1;
	return 0;
}

/* parse a .cue's FILE "..." lines and claim each referenced track file.
 * Reads via Win32 (CreateFile/ReadFile) -- the RXDK CRT fopen does not work
 * for the ROM volumes on Xbox; the rest of the GUI reads files the same way. */
static void cue_claim_files(const char *dir, const char *cuefname)
{
	char path[260], name[256], bn[96];
	HANDLE f;
	DWORD sz, rd = 0;
	char *buf, *p, *end, *s;
	sprintf(path, "%s\\%s", dir, cuefname);
	f = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) return;
	sz = GetFileSize(f, NULL);
	if (sz == 0 || sz == INVALID_FILE_SIZE) { CloseHandle(f); return; }
	buf = (char *)malloc(sz + 1);
	if (!buf) { CloseHandle(f); return; }
	if (!ReadFile(f, buf, sz, &rd, NULL)) rd = 0;
	CloseHandle(f);
	buf[rd] = 0;

	p = buf; end = buf + rd;
	while (p < end) {                                   /* walk the buffer line by line */
		char *line = p, *q, *a, *nstart, *nend;
		int len;
		while (p < end && *p != '\n') p++;
		q = p;                                          /* end of line content */
		if (p < end) p++;                               /* step past '\n' for next iter */
		if (q > line && q[-1] == '\r') q--;             /* trim trailing CR */
		*q = 0;
		s = line;
		while (*s == ' ' || *s == '\t') s++;
		if (ci_cmp_n(s, "FILE", 4) != 0) continue;      /* only FILE lines */
		/* extract the name manually (no sscanf scanset): "quoted name" or bare token */
		a = s + 4;
		while (*a == ' ' || *a == '\t') a++;
		if (*a == '"') {
			nstart = ++a;
			while (*a && *a != '"') a++;
			nend = a;
		} else {
			nstart = a;
			while (*a && *a != ' ' && *a != '\t') a++;
			nend = a;
		}
		len = (int)(nend - nstart);
		if (len <= 0 || len >= (int)sizeof(name)) continue;
		memcpy(name, nstart, len); name[len] = 0;
		path_basename(name, bn, sizeof(bn));
		if (g_nclaimed < MAX_CLAIMED && !is_claimed(bn))
			strcpy(g_claimed[g_nclaimed++], bn);
	}
	free(buf);
}

static void add_game(const char *dir, const char *fname)
{
	char base[48]; int i, L, dot = -1;
	if (g_ngames >= MAX_GAMES) return;
	if (strlen(dir) + 1 + strlen(fname) >= sizeof(g_game_path[0])) return;
	for (i = 0; fname[i]; i++) if (fname[i] == '.') dot = i;
	L = (dot >= 0) ? dot : i;  if (L > 47) L = 47;
	for (i = 0; i < L; i++) base[i] = fname[i];
	base[L] = 0;
	if (!ci_cmp(fname, "SCPH1001.BIN")) return;          /* skip the BIOS */
	for (i = 0; i < g_ngames; i++)                        /* dedupe .cue/.bin pairs by title */
		if (!ci_cmp(g_game_name[i], base)) return;
	strncpy(g_game_name[g_ngames], base, 47); g_game_name[g_ngames][47] = 0;
	sprintf(g_game_path[g_ngames], "%s\\%s", dir, fname);
	g_ngames++;
}

static void scan_ext(const char *dir, const char *ext)
{
	char pat[200]; WIN32_FIND_DATA fd; HANDLE h;
	sprintf(pat, "%s\\%s", dir, ext);
	h = FindFirstFile(pat, &fd);
	if (h == INVALID_HANDLE_VALUE) return;
	do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !is_claimed(fd.cFileName)) add_game(dir, fd.cFileName); }
	while (FindNextFile(h, &fd));
	FindClose(h);
}

/* scan all .cue files: list each as one game and claim the track files it
 * references, so multi-track rips collapse to a single library entry */
static void scan_cues(const char *dir)
{
	char pat[200]; WIN32_FIND_DATA fd; HANDLE h;
	sprintf(pat, "%s\\*.cue", dir);
	h = FindFirstFile(pat, &fd);
	if (h == INVALID_HANDLE_VALUE) return;
	do {
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
			cue_claim_files(dir, fd.cFileName);
			add_game(dir, fd.cFileName);
		}
	} while (FindNextFile(h, &fd));
	FindClose(h);
}

/* scan the configured ROM folder into the library (.cue first so the track
 * files it references are claimed and skipped by the raw-image passes) */
static void scan_games(void)
{
	int i, j;
	g_ngames = 0;
	g_nclaimed = 0;
	/* The sorted indices can change and new art can arrive via FTP. */
	memset(g_game_serial, 0, sizeof(g_game_serial));
	g_cover_for = g_cover_want = -2;
	scan_cues(g_path_roms);
	scan_ext(g_path_roms, "*.bin");
	scan_ext(g_path_roms, "*.img");
	scan_ext(g_path_roms, "*.iso");
	scan_ext(g_path_roms, "*.chd");
	scan_ext(g_path_roms, "*.pbp");
	for (i = 0; i < g_ngames - 1; i++)                   /* selection sort by title */
		for (j = i + 1; j < g_ngames; j++)
			if (ci_cmp(g_game_name[j], g_game_name[i]) < 0) {
				char tn[48], tp[160];
				strcpy(tn, g_game_name[i]); strcpy(g_game_name[i], g_game_name[j]); strcpy(g_game_name[j], tn);
				strcpy(tp, g_game_path[i]); strcpy(g_game_path[i], g_game_path[j]); strcpy(g_game_path[j], tp);
			}
	g_sel = g_top = 0;
	g_active_filter = 0;
	rebuild_view();
}

/* commit settings, then hand the caller the highlighted game's path (NULL when the
 * library is empty -> caller falls back to scanning D:\ for an ISO-test disc). */
static const char *launch_sel(void)
{
	xbox_ftp_stop();
	gui_commit_settings();
	xbox_gui_audio_shutdown();   /* release the menu's DSound so the emulator can create its own */
	return g_nview > 0 ? g_game_path[g_view[g_sel]] : 0;
}

/* list/overlay geometry shared by render + input so scrolling stays in sync */
static void list_metrics(int *pad, int *rowh, int *vis, int *sbw)
{
	*pad = g_w / 40;                     /* inset clears the directory-frame texture border */
	*rowh = g_h / 18;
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
	int m    = W / 26;                   /* content margin: even gap inside the full-screen blade */
	g_frame  = R(m, m, W - 2*m, H - 2*m);

	int ins  = W / 20;                   /* inset from frame; keeps buttons clear of the border glow */
	int bgap = W / 64;                   /* tighter gaps -> wider buttons so labels fit the art */
	int availw = g_frame.w - 2*ins;
	int bw   = (availw - 2*bgap) / 3;
	int bh   = H / 10;                   /* a touch taller */
	int top  = g_frame.y + H / 22;
	int row2 = top + bh + H / 24;

	int colx0 = g_frame.x + ins;
	int colx1 = colx0 + bw + bgap;
	int colx2 = colx1 + bw + bgap;

	g_btn[0] = R(colx0, top,  bw, bh);       /* System */
	g_btn[1] = R(colx1, top,  bw, bh);       /* Video Settings */
	g_btn[2] = R(colx2, top,  bw, bh);       /* Audio Settings */
	g_btn[3] = R(colx1, row2, bw, bh);       /* Xbox Settings */
	g_btn[4] = R(colx2, row2, bw, bh);       /* Directory Setup */

	int botm  = H / 14;
	int browx = colx0;

	/* right column: a SQUARE cover anchored to the right inset (System..Audio right
	 * edge), grown up into the space freed by the removed title strip and down to
	 * the bottom clearance. Its height defines the square's side. */
	int coverbot = g_frame.y + g_frame.h - botm;
	int covertop = row2 + bh + H / 40;          /* just below the second button row */
	int covside  = coverbot - covertop;
	g_cover = R((colx2 + bw) - covside, covertop, covside, covside);
	g_title = R(0, 0, 0, 0);                     /* title strip removed */

	/* browser column: filter stays compact; the game list widens to fill everything
	 * left of the cover so long names have room. */
	g_filter = R(browx, row2, bw, H / 15);
	int listy = g_filter.y + g_filter.h + H / 12;   /* room for the "Game Directory" header */
	int listw = (g_cover.x - W / 40) - browx;
	g_list   = R(browx, listy, listw, coverbot - listy);
}

/* spatial neighbors per focus: [0]=Up [1]=Down [2]=Left [3]=Right, -1 = none */
static const int g_nbr[N_FOCUS][4] = {
	/*0 System    */ { -1, F_FILT, -1, 1 },
	/*1 Video     */ { -1, 3,       0, 2 },
	/*2 Audio     */ { -1, 4,       1, -1 },
	/*3 Xbox      */ {  1, -1,  F_FILT, 4 },
	/*4 Directory */ {  2, -1,      3, -1 },
	/*5 filter    */ {  0, F_LIST, -1, 3 },
	/*6 list      */ { F_FILT, -1, -1, F_EXIT },
	/*7 exit      */ { F_LIST, -1, F_LIST, -1 },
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
	/* reset to flat diffuse-color mode: quad_tex() leaves the stage sampling a
	 * texture, which would otherwise bleed into every solid quad after it. */
	g_dev->SetTexture(0, NULL);
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP,   D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAOP,   D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
	g_dev->SetVertexShader(GUIFVF);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(guivert));
}
static void panel(rect_t r, D3DCOLOR fill, D3DCOLOR border, int bw)
{
	quad(r.x, r.y, r.w, r.h, border);
	quad(r.x + bw, r.y + bw, r.w - 2*bw, r.h - 2*bw, fill);
}

/* quarter-circle triangle fan (screen space, y-down) for rounded corners */
static void corner_fan(int cx, int cy, int rad, int a0, int a1, D3DCOLOR c)
{
	guivert v[10]; int seg = 6, i;
	if (rad < 1) return;
	v[0].x = (float)cx; v[0].y = (float)cy; v[0].z = 0; v[0].rhw = 1; v[0].color = c;
	for (i = 0; i <= seg; i++) {
		float a = (a0 + (a1 - a0) * (float)i / seg) * 3.14159265f / 180.0f;
		v[i+1].x = cx + cosf(a) * rad; v[i+1].y = cy + sinf(a) * rad;
		v[i+1].z = 0; v[i+1].rhw = 1; v[i+1].color = c;
	}
	g_dev->SetTexture(0, NULL);
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP,   D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAOP,   D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
	g_dev->SetVertexShader(GUIFVF);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLEFAN, seg, v, sizeof(guivert));
}

/* filled rounded rectangle (3 bands + 4 corner fans) */
static void fill_round(int x, int y, int w, int h, int rad, D3DCOLOR c)
{
	if (w <= 0 || h <= 0) return;
	if (rad * 2 > w) rad = w / 2;
	if (rad * 2 > h) rad = h / 2;
	if (rad < 1) { quad(x, y, w, h, c); return; }
	quad(x, y + rad, w, h - 2*rad, c);                 /* middle (full width) */
	quad(x + rad, y, w - 2*rad, rad, c);               /* top edge */
	quad(x + rad, y + h - rad, w - 2*rad, rad, c);     /* bottom edge */
	corner_fan(x + rad,     y + rad,     rad, 180, 270, c);
	corner_fan(x + w - rad, y + rad,     rad, 270, 360, c);
	corner_fan(x + w - rad, y + h - rad, rad,   0,  90, c);
	corner_fan(x + rad,     y + h - rad, rad,  90, 180, c);
}

/* rounded panel: rounded border + inset rounded fill */
static void rpanel(rect_t r, D3DCOLOR fill, D3DCOLOR border, int bw, int rad)
{
	fill_round(r.x, r.y, r.w, r.h, rad, border);
	fill_round(r.x + bw, r.y + bw, r.w - 2*bw, r.h - 2*bw, rad - bw > 1 ? rad - bw : 1, fill);
}
static void outline(rect_t r, D3DCOLOR c, int t)   /* focus ring on textured elements */
{
	quad(r.x, r.y, r.w, t, c);
	quad(r.x, r.y + r.h - t, r.w, t, c);
	quad(r.x, r.y, t, r.h, c);
	quad(r.x + r.w - t, r.y, t, r.h, c);
}

/* textured quad over a rect. LIN_ textures want pixel-space (un-normalized)
 * texcoords + the -0.5 texel align, same as the emulator's own vout. */
struct texvert { float x, y, z, rhw; D3DCOLOR c; float u, v; };
#define TEXFVF (D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1)
static void quad_tex(guitex *g, rect_t r, D3DCOLOR tint)
{
	if (!g || !g->t || r.w <= 0 || r.h <= 0) return;
	float tw = (float)g->w, th = (float)g->h;
	texvert v[4] = {
		{ r.x - 0.5f,       r.y - 0.5f,       0.0f, 1.0f, tint, 0.0f, 0.0f },
		{ r.x + r.w - 0.5f, r.y - 0.5f,       0.0f, 1.0f, tint, tw,   0.0f },
		{ r.x - 0.5f,       r.y + r.h - 0.5f, 0.0f, 1.0f, tint, 0.0f, th   },
		{ r.x + r.w - 0.5f, r.y + r.h - 0.5f, 0.0f, 1.0f, tint, tw,   th   },
	};
	g_dev->SetTexture(0, g->t);
	/* MODULATE: texture * diffuse -> tint==white leaves art unchanged; a colored
	 * tint (used for the green focus halo) recolors it. Alpha stays from the texture
	 * so the rounded/transparent shape is preserved. */
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP,   D3DTOP_MODULATE);
	g_dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
	g_dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAOP,   D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
	g_dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_LINEAR);
	g_dev->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_LINEAR);
	g_dev->SetTextureStageState(0, D3DTSS_ADDRESSU,  D3DTADDRESS_CLAMP);
	g_dev->SetTextureStageState(0, D3DTSS_ADDRESSV,  D3DTADDRESS_CLAMP);
	g_dev->SetVertexShader(TEXFVF);
	g_dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(texvert));
}

/* green focus halo: the element's texture, enlarged + green-tinted, drawn behind
 * the base art -> a green glow that follows the (rounded) texture shape. */
static void glow_tex(guitex *g, rect_t r)
{
	int gp = g_w / 120; if (gp < 3) gp = 3;
	rect_t big = R(r.x - gp, r.y - gp, r.w + 2*gp, r.h + 2*gp);
	quad_tex(g, big, COL_GLOW);
}

/* ---- cover art (D3DX: png/jpg/dds/bmp -> linear texture; serial- then name-keyed) ---- */
static void release_cover(void)
{
	if (g_cover_img.t) { g_cover_img.t->Release(); g_cover_img.t = 0; g_cover_img.w = g_cover_img.h = 0; }
}
static const char *const g_cover_ext[] = { ".png", ".jpg", ".jpeg", ".dds", ".bmp" };

/* decode png/jpg/dds/bmp via D3DX into a LINEAR texture (drawn opaque + normalized
 * by blit_fit so a missing alpha channel / swizzle can't hide it) */
/* decode (stb_image) -> our own linear A8R8G8B8 texture (same path as the blade
 * art, which renders correctly -- RXDK's D3DX decodes covers to black). */
static int load_cover_file(const char *path)
{
	int w = 0, h = 0, tw, x, y;
	unsigned char *px = xbox_cover_decode(path, &w, &h);
	IDirect3DTexture8 *t = 0; D3DLOCKED_RECT lr;
	if (!px) return 0;
	if (w <= 0 || h <= 0 || w > 2048 || h > 2048) { xbox_cover_free(px); return 0; }
	/* NV2A linear textures need a 64-byte-aligned row pitch (width a multiple of 16
	 * for 4bpp). Arbitrary cover sizes (e.g. 600px) otherwise hang the GPU when
	 * sampled. Allocate a 16-aligned width; the UVs use the real width so the few
	 * padding columns are never drawn. */
	tw = (w + 15) & ~15;
	if (FAILED(g_dev->CreateTexture(tw, h, 1, 0, D3DFMT_LIN_A8R8G8B8, D3DPOOL_MANAGED, &t)) || !t) {
		xbox_cover_free(px); return 0;
	}
	if (SUCCEEDED(t->LockRect(0, &lr, NULL, 0))) {
		for (y = 0; y < h; y++) {
			unsigned char *d = (unsigned char *)lr.pBits + y * lr.Pitch;
			const unsigned char *s = px + y * w * 4;
			for (x = 0; x < w; x++) {                 /* RGBA -> A8R8G8B8 (BGRA) */
				d[x*4+0] = s[x*4+2]; d[x*4+1] = s[x*4+1];
				d[x*4+2] = s[x*4+0]; d[x*4+3] = s[x*4+3];
			}
		}
		t->UnlockRect(0);
	}
	xbox_cover_free(px);
	g_cover_img.t = t; g_cover_img.w = w; g_cover_img.h = h;
	return 1;
}

/* rank a cover filename by region vs the configured preference (lower = better) */
static int region_rank(const char *name)
{
	const char *want = g_gui_settings.region == 2 ? "(Europe)" :
	                   g_gui_settings.region == 1 ? "(Japan)"  : "(USA)";
	if (strstr(name, want))       return 0;
	if (strstr(name, "(USA)"))    return 1;
	if (strstr(name, "(Europe)")) return 2;
	if (strstr(name, "(Japan)"))  return 3;
	return 4;
}

/* most precise: a cover filename containing the disc serial in brackets, e.g.
 * "Ace Combat 3 - Electrosphere (USA) [SLUS-00972].png" -- robust to name diffs */
static int cover_by_serial(const char *dir, const char *serial)
{
	char pat[300], p[300]; WIN32_FIND_DATA fd; HANDLE h; int e;
	for (e = 0; e < 5; e++) {
		sprintf(pat, "%s\\*[%s]*%s", dir, serial, g_cover_ext[e]);
		h = FindFirstFile(pat, &fd);
		if (h != INVALID_HANDLE_VALUE) {
			sprintf(p, "%s\\%s", dir, fd.cFileName); FindClose(h);
			if (load_cover_file(p)) return 1;
		}
	}
	return 0;
}

/* cover packs sanitize chars in titles ('->_, :, and Windows-illegal ones); turn
 * those into the FindFirstFile '?' wildcard so "Tony Hawk's" matches "Tony Hawk_s". */
static void cover_name_pat(const char *name, char *out)
{
	int i;
	for (i = 0; name[i] && i < 190; i++) {
		char c = name[i];
		out[i] = (c=='\'' || c=='\\' || c=='/' || c==':' || c=='*' ||
		          c=='?'  || c=='"'  || c=='<' || c=='>' || c=='|') ? '?' : c;
	}
	out[i] = 0;
}

/* find the best-region match for "<pat> (Region)...ext" (pat may contain '?') */
static int cover_match(const char *dir, const char *pat_name)
{
	char pat[300], best[300]; WIN32_FIND_DATA fd; HANDLE h; int e, found, bestr;
	for (e = 0; e < 5; e++) {                            /* exact "<name>.ext" */
		char p[300];
		sprintf(pat, "%s\\%s%s", dir, pat_name, g_cover_ext[e]);
		h = FindFirstFile(pat, &fd);
		if (h != INVALID_HANDLE_VALUE) { sprintf(p, "%s\\%s", dir, fd.cFileName); FindClose(h); if (load_cover_file(p)) return 1; }
	}
	for (e = 0; e < 5; e++) {                            /* "<name> (Region)...ext" */
		found = 0; bestr = 99;
		sprintf(pat, "%s\\%s (*%s", dir, pat_name, g_cover_ext[e]);
		h = FindFirstFile(pat, &fd);
		if (h != INVALID_HANDLE_VALUE) {
			do {
				int r = region_rank(fd.cFileName);
				if (r < bestr) { bestr = r; sprintf(best, "%s\\%s", dir, fd.cFileName); found = 1; if (!r) break; }
			} while (FindNextFile(h, &fd));
			FindClose(h);
		}
		if (found && load_cover_file(best)) return 1;
	}
	return 0;
}

static int cover_by_name(const char *dir, const char *name)
{
	char nm[192];
	cover_name_pat(name, nm);
	return cover_match(dir, nm);
}

static void load_cover_for_game(int gi)
{
	release_cover();
	if (gi < 0 || gi >= g_ngames) return;
	if (!g_game_serial[gi][0])
		if (xbox_disc_serial(g_game_path[gi], g_game_serial[gi]) != 0)
			g_game_serial[gi][0] = 0;
	if (g_game_serial[gi][0]) {                                  /* 1. by [serial] in filename */
		if (cover_by_serial(g_path_covers, g_game_serial[gi])) return;
		if (cover_by_serial("D:\\covers",   g_game_serial[gi])) return;
	}
	if (cover_by_name(g_path_covers, g_game_name[gi])) return;   /* 2. by title (+region) */
	cover_by_name("D:\\covers", g_game_name[gi]);
}
static void blit_fit(guitex *g, rect_t area)            /* draw aspect-fit + centered in area */
{
	int iw, ih, sw, sh; rect_t r;
	if (!g || !g->t) return;
	iw = g->w; ih = g->h; sw = area.w; sh = area.h;
	if (iw * sh > ih * sw) sh = ih * sw / iw; else sw = iw * sh / ih;
	r.x = area.x + (area.w - sw)/2; r.y = area.y + (area.h - sh)/2; r.w = sw; r.h = sh;
	/* linear (FILTER_NONE) cover -> pixel-space texcoords. Opaque: covers are full
	 * rectangles and a missing alpha channel (alpha 0) would blend to invisible. */
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	quad_tex(g, r, 0xffffffff);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
}

/* load an uncompressed A8R8G8B8 .dds (128-byte header) into a linear texture.
 * DDS A8R8G8B8 and D3DFMT_A8R8G8B8 share byte order (BGRA), so rows copy direct. */
static int load_dds(const char *path, guitex *out)
{
	out->t = 0; out->w = out->h = 0;
	HANDLE f = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) return 0;
	DWORD sz = GetFileSize(f, NULL), rd = 0;
	BYTE *buf = (BYTE *)malloc(sz);
	if (!buf) { CloseHandle(f); return 0; }
	ReadFile(f, buf, sz, &rd, NULL);
	CloseHandle(f);
	if (rd < 128 || buf[0] != 'D' || buf[1] != 'D' || buf[2] != 'S' || buf[3] != ' ') { free(buf); return 0; }
	DWORD h = *(DWORD *)(buf + 12), w = *(DWORD *)(buf + 16);
	if (w == 0 || h == 0 || sz < 128 + w * h * 4) { free(buf); return 0; }
	const BYTE *px = buf + 128;
	IDirect3DTexture8 *t = 0;
	if (FAILED(g_dev->CreateTexture(w, h, 1, 0, D3DFMT_LIN_A8R8G8B8, D3DPOOL_MANAGED, &t)) || !t) { free(buf); return 0; }
	D3DLOCKED_RECT lr;
	if (SUCCEEDED(t->LockRect(0, &lr, NULL, 0))) {
		DWORD y;
		for (y = 0; y < h; y++)
			memcpy((BYTE *)lr.pBits + y * lr.Pitch, px + y * w * 4, w * 4);
		t->UnlockRect(0);
	}
	free(buf);
	out->t = t; out->w = (int)w; out->h = (int)h;
	return 1;
}
static void scrollbar(int x, int y, int w, int h, int total, int vis, int top)
{
	quad(x, y, w, h, COL_BTN);                       /* track */
	if (total <= vis || total <= 0) return;
	int th = h * vis / total; if (th < h / 8) th = h / 8;
	int ty = y + (h - th) * top / (total - vis);
	quad(x, ty, w, th, COL_FOCUS);                   /* thumb */
}
/* ---------------------- atlas bitmap font (relaunch-proof) -----------------------
 * Replaces XFONT, whose TextOut-to-surface state is left corrupt by the warm
 * XLaunchNewImage relaunch. Themed 16-col x 6-row ASCII atlas (codepoints 32..126),
 * 64px cells, drawn as textured quads -- the same path as the rest of the GUI art,
 * so it always renders. Per-glyph proportional advance is baked below (stored x16).
 * Tune AF_EM (size) / AF_YADJ (baseline) if the text looks too big/small/high/low. */
#define AF_CELL   64    /* atlas cell size (px) */
#define AF_COLS   16
#define AF_EM     36    /* maps GUI 'height' to scale: rendered cap height ~= height */
#define AF_MID    33    /* cell row of the cap-area midpoint -> vertical centering anchor */
#define AF_TRACK 105    /* per-glyph advance scale % (>100 spreads letters so glows don't merge) */
static guitex g_tx_font;
static const unsigned short g_af_adv[95] = {  /* advance*16, ASCII 32..126 (baseline-v2 atlas) */
	215,282,322,519,431,620,540,190,283,283,324,519,784,257,235,226,
	431,431,431,431,431,431,431,431,431,431,248,248,519,519,519,359,
	619,479,472,454,514,423,423,508,518,230,230,480,394,616,518,526,
	454,526,477,446,422,502,479,683,477,448,449,283,226,283,519,310,
	310,418,443,367,443,420,269,443,441,212,212,412,212,645,441,425,
	443,443,305,368,296,441,404,572,399,404,360,441,226,441,519
};
static int af_idx(unsigned char ch) { int i = (int)ch - 32; return (i < 0 || i > 94) ? ('?' - 32) : i; }

/* The 128 MB overlay reuses the menu atlas. Stock uses the built-in pixel font. */
extern "C" IDirect3DTexture8     *xbox_gui_font_tex(void) { return g_tx_font.t; }
extern "C" const unsigned short  *xbox_gui_font_adv(void) { return g_af_adv; }

/* Release menu art on selection. Keep the controller handoff independent
 * of texture ownership. The CHD progress labels still need the atlas. */
extern "C" void xbox_gui_release_textures(void)
{
	guitex *t[] = { &g_tx_outer, &g_tx_filter, &g_tx_filter_h, &g_tx_cover,
	                &g_tx_dir, &g_tx_dir_h, &g_tx_title,
	                &g_tx_btn[0], &g_tx_btn[1], &g_tx_btn[2], &g_cover_img };
	int i;
	if (g_dev) g_dev->SetTexture(0, NULL);
#ifdef PSX_PROFILE
	if (g_pad_inited) xbox_profile_take_pad(g_pad);
	g_pad = NULL;
#endif
	for (i = 0; i < (int)(sizeof(t) / sizeof(t[0])); i++)
		if (t[i]->t) { t[i]->t->Release(); t[i]->t = 0; t[i]->w = t[i]->h = 0; }
	g_tex_loaded = 0;   /* defensive: a GUI re-entry (only after a relaunch) reloads */
}

/* Called after both live and preloaded disc resolution. The reset
 * chord lives in xbox_input.c and relaunches the XBE from scratch. */
extern "C" void xbox_gui_finish_preload(void)
{
	if (g_is128 || !g_tx_font.t) return;
	if (g_dev) {
		g_dev->SetTexture(0, NULL);
		g_dev->BlockUntilIdle();
	}
	g_tx_font.t->Release();
	g_tx_font.t = 0;
	g_tx_font.w = g_tx_font.h = 0;
}

/* Live menu textures only, A8R8G8B8 at four bytes per pixel. */
extern "C" unsigned xbox_gui_vram_bytes(void)
{
	guitex *all[] = { &g_tx_outer, &g_tx_filter, &g_tx_filter_h, &g_tx_cover,
	                  &g_tx_dir, &g_tx_dir_h, &g_tx_title, &g_tx_font,
	                  &g_tx_btn[0], &g_tx_btn[1], &g_tx_btn[2], &g_cover_img };
	unsigned b = 0; int i;
	for (i = 0; i < (int)(sizeof(all)/sizeof(all[0])); i++)
		if (all[i]->t) b += (unsigned)all[i]->w * (unsigned)all[i]->h * 4u;
	return b;
}

/* total pixel width of string s at the given height (integer math: the RXDK runtime
 * has no __ftol2_sse, so we avoid float->int casts entirely) */
static int af_width(const char *s, unsigned height)
{
	int sum = 0;   /* sum of advance*16 */
	for (; *s; s++) sum += g_af_adv[af_idx((unsigned char)*s)];
	return sum * (int)height * AF_TRACK / (16 * AF_EM * 100);
}

/* The exit button sits on the connection status line, against the right
 * edge of the cover column. */
#define EXIT_LABEL "Exit to Dashboard"
static rect_t exit_rect(void)
{
	unsigned fh = (unsigned)(g_h / 40);
	int line = g_h / 34;                       /* the status text height */
	int w = af_width(EXIT_LABEL, fh) + g_w / 40;
	int h = line + g_h / 120;
	int y = g_list.y + g_list.h + g_h / 75 - (h - line) / 2;
	return R(g_cover.x + g_cover.w - w, y, w, h);
}

static void label(int x, int y, const char *s, unsigned height, D3DCOLOR c, int center_w)
{
	float scale, cell, penX, topY;
	if (!g_tx_font.t || !s) return;
	scale = (float)height / (float)AF_EM;
	cell  = (float)AF_CELL * scale;
	if (center_w > 0) x += (center_w - af_width(s, height)) / 2;
	penX = (float)x;
	/* baseline-packed atlas (v2): every cell shares the same top so glyph baselines
	 * (cell row 49) line up and descenders hang; glyphs are left-packed so we draw
	 * each cell straight at the pen. Center the cap area vertically on the text box. */
	topY = (float)y + (float)height * 0.5f - (float)AF_MID * scale;

	g_dev->SetTexture(0, g_tx_font.t);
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
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	g_dev->SetVertexShader(TEXFVF);

	for (; *s; s++) {
		int idx = af_idx((unsigned char)*s);
		int col = idx % AF_COLS, row = idx / AF_COLS;
		float u0 = (float)(col * AF_CELL), v0 = (float)(row * AF_CELL);
		float adv = (float)g_af_adv[idx] / 16.0f * scale * (float)AF_TRACK / 100.0f;
		if (*s != ' ') {
			texvert v[4] = {
				{ penX - 0.5f,        topY - 0.5f,        0.0f, 1.0f, c, u0,           v0           },
				{ penX + cell - 0.5f, topY - 0.5f,        0.0f, 1.0f, c, u0 + AF_CELL, v0           },
				{ penX - 0.5f,        topY + cell - 0.5f, 0.0f, 1.0f, c, u0,           v0 + AF_CELL },
				{ penX + cell - 0.5f, topY + cell - 0.5f, 0.0f, 1.0f, c, u0 + AF_CELL, v0 + AF_CELL },
			};
			g_dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(texvert));
		}
		penX += adv;
	}
}

/* like label() but truncates with ".." when the text would exceed max_w (integer math) */
static void label_clip(int x, int y, const char *s, unsigned height, D3DCOLOR c, int max_w)
{
	if (af_width(s, height) <= max_w) { label(x, y, s, height, c, 0); return; }
	{
		char buf[96]; int n = 0;
		int wsum = 0;                              /* accumulated advance*16 */
		int dots = g_af_adv[af_idx('.')] * 2;      /* ".." advance*16 */
		int limit = height ? max_w * (16 * AF_EM * 100) / ((int)height * AF_TRACK) : 0; /* max_w in advance*16 units */
		while (s[n] && n < 93) {
			int aw = g_af_adv[af_idx((unsigned char)s[n])];
			if (wsum + aw + dots > limit) break;
			buf[n] = s[n]; wsum += aw; n++;
		}
		buf[n] = '.'; buf[n+1] = '.'; buf[n+2] = 0;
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
	int pad, rowh, vis, sbw;
	list_metrics(&pad, &rowh, &vis, &sbw);

	g_dev->Clear(0, NULL, D3DCLEAR_TARGET, COL_BG, 1.0f, 0);
	g_dev->BeginScene();
	g_dev->SetVertexShader(GUIFVF);

	/* textured shell (Xbox blade art); flat-panel fallback when art is missing.
	 * The outer frame stretches to the FULL render target (edge-to-edge) so no
	 * background shows around it; content still lays out inside g_frame. */
	if (g_tx_outer.t) quad_tex(&g_tx_outer, R(0, 0, g_w, g_h), 0xffffffff);
	else {
		quad(g_frame.x, g_frame.y, g_frame.w, bb, COL_PANEL_BRD);
		quad(g_frame.x, g_frame.y + g_frame.h - bb, g_frame.w, bb, COL_PANEL_BRD);
		quad(g_frame.x, g_frame.y, bb, g_frame.h, COL_PANEL_BRD);
		quad(g_frame.x + g_frame.w - bb, g_frame.y, bb, g_frame.h, COL_PANEL_BRD);
	}
	/* textured fields with a green focus cursor on every highlightable one:
	 * buttons swap to the hover art; filter + list get a green halo behind them.
	 * Rounded-flat panels are the fallback if the art is missing. */
	for (int i = 0; i < N_BTN; i++) {
		int f = (focus == i);
		if (g_tx_btn[0].t) quad_tex(f ? &g_tx_btn[1] : &g_tx_btn[0], g_btn[i], 0xffffffff);
		else rpanel(g_btn[i], f ? COL_FOCUS_FILL : COL_BTN, f ? COL_FOCUS : COL_BTN_BRD, bb, g_h/40);
	}
	/* filter + list swap to their on-hover art when focused (like the buttons),
	 * instead of the real-time synthesized green glow. */
	if (g_tx_filter.t) quad_tex(focus == F_FILT && g_tx_filter_h.t ? &g_tx_filter_h : &g_tx_filter, g_filter, 0xffffffff);
	else rpanel(g_filter, COL_PANEL, focus == F_FILT ? COL_FOCUS : COL_PANEL_BRD, bb, g_h/44);
	if (g_tx_dir.t)    quad_tex(focus == F_LIST && g_tx_dir_h.t ? &g_tx_dir_h : &g_tx_dir, g_list, 0xffffffff);
	else rpanel(g_list, COL_PANEL, focus == F_LIST ? COL_FOCUS : COL_PANEL_BRD, bb, g_h/36);
	/* cover: draw the art FIRST, then the frame texture ON TOP -- its opaque border
	 * hides the art's rectangular edges while its transparent center shows it through.
	 * Art tucks slightly under the border (small inset) so the seam is covered. */
	if (!g_tx_cover.t)
		rpanel(g_cover, COL_PANEL, COL_PANEL_BRD, bb, g_h/36);
	if (g_cover_img.t) {
		int cm = g_w / 64;
		blit_fit(&g_cover_img, R(g_cover.x + cm, g_cover.y + cm, g_cover.w - 2*cm, g_cover.h - 2*cm));
	}
	if (g_tx_cover.t) {
		g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		quad_tex(&g_tx_cover, g_cover, 0xffffffff);
	}

	/* list selection highlight + scrollbar */
	{
		int lx = g_list.x + pad, ly = g_list.y + pad;
		int lw = g_list.w - pad * 2 - sbw - pad;
		if (g_nview > 0 && g_sel >= g_top && g_sel < g_top + vis)
			quad(lx, ly + (g_sel - g_top) * rowh, lw, rowh,
			     focus == F_LIST ? COL_FOCUS_FILL : COL_LISTSEL);
		scrollbar(g_list.x + g_list.w - pad - sbw, ly, sbw, vis * rowh, g_nview, vis, g_top);
	}

	/* re-draw the outer frame ON TOP so its border + glow sit over the (now larger)
	 * list and cover panels instead of being hidden behind them (center is transparent). */
	if (g_tx_outer.t) {
		g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		quad_tex(&g_tx_outer, R(0, 0, g_w, g_h), 0xffffffff);
	}

	g_dev->EndScene();

	/* ---- text ---- */
	{	/* slightly smaller button font so the longest labels stay inside the art */
		unsigned bfh = (unsigned)(g_h / 32);
		for (int i = 0; i < N_BTN; i++)
			label(g_btn[i].x, g_btn[i].y + (g_btn[i].h - (int)bfh) / 2, g_btn_label[i], bfh, COL_TEXT, g_btn[i].w);
	}

	{	/* "Game Directory" header centered in the gap between filter + list frames */
		int hh = g_h / 30, gy = g_filter.y + g_filter.h;
		int hy = gy + (g_list.y - gy - hh) / 2;
		label(g_list.x + g_w/64, hy, "Game Directory", (unsigned)hh, COL_TEXT_DIM, 0);
		{	/* version, centered under Xbox Settings in the gap above the game list */
			int vh = g_h / 36, vy0 = g_btn[3].y + g_btn[3].h;
			label(g_btn[3].x, vy0 + (g_list.y - vy0 - vh) / 2, XBOX_EMU_VERSION, (unsigned)vh, COL_TEXT_DIM, g_btn[3].w);
		}
		/* SPIKE (cd-loading): physical-disc probe result, shown only while toggled on
		 * via Directory Setup > Test Disc Drive. o=open t=READtoc trk=first|last
		 * r=READcd x=bytes s=sector[0]. NT_SUCCESS = small/zero; 0xC0000000+ = error. */
		if (g_dvd_diag) {
			char d[80]; sprintf(d, "DVD o=%X t=%X trk=%04X r=%X x=%d s=%08X",
			    xbox_physcd_open, xbox_physcd_toc, xbox_physcd_ntrk,
			    xbox_physcd_read, xbox_physcd_xfer, xbox_physcd_sec0);
			label(g_list.x + g_w/5, hy, d, (unsigned)hh, 0xff80ffd0, 0);
		}
	}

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
			label_clip(lx, ly + r * rowh + (rowh - (int)flist)/2, g_game_name[g_view[vi]], flist, c, maxw);
		}
		if (g_nview == 0)
			label(lx, ly + (rowh - (int)flist)/2, "(no games)", flist, COL_TEXT_DIM, 0);
	}

	if (g_gui_settings.ftp_enabled) {
		label(g_list.x + g_w/64, g_list.y + g_list.h + g_h/75, xbox_ftp_status(),
		      g_h/34, xbox_ftp_connected() ? 0xff80ffd0 : COL_TEXT_DIM, 0);
	}

	/* small exit button: same line as the connection status, far right */
	{
		rect_t r = exit_rect();
		unsigned fh = (unsigned)(g_h / 40);
		int f = (focus == F_EXIT);
		rpanel(r, f ? COL_FOCUS_FILL : COL_BTN, f ? COL_FOCUS : COL_BTN_BRD, bb, g_h/90);
		label(r.x, r.y + (r.h - (int)fh) / 2, EXIT_LABEL, fh, f ? COL_TEXT : COL_TEXT_DIM, r.w);
	}

	/* cover-art placeholder only when no cover image is loaded */
	if (!g_cover_img.t)
		label(g_cover.x, g_cover.y + (g_cover.h - (int)(g_h/18)) / 2, "Cover Art", (unsigned)(g_h/18), COL_TEXT_DIM, g_cover.w);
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
			if (row == &xbox_rows[XBOX_FAN_ROW]) {
				int w = vw - g_w/12, gap = g_w / 480 + 1;
				for (int i = 0; i < 10; ++i) {
					int l = i*w/10, r = (i+1)*w/10;
					quad(bx+l, by, r-l-gap, bh_, row->val >= (i+1)*10 ? COL_FOCUS : COL_BTN);
				}
			} else {
				quad(bx, by, bw_, bh_, COL_BTN);
				quad(bx, by, bw_ * row->val / 100, bh_, COL_FOCUS);
			}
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
		const char *lockhint = " (Dynarec only)";
		int locked = row == &sys_rows[4] && sys_rows[0].val;
		D3DCOLOR nc = locked ? COL_BTN_BRD : (idx == g_ov_sel) ? COL_TEXT : COL_TEXT_DIM;
		label(rx, yy, row->name, fhr, nc, 0);
		if (row->type == ROW_CHOICE) {
			char line[48]; int j = 0; const char *v = row->choices[row->val];
			/* Show the CPU core requirement instead of adjustment arrows. */
			if (!locked) { line[j++] = '<'; line[j++] = ' '; }
			while (*v && j < 36) line[j++] = *v++;
			if (!locked) { line[j++] = ' '; line[j++] = '>'; }
			else { const char *h = lockhint; while (*h && j < 46) line[j++] = *h++; }
			line[j] = 0;
			label(vx, yy, line, fhr, locked ? COL_BTN_BRD : COL_TEXT, vw);
		} else if (row->type == ROW_ACTION) {
			label_clip(vx, yy, row->disp ? row->disp : "Press A", fhr, COL_TEXT, vw);
		} else if (row == &xbox_rows[XBOX_FAN_ROW]) {
			char num[8];
			int size = (int)fhr;
			if (row->val == FAN_AUTO) strcpy(num, "Auto");
			else sprintf(num, "%d%%", row->val);
			while (size > 9 && af_width(num, size) > g_w/12) --size;
			label(vx + vw - g_w/12, yy + ((int)fhr-size)/2, num, size,
			      row->val >= 0 && row->val < 20 ? 0xffffbc54 : COL_TEXT, g_w/12);
		} else { /* slider value number, to the right of the bar */
			char num[8]; uitoa(row->val, num);
			label(vx + vw - g_w/20, yy, num, fhr, COL_TEXT, 0);
		}
	}

	if (cat->rows == xbox_rows && g_gui_settings.ftp_enabled) {
		int sz = g_h/32, y = ry + cat->nrows * rowh;
		const char *state = xbox_ftp_status();
		while (sz > 9 && af_width(state, sz) > rw) --sz;
		label(ox, y + (rowh-sz)/2, state, sz, xbox_ftp_connected() ? 0xff80ffd0 : COL_TEXT, ow);
		const char *login = "Port 21   User xbox   Pass xbox";
		while (sz > 9 && af_width(login, sz) > rw) --sz;
		label(ox, y + rowh + (rowh-sz)/2, login, sz, COL_TEXT_DIM, ow);
	}

	/* footer hint: concise + estimate-centered so it stays inside the panel (the
	 * XFONT floor makes the full legend wider than the overlay otherwise). */
	{
		int ffh = g_h / 32, cw = ffh * 3 / 4;
		const char *f = "Left/Right: Change      B: Back";
		if (cat->rows == xbox_rows && g_ov_sel == XBOX_FAN_ROW) {
			int v = xbox_gui_fan_target();
			f = v >= 0 && v < 20 ? "Low speed may stop fan. Confirm in game."
			                   : "In game   Back + White + Black";
			while (ffh > 9 && af_width(f, ffh) > rw) --ffh;
			label(ox, oy + oh - g_h/15, f, (unsigned)ffh, COL_TEXT_DIM, ow);
			return;
		}
		int n = 0; while (f[n]) n++;
		int est = n * cw;
		int fx = ox + (ow - est) / 2; if (fx < ox + ow/20) fx = ox + ow/20;
		label(fx, oy + oh - g_h/15, f, (unsigned)ffh, COL_TEXT_DIM, 0);
	}
}

/* ---- folder / file picker (opened from Directory Setup) ---- */
static int dir_ok(const char *d)
{
	char b[160];
	if (d[0] && d[1] == ':' && d[2] == 0) sprintf(b, "%s\\", d);   /* "F:" -> "F:\\" */
	else { strncpy(b, d, sizeof(b) - 1); b[sizeof(b) - 1] = 0; }
	return GetFileAttributes(b) != 0xFFFFFFFF;
}

static void pick_populate(void)
{
	g_pick_n = 0; g_pick_sel = 0; g_pick_top = 0;
	if (g_pick_dir[0] == 0) {                        /* drive-root list */
		static const char *drv[] = { "C:", "D:", "E:", "F:", "G:", "T:", "Z:" };
		int i;
		for (i = 0; i < 7 && g_pick_n < PICK_MAX; i++) {
			char r[8]; sprintf(r, "%s\\", drv[i]);
			if (GetFileAttributes(r) != 0xFFFFFFFF) {
				strcpy(g_pick_names[g_pick_n], drv[i]);
				g_pick_isdir[g_pick_n] = 1; g_pick_n++;
			}
		}
		return;
	}
	if (!g_pick_file) {                              /* folder mode: offer "use this" */
		strcpy(g_pick_names[g_pick_n], "[Use this folder]");
		g_pick_isdir[g_pick_n] = 0; g_pick_n++;
	}
	strcpy(g_pick_names[g_pick_n], ".."); g_pick_isdir[g_pick_n] = 1; g_pick_n++;
	{
		char pat[160]; WIN32_FIND_DATA fd; HANDLE h;
		sprintf(pat, "%s\\*", g_pick_dir);
		h = FindFirstFile(pat, &fd);
		if (h != INVALID_HANDLE_VALUE) {
			do {
				int isdir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
				if (fd.cFileName[0] == '.') continue;
				if (!isdir && !g_pick_file) continue;            /* folder mode: dirs only */
				if (!isdir && g_pick_file) {                     /* file mode: .bin only */
					int L = 0; while (fd.cFileName[L]) L++;
					if (L < 4 || (fd.cFileName[L-3]|32) != 'b' ||
					    (fd.cFileName[L-2]|32) != 'i' || (fd.cFileName[L-1]|32) != 'n') continue;
				}
				if (g_pick_n >= PICK_MAX) break;
				if (strlen(fd.cFileName) >= sizeof(g_pick_names[0])) continue;
				strcpy(g_pick_names[g_pick_n], fd.cFileName);
				g_pick_isdir[g_pick_n] = isdir; g_pick_n++;
			} while (FindNextFile(h, &fd));
			FindClose(h);
		}
	}
}

static void pick_commit(const char *path)
{
	char *dst = g_pick_target == 0 ? g_path_roms : g_pick_target == 1 ? g_path_covers : g_path_bios;
	strncpy(dst, path, 127); dst[127] = 0;
	xbox_config_save();                              /* dir_rows[].disp points at these globals */
	if (g_pick_target == 0) scan_games();            /* new ROM folder -> re-scan the library */
}

static void pick_enter(void)
{
	const char *name = g_pick_names[g_pick_sel];
	if (g_pick_dir[0] == 0) { strcpy(g_pick_dir, name); pick_populate(); return; }  /* descend drive */
	if (!g_pick_file && !strcmp(name, "[Use this folder]")) { pick_commit(g_pick_dir); g_pick = 0; return; }
	if (!strcmp(name, "..")) {
		char *s = strrchr(g_pick_dir, '\\');
		if (s) *s = 0; else g_pick_dir[0] = 0;
		pick_populate(); return;
	}
	if (strlen(g_pick_dir) + 1 + strlen(name) >= sizeof(g_pick_dir)) return;
	if (g_pick_isdir[g_pick_sel]) {
		char nd[160]; sprintf(nd, "%s\\%s", g_pick_dir, name);
		strncpy(g_pick_dir, nd, 127); g_pick_dir[127] = 0;
		pick_populate(); return;
	}
	if (g_pick_file) {                               /* file chosen */
		char f[160]; sprintf(f, "%s\\%s", g_pick_dir, name);
		pick_commit(f); g_pick = 0;
	}
}

static void pick_open(int target)
{
	const char *cur = target == 0 ? g_path_roms : target == 1 ? g_path_covers : g_path_bios;
	g_pick = 1; g_pick_target = target; g_pick_file = (target == 2);
	strncpy(g_pick_dir, cur, 127); g_pick_dir[127] = 0;
	if (g_pick_file) { char *s = strrchr(g_pick_dir, '\\'); if (s) *s = 0; }
	if (!g_pick_dir[0] || !dir_ok(g_pick_dir)) g_pick_dir[0] = 0;
	pick_populate();
}

static void render_picker(void)
{
	unsigned fhr = (unsigned)(g_h / 26), fsm = (unsigned)(g_h / 32);
	int bb = g_w/200; if (bb < 2) bb = 2;
	int ox, oy, ow, oh, hh, rowh, vis, r;
	ov_metrics(&ox, &oy, &ow, &oh, &hh, &rowh, &vis);
	int sbw = g_w/110; if (sbw < 6) sbw = 6;
	int rx = ox + ow/14, rw = ow - ow/7 - sbw - bb*2;
	int ry = oy + hh;

	g_dev->BeginScene();
	g_dev->SetVertexShader(GUIFVF);
	quad(0, 0, g_w, g_h, COL_DIM);
	panel(R(ox, oy, ow, oh), COL_PANEL, COL_FOCUS, bb);
	quad(ox + bb, oy + hh - bb, ow - bb*2, bb, COL_PANEL_BRD);
	for (r = 0; r < vis; r++) {
		int idx = g_pick_top + r; if (idx >= g_pick_n) break;
		if (idx == g_pick_sel) quad(ox + bb, ry + r*rowh, ow - bb*2, rowh, COL_FOCUS_FILL);
	}
	scrollbar(ox + ow - bb - sbw - bb, ry, sbw, vis*rowh, g_pick_n, vis, g_pick_top);
	g_dev->EndScene();

	label(rx, oy + 4, g_pick_file ? "Select BIOS File" : "Select Folder", fhr, COL_TEXT, 0);
	label_clip(rx, oy + 4 + (int)fhr + 2, g_pick_dir[0] ? g_pick_dir : "(drives)", fsm, COL_TEXT_DIM, ow - ow/7);
	for (r = 0; r < vis; r++) {
		int idx = g_pick_top + r; if (idx >= g_pick_n) break;
		int yy = ry + r*rowh + (rowh - (int)fhr)/2;
		D3DCOLOR c = (idx == g_pick_sel) ? COL_TEXT : COL_TEXT_DIM;
		if (g_pick_isdir[idx] && strcmp(g_pick_names[idx], "..")) {   /* folders get a trailing slash */
			char nm[48]; int L = 0; const char *s = g_pick_names[idx];
			while (s[L] && L < 44) { nm[L] = s[L]; L++; }
			nm[L++] = '\\'; nm[L] = 0;
			label_clip(rx, yy, nm, fhr, c, rw);
		} else label_clip(rx, yy, g_pick_names[idx], fhr, c, rw);
	}
	{
		int ffh = g_h/32, cw = ffh*3/4;
		const char *f = g_pick_file ? "A: Open / Select     B: Cancel"
		                            : "A: Open / Use Folder     B: Cancel";
		int n = 0; while (f[n]) n++;
		int est = n * cw;
		int fx = ox + (ow - est)/2; if (fx < ox + ow/20) fx = ox + ow/20;
		label(fx, oy + oh - g_h/15, f, (unsigned)ffh, COL_TEXT_DIM, 0);
	}
}

/* Preload progress popup: a small box near the top with the game name + percent.
 * Driven by the CHD extractor, which runs after the GUI loop exits -- g_dev and the atlas
 * are still valid, so we reuse them. Throttled by the caller (once per percent). */
extern "C" void xbox_gui_preload_progress(const char *game, int pct)
{
	int bb, pad, barx, barw, barh, bary, n = 0;
	rect_t box;
	char hdr[128]; const char *pre = "Preloading: ";
	char pc[8];

	if (!g_dev) return;
	if (g_is128 && !g_font) XFONT_OpenDefaultFont(&g_font);
	if (pct < 0) pct = 0; if (pct > 100) pct = 100;

	bb  = g_w / 200; if (bb < 2) bb = 2;
	box = R((g_w - g_w*3/5) / 2, g_h/12, g_w*3/5, g_h/6);
	pad = g_w / 40;
	barh = g_h / 36;
	barx = box.x + pad; barw = box.w - pad*2;
	bary = box.y + box.h / 2;          /* bar mid-box: header above, percent below */

	g_dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	g_dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
	g_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);

	g_dev->Clear(0, NULL, D3DCLEAR_TARGET, COL_BG, 1.0f, 0);
	g_dev->BeginScene();
	g_dev->SetVertexShader(GUIFVF);
	panel(box, COL_PANEL, COL_FOCUS, bb);
	quad(barx, bary, barw, barh, COL_BTN);
	quad(barx, bary, barw * pct / 100, barh, COL_FOCUS);
	g_dev->EndScene();

	while (*pre && n < 127) hdr[n++] = *pre++;
	while (*game && n < 127) hdr[n++] = *game++;
	hdr[n] = 0;
	label_clip(box.x + pad, box.y + g_h/50, hdr, (unsigned)(g_h/26), COL_TEXT, box.w - pad*2);
	sprintf(pc, "%d%%", pct);
	label(box.x, bary + barh + g_h/120, pc, (unsigned)(g_h/28), COL_TEXT_DIM, box.w);

	g_dev->Present(NULL, NULL, NULL, NULL);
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
#ifdef XP_PROBE
			xp_bb_width = g_w;
			xp_bb_height = g_h;
#endif
		}
	}
	{ MEMORYSTATUS ms; GlobalMemoryStatus(&ms);
	  g_is128 = ms.dwTotalPhys > (80u << 20); }   /* 1080i requires 128 MB */
	gui_layout(g_w, g_h);
	gui_load_settings();   /* reflect persisted config (ps1emu.cfg) in the rows */
	scan_games();          /* scan the configured ROM folder -> library + view */

	if (g_is128 && !g_font) g_font_hr = XFONT_OpenDefaultFont(&g_font);   /* DIAG: capture result */

	if (!g_tex_loaded) {
		g_tex_loaded = 1;
		load_dds("D:\\gui\\main_outer_frame.dds", &g_tx_outer);
		load_dds("D:\\gui\\button_default.dds",   &g_tx_btn[0]);
		load_dds("D:\\gui\\button_hover.dds",     &g_tx_btn[1]);
		load_dds("D:\\gui\\button_pressed.dds",   &g_tx_btn[2]);
		load_dds("D:\\gui\\filter_input.dds",     &g_tx_filter);
		load_dds("D:\\gui\\filter_input_hover.dds",    &g_tx_filter_h);
		load_dds("D:\\gui\\cover_frame.dds",      &g_tx_cover);
		load_dds("D:\\gui\\directory_frame.dds",  &g_tx_dir);
		load_dds("D:\\gui\\directory_frame_hover.dds", &g_tx_dir_h);
		load_dds("D:\\gui\\title_strip.dds",      &g_tx_title);
		load_dds("D:\\gui\\font_large.dds",       &g_tx_font);   /* atlas bitmap font */
	}

	g_dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	g_dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	g_dev->SetRenderState(D3DRS_LIGHTING, FALSE);
	g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	g_dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
	g_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
	g_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	g_dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
	g_dev->SetTexture(0, NULL);

	if (g_gui_settings.gui_sfx)
		xbox_gui_audio_init();   /* menu SFX + ambient loop (released on launch); no-op when off */

	if (g_gui_settings.ftp_enabled) xbox_ftp_start();

	int focus = F_LIST;
	WORD prev = 0xffff;
	BYTE prev_a = 0, prev_b = 0;

	for (;;) {
		WORD btn; BYTE a[8];
		pad_read(&btn, a);
		xbox_gui_audio_pump();   /* advance the menu mixer */
		xbox_ftp_poll();
		WORD pressed = (WORD)(btn & ~prev);
		int  up    = (pressed & XINPUT_GAMEPAD_DPAD_UP)    != 0;
		int  down  = (pressed & XINPUT_GAMEPAD_DPAD_DOWN)  != 0;
		int  left  = (pressed & XINPUT_GAMEPAD_DPAD_LEFT)  != 0;
		int  right = (pressed & XINPUT_GAMEPAD_DPAD_RIGHT) != 0;
		int  a_press = (a[0] > 30 && prev_a <= 30);
		int  b_press = (a[1] > 30 && prev_b <= 30) || (pressed & XINPUT_GAMEPAD_BACK);

#ifdef XP_COMBINED
		if (vid_rows[VID_DEBUG_ROW].val && !g_pick && !g_overlay && !g_dvd_diag &&
		    (pressed & XINPUT_GAMEPAD_LEFT_THUMB))
#ifdef XP_GENERAL
            /* Wait needs normal timing. Retain the selection if the user
             * returns to Normal without changing L3 or launching. */
            xp_run_mode = sys_rows[4].val ? !xp_run_mode : (xp_run_mode + 1) % 3;
#else
			xp_small_pool ^= 1;
#endif
#endif
		if (up || down || left || right) xbox_gui_audio_sfx(SFX_MOVE);
		if (a_press) xbox_gui_audio_sfx(SFX_CONFIRM);
		if (b_press) xbox_gui_audio_sfx(SFX_BACK);

		if (g_pick) {
			int po, py, pw, ph, phh, prh, vis;
			ov_metrics(&po, &py, &pw, &ph, &phh, &prh, &vis);
			if (up   && g_pick_sel > 0)            { g_pick_sel--; if (g_pick_sel < g_pick_top) g_pick_top = g_pick_sel; }
			if (down && g_pick_sel < g_pick_n - 1) { g_pick_sel++; if (g_pick_sel >= g_pick_top + vis) g_pick_top = g_pick_sel - vis + 1; }
			if (a_press) pick_enter();
			if (b_press) g_pick = 0;
		} else if (g_overlay) {
			setcat *cat = &g_cats[g_ov_cat];
			int dummy_o, dummy_y, dummy_w, dummy_h, dummy_hh, dummy_rh, vis;
			ov_metrics(&dummy_o, &dummy_y, &dummy_w, &dummy_h, &dummy_hh, &dummy_rh, &vis);
			if (up   && g_ov_sel > 0)             { g_ov_sel--; if (g_ov_sel < g_ov_top) g_ov_top = g_ov_sel; }
			if (down && g_ov_sel < cat->nrows-1)  { g_ov_sel++; if (g_ov_sel >= g_ov_top + vis) g_ov_top = g_ov_sel - vis + 1; }
			setrow *row = &cat->rows[g_ov_sel];
			int row_locked = row == &sys_rows[4] && sys_rows[0].val;
			if (left && !row_locked) {
				if (row->type == ROW_CHOICE) row->val = (row->val + row->nchoices - 1) % row->nchoices;
				else if (row == &xbox_rows[XBOX_FAN_ROW]) row->val = xbox_fan_step(row->val, -1);
				else if (row->type == ROW_SLIDER) { row->val -= 5; if (row->val < 0) row->val = 0; }
			}
			if (right && !row_locked) {
				if (row->type == ROW_CHOICE) row->val = (row->val + 1) % row->nchoices;
				else if (row == &xbox_rows[XBOX_FAN_ROW]) row->val = xbox_fan_step(row->val, 1);
				else if (row->type == ROW_SLIDER) { row->val += 5; if (row->val > 100) row->val = 100; }
			}
			if (row == &sys_rows[0] && row->val) sys_rows[4].val = 0;
			if (row == &xbox_rows[XBOX_FTP_ROW] && row->val != g_gui_settings.ftp_enabled) {
				g_gui_settings.ftp_enabled = row->val;
				if (row->val) xbox_ftp_start();
				else xbox_ftp_stop();
				xbox_config_save();
			}
			if (a_press && g_ov_cat == 4) {           /* Directory Setup: open picker / rescan / disc test */
				if (g_ov_sel <= 2) pick_open(g_ov_sel);
				else if (g_ov_sel == 3) scan_games();           /* Rescan Library */
				else {                                           /* Test Disc Drive: toggle + probe */
					g_dvd_diag = !g_dvd_diag;
					if (g_dvd_diag) xbox_physcd_run();
					dir_rows[4].disp = g_dvd_diag ? "On" : "Off";
				}
			}
			if (b_press) {
				/* Resolution changed -> persist all settings and soft-reset so the new
				 * output mode applies (the relaunch recreates the device + GUI at it). */
				if (g_ov_cat == 1 && vid_rows[VID_RES_ROW].val != g_gui_settings.video_mode) {
					xbox_ftp_stop();
					gui_commit_settings();
					xbox_soft_reset();                /* saves + relaunches; does not return */
				}
				g_overlay = 0;
			}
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
				if (right) focus = F_EXIT;
				if (a_press || (pressed & XINPUT_GAMEPAD_START)) return launch_sel();  /* launch */
			} else if (focus == F_EXIT) {
				if (a_press) {
					gui_commit_settings();            /* menu rows -> settings, so edits made without a launch are kept */
					xbox_exit_dashboard();            /* saves settings; does not return */
				}
				else if (up || left || b_press) focus = F_LIST;
			} else if (focus == F_FILT) {
				if (a_press) { g_gutter = 1; g_gut_sel = g_active_filter; g_gut_top = g_gut_sel > GUT_VIS-1 ? g_gut_sel - GUT_VIS + 1 : 0; }
				else {
					int dir = up ? 0 : down ? 1 : left ? 2 : right ? 3 : -1;
					if (dir >= 0 && g_nbr[F_FILT][dir] >= 0) focus = g_nbr[F_FILT][dir];
				}
				if (pressed & XINPUT_GAMEPAD_START) return launch_sel();
			} else { /* settings buttons */
				if (a_press) { g_overlay = 1; g_ov_cat = focus; g_ov_sel = 0; g_ov_top = 0; }
				else {
					int dir = up ? 0 : down ? 1 : left ? 2 : right ? 3 : -1;
					if (dir >= 0 && g_nbr[focus][dir] >= 0) focus = g_nbr[focus][dir];
				}
				if (pressed & XINPUT_GAMEPAD_START) return launch_sel();
			}
		}

		/* cover art for the highlighted game, debounced so fast scrolling doesn't
		 * thrash the D3DX loader / disc-serial reads */
		{
			int gi = (g_nview > 0) ? g_view[g_sel] : -1;
			if (gi != g_cover_want) { g_cover_want = gi; g_cover_delay = 6; }
			else if (g_cover_delay > 0 && --g_cover_delay == 0 && g_cover_for != gi) {
				load_cover_for_game(gi); g_cover_for = gi;
			}
		}

		render_main(focus);
		if (g_gutter)  render_gutter();
		if (g_overlay) render_overlay();
		if (g_pick)    render_picker();
		g_dev->Present(NULL, NULL, NULL, NULL);

		prev = btn; prev_a = a[0]; prev_b = a[1];
	}
}
