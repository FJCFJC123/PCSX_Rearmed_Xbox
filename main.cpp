//-----------------------------------------------------------------------------
// GPU software-renderer smoke test. Brings up a DX8 device, hands it to our
// vout, then runs the gpulib + gpu_unai + DX8-vout chain (no CPU/BIOS): issues
// raw PS1 GPU commands and presents the rasterized VRAM. Expect a dark-blue
// field with a red triangle = the software GPU path works on the console.
//-----------------------------------------------------------------------------

#include <xtl.h>
#include <stdio.h>
#include "xbox_paths.h"
#include "xbox_gui_settings.h"
#include "xbox_fan.h"
#include "xbox_profile.h"

extern "C" int xbox_chd_extract(const char *chd_path, const char *out_bin, const char *out_cue);
extern "C" const char *xbox_chd_resolve_slot(const char *chd_path);

extern "C" void xbox_dx8_set_device(void *dev);
extern "C" void xbox_dx8_set_screen(int fb_w, int fb_h);
extern "C" void xbox_dx8_set_req_mode(int vm);
extern "C" void xbox_dx8_set_vf(int bits);
extern "C" void xbox_dx8_prealloc(void);
extern "C" void *xbox_codepage_alloc(unsigned int size);   /* xbox_codepage.c */
extern "C" int  xbox_fastmem_init(void);   /* PTE-aliased mirrored RAM self-test */
extern "C" int  run_gpu_smoke_test(void);
extern "C" int  run_pcsx_bios_render(void);
extern "C" int  run_pcsx_cd_boot(const char *iso_path);
extern "C" const char *xbox_gui_run(void *device);
extern "C" void xbox_gui_release_textures(void);
extern "C" void xbox_gui_finish_preload(void);
extern "C" void xbox_dx8_set_flip_count(unsigned count);

/* case-insensitive string equality (RXDK CRT is thin; avoid stricmp dependency) */
static int ci_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char ca = *a, cb = *b;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return 0;
    }
    return *a == 0 && *b == 0;
}

/* Scan a directory for the first disc image: prefer a .cue (multi-track discs
 * ship one .bin per track; a raw .bin in XISO tree order can be an audio track,
 * while cdriso parses the .cue and binds the data track), else the first .bin
 * (excluding the BIOS). */
static const char *scan_dir_for_rom(const char *dir)
{
    static char path[160];
    char pat[160];
    WIN32_FIND_DATA fd;
    HANDLE h;

    sprintf(pat, "%s\\*.cue", dir);
    h = FindFirstFile(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        sprintf(path, "%s\\%s", dir, fd.cFileName);
        FindClose(h);
        return path;
    }

    sprintf(pat, "%s\\*.bin", dir);
    h = FindFirstFile(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    do {
        if (!ci_eq(fd.cFileName, "SCPH1001.BIN")) {
            sprintf(path, "%s\\%s", dir, fd.cFileName);
            FindClose(h);
            return path;
        }
    } while (FindNextFile(h, &fd));
    FindClose(h);
    return NULL;
}

/* configured ROM folder first, then D:\ (the XBE dir) so ISO-on-DVD testing
 * still finds the disc packed beside default.xbe. */
static const char *find_rom(void)
{
    const char *r = scan_dir_for_rom(g_path_roms);
    if (r) return r;
    return scan_dir_for_rom("D:");
}

/* If rom is a .chd, extract it to a utility partition (X/Y/Z) and return the
 * generated .cue to boot. Non-.chd paths pass straight through. Short-term: a
 * single fixed temp slot; the LRU "3 cartridge" slot manager comes later. */
static const char *resolve_chd(const char *rom)
{
    int L = rom ? (int)lstrlen(rom) : 0;
    if (L < 4) return rom;
    if (!ci_eq(rom + L - 4, ".chd")) return rom;   /* not a CHD */
    if (g_gui_settings.chd_live) return rom;       /* Live: cdriso decodes the .chd on the fly */

    /* Preload: extract into a serial-keyed X/Y/Z slot (quick-boot if already there);
     * if no utility partition is usable, fall back to live decode so it still boots. */
    {
        const char *cue = xbox_chd_resolve_slot(rom);
        return cue ? cue : rom;
    }
}

void __cdecl main()
{
    /* Load config FIRST so the saved output resolution drives the device we create. */
    xbox_paths_init();     /* detect F:/G: data root, load ps1emu.cfg (paths+settings) */

    /* Output resolution: g_gui_settings.video_mode (0=SD 480, 1=720p, 2=1080i).
     * Stock consoles can request up to 720p. We do not use
     * XGetVideoFlags to gate HD (the dashboard may not advertise a mode the
     * TV actually supports); instead we TRY the requested mode and step down to the
     * next on CreateDevice failure, so an unsupported mode falls back cleanly to SD.
     * A change in the GUI is saved and applied via the soft reset (relaunch). */
    DWORD vf = XGetVideoFlags();
    MEMORYSTATUS ms; GlobalMemoryStatus(&ms);
    int is128 = ms.dwTotalPhys > (80u << 20);      /* same threshold the texcache uses */

    int want = g_gui_settings.video_mode;
    if (!is128 && want > 1) want = 1;              /* 1080i needs 128 MB */

    /* candidate device modes, highest requested first, always ending at SD 640x480 */
    struct { int w, h; DWORD flags; } cand[3];
    int ncand = 0;
    if (want >= 2) { cand[ncand].w = 1920; cand[ncand].h = 1080;  /* 1080i: full progressive RT, presented interlaced */
                     cand[ncand].flags = D3DPRESENTFLAG_INTERLACED  | D3DPRESENTFLAG_WIDESCREEN; ncand++; }
    if (want >= 1) { cand[ncand].w = 1280; cand[ncand].h = 720;
                     cand[ncand].flags = D3DPRESENTFLAG_PROGRESSIVE | D3DPRESENTFLAG_WIDESCREEN; ncand++; }
    cand[ncand].w = 640; cand[ncand].h = 480;
    /* SD: progressive only when 480p is available, else interlaced (forcing
     * progressive on a composite/480i cable makes CreateDevice fail). */
    cand[ncand].flags = (vf & XC_VIDEO_FLAGS_HDTV_480p)
                            ? D3DPRESENTFLAG_PROGRESSIVE : D3DPRESENTFLAG_INTERLACED;
    ncand++;

    IDirect3D8*       d3d = Direct3DCreate8(D3D_SDK_VERSION);
    IDirect3DDevice8* dev = NULL;
    /* Enlarge the GPU push-buffer (default 512KB / 32KB kickoff) BEFORE CreateDevice.
     * The 512KB default is what actually capped distinct palette/texture binds per frame
     * (the "~256 freeze" was push-buffer exhaustion, NOT a palette-HW wall - see
     * palette-research.md). More headroom lets us raise PAL_MAX_BINDS so the paletted path
     * stops overflowing into the 16bpp fallback. 2MB/64KB: 2MB is a multiple of 64KB and
     * 2MB/64KB=32 (>=4), per the SetPushBufferSize constraints. */
    if (d3d) d3d->SetPushBufferSize(2 * 1024 * 1024, 64 * 1024);
    int fb_w = 640, fb_h = 480;
    for (int ci = 0; ci < ncand && !dev; ci++) {
        D3DPRESENT_PARAMETERS pp;
        ZeroMemory(&pp, sizeof(pp));
        pp.BackBufferWidth            = cand[ci].w;
        pp.BackBufferHeight           = cand[ci].h;
        pp.BackBufferFormat           = D3DFMT_X8R8G8B8;
        /* One front buffer plus one back on stock, two backs on 128 MB.
         * Persistent game pages are separate from the physical flip chain. */
        pp.BackBufferCount            = is128 ? 2 : 1;   /* 128MB: triple (HD perf). 64MB: double -- saves a backbuffer we can't spare */
        pp.SwapEffect                 = D3DSWAPEFFECT_FLIP;
        pp.Flags                      = cand[ci].flags;
        pp.FullScreen_RefreshRateInHz = 60;
        /* Keep INTERVAL_ONE for tear-free output; with triple buffering Present no longer
         * blocks, so the wall-clock limiter (xbox_frametime.c) is the speed pacer. */
        pp.FullScreen_PresentationInterval = D3DPRESENT_INTERVAL_ONE;
        HRESULT result = d3d->CreateDevice(0, D3DDEVTYPE_HAL, NULL,
                                           D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
#ifdef XP_PROBE
        /* Preserve the initial device result even if a later candidate succeeds. */
        if (!ci) {
            xp_boot_video = (unsigned)g_gui_settings.video_mode;
            xp_mode_attempt = cand[ci].h == 1080 ? 2 : cand[ci].h == 720 ? 1 : 0;
            xp_mode_result = (unsigned)result;
        }
#endif
        if (SUCCEEDED(result) && dev) {
            fb_w = cand[ci].w; fb_h = cand[ci].h;
            xbox_dx8_set_flip_count(pp.BackBufferCount + 1);
        } else {
            dev = NULL;
        }
    }

    xbox_dx8_set_device(dev);
    xbox_dx8_set_req_mode(g_gui_settings.video_mode);  /* DIAG: raw cfg mode, before RAM/CreateDevice clamps */
    /* DIAG: what the console/cable advertises -> tells us if HD is even possible.
     * bit0=480p, bit1=720p, bit2=1080i, bit3=widescreen (VF=0/1 => SD-only cable). */
    { int vfb = ((vf & XC_VIDEO_FLAGS_HDTV_480p)  ? 1 : 0)
              | ((vf & XC_VIDEO_FLAGS_HDTV_720p)  ? 2 : 0)
              | ((vf & XC_VIDEO_FLAGS_HDTV_1080i) ? 4 : 0)
              | ((vf & XC_VIDEO_FLAGS_WIDESCREEN) ? 8 : 0);
      xbox_dx8_set_vf(vfb);
#ifdef XP_PROBE
      xp_video_flags = (unsigned)vfb;
#endif
    }
    xbox_dx8_set_screen(fb_w, fb_h);  /* output geometry (pillarbox 4:3 in HD); SD == unchanged */
    xbox_dx8_prealloc();   /* texture cache (128MB upper bank) BEFORE audio inits */
    xbox_fastmem_init();   /* PTE-aliased mirrored RAM for lightrec fast memory */
    xbox_codepage_alloc(8u * 1024 * 1024);   /* recompiler code buffer on 4 MB pages, while memory is unfragmented */

    /* front-end GUI: returns the selected game's path (or NULL -> fall back to
     * scanning D:\ for a disc packed beside the XBE, i.e. ISO-on-DVD testing). */
    {
        const char *sel = xbox_gui_run(dev);
        xbox_gui_release_textures();   /* keep the atlas through CHD progress */
        const char *rom = sel ? sel : find_rom();
        if (rom) rom = resolve_chd(rom);
        xbox_gui_finish_preload();
        if (rom) {
            xbox_fan_start(xbox_gui_fan_target());
            run_pcsx_cd_boot(rom);
            xbox_fan_stop();
        }
    }

    // no .bin found / boot failed: solid red so it's obvious something's wrong
    for (;;) {
        if (dev) { dev->Clear(0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(200, 0, 0), 1.0f, 0);
                   dev->Present(NULL, NULL, NULL, NULL); }
    }
}
