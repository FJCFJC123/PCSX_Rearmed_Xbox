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

extern "C" int xbox_chd_extract(const char *chd_path, const char *out_bin, const char *out_cue);
extern "C" const char *xbox_chd_resolve_slot(const char *chd_path);

extern "C" void xbox_dx8_set_device(void *dev);
extern "C" void xbox_dx8_prealloc(void);
extern "C" int  xbox_fastmem_init(void);   /* PTE-aliased mirrored RAM self-test */
extern "C" int  run_gpu_smoke_test(void);
extern "C" int  run_pcsx_bios_render(void);
extern "C" int  run_pcsx_cd_boot(const char *iso_path);
extern "C" const char *xbox_gui_run(void *device);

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
    /* Video mode: the dashboard reports what the cable/TV supports. Composite is
     * 480i (interlaced) -- forcing D3DPRESENTFLAG_PROGRESSIVE there makes
     * CreateDevice return NULL, which skips the GUI and leaves the emulator
     * rendering to nothing (black screen, audio only). Use progressive only when
     * 480p is available; else interlaced. (Backbuffer stays 640x480 for now -- the
     * renderer assumes SD; HD/720p is a later pass with emulation render-scaling.) */
    DWORD vf = XGetVideoFlags();

    D3DPRESENT_PARAMETERS pp;
    ZeroMemory(&pp, sizeof(pp));
    pp.BackBufferWidth            = 640;
    pp.BackBufferHeight           = 480;
    pp.BackBufferFormat           = D3DFMT_X8R8G8B8;
    pp.BackBufferCount            = 1;
    pp.SwapEffect                 = D3DSWAPEFFECT_COPY;  /* persistent framebuffer (no flicker), the renderer never clears */
    pp.Flags                      = (vf & XC_VIDEO_FLAGS_HDTV_480p)
                                        ? D3DPRESENTFLAG_PROGRESSIVE
                                        : D3DPRESENTFLAG_INTERLACED;
    pp.FullScreen_RefreshRateInHz = 60;
    /* vsync the present: on real 733MHz HW lightrec runs FASTER than realtime, so
     * INTERVAL_ONE paces the present to the display = correct speed. */
    pp.FullScreen_PresentationInterval = D3DPRESENT_INTERVAL_ONE;

    IDirect3D8*       d3d = Direct3DCreate8(D3D_SDK_VERSION);
    IDirect3DDevice8* dev = NULL;
    if (FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, NULL,
                                 D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev)) || !dev) {
        /* fallback: some modes reject the first flag choice -- try interlaced. */
        pp.Flags = D3DPRESENTFLAG_INTERLACED;
        d3d->CreateDevice(0, D3DDEVTYPE_HAL, NULL,
                          D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
    }

    xbox_dx8_set_device(dev);
    xbox_dx8_prealloc();   /* texture cache (128MB upper bank) BEFORE audio inits */
    xbox_fastmem_init();   /* PTE-aliased mirrored RAM for lightrec fast memory */

    xbox_paths_init();     /* detect F:/G: data root, load ps1emu.cfg (paths+settings) */

    /* front-end GUI: returns the selected game's path (or NULL -> fall back to
     * scanning D:\ for a disc packed beside the XBE, i.e. ISO-on-DVD testing). */
    {
        const char *sel = xbox_gui_run(dev);
        const char *rom = sel ? sel : find_rom();
        if (rom) {
            rom = resolve_chd(rom);          /* .chd -> extract to X/Y/Z, boot the .cue */
            if (rom)
                run_pcsx_cd_boot(rom);
        }
    }

    // no .bin found / boot failed: solid red so it's obvious something's wrong
    for (;;) {
        if (dev) { dev->Clear(0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(200, 0, 0), 1.0f, 0);
                   dev->Present(NULL, NULL, NULL, NULL); }
    }
}
