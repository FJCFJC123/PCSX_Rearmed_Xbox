/* Exercise the Xbox config reader and writer in the runner's scratch directory.
 * Never mount partitions or relaunch anything from a host test. */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>
/* Emulate existing mappings and a rejected G: link. */
static DWORD test_attributes(const char *name)
{
    assert(strlen(name)==3 && !strcmp(name+1,":\\"));
    return strchr("EFZ",name[0]) ? FILE_ATTRIBUTE_DIRECTORY : INVALID_FILE_ATTRIBUTES;
}
#undef GetFileAttributes
#define GetFileAttributes test_attributes
#define XLaunchNewImage(path,data) abort()
#include "../../xbox/xbox_paths.c"

xbox_gui_settings_t g_gui_settings;
static int created,removed;
long __stdcall IoCreateSymbolicLink(ANSI_STR *link, ANSI_STR *dev)
{
    const char *letters="ECXYZFG";
    char expected[64];
    unsigned char drive=link->Buffer[4];
    assert(strchr("CXYG",drive) && link->Length==6 && !strncmp(link->Buffer,"\\??\\",4));
    sprintf(expected,"\\Device\\Harddisk0\\Partition%d",(int)(strchr(letters,drive)-letters)+1);
    assert(!strcmp(dev->Buffer,expected));
    if (drive=='G') return -1;
    created++;
    return 0;
}
long __stdcall IoDeleteSymbolicLink(ANSI_STR *link)
{
    assert(strchr("CXY",link->Buffer[4]));
    removed++;
    return 0;
}
void xbox_dx8_shutdown(void) { abort(); }
void xbox_fastmem_teardown(void) { abort(); }
void xbox_cdlog_flush(void) { abort(); }
void xbox_codepage_teardown(void) { abort(); }

int main(void)
{
    FILE *legacy;
    char cfg[1024]={0};
    xbox_paths_ftp_drives(1);
    xbox_paths_ftp_drives(1);
    assert(created==3 && removed==0);
    xbox_paths_ftp_drives(0);
    xbox_paths_ftp_drives(0);
    assert(removed==3);
    strcpy(g_path_root, ".");
    assert(GetFileAttributesA("ps1emu.cfg") == INVALID_FILE_ATTRIBUTES);
    legacy = fopen("ps1emu.cfg", "wb");
    assert(legacy);
    fputs("vmode=1\r\naspect=2\r\nguisfx=1\r\nroms=F:\\Games\r\n", legacy);
    fclose(legacy);
    load_config();
    assert(!g_gui_settings.ftp_enabled);
    legacy=fopen("ps1emu.cfg","ab");
    assert(legacy);
    fputs("diag=1\r\nftp=1\r\nftppin=78423012\r\n",legacy);
    fclose(legacy);
    load_config();
    assert(g_gui_settings.ftp_enabled);
    xbox_config_save();
    legacy=fopen("ps1emu.cfg","rb");
    assert(legacy);
    assert(fread(cfg,1,sizeof(cfg)-1,legacy)>0);
    fclose(legacy);
    assert(!strstr(cfg,"ftppin") && !strstr(cfg,"78423012"));
    memset(&g_gui_settings, 0, sizeof g_gui_settings);
    g_path_roms[0] = 0;
    load_config();
    assert(g_gui_settings.ftp_enabled);
    assert(g_gui_settings.video_mode == 1 && g_gui_settings.aspect == 2);
    assert(g_gui_settings.gui_sfx && !strcmp(g_path_roms, "F:\\Games"));
    assert(xbox_debug_overlay_enabled());
    g_gui_settings.diag_overlay = 0;
    g_gui_settings.ftp_enabled = 0;
    xbox_config_save();
    g_gui_settings.ftp_enabled = 1;
    g_gui_settings.diag_overlay = 1;
    load_config();
    assert(!xbox_debug_overlay_enabled());
    assert(!g_gui_settings.ftp_enabled);
    puts("FTP drive mappings, legacy settings, PIN removal and On/Off persistence passed");
    return 0;
}
