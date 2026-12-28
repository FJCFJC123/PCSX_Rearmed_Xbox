/*
 * xbox_paths.h - data-location + persistent config for the front-end.
 *
 * The main emu directory auto-detects to a large HDD partition (F:, fallback G:,
 * fallback D:\ = the XBE's own folder). ROM / cover / BIOS paths default under
 * that root but are user-overridable and persisted to <root>\ps1emu.cfg along
 * with the GUI settings, so choices survive a reboot.
 *
 * Paths are stored WITHOUT a trailing backslash (subpaths are built with "%s\\..").
 */
#ifndef XBOX_PATHS_H
#define XBOX_PATHS_H

#ifdef __cplusplus
extern "C" {
#endif

extern char g_path_root[128];     /* e.g. "F:\\PS1Emu" or "D:" */
extern char g_path_roms[128];     /* ROM scan dir */
extern char g_path_covers[128];   /* cover-art dir */
extern char g_path_bios[128];     /* BIOS file (full path) */

void xbox_paths_ftp_drives(int enable); /* temporary missing HDD links for menu FTP */
void xbox_paths_init(void);       /* detect partition, set defaults, load config */
void xbox_paths_memcard(int slot, char *out);  /* card file for slot 1 or 2; out >= 160 bytes */
void xbox_config_save(void);      /* write settings + paths to <root>\ps1emu.cfg */
void xbox_exit_dashboard(void);  /* save config, leave to the dashboard */
void xbox_soft_reset(void);       /* save config, relaunch the XBE -> back to the GUI */

#ifdef __cplusplus
}
#endif

#endif /* XBOX_PATHS_H */
