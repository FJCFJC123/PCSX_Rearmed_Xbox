# PCSX-ReARMed for the Original Xbox

**Video Settings > Debug Overlay** controls the [Xbox performance recorder](docs/PROFILING.md). Leave it off to use L3 and R3 in games. Turn it on for performance and memory panels, automatic boot capture and manual recording.

A PlayStation 1 emulator for the **Original Xbox (2001 hardware)**, built on the
PCSX-ReARMed core with the Lightrec dynamic recompiler and a from-scratch
Direct3D 8 / NV2A hardware graphics backend.

The Original Xbox is an x86 machine (733 MHz Coppermine-class Pentium III, 64 MB
unified RAM, NV2A GPU). That makes it an unusually good host for a PS1 emulator:
Lightrec already has an x86 dynarec path, and the NV2A can rasterize PS1 geometry
directly instead of falling back to a software blitter. This project wires those
two facts together and adds the Xbox-specific plumbing needed to make them run on
a fixed 64 MB (or 128 MB-modded) console.

---

## Table of contents

- [Hardware target](#hardware-target)
- [Architecture overview](#architecture-overview)
- [Building the XBE](#building-the-xbe)
- [The Direct3D 8 / NV2A renderer](#the-direct3d-8--nv2a-renderer)
- [PGXP (anti-wobble)](#pgxp-anti-wobble)
- [Xbox-specific techniques](#xbox-specific-techniques)
- [Front-end and cover art](#front-end-and-cover-art)
- [Running it](#running-it)
- [Repository layout](#repository-layout)
- [Third-party components](#third-party-components)
- [Legal](#legal)

---

## Hardware target

| Component | Original Xbox | Relevance |
|-----------|---------------|-----------|
| CPU | Intel Pentium III "Coppermine", 733 MHz | x86 host for Lightrec's existing dynarec |
| RAM | 64 MB unified (128 MB on RAM-modded consoles) | Texture cache + JIT + fast-mem all share this budget |
| GPU | NVIDIA NV2A (fixed-function + shaders, DirectX 8 era) | Rasterizes PS1 geometry directly via D3D8 |
| Privilege | Code runs in **ring 0** | Lets us patch the kernel and edit page tables |

---

## Architecture overview

```
            +-------------------------------------------------------------+
            |  main.cpp  (entry: D3D device, prealloc, fast-mem, GUI)     |
            +-------------------------------------------------------------+
                     |                                   |
                     v                                   v
   +-----------------------------------+   +-----------------------------+
   |  PCSX-ReARMed core (third_party)  |   |  Xbox platform layer        |
   |  - libpcsxcore (CPU/DMA/GPU/SPU)  |   |  (xbox_*.c / xbox_*.cpp)    |
   |  - Lightrec dynarec + Lightning   |   |  - DX8/NV2A renderer        |
   |  - gpulib command parser          |   |  - audio (DirectSound)      |
   +-----------------------------------+   |  - input (XInput)           |
                     |                     |  - file I/O, memcards       |
                     v                     |  - CHD decode, fast-mem     |
   +-----------------------------------+   |  - front-end GUI            |
   |  gpulib -> xbox_gpu_dx8_glue.c    |-->|  - xbox_gpu_dx8.cpp (NV2A)  |
   |  (GP0 stream -> dx8_vert batches) |   +-----------------------------+
   +-----------------------------------+
```

The PS1 core is kept as close to upstream PCSX-ReARMed as possible. Everything
Xbox-specific lives in the `xbox_*` translation units and a small set of glue
files, so the core can be updated without re-porting the platform layer.

A deliberate split runs through the graphics code: `gpu.h` (the gpulib world) and
`xtl.h` (the Xbox SDK world) cannot be included in the same translation unit
without clashing, so the renderer is divided into:

- **`xbox_gpu_dx8_glue.c`** - includes `gpu.h`, turns the PS1 GP0 command stream
  into transformed vertex batches.
- **`xbox_gpu_dx8.cpp`** - includes `xtl.h`, owns the `IDirect3DDevice8` and does
  the actual NV2A drawing.
- **`xbox_dx8.h`** - the narrow C ABI between them (`dx8_vert`, `dx8_tvert`, and
  the draw/texture/palette entry points).

---

## Building the XBE

### Requirements

- **Windows** with **Visual Studio 2019/2022** (MSBuild). The project auto-selects
  the platform toolset by VS version (`v142` / `v143` / `v145`).
- **RXDK** (the community "Reloaded XDK"). The build references it through the
  `RXDK_LIBS` environment variable for headers (`$(RXDK_LIBS)include`), libraries
  (`$(RXDK_LIBS)lib`), and the image tools (`$(RXDK_LIBS)bin`).
- The PlayStation BIOS (`SCPH1001.BIN`) - **not included** (see [Legal](#legal)).

### Project configuration

- **Configuration / Platform:** `Release|Win32` (or `Debug|Win32`). There is no
  "Xbox" platform in the project - RXDK targets the Win32 platform with a custom
  toolset and the xbox runtime libraries.
- **Subsystem:** Console, then patched to the Xbox subsystem (`0x000E`).
- **Runtime:** statically linked (`/MT`), all default libraries ignored; links
  against `xboxkrnl.lib`, `xapilib.lib`, `d3d8.lib`, `d3dx8.lib`, `dsound.lib`,
  `xgraphics.lib`.
- **Key preprocessor defines:** `XBOX;_XBOX;LIGHTREC;LIGHTREC_CUSTOM_MAP=1;`
  `LIGHTREC_CODE_INV=1;P_HAVE_MMAP=0;P_HAVE_POSIX_MEMALIGN=0` plus the
  libchdr/LZMA single-thread flags (`_7ZIP_ST;Z7_ST;Z7_NO_LARGE_PAGES`).
- **Instruction set:** `/arch:SSE`.

### Command line

```powershell
# from the repository root
msbuild ".\PS1 Emu.vcxproj" /p:Configuration=Release /p:Platform=Win32 /t:Build /m
```

### What the build produces

The link step emits `Release\PS1 Emu.exe`; the **PostBuildEvent** then turns it
into a bootable disc image:

1. `patchSubsystem.exe -s=0x000E` - retarget the PE to the Xbox subsystem.
2. `imagebld.exe ... /stack:65536 /TESTID:0x50535258 /TESTNAME:PSReArmedXbox` -
   build the signed `default.xbe`.
3. Stage `Release\Build\PS1 Emu\` with `default.xbe` and an `XCOPY` of everything
   under `Media\` (GUI art, SFX, and the BIOS if present).
4. `xdvdfs.exe pack ...` - produce **`Release\XISO\PS1 Emu.iso`**, the image you
   boot on the console.

`Media\*` is wildcard-copied, so any asset dropped into `Media\` (or
`Media\gui\`) is bundled automatically on the next build.

---

## The Direct3D 8 / NV2A renderer

The renderer rasterizes PS1 primitives on the NV2A instead of in software. The
design priorities, in order, were: **don't hang the NV2A**, **be fast enough at
733 MHz**, and **fit in 64 MB**.

### Direct-to-backbuffer drawing

An early attempt rendered to a separate 1024x512 render target (mirroring PS1
VRAM) and blitted it to screen. The render-target path repeatedly hung the NV2A
on this hardware, so the robust path draws PS1 geometry **directly to the
640x480 backbuffer**. The glue transforms PS1 framebuffer coordinates into screen
coordinates before handing vertices to the backend. Frame model:
`clear -> game draws -> present`. The backbuffer is `X8R8G8B8`, presented with
`D3DPRESENT_INTERVAL_ONE` (vsync), progressive when the display reports 480p,
interlaced otherwise.

### Orthographic, untransformed vertices

Vertices are submitted as untransformed `XYZ` through an orthographic projection
(screen pixels mapped to clip space) with identity world/view. This lets the
NV2A do **proper frustum clipping**. Pre-transformed `XYZRHW` vertices only get
guard-band clipping, which drops whole primitives whose vertices sit far
off-screen - producing missing floors and walls when the camera is close.

### Primitive batching

A PS1 GP0 stream issues thousands of tiny primitives per frame. One
`DrawPrimitiveUP` per primitive collapsed the frame rate to roughly 4 FPS.
Instead, vertices accumulate into large flat/textured batch buffers and a draw
call is only kicked when:

- the draw **mode** changes (flat <-> textured), or
- the **bound texture / palette** changes, or
- a **blend mode** changes, or
- the frame is presented.

Long runs of same-texture or flat geometry collapse into a single GPU kick. A
small redundant-state cache avoids re-issuing render states that did not actually
change between flushes.

### 16-bit textures and PS1 blend modes

Texels are uploaded as **A1R5G5B5** - the PS1's native 15-bit color plus one
alpha bit - which halves both memory footprint and upload bandwidth versus 32-bit
and lets the cache hold more texture pages in safe VRAM. Color combination uses
`MODULATE2X` to reproduce the PS1's `texel * color / 128` shading. The four PS1
semi-transparency modes (texpage bits 5-6: average, additive, subtractive, and
quarter-add) are mapped to the matching D3D blend states.

### VRAM-as-background

Some frames are image-only: the game uploads a loading screen or logo into VRAM
and never draws it as polygons. For those, the displayed VRAM region is presented
as a full-screen A1R5G5B5 background so the image still shows.

---

## PGXP (anti-wobble)

The PS1's GTE projects vertices in fixed point and truncates screen X/Y to 16-bit
integers with no sub-pixel fraction, and the GPU rasterizes affine (no perspective
W). That produces the signature PS1 look: polygons jitter/"wobble" as the camera
moves, and textures swim/warp across triangles. PGXP (Precision Geometry Transform
Pipeline) recovers the precise, perspective-correct geometry. This is a from-scratch
implementation adapted from DuckStation, including the dynarec taint analysis, run
on a 733 MHz CPU.

It's a **four-mode cost ladder** (selectable in Video Settings), each tier paying
only for what it needs:

| Mode | What it does | Cost |
|------|--------------|------|
| **Off** | nothing (byte-identical baseline) | none |
| **Geometry** | sub-pixel **de-wobble** — recompute the GTE projection in float and use the precise X/Y; textures stay affine | low (JIT-resident) |
| **Memory** | + **perspective-correct textures** — follow GTE output (`SWC2`) into RAM and look it up by command-list address, where the depth is reliable | medium |
| **Full** | + **CPU tracking** — follow precision through register arithmetic (`MFC2`/`MOVE`/`ADD`/`SUB`/shifts) for vertices transformed in CPU code | higher |

**Producer.** When PGXP is on, the GTE op (`cop2_op` in the Lightrec plugin)
recomputes the RTPS/RTPT projection in floating point and caches the precise vertex
keyed on its packed screen coordinate.

**Geometry tier** is JIT-resident and needs no recompiler changes — Lightrec
already routes GTE ops through a C callback. The cached depth is ambiguous (two
vertices can project to the same pixel), so this tier uses precise X/Y only
(de-wobble), exactly like DuckStation's vertex-cache path.

**Memory tier** gives reliable depth by following the value into RAM: the producer
seeds the COP2 register shadow, `SWC2` copies it into an address-keyed RAM shadow,
and the renderer looks the vertex up by the command-list address it came from. Only
the rare COP2 memory ops (`SWC2`/`LWC2`) are hooked, so it's cheap. The ~8 MB shadow
means Memory/Full are **gated to 128 MB consoles** (downgraded to Geometry on 64 MB,
in both the boot path and the menu).

**Full tier — taint analysis.** Following precision through CPU arithmetic naively
would hook *every* `SW`/`LW`/ALU op — unaffordable at 733 MHz. Instead a
compile-time **taint pass** in the Lightrec optimizer (modeled on its existing
flag-setting passes) forward-tracks which registers can hold a vertex value within
a block and flags **only** the instructions a value actually flows through. The
emitter hooks just those, so the flood of untracked ops stays free and FPS stays
near Memory mode. The propagation math (16-bit-component fixed point) is ported from
DuckStation's `CPU_*` functions.

**Renderer.** Textured primitives are drawn `XYZRHW` with `rhw = 1/W` so the NV2A
interpolates texcoords perspective-correct; `W = 1` is affine (PS1-native), so Off
is unchanged.

**Correctness safety nets.** Several guards keep it robust rather than producing
garbage: perspective is applied only for a genuine GTE depth (a `PV_ZVALID` flag —
after CPU arithmetic the depth is approximate, so those vertices de-wobble but don't
warp); a tolerance check rejects a precise position that diverged too far; a
textured triangle uses perspective only if **all three** vertices have a consistent
W (else affine), avoiding UV seams; positions come from the value-keyed cache so a
shared vertex maps identically across adjacent triangles (no edge cracks); and a
`Validate` on the store path means the taint analysis erring toward *more* tracking
can only miss an optimization, never corrupt geometry.

---

## Xbox-specific techniques

These are the pieces that make a PS1 emulator actually run inside the Original
Xbox's constraints.

### 1. Lifting the 64 MB kernel allocation cap (128 MB consoles)

`MmAllocateContiguousMemoryEx` clamps physical allocations to `MAX_USABLE_PFN`
(64 MB - 128 KB) through a hardcoded `mov reg, 0x3FDF` immediate in the kernel,
so upper-bank allocations return `NULL` even on a 128 MB-modded console. Running
in ring 0, the renderer pattern-matches that immediate within the first 0x80
bytes of the resolved function (following the import thunk if present), clears
`CR0.WP` to defeat the write-protected kernel `.text`, rewrites the immediate to
`0x7FCF` (128 MB - 128 KB), and restores `WP`. On an unrecognized kernel the scan
simply finds nothing and no-ops, so it is safe on stock consoles. (Credit:
grimdoomer's Halo 2 HD technique.)

### 2. Memory mapping and the texture cache

All texture pools are allocated **once** at init (the NV2A cannot create textures
mid-scene) and sized at runtime from the RAM the kernel reports. The same caching
strategy runs on both console types; only the memory budget differs.

**Stock 64 MB console.** RAM is tight - the pools are sized to leave roughly 8 MB
of headroom for the Lightrec JIT during area loads (running out at 63/64 MB used
was a freeze). Everything lives in the single low bank.

**128 MB (RAM-modded) console.** The kernel's 64 MB contiguous-allocation cap is
lifted (see the previous section) and the entire 16 bpp pool is placed in the
**upper 64 MB bank**, which the NV2A samples fine. That keeps the low 64 MB - the
only memory the audio DMA can reach - free for the core, the JIT, and the
DirectSound buffer. The extra room is spent on a much larger fallback pool, not a
different code path.

Two cooperating caches do the work on **both** consoles:

- **Paletted CLUT cache (primary).** PS1 4-/8-bit texture pages are stored as
  **swizzled P8 index textures** (64 KB each - half the size of a 16 bpp
  expansion), keyed on the texpage. Palettes are a **separate** pool of hardware
  CLUTs, keyed on the PS1 CLUT and **shared** across every index texture that uses
  it. Decoupling the two means one index texture can serve many palettes and one
  palette many index textures, roughly doubling the working set that fits in a
  given amount of RAM. Hardware palettes are the scarce NV2A resource (~384
  distinct palette objects froze the console), so the palette pool is a
  cross-frame cache of **320** entries while the glue caps **distinct palettes
  bound per frame at 192**, under the per-frame NV2A ceiling. The index pool holds
  **192** texture pages. Paletted primitives use normalized UVs (a swizzled-texture
  requirement).

- **16 bpp fallback pool.** A pool of 256x256 **A1R5G5B5** textures (128 KB each)
  handles 15-bit direct-color pages and absorbs paletted overflow (heavy-CLUT
  scenes). On 64 MB it is small (about 104 slots / 13 MB); on 128 MB it is the
  generous upper-bank pool (about 296 slots / 37 MB) that drives the fallback miss
  rate close to zero. An eviction guard skips any primitive that still cannot be
  cached rather than risk a freeze.

This is what tamed the cache thrash the original all-16 bpp design suffered (PS1
texture pages evicting dozens of times per frame).

### 3. PTE-aliased mirrored RAM for Lightrec "fast memory"

Lightrec runs fastest when the PS1's 2 MB RAM is mapped four times contiguously
(the PS1 address mirrors), letting generated code skip per-access bounds
wrappers. The POSIX build does this with a 4x `mmap`; the Xbox has no `mmap`, so
the platform layer does it by hand:

1. Reserve an 8 MB virtual window and fault in every page.
2. Verify the self-mapped page-table base read-only (compare a PTE's frame
   against `MmGetPhysicalAddress`) before touching anything.
3. Rewrite the page-table entries of the upper 6 MB to alias the lower 2 MB.
4. Flush the TLB (`mov cr3, eax`) and prove the aliasing with read-back writes.

If any safety check fails it returns a negative status and the caller falls back
to the normal allocator - no crash, no kernel corruption.

### 4. Wall-clock frame limiter

Timing is driven by a **wall clock**, not by audio. On real 733 MHz hardware
Lightrec runs faster than realtime, so emulated time must be paced to a real-time
reference. The limiter is a port of PCSX-ReARMed's `pl_frame_limit()` using
`GetTickCount` (a ~1 ms cheap read of an interrupt-updated kernel global) plus a
busy-spin, with a microsecond accumulator to keep the average rate exact. It
paces to `psxGetFps()` (NTSC 60 / PAL 50), so it is region-correct and
interlace-independent. `QueryPerformanceCounter` was rejected (a slow trapping
ACPI read that craters FPS when spun on) and so was audio-driven throttling
(disengages during sparse-audio gameplay and lets emulated time free-run).

### 5. CHD support (live decode, optional preload)

Compressed `.chd` discs are supported two ways. The default is **live decode**:
libchdr decompresses hunks on demand through the normal cdriso path. In practice
this does not meaningfully tax the 733 MHz CPU, so it is the recommended mode and
needs no scratch space. libchdr (with LZMA + zlib) is fed a Win32-backed
`core_file` because RXDK's CRT can't `fopen` disc files.

For the lowest possible per-frame CPU overhead there is an optional **preload**
mode: the disc is decompressed once to a raw `.bin` + generated `.cue` in a
serial-keyed slot on a utility partition (X/Y/Z), with quick-boot if it is already
there, then booted uncompressed. If no utility partition is usable, preload falls
back to live decode so the game still boots.

### 6. Platform glue

- **Audio:** DirectSound (Xbox C-style API), SPU mixed synchronously on the
  emulation thread so the frame limiter paces sound with motion.
- **Input:** XInput gamepad.
- **File I/O / memory cards:** Win32 file APIs throughout (the thin RXDK CRT
  cannot open console paths with stdio).

---

## Front-end and cover art

A textured Xbox-blade-style GUI (`xbox_gui.cpp`, XFONT text) scans the configured
directories for discs, shows a scrollable list with a filter, and displays box
art for the highlighted game.

- **Disc serial reader:** parses `SYSTEM.CNF` from raw `.bin`/`.cue`/`.img`/`.iso`
  images to recover the disc serial (e.g. `SLUS-00214`) for precise cover
  matching.
- **Cover matching:** by `[serial]` embedded in the filename first, then by title
  with region preference (USA / Japan / Europe), tolerant of the character
  sanitization cover packs apply to titles.
- **Cover decoding:** RXDK's D3DX decodes covers to a black texture, and
  stb_image's PNG decoder hangs on this CPU, so images are decoded in-house -
  **PNG via lodepng, JPG/BMP via stb_image** - into a linear `A8R8G8B8` texture.
  Cover textures are allocated at a 16-aligned width (64-byte row pitch) because
  an unaligned linear-texture pitch hangs the NV2A on sample; the UVs use the real
  width so the padding is never drawn.

GUI textures and sound effects live in `Media/gui/` and are committed to the
repository, so a fresh clone builds a complete, themed ISO.

---

## Running it

1. Build `PS1 Emu.iso` (above) and launch it on a softmodded/modchipped console,
   or run the staged `default.xbe`.
2. **BIOS:** place `SCPH1001.BIN` in `Media\` before building (it is bundled into
   the ISO but never committed to git).
3. **Games:** the front-end auto-detects a large HDD data partition (F:/G:, with a
   D: fallback) and scans it for discs; CHDs are supported. A disc packed beside
   `default.xbe` on the DVD is also found, for ISO-on-DVD testing.
4. **Cover art:** drop a PS1 cover pack (PNG/JPG, named by title and/or serial)
   into the configured covers folder; matching is automatic.

Configuration (paths and settings) is stored in `ps1emu.cfg` on the data root.

---

## Repository layout

```
PS1 Emu.vcxproj         MSBuild project (Release|Win32 -> default.xbe + ISO)
main.cpp                Entry point: D3D device, prealloc, fast-mem, GUI, boot
xbox/                   Xbox platform layer (the xbox_* files below):
  xbox_gpu_dx8.cpp        DX8/NV2A backend (device, batching, texture/palette pools)
  xbox_gpu_dx8_glue.c     gpulib GP0 stream -> transformed vertex batches; PGXP consume
  xbox_dx8.h              C ABI between the glue and the backend
  xbox_pgxp.c             PGXP: vertex cache, RAM/register shadows, CPU propagation
  xbox_fastmem.c          PTE-aliased 4x-mirrored PS1 RAM for Lightrec
  xbox_frametime.c        Wall-clock frame limiter (GetTickCount + spin)
  xbox_chd.c              CHD live decode + optional .bin/.cue preload to a slot
  xbox_cover.c            Cover decode (lodepng PNG / stb JPG-BMP)
  xbox_gui.cpp            Front-end GUI, cover matching, layout
  xbox_sound.c            DirectSound output
  xbox_input.c            XInput
  xbox_mcd.c / xbox_file.c  Memory cards + Win32 file I/O
  xbox_paths.c            Data-root detection + config
Media/gui/              Committed GUI textures (.dds) and SFX (.wav)
third_party/            Vendored dependencies (see below); lightrec is locally
                        modified for the PGXP taint pass + value-tracking hooks
docs/                   Supplementary notes
```

---

## Third-party components

Vendored under `third_party/`:

- **pcsx_rearmed** - PS1 core (libpcsxcore, gpulib, gpu_unai, dfsound).
- **lightrec** + **lightning** (+ `lightning_compat`) - dynamic recompiler and
  JIT backend.
- **libchdr** + **lzma** + **zlib** + **zstd_shim** - CHD decompression.
- **lodepng** - PNG decoder for cover art (zlib license).
- **stb** (`stb_image.h`) - JPG/BMP decoder for cover art (public domain).
- **xbox_shim** - small compatibility shims for the RXDK environment.

---

Credits To
- PCSX Team
- PCSX Rearmed Team
- Duckstation Team
- RXDK Team
- Project Stellar Team
- OG Xbox Modders & Devs that laid the foundation for these consoles
- Grimdoomer for their clever 128mb trick
- Many More that i probably am forgetting without yalls real efforts my AI bot couldnt have done this

---

## Legal

This project does **not** include or distribute any copyrighted material. It does
not ship a PlayStation BIOS, and it does not include any game software, disc
images, or cover art. You must supply your own legally obtained BIOS dump and game
images. PlayStation is a trademark of Sony Interactive Entertainment; Xbox is a
trademark of Microsoft. This is an unofficial, non-commercial port for
preservation and research, with no affiliation to or endorsement by either
company.

The vendored components retain their respective upstream licenses.
