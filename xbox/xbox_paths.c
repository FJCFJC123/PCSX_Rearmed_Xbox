/*
 * xbox_paths.c - partition auto-detect + persistent config (see xbox_paths.h).
 */
#include "xbox_profile.h"
#include <xtl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xbox_paths.h"
#include "xbox_gui_settings.h"

/* Cache lines of a block the dispatcher asks for ahead of time (0 to 6).
 * "prefetch=N" in ps1emu.cfg. Off by default: measured on the console it
 * costs as much as it saves, even with the code buffer on 4 MB pages. */
int xbox_prefetch_lines = 0;

char g_path_root[128]   = "D:";
char g_path_roms[128]   = "D:";
char g_path_covers[128] = "D:\\covers";
char g_path_bios[128]   = "D:\\SCPH1001.BIN";

static int dir_exists(const char *p)
{
	DWORD a = GetFileAttributes(p);
	return a != 0xFFFFFFFF;
}

/* Kernel symbolic-link mount: when the XBE boots from DVD the large HDD data
 * partitions (F: = Partition6, G: = Partition7) aren't auto-mounted, so map them
 * ourselves. No-op if already mounted; a dangling link on a drive that lacks the
 * partition just reads back as "not present" and we fall through. */
typedef struct _ANSI_STR { unsigned short Length, MaximumLength; char *Buffer; } ANSI_STR;
extern long __stdcall IoCreateSymbolicLink(ANSI_STR *link, ANSI_STR *dev);
extern long __stdcall IoDeleteSymbolicLink(ANSI_STR *link);

static void astr(ANSI_STR *s, char *b) { unsigned short L = 0; while (b[L]) L++; s->Length = L; s->MaximumLength = (unsigned short)(L + 1); s->Buffer = b; }
static void mount_part(char *drive, char *device)
{
	ANSI_STR d, t; astr(&d, drive); astr(&t, device);
	IoDeleteSymbolicLink(&d);          /* clear a stale link first */
	IoCreateSymbolicLink(&d, &t);
}
static void mount_partitions(void)
{
	char fl[] = "\\??\\F:", fd[] = "\\Device\\Harddisk0\\Partition6";
	char gl[] = "\\??\\G:", gd[] = "\\Device\\Harddisk0\\Partition7";
	if (!dir_exists("F:\\")) mount_part(fl, fd);
	if (!dir_exists("G:\\")) mount_part(gl, gd);
}
/* Keep dashboard mappings, including D: (the running title), intact.
 * For dashboard-style FTP, add missing drive letters for data, system,
 * caches and extended volumes. The FTP root probes each link before use.
 * Only remove links successfully created here, never an existing mapping. */
void xbox_paths_ftp_drives(int enable)
{
	static const char letters[] = "ECXYZFG"; /* Harddisk0 partitions 1..7 */
	static unsigned added;
	char root[] = "?:\\", link[] = "\\??\\?:", target[] = "\\Device\\Harddisk0\\Partition0";
	unsigned i;
	for (i = 0; i < sizeof(letters)-1; i++) {
		unsigned bit = 1u << i;
		ANSI_STR name, dev;
		root[0] = link[4] = letters[i];
		astr(&name, link);
		if (!enable) {
			if ((added & bit) && IoDeleteSymbolicLink(&name) >= 0) added &= ~bit;
		} else if (!(added & bit) && !dir_exists(root)) {
			target[sizeof(target)-2] = (char)('1' + i);
			astr(&dev, target);
			if (IoCreateSymbolicLink(&name, &dev) >= 0) added |= bit;
		}
	}
}

static void ensure_dir(const char *p)
{
	if (!dir_exists(p)) CreateDirectory(p, NULL);
}
static void ensure_parent(const char *file)   /* mkdir the directory holding 'file' */
{
	char d[128]; char *s;
	strncpy(d, file, sizeof(d) - 1); d[sizeof(d) - 1] = 0;
	s = strrchr(d, '\\');
	if (s) { *s = 0; ensure_dir(d); }
}

/* part is a drive base like "F:" (large HDD partition) or "D:" (XBE-dir fallback) */
static void set_defaults_for_part(const char *part)
{
	if (part[0] == 'D') {                  /* fallback: flat layout in the XBE dir */
		strcpy(g_path_root,   "D:");
		strcpy(g_path_roms,   "D:");
		strcpy(g_path_covers, "D:\\covers");
		strcpy(g_path_bios,   "D:\\SCPH1001.BIN");
		return;
	}
	sprintf(g_path_root,   "%s\\PS1Emu", part);
	sprintf(g_path_roms,   "%s\\PS1Emu\\roms", part);
	sprintf(g_path_covers, "%s\\PS1Emu\\covers", part);
	sprintf(g_path_bios,   "%s\\PS1Emu\\bios\\SCPH1001.BIN", part);
}

static void cfg_path(char *out) { sprintf(out, "%s\\ps1emu.cfg", g_path_root); }

/* ---- memory cards ----
 * Plain files in a "memcards" folder beside default.xbe. When that folder is
 * read-only (disc boot) they go under the data root instead. Never the title
 * save areas (T:/U:), which the image no longer asks the system to set up. */
static int can_write_dir(const char *dir)
{
	char probe[176];
	HANDLE f;
	ensure_dir(dir);
	sprintf(probe, "%s\\probe.tmp", dir);
	f = CreateFile(probe, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) return 0;
	CloseHandle(f);
	DeleteFile(probe);
	return 1;
}

/* Earlier builds kept one card in the title save area. Copy it across once
 * so saves carry over. The old file is only read, never changed or removed. */
static void import_old_card(const char *dst)
{
	char link[] = "\\??\\Q:";
	char target[] = "\\Device\\Harddisk0\\Partition1\\TDATA\\50535258";
	ANSI_STR name, dev;
	if (dir_exists("T:\\mcd1.mcd")) { CopyFile("T:\\mcd1.mcd", dst, TRUE); return; }
	astr(&name, link); astr(&dev, target);
	if (IoCreateSymbolicLink(&name, &dev) < 0) return;   /* letter in use: skip */
	if (dir_exists("Q:\\mcd1.mcd")) CopyFile("Q:\\mcd1.mcd", dst, TRUE);
	IoDeleteSymbolicLink(&name);
}

void xbox_paths_memcard(int slot, char *out)
{
	static char dir[144];
	if (!dir[0]) {
		strcpy(dir, "D:\\memcards");
		if (!can_write_dir(dir)) {
			sprintf(dir, "%s\\memcards", g_path_root);
			ensure_dir(dir);
		}
	}
	sprintf(out, "%s\\mcd%d.mcd", dir, slot);
	if (slot == 1 && !dir_exists(out)) import_old_card(out);
}

static void load_config(void)
{
	char path[160];
	HANDLE f;
	DWORD sz, rd = 0;
	char *buf, *line;

	cfg_path(path);
	f = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) return;
	sz = GetFileSize(f, NULL);
	if (sz == 0 || sz > 8192) { CloseHandle(f); return; }
	buf = (char *)malloc(sz + 1);
	if (!buf) { CloseHandle(f); return; }
	ReadFile(f, buf, sz, &rd, NULL); CloseHandle(f); buf[rd] = 0;

	line = buf;
	while (line && *line) {
		char *nl = strchr(line, '\n');
		char *eq;
		if (nl) *nl = 0;
		eq = strchr(line, '=');
		if (eq) {
			char *k = line, *v = eq + 1;
			size_t vl;
			*eq = 0;
			vl = strlen(v);
			if (vl && v[vl - 1] == '\r') v[--vl] = 0;
			if      (!strcmp(k, "roms"))     { strncpy(g_path_roms, v, 127);   g_path_roms[127] = 0; }
			else if (!strcmp(k, "covers"))   { strncpy(g_path_covers, v, 127); g_path_covers[127] = 0; }
			else if (!strcmp(k, "bios"))     { strncpy(g_path_bios, v, 127);   g_path_bios[127] = 0; }
			else if (!strcmp(k, "cpu"))      g_gui_settings.cpu_interp = atoi(v);
			else if (!strcmp(k, "hle"))      g_gui_settings.use_hle    = atoi(v);
			else if (!strcmp(k, "region"))   g_gui_settings.region     = atoi(v);
			else if (!strcmp(k, "fastboot")) g_gui_settings.fast_boot  = atoi(v);
			else if (!strcmp(k, "volume"))   g_gui_settings.volume     = atoi(v);
			else if (!strcmp(k, "reverb"))   g_gui_settings.reverb     = atoi(v);
			else if (!strcmp(k, "interp"))   g_gui_settings.interp     = atoi(v);
			else if (!strcmp(k, "xapitch"))  g_gui_settings.xa_pitch   = atoi(v);
			else if (!strcmp(k, "hwspu"))    g_gui_settings.hw_spu       = atoi(v);
			else if (!strcmp(k, "xa"))       g_gui_settings.xa_audio     = atoi(v);
			else if (!strcmp(k, "cdda"))     g_gui_settings.cd_audio     = atoi(v);
			/* "clock" and "chdlive" are no longer options: an old cfg's values
			 * are ignored (always wall-clock, always live CHD decode). */
			else if (!strcmp(k, "diag"))     g_gui_settings.diag_overlay = atoi(v);
			else if (!strcmp(k, "guisfx"))   g_gui_settings.gui_sfx      = atoi(v);
			else if (!strcmp(k, "pgxp"))     g_gui_settings.pgxp         = atoi(v);
			else if (!strcmp(k, "vmode"))    g_gui_settings.video_mode   = atoi(v);
			else if (!strcmp(k, "aspect"))   g_gui_settings.aspect       = atoi(v);
			else if (!strcmp(k, "ftp"))      g_gui_settings.ftp_enabled  = !strcmp(v, "1");
			else if (!strcmp(k, "multitap")) { int n = atoi(v); g_gui_settings.multitap = n < 0 || n > 2 ? 0 : n; }
			else if (!strcmp(k, "scan"))     g_gui_settings.scanlines    = !strcmp(v, "1");
			else if (!strcmp(k, "fps"))      g_gui_settings.show_fps     = !strcmp(v, "1");
			else if (!strcmp(k, "prefetch")) { int n = atoi(v); xbox_prefetch_lines = n < 0 ? 0 : n > 6 ? 6 : n; }
		}
		line = nl ? nl + 1 : 0;
	}
	g_gui_settings.valid = 1;
	free(buf);
}

void xbox_paths_init(void)
{
	mount_partitions();                    /* make F:/G: reachable even from a DVD boot */

	if      (dir_exists("F:\\")) set_defaults_for_part("F:");
	else if (dir_exists("G:\\")) set_defaults_for_part("G:");
	else                         set_defaults_for_part("D:");

	if (g_path_root[0] != 'D') {            /* build the tree on the writable partition */
		ensure_dir(g_path_root);
		ensure_dir(g_path_roms);
		ensure_dir(g_path_covers);
		ensure_parent(g_path_bios);
	}
	load_config();                         /* user overrides (paths + settings) */
}

void xbox_config_save(void)
{
	char path[160];
	char out[1024];
	HANDLE f;
	DWORD wr = 0;
	int n;

	cfg_path(path);
	n = sprintf(out,
		"roms=%s\ncovers=%s\nbios=%s\n"
		"cpu=%d\nhle=%d\nregion=%d\nfastboot=%d\n"
		"volume=%d\nreverb=%d\ninterp=%d\nxapitch=%d\nhwspu=%d\n"
		"xa=%d\ncdda=%d\nclock=%d\ndiag=%d\nchdlive=%d\nguisfx=%d\npgxp=%d\nvmode=%d\naspect=%d\nftp=%d\nprefetch=%d\nscan=%d\nfps=%d\nmultitap=%d\n",
		g_path_roms, g_path_covers, g_path_bios,
		g_gui_settings.cpu_interp, g_gui_settings.use_hle,
		g_gui_settings.region, g_gui_settings.fast_boot,
		g_gui_settings.volume, g_gui_settings.reverb,
		g_gui_settings.interp, g_gui_settings.xa_pitch,
		g_gui_settings.hw_spu,
		g_gui_settings.xa_audio, g_gui_settings.cd_audio,
		g_gui_settings.master_clock, g_gui_settings.diag_overlay,
		g_gui_settings.chd_live, g_gui_settings.gui_sfx, g_gui_settings.pgxp,
		g_gui_settings.video_mode, g_gui_settings.aspect,
		g_gui_settings.ftp_enabled, xbox_prefetch_lines,
		g_gui_settings.scanlines, g_gui_settings.show_fps,
		g_gui_settings.multitap);

	f = CreateFile(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) return;   /* read-only partition (e.g. DVD test) -> skip */
	WriteFile(f, out, (DWORD)n, &wr, NULL);
	CloseHandle(f);
}

/* In-app soft reset: persist settings, then relaunch our own XBE. The relaunch
 * re-runs main() -- which recreates the D3D device at the saved video_mode and
 * drops back into the front-end GUI -- so it doubles as the "apply resolution"
 * path (no fragile mid-session device Reset). Safe to call from anywhere,
 * including deep inside the emulation loop: XLaunchNewImage tears the title down.
 *
 * RXDK (retail XDK): a NULL title path relaunches the CURRENT image. If a console
 * instead drops to the dashboard here, pass the explicit XBE path ("D:\\default.xbe"). */
extern void xbox_dx8_shutdown(void);     /* xbox_gpu_dx8.cpp: release device before relaunch */
extern void xbox_fastmem_teardown(void); /* xbox_fastmem.c: un-alias PTEs before relaunch */
extern void xbox_codepage_teardown(void); /* xbox_codepage.c: remove the 4 MB code pages */
extern void xbox_cdlog_flush(void);       /* xbox_cdra.c: write the disc read log */

#ifdef _XBOX
#include "xbox_fan.h"
#endif
/* Leave to the dashboard, with the same teardown as a soft reset. */
#ifdef _XBOX
VOID WINAPI HalReturnToFirmware(ULONG Routine);
#endif
void xbox_exit_dashboard(void)
{
#ifdef _XBOX
	xbox_fan_stop();
#endif
#ifdef PSX_PROFILE
	xp_finish();
#endif
	xbox_config_save();
	xbox_cdlog_flush();
	xbox_dx8_shutdown();
	xbox_fastmem_teardown();
	xbox_codepage_teardown();
	XLaunchNewImage(NULL, NULL);   /* a NULL path returns to the dashboard */
#ifdef _XBOX
	HalReturnToFirmware(2);        /* quick reboot, if the launch is refused */
#endif
}

void xbox_soft_reset(void)
{
#ifdef _XBOX
	xbox_fan_stop();
#endif
#ifdef PSX_PROFILE
	xp_finish();
#endif
	xbox_config_save();
	xbox_cdlog_flush();
	/* XLaunchNewImage is a WARM relaunch. Undo our low-level state first so the next
	 * instance starts clean: release the D3D device, and UN-ALIAS the fastmem PTEs --
	 * otherwise title teardown double-frees the aliased physical frames and the
	 * relaunched GUI gets corrupt memory (observed: XFONT text vanishes). */
	xbox_dx8_shutdown();
	xbox_fastmem_teardown();
	xbox_codepage_teardown();
	/* D: always maps to the running title's own folder on Xbox, so this relaunches
	 * THIS xbe (re-runs main() -> new device + GUI). A NULL path reboots to the
	 * dashboard on retail kernels, so relaunch the image explicitly. */
	XLaunchNewImage("D:\\default.xbe", NULL); /* does not return on success */
	XLaunchNewImage(NULL, NULL);              /* last resort if D: relaunch is refused */
}
