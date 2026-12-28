$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$test = Join-Path $env:TEMP ('psx-profile-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $test | Out-Null
Push-Location -LiteralPath $test
try {
    # Use a Win32 VS developer prompt. Stub platform headers in this scratch folder only.
    Set-Content -LiteralPath 'xtl.h' -Value '/* Windows declarations supplied by the test */' -Encoding ASCII
    foreach ($header in @('psxcommon.h', 'plugins.h', 'plugin_lib.h', 'psxcounters.h')) {
        Set-Content -LiteralPath $header -Value '/* Test pad declarations supplied by controls_test.c */' -Encoding ASCII
    }
    & cl.exe /nologo /W4 /O2 /I. "$PSScriptRoot\ftp_config_test.c" /Fe:ftp_config_test.exe
    if ($LASTEXITCODE) { throw 'Compiler failure in ftp_config_test' }
    & .\ftp_config_test.exe
    if ($LASTEXITCODE) { throw 'Menu FTP settings tests failed' }
    # Exercise the same vararg formatter used by the Xbox binary.
    $shim = [IO.File]::ReadAllText((Join-Path $repo 'xbox\xbox_crt_shim.c'))
    $start = $shim.IndexOf('struct sb {', [StringComparison]::Ordinal)
    $end = $shim.IndexOf('static FILE g_iob_dummy', [StringComparison]::Ordinal)
    if ($start -lt 0 -or $end -le $start) { throw 'Missing Xbox formatter test anchors' }
    $formatter = $shim.Substring($start,$end-$start).Replace('__stdio_common_vsprintf','xbox_format_test')
    Set-Content -LiteralPath 'ftp_format.h' -Value $formatter -Encoding ASCII
    & cl.exe /nologo /W4 /O2 /I. "$PSScriptRoot\ftp_test.cpp" ws2_32.lib /Fe:ftp_test.exe
    if ($LASTEXITCODE) { throw 'Compiler failure in ftp_test' }
    & python -B "$PSScriptRoot\ftp_test.py" (Join-Path $test 'ftp_test.exe')
    if ($LASTEXITCODE) { throw 'Menu FTP checks failed' }
    # Compile the actual cache and drawing functions with a tiny
    # simulated device. Keep production code free of extra host-only paths.
    $glue = [IO.File]::ReadAllText((Join-Path $repo 'xbox\xbox_gpu_dx8_glue.c'))
    function Get-GlueFragment([string]$first,[string]$last) {
        $a = $glue.IndexOf($first,[StringComparison]::Ordinal)
        if ($a -lt 0) {throw "Missing renderer test anchor $first"}
        $b = $glue.IndexOf($last,$a,[StringComparison]::Ordinal)
        if ($b -lt 0) {throw "Missing renderer test anchor $last"}
        $glue.Substring($a,$b-$a)
    }
    $primitive = @(
        (Get-GlueFragment 'static int sext11(' "`n").TrimEnd()
        (Get-GlueFragment 'static int prim_too_big_3(' '/* DIAG: track the vertical screen span')
    ) -join "`n"
    Set-Content -LiteralPath 'primitive_under_test.h' -Value $primitive -Encoding ASCII
    $code = @(
        (Get-GlueFragment '#define TEXWIN_MX' 'static int g_cur_blend')
        (Get-GlueFragment '#define CLUT_SOLID' 'static int g_pal_enable')
        (Get-GlueFragment '/* Readback updates CPU VRAM' 'void renderer_flush_queues')
        'static void test_write_rect(int x,int y,int w,int h) { XP_BEGIN(vram); invalidate_texture_pages(x,y,w,h); XP_END(vram); }'
    )
    Set-Content -LiteralPath 'cache_under_test.h' -Value $code -Encoding ASCII
    # Keep GP0 dispatch in the test, including the second triangle of a quad.
    $texture = @(
        (Get-GlueFragment 'static int sext11(' "`n").TrimEnd()
        (Get-GlueFragment 'static unsigned long col(' '/* PS1 RAM address')
        (Get-GlueFragment 'static int blend_of(' '/* PS1 15-bit BGR555')
        (Get-GlueFragment '#define TEX_PALETTED' 'static struct { uint64_t key')
        (Get-GlueFragment '#define UVU(w)' '/* ------------------------------- renderer API')
        'static void dispatch(uint32_t *p) { uint32_t c = p[0]; int cmd = (int)(c >> 24);'
        'g_cur_blend = blend_of(c, ex_regs[1]); switch (cmd) {'
        (Get-GlueFragment 'case 0x24:' '/* flat quad (4pt)')
        (Get-GlueFragment 'case 0x2c:' '/* gouraud poly (3pt)')
        (Get-GlueFragment 'case 0x34:' '/* gouraud quad (4pt)')
        (Get-GlueFragment 'case 0x3c:' '/* Lines and polylines.')
        (Get-GlueFragment 'case 0x64:' 'case 0xe5:')
        (Get-GlueFragment 'case 0xe1:' 'case 0xe3:')
        'default: assert(0); } }'
    )
    Set-Content -LiteralPath 'texture_under_test.h' -Value $texture -Encoding ASCII
    # Exercise the actual screen-copy entry points on a mock DX8 device.
    $backend = [IO.File]::ReadAllText((Join-Path $repo 'xbox\xbox_gpu_dx8.cpp'))
    function Get-BackendFragment([string]$first,[string]$last) {
        $a = $backend.IndexOf($first,[StringComparison]::Ordinal)
        if ($a -lt 0) {throw "Missing DX8 test anchor $first"}
        $b = $backend.IndexOf($last,$a,[StringComparison]::Ordinal)
        if ($b -lt 0) {throw "Missing DX8 test anchor $last"}
        $backend.Substring($a,$b-$a)
    }
    $menu = [IO.File]::ReadAllText((Join-Path $repo 'xbox\xbox_gui.cpp'))
    $boot = [IO.File]::ReadAllText((Join-Path $repo 'pcsx_bios_render.c')).Replace("`r","")
    function Get-DebugFragment([string]$source,[string]$first,[string]$last) {
        $a = $source.IndexOf($first,[StringComparison]::Ordinal)
        if ($a -lt 0) { throw "Missing debug test anchor $first" }
        $b = $source.IndexOf($last,$a,[StringComparison]::Ordinal)
        if ($b -lt 0) { throw "Missing debug test anchor $last" }
        $source.Substring($a,$b-$a)
    }
    $overlay = @(
        (Get-DebugFragment $menu 'extern "C" { xbox_gui_settings_t g_gui_settings =' '/* ---- theme')
        (Get-DebugFragment $menu 'enum { ROW_CHOICE' '/* ---- game library')
        (Get-DebugFragment $menu 'static int clampi(int v' '/* case-insensitive compare')
        (Get-BackendFragment 'static int g_overlay_mode;' 'static PaceMeter g_pace;')
        (Get-BackendFragment 'static void draw_profile_overlays(' '#endif')
        (Get-BackendFragment 'static const char DFONT_CHARS' '#ifdef PSX_PROFILE')
        (Get-BackendFragment 'static int ov_scale(void)' 'static void ov_row(')
        (Get-BackendFragment 'static void fan_number(' '#ifdef PSX_PROFILE')
        'static void boot_recorder() {'
        (Get-DebugFragment $boot 'if (xbox_debug_overlay_enabled()) {' ('#endif' + "`n" + "`tpsxRegs.stop = 0;"))
        '}'
    )
    Set-Content -LiteralPath 'overlay_under_test.h' -Value $overlay -Encoding ASCII
    & cl.exe /nologo /W4 /O2 /I. "/I$repo\xbox" "$PSScriptRoot\overlay_test.cpp" /Fe:overlay_test.exe
    if ($LASTEXITCODE) { throw 'Compiler failure in overlay_test' }
    & .\overlay_test.exe
    if ($LASTEXITCODE) { throw 'Debug overlay test failed' }
    $main = [IO.File]::ReadAllText((Join-Path $repo 'main.cpp'))
    $first = $main.IndexOf('int want = g_gui_settings.video_mode;')
    $last = $main.IndexOf('xbox_dx8_set_screen(fb_w, fb_h);',$first)
    $vertex = @(
        'static void vertex_buffers() {'
        (Get-BackendFragment '/* DrawPrimitiveUP takes CPU pointers.' 'build_rt_vs();')
        '}'
        'static void choose_mode(int is128, DWORD vf) {'
        $main.Substring($first,$last-$first+'xbox_dx8_set_screen(fb_w, fb_h);'.Length)
        '}'
    )
    Set-Content -LiteralPath 'vertex_under_test.h' -Value $vertex -Encoding ASCII
    & cl.exe /nologo /W4 /O2 /I. "$PSScriptRoot\vertex_test.cpp" /Fe:vertex_test.exe
    if ($LASTEXITCODE) { throw 'Compiler failure in vertex_test' }
    & .\vertex_test.exe
    if ($LASTEXITCODE) { throw 'Test failure in vertex_test' }
    & cl.exe /nologo /W4 /O2 /arch:SSE "/I$repo\xbox" "$PSScriptRoot\coverage_test.cpp" /Fe:coverage_test.exe
    if ($LASTEXITCODE) { throw 'Compiler failure in coverage_test' }
    & .\coverage_test.exe
    if ($LASTEXITCODE) { throw 'Coverage mismatch in coverage_test' }
    $replay = @(
        (Get-BackendFragment 'static int first_persist =' '/* 32px dirty-region')
        (Get-BackendFragment 'struct FrameMarker {' 'static FrameMarker marker;')
        'static FrameMarker marker;'
    )
    Set-Content -LiteralPath 'replay_under_test.h' -Value $replay -Encoding ASCII
    & cl.exe /nologo /W4 /O2 /I. "$PSScriptRoot\replay_test.cpp" /Fe:replay_test.exe
    if ($LASTEXITCODE) { throw 'Compiler failure in replay_test' }
    & .\replay_test.exe
    if ($LASTEXITCODE) { throw 'Test failure in replay_test' }
    $readback = @(
        'static int page_y[2] = { -1, -1 };'
        (Get-GlueFragment 'static struct { int y, rows; } page_upload;' '#define PENDING_LIMIT')
        (Get-GlueFragment 'static unsigned short read_bgr555' '/* Permit a double-buffered save')
    )
    Set-Content -LiteralPath 'readback_under_test.h' -Value $readback -Encoding ASCII
    $routing = @(
        (Get-GlueFragment '#define OVERSCAN_CROP_DIV' 'static int   g_draw_x')
        (Get-GlueFragment 'static int page_y[2]' 'static int g_geo_x')
        (Get-GlueFragment '#define PENDING_LIMIT' 'int  renderer_init(void)')
        (Get-GlueFragment 'static void video_fill(' 'static int render_packets(')
        '#include "xbox_fmv24.h"'
    )
    Set-Content -LiteralPath 'routing_under_test.h' -Value $routing -Encoding ASCII
    $gui = [IO.File]::ReadAllText((Join-Path $repo 'xbox\xbox_gui.cpp'))
    $first = $gui.IndexOf('extern "C" void xbox_gui_release_textures(void)')
    $last = $gui.IndexOf('/* total pixel width', $first)
    $stock = @(
        $gui.Substring($first,$last-$first)
        (Get-BackendFragment 'static int direct_limit;' '/* 64MB paletted:')
        (Get-BackendFragment 'static const char DFONT_CHARS[]' '#ifdef PSX_PROFILE')
    ) -join "`n"
    Set-Content -LiteralPath 'stock_under_test.h' -Value $stock -Encoding ASCII
    & cl.exe /nologo /W4 /O2 /I. "$PSScriptRoot\stock_test.cpp" /Fe:stock_test.exe
    if ($LASTEXITCODE) { throw 'Compiler failure in stock_test' }
    & .\stock_test.exe
    if ($LASTEXITCODE) { throw 'Test failure in stock_test' }
    $targets = Get-BackendFragment 'static int g_page_w = 640;' 'static int g_img_w ='
    $targets += Get-BackendFragment 'static int allocate_display_rt(' '/* Glue tells us which VRAM'
    $targets += Get-BackendFragment 'struct ReplayState {' '/* replay the frame''s accumulated'
    Set-Content -LiteralPath 'targets_under_test.h' -Value $targets -Encoding ASCII
    & cl.exe /nologo /W4 /O2 /I. "$PSScriptRoot\targets_test.cpp" /Fe:targets_test.exe
    if ($LASTEXITCODE) { throw 'Compiler failure in targets_test' }
    & .\targets_test.exe
    if ($LASTEXITCODE) { throw 'Test failure in targets_test' }
    $displayTypes = Get-BackendFragment 'struct DXVT {' '#define FVF_GEOM'
    Set-Content -LiteralPath 'display_types.h' -Value $displayTypes -Encoding ASCII
    $display = @(
        (Get-GlueFragment 'static int sole_scanout(' '/* A drawing offset translates')
        (Get-GlueFragment 'int xbox_single_scanout(void) {' "`n")
        (Get-GlueFragment '#define UPLOAD_WORDS' 'static void update_vram(')
        (Get-BackendFragment 'static int g_page_w = 640;' 'static int g_img_w =')
        (Get-BackendFragment 'extern "C" int xbox_dx8_img_x(void)' 'extern "C" int xbox_dx8_img_y(void)')
        (Get-BackendFragment 'static void clear_pillarbox_bars(' '/* 16bpp FALLBACK')
        (Get-BackendFragment 'static void make_blit_quad(' '/* Mirror a VRAM->VRAM copy')
        (Get-BackendFragment 'static void draw_band_quad(' '/* Use a separate linear strip')
    )
    Set-Content -LiteralPath 'display_under_test.h' -Value $display -Encoding ASCII
    & cl.exe /nologo /W4 /O2 /I. "/I$repo\xbox" "$PSScriptRoot\display_test.cpp" /Fe:display_test.exe
    if ($LASTEXITCODE) { throw 'Compiler failure in display_test' }
    & .\display_test.exe
    if ($LASTEXITCODE) { throw 'Test failure in display_test' }

    $hud = @(
        (Get-GlueFragment 'static int sext11(' "`n").TrimEnd()
        (Get-GlueFragment 'static unsigned long col(' '/* PS1 RAM address')
        (Get-GlueFragment 'static __inline float precise_x(' 'static float vx(')
        (Get-GlueFragment 'static float tx(' "`n").TrimEnd()
        (Get-GlueFragment 'static float ty(' "`n").TrimEnd()
        (Get-GlueFragment 'static void quad_rect(' '/* Recompute the PS1->screen SCALE')
        'static int packet(uint32_t *p, int n, int len) { uint32_t *end=p+n,c=*p; int cmd=c>>24; switch(cmd) {'
        (Get-GlueFragment 'case 0x40:' 'case 0x60:')
        'default: assert(0); } done: return cmd==-1 ? -1 : len+1; }'
    )
    Set-Content -LiteralPath 'hud_under_test.h' -Value $hud -Encoding ASCII
    & cl.exe /nologo /W4 /O2 /I. "/I$repo\xbox" "$PSScriptRoot\hud_test.cpp" /Fe:hud_test.exe
    if ($LASTEXITCODE) { throw 'Compiler failure in hud_test' }
    & .\hud_test.exe
    if ($LASTEXITCODE) { throw 'Test failure in hud_test' }

    foreach ($target in @('primitive_test', 'pgxp_test', 'recorder_test', 'clock_io_test', 'frametime_test', 'controls_test', 'fan_test', 'cache_test', 'routing_test', 'readback_test', 'texture_test', 'driver2_test', 'jit_test', 'combined_test', 'probe_test', 'pmc_test', 'trace_test', 'general_test', 'voice_test')) {
        & cl.exe /nologo /W4 /O2 /I. "/I$PSScriptRoot" "/I$repo\xbox" "$PSScriptRoot\$target.c" "/Fe:$target.exe"
        if ($LASTEXITCODE) { throw "Compiler failure in $target" }
        & ".\$target.exe"
        if ($LASTEXITCODE) { throw "Test failure in $target" }
    }
    # Exercise the x86 JIT workspace and the actual PCSX projection functions.
    $third = Join-Path $repo 'third_party'
    $pr = Join-Path $third 'pcsx_rearmed'
    $core = Join-Path $pr 'libpcsxcore'
    $flags = @('/nologo','/O2','/Gy','/arch:SSE','/DNDEBUG','/DP_HAVE_MMAP=0',
        '/DP_HAVE_POSIX_MEMALIGN=0','/DLIGHTREC','/DLIGHTREC_STATIC','/DLIGHTREC_CUSTOM_MAP=1',
        '/DLIGHTREC_CODE_INV=1','/DLIGHTREC_ENABLE_THREADED_COMPILER=0',
        '/DLIGHTREC_ENABLE_DISASSEMBLER=0','/DLIGHTREC_NO_DEBUG=1',
        "/FI$third\lightning_compat\xbox_lightning_compat.h",
        "/I$core", "/I$core\new_dynarec", "/I$pr\include", "/I$pr",
        "/I$pr\plugins\gpulib", "/I$pr\plugins\dfsound", "/I$pr\frontend",
        "/I$repo\xbox", "/I$third\zlib", "/I$third\lightning\include",
        "/I$third\lightrec", "/I$third\lightrec\tlsf", "/I$third\xbox_shim")
    & cl.exe @flags "$PSScriptRoot\workspace_test.c" /Fe:workspace_test.exe /link /OPT:REF
    if ($LASTEXITCODE) { throw 'Compiler failure in workspace test' }
    & .\workspace_test.exe
    if ($LASTEXITCODE) { throw 'JIT workspace regression' }
    & cl.exe @flags /DPC_DX8 /DGPU_UNAI /DREARMED /DUSE_GPULIB=1 /DGPU_UNAI_NO_OLD "$PSScriptRoot\dma_test.c" "$pr\plugins\gpulib\gpu.c" /Fe:dma_test.exe /link /OPT:REF
    if ($LASTEXITCODE) { throw 'Compiler failure in DMA test' }
    & .\dma_test.exe
    if ($LASTEXITCODE) { throw 'DMA grouping regression' }
    & cl.exe @flags "$PSScriptRoot\gte_vectors.c" "$core\gte.c" "$core\gte_divider.c" /Fe:gte_vectors.exe /link /OPT:REF
    if ($LASTEXITCODE) { throw 'Compiler failure in GTE vectors' }
    & .\gte_vectors.exe
    if ($LASTEXITCODE) { throw 'GTE register mismatch' }
    $lr = @('blockcache','constprop','emitter','interpreter','lightrec','memmanager','optimizer','regcache') |
        ForEach-Object { "$third\lightrec\$_.c" }
    $jit = @('lightning','jit_memory','jit_note','jit_print','jit_size','jit_disasm') |
        ForEach-Object { "$third\lightning\lib\$_.c" }
    & cl.exe @flags /wd4129 "$PSScriptRoot\retag_test.c" @lr @jit "$third\lightrec\tlsf\tlsf.c" /Fe:retag_test.exe /link /OPT:REF
    if ($LASTEXITCODE) { throw 'Compiler failure in Lightrec retag test' }
    & .\retag_test.exe
    if ($LASTEXITCODE) { throw 'JIT retag or guest code invalidation regression' }
    & cl.exe @flags /wd4129 "$PSScriptRoot\unified_test.c" @lr @jit "$third\lightrec\tlsf\tlsf.c" /Fe:unified_test.exe /link /OPT:REF
    if ($LASTEXITCODE) { throw 'Compiler failure in unified layout test' }
    & .\unified_test.exe
    if ($LASTEXITCODE) { throw 'Unified memory layout regression' }
    & cl.exe @flags /wd4129 /wd4733 "-I$repo\xbox" "$PSScriptRoot\guard_test.c" @lr @jit "$third\lightrec\tlsf\tlsf.c" /Fe:guard_test.exe /link /OPT:REF /SAFESEH:NO
    if ($LASTEXITCODE) { throw 'Compiler failure in fault guard test' }
    & .\guard_test.exe
    if ($LASTEXITCODE) { throw 'Fault guard regression' }
    # The block entry trace in the real x86 dispatcher.
    & cl.exe @flags /DXP_TRACE /wd4129 "$PSScriptRoot\trace_hook_test.c" @lr @jit "$third\lightrec\tlsf\tlsf.c" /Fe:trace_hook_test.exe /link /OPT:REF
    if ($LASTEXITCODE) { throw 'Compiler failure in dispatcher trace test' }
    & .\trace_hook_test.exe
    if ($LASTEXITCODE) { throw 'Dispatcher block trace regression' }
    & python -B "$PSScriptRoot\test_combined.py"
    if ($LASTEXITCODE) { throw 'Combined recorder tests failed' }
    & python -B "$PSScriptRoot\test_report.py"
    if ($LASTEXITCODE) { throw 'Report tests failed' }
    & python -B "$repo\tools\profile_report.py" prof-scratch --out clocks.html
    if ($LASTEXITCODE) { throw 'Clock trace failed to decode' }
    & python -B "$repo\tools\profile_report.py" fixture.csv --out synthetic.html --json synthetic.json
    if ($LASTEXITCODE) { throw 'Synthetic trace failed to decode' }
    & python -B "$repo\tools\profile_report.py" jit.csv jit_many.csv --out jit.html --json jit.json --jit-csv attempts.csv
    if ($LASTEXITCODE) { throw 'JIT trace export failed' }
    & python -B "$repo\tools\profile_report.py" pmc.csv pmc_off.csv --out pmc_full.html
    if ($LASTEXITCODE) { throw 'Event counter capture failed to decode' }
    & python -B "$repo\tools\pmc_report.py" pmc.csv pmc_off.csv --out pmc.html --csv pmc_events.csv
    if ($LASTEXITCODE) { throw 'Event counter report failed' }
    & python -B "$PSScriptRoot\test_footprint.py"
    if ($LASTEXITCODE) { throw 'Footprint report tests failed' }
    & python -B "$repo\tools\footprint_report.py" trace.trc --out footprint.html --csv footprint.csv
    if ($LASTEXITCODE) { throw 'Block trace failed to decode' }
    Write-Output "Test output in $test"
} finally {
    Pop-Location
}
