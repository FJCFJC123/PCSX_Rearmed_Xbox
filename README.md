# PCSX-ReARMed for the Original Xbox

A PlayStation 1 emulator for the **Original Xbox (2001 hardware)**, built on the
PCSX-ReARMed core with the Lightrec dynamic recompiler and a purpose-built
Direct3D 8 / NV2A hardware renderer.

The Original Xbox is an x86 machine (733 MHz Pentium III class CPU, 64 MB of
unified RAM, NV2A GPU). Lightrec already has an x86 backend, and the NV2A can
rasterize PS1 geometry directly instead of using a software blitter. This project
joins the two and adds the Xbox-specific work needed to make them run well on a
stock 64 MB console, with extra features on 128 MB RAM-upgraded consoles.

**Downloads:** ready-built packages are on the
[Releases](https://github.com/FJCFJC123/PCSX_Rearmed_Xbox/releases) page.
**Game compatibility:** see the
[searchable compatibility list](https://fjcfjc123.github.io/PCSX_Rearmed_Xbox/docs/)
or [COMPATIBILITY.md](COMPATIBILITY.md) for the games tested so far and how to
report your own results.

---

## Table of contents

- [Features](#features)
- [What you need](#what-you-need)
- [Setting it up](#setting-it-up)
- [Controls](#controls)
- [Settings](#settings)
- [FTP server](#ftp-server)
- [Fan override](#fan-override)
- [Debug overlay and performance recorder](#debug-overlay-and-performance-recorder)
- [Known limitations](#known-limitations)
- [Building](#building)
- [How it works](#how-it-works)
- [Repository layout](#repository-layout)
- [Third-party components](#third-party-components)
- [Credits](#credits)
- [Legal](#legal)

---

## Features

- **Hardware rendering** at 480, 720p or 1080i (1080i needs 128 MB), with 4:3,
  stretched or true 16:9 widescreen output.
- **Lightrec dynarec** with Xbox-specific memory mapping, or the interpreter.
- **PGXP** geometry correction (less polygon wobble, perspective-correct textures).
- **Disc images:** `.cue`/`.bin`, `.img`, `.iso` and `.chd` (decoded live).
- **Front-end** with a filterable game list and automatic cover art.
- **Optional extras:** scanlines, an FPS counter, a PS1 CPU overclock, an FTP
  server in the menu, a manual fan override and a performance recorder.

---

## What you need

- A softmodded or modchipped Original Xbox. A 128 MB RAM upgrade is optional and
  unlocks 1080i and the two higher PGXP modes.
- A PlayStation BIOS dump, `SCPH1001.BIN` (512 KB). It is **not included**. The
  HLE BIOS option runs without one.
- Your own game disc images.

---

## Setting it up

1. Copy the emulator folder to the console: either the unzipped release package,
   or your own build (`Release\Build\PS1 Emu\`). You can also burn/boot the ISO
   (see [Building](#building)).
2. On first start the emulator picks a data folder:
   - `F:\PS1Emu\` if the console has an F: partition, otherwise `G:\PS1Emu\`.
     The subfolders `roms`, `covers` and `bios` are created automatically.
   - If neither exists, it uses the folder `default.xbe` runs from: games beside
     the XBE, covers in `covers\`, and the BIOS as `SCPH1001.BIN`.
3. Put the BIOS at `PS1Emu\bios\SCPH1001.BIN` (or beside `default.xbe`). You can
   also place it in `Media\` before building so it is bundled into the build.
4. Put games in `PS1Emu\roms\`. Only the top level of the folder is scanned, up
   to 512 entries. Track files named inside a `.cue` are hidden from the list.
5. Optionally put cover images (PNG, JPG or BMP) in `PS1Emu\covers\`.

All three locations can be changed in **Directory Setup**. Settings are stored in
`ps1emu.cfg` in the data folder.

**Cover art** is matched automatically when a game is highlighted: first by a
`[SERIAL]` in the file name (the serial is read from the disc image), then by
title, preferring the configured region.

**Memory cards:** both PS1 slots hold a 128 KB card shared by all games. They are
plain files, `memcards\mcd1.mcd` and `memcards\mcd2.mcd`, beside `default.xbe`
(or in the data folder when running from a read-only disc). A card from an older
build, which lived in the Xbox save area, is copied across the first time.

The emulator does not use the Xbox save areas or cache partitions: the XBE is
built so the system does not set up `T:`/`U:` or mount a utility drive for it.

**If the screen turns solid red** after launching a game, the boot failed. The
usual cause is a missing or incomplete BIOS file.

---

## Controls

### In games

| PlayStation | Xbox |
|-------------|------|
| Cross / Circle / Square / Triangle | A / B / X / Y |
| L1 / R1 | White / Black |
| L2 / R2 | Left trigger / Right trigger |
| L3 / R3 | Left / right stick click |
| Select / Start | Back / Start |
| D-pad, both analog sticks | D-pad, both sticks |

Each controller is a DualShock that starts in digital mode, as a real one does.
Games that support analog switch it on themselves; older games see the plain
digital pad they expect.

**Players:** Xbox controller ports 1 and 2 are PS1 ports 1 and 2. For three or
four players, set **System > Multitap** to the PS1 port the game expects the
multitap in (usually Port 1). Leave it Off for games that do not support one.

| Multitap | Xbox port 1 | Xbox port 2 | Xbox port 3 | Xbox port 4 |
|----------|-------------|-------------|-------------|-------------|
| Off | PS1 port 1 | PS1 port 2 | - | - |
| Port 1 | 1A | 1B | 1C | 1D |
| Port 2 | PS1 port 1 | 2A | 2B | 2C |

| Combination | Action |
|-------------|--------|
| Hold both triggers + White + Black for 1 second (player 1) | Save settings and return to the menu |
| Back + White + Black (player 1) | Open the fan override panel |
| Hold both triggers + Back for 1 second, White and Black released (player 1) | Change to the next disc of a multi-disc game |
| Hold both stick clicks for about a second | The DualShock's Analog button: toggles analog mode for that controller |

### Multi-disc games

Keep all discs of a game in the same folder, with the same file type and the
same name apart from the disc number, for example `Final Fantasy VII (Disc 1).chd`
and `Final Fantasy VII (Disc 2).chd` ("Disc", "Disk" or "CD" followed by the
number). When the game asks for the next disc, hold **both triggers + Back** for
one second. The emulator opens the next disc of the set, shows **DISC n** and
reports the lid as opened and closed, as a real console would. Repeating the
combination steps through the discs and wraps round to the first. Saves need
nothing special: these games save to the ordinary memory card. To start from a
later disc, pick that disc in the menu.

### In the menu

D-pad to move, **A** to select, **B** or **Back** to go back, **A** or **Start**
on a game to launch it. Left/Right changes a setting. "Exit to Dashboard" is at
the bottom right of the main screen.

---

## Settings

Settings are saved when a game is launched. A resolution change restarts the
emulator when you leave the Video menu.

### System

| Setting | Choices | Notes |
|---------|---------|-------|
| CPU Core | **Dynarec**, Interpreter | The interpreter is far slower; PGXP needs the dynarec |
| BIOS | **Real BIOS**, HLE | HLE needs no BIOS file but is less compatible |
| Region | **NTSC-U**, NTSC-J, PAL | Set manually to match the game |
| Fast Boot | **Off**, On | Shortens the BIOS start-up |
| PS1 CPU | **Normal**, 1.25x, 1.5x, 1.67x, PCSX 57% | Dynarec only. Resets to Normal every time the menu starts |
| Multitap | **Off**, Port 1, Port 2 | For 3-4 players. See [Controls](#controls) |

To test PCSX-ReARMed's default timing, press **Left** once from **Normal**
on the PS1 CPU row. **PCSX 57%** charges 175 cycle units per instruction
where Normal charges 100. This gives the game about 57% of the usual
instruction budget between interrupts. It can help with timing-sensitive
games. Some games will draw fewer frames.

To compare the two settings, replay the same scene with **Debug Overlay**
enabled. The **CPU** value shows the selected instruction rate after game
overrides. **VBL** shows emulated vertical blanks per second (target 60
for NTSC and 50 for PAL). **FPS** counts the frames the emulator presents.
Check both values because a game can draw fewer frames at full VBL speed.

### Video

| Setting | Choices | Notes |
|---------|---------|-------|
| Aspect Ratio | **4:3**, Stretch, 16:9 | 16:9 widens the game's field of view; Stretch only stretches the picture |
| Resolution | **480**, 720p, 1080i | 1080i needs 128 MB. An unsupported mode falls back to the next one down |
| PGXP | **Off**, Geometry, Memory, Full | Memory and Full need 128 MB. See [PGXP](#pgxp) |
| Scanlines | **Off**, On | Best at 480p and 720p. Not drawn for 16:9 at 480 |
| Show FPS | **Off**, On | Small counter at the top right. Hidden while Debug Overlay is on |
| Debug Overlay | **Off**, On | See [Debug overlay and performance recorder](#debug-overlay-and-performance-recorder) |

### Audio

| Setting | Choices |
|---------|---------|
| Volume | 0 to **100** |
| Reverb | Off, **On** |
| Interpolation | None, **Simple**, Gaussian, Cubic |
| XA Audio | Off, **On** |
| CD Audio | Off, **On** |
| XA Pitch | **Off**, On |
| HW SPU | **Off**, On (experimental) |

**HW SPU** plays ordinary PS1 voices on the Xbox's hardware sound voices to save
CPU time. Noise, pitch-modulated and streaming voices, XA and CD audio stay in
the software mixer. Reverb on the hardware voices needs Microsoft's `dsstdfx.bin`
effects image from the Xbox XDK, which is **not distributed here**. If you have
it, place it in `Media\` before building, or copy it beside `default.xbe` on the
console. Without it the hardware voices simply play without reverb.

Many Xbox games ship a `dsstdfx.bin` in their own folder, so a game you already
have installed is the easiest place to find one. The file is not the same in
every game: nine games checked during development carried five different
versions between them. The emulator was developed against the version below,
which is the one found in, for example, *Psychonauts* and *Shrek 2*. In that
sample it appeared only in games built with late XDK releases (5788 and 5849);
games from earlier XDKs carried an older, larger file. Check yours against it:

| | |
|---|---|
| Size | 18,608 bytes |
| MD5 | `4a3aa9e539d290404b4bdd119a5f8470` |
| SHA-1 | `df4bc8c9526384a422d7a31bdc8c960413a7547a` |
| SHA-256 | `abbcabe339455786fda506c9427005a1881958b3e31ab3ba889342232cba6f52` |

A different version may give wrong or missing reverb on the hardware voices. If
that happens, turn **HW SPU** off or remove the file.

### Xbox

| Setting | Choices | Notes |
|---------|---------|-------|
| FTP | **Off**, On | See [FTP server](#ftp-server) |
| Fan Override | **Auto**, 0% to 100% | Not saved. See [Fan override](#fan-override) |
| GUI Sound | **Off**, On | Menu sound effects. Takes effect the next time the menu starts |

### Directory Setup

Game Folder, Cover Folder and BIOS File open a folder/file picker. Rescan Library
rereads the game folder. Test Disc Drive is a diagnostic for the DVD drive only;
playing from physical discs is not supported.

---

## FTP server

Turning on **Xbox Settings > FTP** starts a small FTP server for copying games,
covers and saves over the network. The address is shown in the Xbox Settings menu.

- **Port** 21, **user** `xbox`, **password** `xbox`.
- Passive mode only, plain (unencrypted) FTP, up to 3 connections.
- It runs **only while the menu is open** and stops when a game starts.
- It exposes **every mounted drive with write and delete access**, including the
  system drives (C:, E:). Use it only on a network you trust.

---

## Fan override

The fan can be set manually from 0% to 100% in 10% steps, either as a preset in
Xbox Settings before launch or in game with **Back + White + Black**.

In the panel: Left/Right changes the speed, **A** applies, **X** returns to
automatic, **B** closes. The game receives no input while the panel is open.

Safety behaviour:

- Speeds below 20% need a second confirmation, because the fan may stop.
- Control returns to automatic if the CPU reaches 60 C or the board 55 C (50 C /
  45 C for speeds below 20%), if a sensor read fails, if the game stops producing
  frames for 5 seconds, or if the controller is unplugged.
- The fan is released on reset and exit, and the setting is never saved.

---

## Debug overlay and performance recorder

**Video Settings > Debug Overlay** turns on the on-screen diagnostics and the
recorder. Leave it off for normal play: while it is on, **L3 and R3 are taken by
the overlay and do not reach the game**.

- **L3** cycles the panel: performance, memory, or status only.
- **R3** starts or stops a recording.
- A recording also starts automatically when a game is launched.

A recording covers up to 600 frames (about 10 seconds) and is written as
`pcsx_NNNN.csv` (plus a `.trc` trace) in a `PS1Prof` folder beside `default.xbe`,
or on F: or G: when the emulator runs from a read-only disc. Files are never
overwritten. Each row is one frame, with
timing per subsystem, renderer and cache counts, JIT compile records, memory use
and Pentium III performance-counter samples.

The `tools\` scripts (Python 3.9+, no extra packages) turn recordings into
reports:

```powershell
python tools\profile_report.py <csv or folder> --out report.html
python tools\pmc_report.py <csv or folder> --out counters.html
python tools\footprint_report.py <trc or folder> --out footprint.html
```

The emulator may also write small diagnostic logs beside `default.xbe`
(`codepage.txt`, `faults.txt`, `cdlog.txt`).

---

## Known limitations

- No rumble.
- No save states and no disc-swap option.
- The two memory cards are shared by all games.
- Physical PS1 discs in the DVD drive are not supported.
- CHD images compressed with Zstandard are not supported (zlib, LZMA, Huffman and
  FLAC are).
- `.pbp` files are listed but untested.
- PGXP has no effect with the interpreter.
- Final Fantasy II (Japan, `SLPS03502`) uses the PCSX-ReARMed default CPU
  timing at every PS1 CPU setting. The faster Xbox presets can make the
  game check its startup data before the disc read completes.
- Scanlines can shimmer on interlaced output (480i, 1080i).
- HW SPU is experimental; the software mixer is the stable default.

---

## Building

### Requirements

- **Windows** with **Visual Studio 2019 or later** (MSBuild). The project picks
  the toolset from the Visual Studio version (`v142`, `v143` or `v145`).
- **RXDK** (the community "Reloaded XDK"). Set the `RXDK_LIBS` environment
  variable to its folder, with a trailing backslash. The build uses
  `$(RXDK_LIBS)include`, `$(RXDK_LIBS)lib` and the image tools in
  `$(RXDK_LIBS)bin`.

### Command line

```powershell
# from the repository root
msbuild ".\PS1 Emu.vcxproj" /p:Configuration=Release /p:Platform=Win32 /t:Build /m
```

`Release|Win32` is the supported configuration. There is no "Xbox" platform: the
project builds a Win32 console executable with the standard MSVC toolset against
the RXDK headers and libraries (`/MT`, `/arch:SSE`, default libraries ignored),
then converts it.

### What the build produces

The link step emits `Release\PS1 Emu.exe`. The post-build step then:

1. Retargets it to the Xbox subsystem (`patchSubsystem.exe -s=0x000E`).
2. Builds `Release\PS1 Emu.xbe` with `imagebld.exe` and copies it to
   **`Release\Build\PS1 Emu\default.xbe`**. The image is built with
   `/DONTMOUNTUD /DONTMODIFYHD` so the Xbox system libraries do not mount a
   cache partition or create save areas for it.
3. Copies everything under `Media\` beside it (GUI art and sounds, plus the BIOS
   and `dsstdfx.bin` if you placed them there).
4. Packs **`Release\XISO\PS1 Emu.iso`** with `xdvdfs.exe`.

### Build options

The standard Release build enables a set of MSBuild properties. Despite the
names, `ProfileGeneral` also carries real optimizations (direct hardware-register
reads and idle-loop skipping), so the default build is the one to ship.

| Property | Effect |
|----------|--------|
| `PsxProfile` | Performance recorder |
| `ProfileGeneral` | General optimizations plus device timing |
| `ProfileCombined`, `ProfileJit` | Extra recorder detail (tags, per-compile records) |
| `ProfileBoot` | Automatic recording at game launch |
| `ProfilePmc`, `ProfileTrace` | Pentium III counters and the block trace |
| `ProfileTag` | Recording file prefix (default `pcsx_`) |

Individual parts can be turned off, for example `/p:ProfileBoot=false`. Building
with `/p:PsxProfile=false` removes the recorder **and** the general
optimizations, and is not a tested configuration.

### PC debug build

`build_pc_dx8.bat` builds `PS1emu_pc_dx8.exe`, a Windows test harness that runs
the same core and the same renderer front half over Direct3D 9, for debugging
with PC graphics tools. It has no menu and no recorder: pass a disc image path on
the command line and keep `SCPH1001.BIN` in the working directory. It is a
development aid, not a way to play games. `build_pc.bat` (software renderer)
currently does not link.

---

## How it works

```
            +-------------------------------------------------------------+
            |  main.cpp  (config, video mode, memory setup, GUI, boot)    |
            +-------------------------------------------------------------+
                     |                                   |
                     v                                   v
   +-----------------------------------+   +-----------------------------+
   |  PCSX-ReARMed core (third_party)  |   |  Xbox platform layer        |
   |  - libpcsxcore (CPU/DMA/GPU/SPU)  |   |  (xbox\xbox_*)              |
   |  - Lightrec dynarec + Lightning   |   |  - DX8/NV2A renderer        |
   |  - gpulib command parser          |   |  - audio, input, files      |
   +-----------------------------------+   |  - CHD, memory mapping      |
                     |                     |  - front-end, FTP, fan      |
                     v                     |  - performance recorder     |
   +-----------------------------------+   +-----------------------------+
   |  gpulib -> xbox_gpu_dx8_glue.c    |-->   xbox_gpu_dx8.cpp (NV2A)
   |  (GP0 stream -> vertex batches)   |
   +-----------------------------------+
```

The platform code lives in `xbox\`. The vendored core is not untouched: Lightrec,
Lightning, the GTE, the sound plugin and the Lightrec plugin glue all carry local
changes (see [Third-party components](#third-party-components)).

The renderer is split in two because `gpu.h` (gpulib) and `xtl.h` (the Xbox SDK)
cannot be included in the same file: `xbox_gpu_dx8_glue.c` turns the PS1 command
stream into vertex batches, `xbox_gpu_dx8.cpp` owns the Direct3D device, and
`xbox_dx8.h` is the narrow C interface between them.

### Start-up

`main.cpp` loads the configuration first so the saved resolution decides which
display mode to create. It tries the requested mode and steps down to 480 if the
device cannot be created. It then reserves the texture pools, the mirrored PS1
RAM and the recompiler's code buffer while memory is unfragmented, runs the
front-end, and boots the selected game.

Returning to the menu (and changing resolution) is a **soft reset**: settings are
saved, the low-level memory changes are undone, and the emulator relaunches its
own `default.xbe`.

### Renderer

**Frame model.** PS1 games draw into a persistent frame buffer and often rely on
what is already there. The renderer therefore draws into two persistent
off-screen pages at output resolution (one per PS1 display buffer) and never
clears them itself; only the game's own fills do. Each frame, the page being
displayed is copied 1:1 to the back buffer and flipped. 128 MB consoles use three
flip surfaces, stock consoles two.

**Vertices.** Flat primitives go through an orthographic projection as
untransformed vertices so the NV2A clips them properly. Textured primitives are
pre-transformed so the per-vertex depth from PGXP can drive perspective-correct
texturing.

**Batching.** One draw call per PS1 primitive is far too slow, so vertices are
accumulated and a draw is issued only when the state changes (flat/textured,
texture, palette, blend mode, draw area, target page) or the frame ends. A small
cache avoids resending render states that did not change.

**Textures.** PS1 4-bit and 8-bit texture pages are stored as 8-bit paletted
textures with separate hardware palettes, so one page can serve many palettes and
one palette many pages. 15-bit pages, and overflow, use a pool of 16-bit textures.
On 128 MB consoles the 16-bit pool lives in the upper 64 MB so the lower bank
stays free for the core and audio.

| Console / mode | Paletted pages | 16-bit pages | Palettes |
|----------------|----------------|--------------|----------|
| 64 MB | 64 | 16 | 1024 |
| 128 MB, 480 or 720p | 288 | 208 | 1024 |
| 128 MB, 1080i | 160 | 96 | 1024 |

Entries are evicted least-recently-used, never one already used in the current
frame; a primitive that cannot get a texture is skipped. The GPU push buffer is
enlarged to 2 MB so a frame can bind many distinct palettes.

**Render-to-texture effects.** A 1024x512 mirror of PS1 video memory is kept on
the GPU so games can use pixels the GPU itself drew as a texture (motion blur,
screen captures, some menus). Geometry is replayed into the mirror only on frames
that actually need it.

**Also handled:** the four PS1 blend modes, texture windows, lines, uploads to the
visible screen (loading screens and 2D backgrounds), video-memory copies, and
24-bit FMV, which is shown full screen with filtering.

**Widescreen.** 16:9 scales the GTE's horizontal projection so games render a
wider field of view; it is not a stretch.

### Memory and the recompiler

**128 MB kernel patch.** The Xbox kernel caps contiguous allocations at 64 MB even
on upgraded consoles. On consoles reporting more than 80 MB the emulator patches
that limit in the running kernel so the upper bank can be used. Stock consoles
never run the patch. (Credit: grimdoomer's technique.)

**Mirrored PS1 RAM.** Lightrec is fastest when the PS1's 2 MB of RAM appears four
times in a row, matching the PS1's address mirrors. The Xbox has no `mmap`, so
the emulator reserves an 8 MB window and rewrites page-table entries so the upper
6 MB alias the lower 2 MB. The other PS1 memory areas are placed at fixed offsets
from the same base, so a guest memory access compiles to a mask and a single
load. If any step fails it falls back to ordinary allocations.

**Code buffer on 4 MB pages.** The recompiler's 8 MB code buffer is mapped with
two 4 MB pages to reduce TLB misses.

**Compile budget.** Compiling new code is limited to about 3 ms per frame. Blocks
that miss the budget are interpreted until there is time, which keeps bursts of
new code from freezing a frame.

**Fault guard.** A guest access to unmapped memory is caught, backed with a zeroed
page and retried, so a stray access does not crash the console.

**Idle-loop skipping.** Common busy-wait loops (waiting for the GPU, for vertical
blank, or for the CD drive) are recognised and fast-forwarded to the next event.
This requires Normal CPU timing and is disabled for PGXP Memory/Full.

### Timing

The emulator is paced by a **wall clock**, not by audio. A limiter ported from
PCSX-ReARMed waits to a deadline per vertical blank (60 Hz NTSC, 50 Hz PAL) and
resynchronises if it falls far behind.

### PGXP

The PS1 projects vertices to whole pixels and draws textures without perspective,
which causes its familiar polygon wobble and texture warping. PGXP recovers the
precise values. The implementation is adapted from DuckStation's.

| Mode | What it does | Cost |
|------|--------------|------|
| **Off** | Nothing | None |
| **Geometry** | Sub-pixel vertex positions (less wobble); textures stay affine | Low |
| **Memory** | Adds perspective-correct textures by following GTE results through memory | Medium |
| **Full** | Also follows values through CPU arithmetic | Higher |

Memory and Full need about 13 MB for their tables, so they are limited to 128 MB
consoles and fall back to Geometry otherwise. For Full, a compile-time pass in
Lightrec marks only the instructions a vertex value actually flows through, so
the cost stays close to Memory.

Several guards keep results sane: perspective is used only when all three
vertices of a triangle have a real GTE depth, a precise position that strays too
far from the original is rejected, and sprites are always drawn flat.

### Discs and audio

- **CHD** images are decompressed on demand through libchdr, which is given a
  Win32-backed file layer because the RXDK C runtime cannot open disc files.
- **Audio** is 44.1 kHz stereo through DirectSound. The software SPU is mixed on
  the emulation thread so sound stays in step with the frame limiter.
- **Files** use Win32 APIs throughout.

---

## Repository layout

```
PS1 Emu.vcxproj         MSBuild project (Release|Win32 -> default.xbe + ISO)
main.cpp                Entry point: config, display mode, memory setup, GUI, boot
pcsx_bios_render.c      Applies settings, loads the BIOS, runs the core
pcsx_stubs.c            PS1 memory map, per-frame hooks, stubs
pcsx_glue_xbox.c        Core glue for the Xbox build (pcsx_glue.c: PC build)
lightrec_stubs.c        Stubs for unused Lightrec features
xbox/                   Xbox platform layer
  xbox_gpu_dx8.cpp        NV2A backend: device, pages, batching, texture pools, overlays
  xbox_gpu_dx8_glue.c     PS1 GP0 stream -> vertex batches, texture cache, PGXP use
  xbox_dx8.h              C interface between the two
  xbox_pgxp.c             PGXP vertex cache and value tracking
  xbox_fastmem.c          Mirrored PS1 RAM via page-table aliasing
  xbox_codepage.c         Recompiler code buffer on 4 MB pages
  xbox_guard.c            Handler for stray guest memory accesses
  xbox_wait*.h            Idle-loop detection and skipping
  xbox_frametime.c        Wall-clock frame limiter
  xbox_sound.c            DirectSound output
  xbox_spu_wire.c         Software SPU hookup
  xbox_hwspu.c            Experimental hardware SPU voices
  xbox_cdra.c             Disc image read layer, disc change
  xbox_disc.c             Finds the other discs of a multi-disc game
  xbox_chd.c              CHD support
  xbox_file.c, xbox_mcd.c File access and memory card
  xbox_paths.c            Data folder detection, config, reset and exit
  xbox_input.c            Controller mapping and button combinations
  xbox_gui.cpp            Front-end: game list, settings, covers, folder picker
  xbox_cover.c            Cover decoding (PNG via lodepng, JPG/BMP via stb_image)
  xbox_ftp.cpp            Menu FTP server
  xbox_fan.c              Fan override and its safety monitor
  xbox_profile.c          Performance recorder
pc/                     Windows test harness (Direct3D 9 backend, input, sound)
tools/                  Python report scripts for recordings
Media/gui/              GUI textures (.dds) and sounds (.wav)
third_party/            Vendored dependencies (below)
```

---

## Third-party components

Vendored under `third_party/`. Each keeps its upstream licence.

| Component | Use | Licence | Local changes |
|-----------|-----|---------|---------------|
| **pcsx_rearmed** | PS1 core (libpcsxcore, gpulib, dfsound) | GPL v2 | Yes: disc layer, GTE, sound plugin, gpulib, Lightrec plugin glue |
| **lightrec** | Dynamic recompiler | LGPL 2.1 or later | Yes: PGXP tracking, idle-loop skipping, compile budget, profiling |
| **lightning** | JIT backend | LGPL | Yes: x86 backend and memory handling |
| **libchdr** | CHD decompression | BSD-style | Small Xbox file-access change |
| **lzma** | LZMA for libchdr | Public domain | Small Xbox compatibility change |
| **zlib** | Deflate | zlib | No |
| **lodepng** | PNG decoding for covers | zlib-style | No |
| **stb** (`stb_image.h`) | JPG/BMP decoding for covers | MIT or public domain | No |

`xbox_shim`, `lightning_compat` and `zstd_shim` are small compatibility shims
written for this port.

The PGXP code (`xbox/xbox_pgxp.c`) is adapted from DuckStation's
`cpu_pgxp.cpp`; the source file notes the portions under DuckStation's
CC-BY-NC-ND-4.0 licence.

---

## Credits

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

This project does not ship a PlayStation BIOS, game software, disc images or
cover art, and it does not ship Microsoft's Xbox XDK files. You must supply your
own legally obtained BIOS dump and game images. PlayStation is a trademark of
Sony Interactive Entertainment; Xbox is a trademark of Microsoft. This is an
unofficial, non-commercial port for preservation and research, with no
affiliation to or endorsement by either company.

The vendored components retain their respective upstream licences.
