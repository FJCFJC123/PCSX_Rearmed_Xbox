//-----------------------------------------------------------------------------
// GPU software-renderer smoke test. Brings up a DX8 device, hands it to our
// vout, then runs the gpulib + gpu_unai + DX8-vout chain (no CPU/BIOS): issues
// raw PS1 GPU commands and presents the rasterized VRAM. Expect a dark-blue
// field with a red triangle = the software GPU path works on the console.
//-----------------------------------------------------------------------------

#include <xtl.h>

extern "C" void xbox_dx8_set_device(void *dev);
extern "C" void xbox_dx8_prealloc(void);
extern "C" int  xbox_fastmem_init(void);   /* PTE-aliased mirrored RAM self-test */
extern "C" int  run_gpu_smoke_test(void);
extern "C" int  run_pcsx_bios_render(void);
extern "C" int  run_pcsx_cd_boot(const char *iso_path);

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

/* Find the first disc image next to the XBE: scan D:\ (which aliases the XBE's
 * own directory on the Xbox) for *.bin, skipping the BIOS (SCPH1001.BIN). Lets
 * you just drop any game .bin in beside default.xbe + SCPH1001.BIN. */
static const char *build_dpath(char *path, const char *fname)
{
    char *d = path; const char *s;
    for (s = "D:\\";  *s; ) *d++ = *s++;
    for (s = fname;   *s; ) *d++ = *s++;
    *d = 0;
    return path;
}

static const char *find_rom(void)
{
    static char path[96];
    WIN32_FIND_DATA fd;
    HANDLE h;

    /* Prefer a .cue: multi-track discs ship one .bin per track, and picking a
     * raw .bin off the XISO (FindFirstFile returns tree order, not sorted) can
     * grab an audio track. cdriso parses the .cue and binds the data track. */
    h = FindFirstFile("D:\\*.cue", &fd);
    if (h != INVALID_HANDLE_VALUE) {
        build_dpath(path, fd.cFileName);
        FindClose(h);
        return path;
    }

    /* No cue -> first .bin next to the XBE (excluding the BIOS). */
    h = FindFirstFile("D:\\*.bin", &fd);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    do {
        if (!ci_eq(fd.cFileName, "SCPH1001.BIN")) {
            build_dpath(path, fd.cFileName);
            FindClose(h);
            return path;
        }
    } while (FindNextFile(h, &fd));
    FindClose(h);
    return NULL;
}

void __cdecl main()
{
    D3DPRESENT_PARAMETERS pp;
    ZeroMemory(&pp, sizeof(pp));
    pp.BackBufferWidth            = 640;
    pp.BackBufferHeight           = 480;
    pp.BackBufferFormat           = D3DFMT_X8R8G8B8;
    pp.BackBufferCount            = 1;
    pp.SwapEffect                 = D3DSWAPEFFECT_COPY;  /* preserve backbuffer -> persistent framebuffer (no flicker), the renderer never clears */
    pp.Flags                      = D3DPRESENTFLAG_PROGRESSIVE;
    pp.FullScreen_RefreshRateInHz = 60;
    /* vsync the present: on real 733MHz HW lightrec runs FASTER than realtime, so
     * without a cap it free-runs (~2x). INTERVAL_ONE paces the present to the 60Hz
     * NTSC display = correct speed. (xemu is slower than realtime so it never hits
     * this cap; the audio throttle is the limiter there.) */
    pp.FullScreen_PresentationInterval = D3DPRESENT_INTERVAL_ONE;

    IDirect3D8*       d3d = Direct3DCreate8(D3D_SDK_VERSION);
    IDirect3DDevice8* dev = NULL;
    d3d->CreateDevice(0, D3DDEVTYPE_HAL, NULL,
                      D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);

    xbox_dx8_set_device(dev);
    xbox_dx8_prealloc();   /* texture cache (128MB upper bank) BEFORE audio inits */
    xbox_fastmem_init();   /* PTE-aliased mirrored RAM for lightrec fast memory */

    {
        const char *rom = find_rom();   /* first .bin next to the XBE (excluding the BIOS) */
        if (rom)
            run_pcsx_cd_boot(rom);
    }

    // no .bin found / boot failed: solid red so it's obvious something's wrong
    for (;;) {
        if (dev) { dev->Clear(0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(200, 0, 0), 1.0f, 0);
                   dev->Present(NULL, NULL, NULL, NULL); }
    }
}
