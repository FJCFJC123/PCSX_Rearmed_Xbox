# Ape Escape ~8fps In-Game — Investigation Handoff

**Status:** in-game runs ~8fps under lightrec (should be 30). Root NARROWED to *our MSVC build of lightrec* mischarging cycles for GTE-heavy code, but the exact mechanism (cycle miscount vs miscompile) is not yet pinned. This doc is a cold-start handoff with all data, attempts, and dead-ends.

---

## 1. The system

- **Emulator:** PCSX-ReARMed core + **lightrec** JIT, ported to Original Xbox (RXDK/DX8/NV2A). A **PC Direct3D9 debug twin** is the fast-iteration harness (build gate `PC_DX8`). All work below is on the **PC build**; bugs reproduce identically on Xbox and on a PC i9 (so it is NOT a 733MHz/host-speed limit).
- **Worktree / branch:** `H:\OG XBOX Port\SSB\PS1 Core-Update` (branch `Core-Update`, cut from `pc-unified-renderer`).
- **Core:** freshly swapped to **pure upstream** notaz/pcsx_rearmed `f8c6f9c` + deps/lightrec `a173cf4` (zero of our PGXP/widescreen changes). Vendored (not submodule) under `third_party/pcsx_rearmed` and `third_party/lightrec`.
- **Test ROM:** Ape Escape (USA), serial **SCUS-94423**. Cue: `H:\OG XBOX Port\SSB\PS1 Emu\ROMS\Ape Escape (USA)\Ape Escape (USA).cue`.
- **Reference:** DuckStation runs Ape Escape at **30fps everywhere** (menus, FMV, in-game — never 60). RetroArch's PCSX-ReARMed core (libretro rev `228c14e1`, `drc=enabled` → lightrec on x86) also runs it **fine (30fps)**.

### Build & run (PC)
```
# build (from the worktree, via PowerShell — Git Bash mangles the H: path):
& "H:\OG XBOX Port\SSB\PS1 Core-Update\build_pc_dx8.bat"      # -> PS1emu_pc_dx8.exe, prints "BUILD OK"
# run:
Start-Process "H:\OG XBOX Port\SSB\PS1 Core-Update\PS1emu_pc_dx8.exe" -ArgumentList '"<cue>"' -WorkingDirectory "H:\OG XBOX Port\SSB\PS1 Core-Update"
```
NOTE: kill any running `PS1emu_pc_dx8` before rebuilding (it holds the exe → `LNK1168`).

### Env-var knobs (read in `pc/pc_frontend.c` ~line 432)
- `PS1_INTERP=1` → interpreter instead of lightrec.
- `PS1_CYCMULT=<n>` → `Config.cycle_multiplier` (default 100).
- `PS1_NOLIMIT=1` → skip the real-time pace loop (free-spin).
- `PS1_NOICACHE=1` → disable icache emulation (default now ON).

---

## 2. THE decisive result (this is solid, reproduced)

Same build, same glue, same game, **only the CPU core changed**:

| CPU | In-game | Menus | Cutscenes |
|-----|---------|-------|-----------|
| **Interpreter** (`PS1_INTERP=1`) | **30fps (correct)** | 40fps | 30/40fps |
| **lightrec** (default) | **8fps (broken)** | 40fps | 30/40fps |

→ **The in-game 8fps IS the CPU/cycle path (lightrec).** It is NOT the glue, NOT the game logic, NOT the renderer, NOT timing.

RetroArch's lightrec (same source) = 30fps in-game. So it's specifically **our BUILD of lightrec**, not lightrec itself.

---

## 3. Hard measurements (all on the PC Core-Update build)

Probe = `[N]` line printed per emulated vblank from `vout_update` (xbox/xbox_gpu_dx8_glue.c), `[spin]`/`[rate]` from EmuUpdate / the D3D9 present.

- **Timing is PERFECT.** Per vblank: `dcyc = 564478..564484` (= `PSXCLK/60 = 33868800/60 = 564480`, i.e. exactly one vblank of CPU cycles) and `dt1 = 263` (= one NTSC frame of HSyncs). So Timer1 and the vblank cadence are dead-on. **The earlier "inflated Timer-1 delta" theory is DEAD.**
- **In-game lightrec (paced, cm100):** `FPS=7-8, VPS=60` → the game spends **~7.5-8.5 emulated vblanks per rendered frame**.
- **In-game is NOT a GPUSTAT spin.** `[spin]` = ~110 GPUSTAT reads/vblank (modest) with `lastpc` scattered across game code `8001xxxx..8007xxxx` (real work, not a tight poll loop).
- **A SEPARATE boot/loading spin exists:** during load/FMV, `[spin] gpusr=373027 lastpc=80059d54` (~23k GPUSTAT reads/vblank, a tight wait at PC `0x80059d54`). This is NOT the in-game issue; leave it aside unless it turns out relevant.
- **cycle_multiplier behavior:**
  - cm100 (default): menus 40fps (too fast; DuckStation=30), in-game 8fps.
  - cm175 (RetroArch's `psxclock=auto` default): **menus 40→30 (fixed!)**, in-game **still 8fps (unchanged)**, and causes **audio hitching/lapping** (our SPU glue; RetroArch runs 175 clean).
  - cm50: VPS **ballooned** (higher N). → **lower per-op cost ⇒ higher N (inverse relationship).**
- **Free-spin (`PS1_NOLIMIT`, vsync present):** in-game VPS ~480 at cm175 (was ~440 at cm100), roughly constant.
- **Free-spin without vsync (IMMEDIATE present):** runs at ~35× realtime and floods **`No more registers! Abandon ship!`** from lightrec `regcache.c` (register exhaustion). This is **absent from all normal-speed logs** (grep = 0) → latent, only surfaces when compiling far more blocks at 35×. **Not the 8fps cause** (in-game 8fps runs produce zero of these), but a real latent bug.

### RetroArch's settings (from `D:\SteamLibrary\steamapps\common\RetroArch\config\PCSX-ReARMed\PCSX-ReARMed.opt`)
`drc=enabled`, `icache_emulation=enabled`, `nostalls=disabled` (stalls ON), `psxclock=auto` (→ cm175), `dithering=enabled`, `gpu_slow_llists=auto`, `rgb32_output=disabled`. Ape Escape has **no per-game override** in `database.c`.

---

## 4. Ruled out (with evidence)

- **Stale core** — pure upstream `f8c6f9c` still 8fps.
- **PGXP / widescreen** — not present in this build at all.
- **Timer1 / vblank cadence** — measured perfect (`dcyc`/`dt1`).
- **In-game GPUSTAT spin** — modest reads, varied PC.
- **cycle_multiplier** — fixes menus but NOT in-game (in-game cm-insensitive; N saturates at the catch-up clamp), and cm175 breaks audio.
- **lightrec version** — our `a173cf4` vs RetroArch's `66a6a9a`: byte-identical on the relevant paths; **neither has GTE-stall emulation** (both hit the DB comment "missing gte stalling #ifdef LIGHTREC").
- **database.c per-game overrides** — Ape Escape (SCUS-94423 / `9442x`) is absent from every hack table.
- **gpulib timing** — our `plugins/gpulib/gpu.c` vs upstream: only VRAM-alloc + a debug print differ (0 timing/cycle changes); `gpu.h`/`prim.c` identical.
- **icache_emulation** — was defaulting OFF; enabling it (matches RetroArch) changed nothing in-game.
- **"No more registers"** regcache failure — latent, 35× free-spin only.

---

## 5. Real bugs FIXED this session (keepers, unrelated to 8fps but correct)

1. **Frame pacing was 2× too fast.** Old drive called `psxCpu->Execute()` once (continuous) with only coarse vsync/audio pacing → everything ran at 2× realtime (this is the "30fps game runs at 40fps" symptom). **Fix (pc_frontend.c + pcsx_stubs.c EmuUpdate):** libretro model — `EmuUpdate()` sets `psxRegs.stop=1` each emulated vblank so `Execute()` returns per vblank; a frontend loop re-enters and paces to real-time with an absolute-time (drift-free) QPC wait. Now true **1.0×/60 VPS**. `PS1_NOLIMIT` env skips the pace (free-spin). Present is `D3DPRESENT_INTERVAL_ONE`.
2. **gpulib's frame counter was frozen at 0.** `xbox/xbox_gpu_glue.c` wired `s_cbs.gpu_frame_count = &s_frame_count`, but `s_frame_count` is **never incremented anywhere**. gpulib uses it for frameskip cadence, field state, and VRAM-read-staleness (gpu.c:1209). **Fix:** wired `gpu_frame_count`/`gpu_hcnt` to the core's real `frame_counter`/`hSyncCount` (psxcounters.c, bumped every vblank) — exactly like libretro's `.gpu_frame_count=&frame_counter`.
3. **icache emulation was off.** `Config.icache_emulation=1` + `Config.DisableStalls=0` set in pc_frontend.c (RetroArch defaults).

Also required just to BOOT the swapped core (upstream lightrec ≠ our fast-mem): **hybrid memory** in `pcsx_stubs.c lightrec_init_mmap` — `LIGHTREC_CUSTOM_MAP=1` + plain `malloc` RAM (skip the fast-mem PTE-mirror; Windows-safe) + our **executable** code buffer via `pcsx_alloc_code_buffer` (plain lightrec alloc is DEP-protected → `EXEC` fault at BFC00000).

---

## 6. The catch-up engine (game side, from earlier RE — pre-core-swap, re-verify)

Ape Escape is a **fixed-timestep catch-up engine**: per rendered frame it runs **N logic steps**, where N is derived from elapsed time (Timer1 + GPUSTAT). Decoded addresses (gameplay overlay, loaded at runtime — may differ post-swap):
- VSync wait fn `0x8002e698` — waits frame-counter `[0x800a9bb0]` ≥ target (a0), with `a1<<15` safety countdown.
- Catch-up loop `0x2e42c` decrements `N = [0x800a8a20]`.
- N set at `0x2e090` = `(FUNC_0x2ca34() & 0xf) << 1`; `FUNC_0x2ca34` reads Timer1 (`0x1f801110`) + GPUSTAT (`0x1f801814`).
- Frame counter `[0x800a9bb0]` incremented by the vblank ISR (writer PC `0x8002eea8`).

Observed: N ≈ 2 (interpreter, 30fps) vs N ≈ 7 (lightrec, 8fps). N is **inversely** related to per-op cost (cm50 → N balloons) and **self-reinforcing** (higher N → more steps → more emulated time/frame → higher N), and appears to **saturate at a clamp (~7)** in-game (cm-insensitive). NOTE: a probe reading `[0x800a8a20]` returned 0 — address likely stale/not-loaded post-swap; the actual N variable/address should be re-found.

---

## 7. Leading hypothesis + the CONTRADICTION to resolve

**Hypothesis:** our MSVC build of lightrec computes a per-frame cycle cost for Ape Escape's **GTE-heavy in-game code** that is ~3.75× off from the interpreter's (and RetroArch's lightrec's). Menus (no GTE, catch-up N=0) are *undercounted* (40fps at cm100, corrected by cm175); in-game (GTE-heavy) is off in the *opposite* direction and cm-insensitive → the mischarge is **GTE-specific**, so a uniform multiplier can't fix both.

**The contradiction that must be explained:** RetroArch's lightrec is the *same source* (no GTE stalls) yet runs Ape Escape at 30fps in-game at the default cm175, while ours is 8fps. So the divergence is in **our build/integration**, candidates:
- lightrec's per-op **cost model** — is `lightrec_cycles_of_opcode` flat (`state->cycles_per_op`) or per-op? Where is `cycles_per_op` set, and does our build set it differently than RetroArch?
- **`lightrec_transition_to_pcsx`** cycle sync — historically our tree did `psxRegs.cycle += lightrec_current_cycle_count(state) / 1024`. Verify the upstream value and that the transition (which fires on GTE/COP2 ops → C) isn't over/under-charging.
- MSVC codegen of the cost/analysis path — the swap re-patched lightrec for MSVC: `popcount`/`clz`/`ctz` → `xbox_*` (defs in `third_party/lightning_compat/xbox_lightning_compat.h`, used by `constprop.c`/`optimizer.c`/`lightrec.c`), `container_of`, `mkcode`, void* cast fixes, 64-bit overflow builtins. A wrong bit-op or overflow helper could corrupt block analysis/cost or cause a subtle miscompile.

---

## 8. NEXT STEP (in progress) — split overcount vs miscompile

Add an **emulated-instructions-per-render** counter and compare lightrec vs interpreter in-game:
- **Same instructions/render, different cycles** ⇒ lightrec **miscounts cycles** (audit the cost model + `lightrec_transition` `/1024`).
- **More instructions/render under lightrec** ⇒ a **miscompiled block** makes the game loop (audit codegen / the MSVC patches).

Hook points identified:
- Interpreter: `execI` at **psxinterpreter.c:1173** (`psxBSC[regs->code >> 26](...)`; one call = one instruction). Increment a global there.
- lightrec: block run at **third_party/lightrec/lightrec.c:772** (`func = block->function;`) — increment global by `block->nb_ops`.
- Log the global per second in `EmuUpdate` (pcsx_stubs.c), then compute instr/render = instr_per_sec ÷ FPS (FPS from `[rate]`).

(Both CPUs paced at 60 VPS. If lightrec's instr/render ≈ 3.75× interpreter's → miscompile/loop. If ≈ equal → cycle overcount.)

---

## 9. Instrumentation currently in the tree (TEMP — remove before merge)

- `pcsx_stubs.c`: `psx_dbg_cycle/timer1/gvar`, `g_dbg_gpusr_rd/g_dbg_last_rdpc`, EmuUpdate `[spin]` log, `EmuUpdate` sets `psxRegs.stop=1`.
- `xbox/xbox_gpu_dx8_glue.c` `vout_update`: `[N]` per-render probe (dcyc/dt1/N/stat).
- `pc/pc_gpu_d3d9.cpp`: `[rate]` FPS/VPS/speed log; present = `INTERVAL_ONE`.
- `pc/pc_frontend.c`: the libretro drive loop + absolute-time pace (`PS1_NOLIMIT` gate); `Config.icache_emulation`/`DisableStalls`; env knobs.
- `third_party/pcsx_rearmed/libpcsxcore/psxhw.c:289`: GPUSTAT-read counter.

## 10. Tools available
- **CDB** (Windows console debugger) is available and was used successfully — good for host-side inspection of the lightrec JIT / cycle state at runtime.
- Upstream clones for diffing: `C:\Users\ob\AppData\Local\Temp\pcsx_up` (notaz f8c6f9c + lightrec a173cf4), `C:\Users\ob\AppData\Local\Temp\pcsx_lr` (libretro).

## 11. The single most important question for the next agent
Same lightrec **source**, same **cm175** config: RetroArch = 30fps in-game, ours = 8fps. **What about our MSVC build/integration of lightrec makes its per-frame cost (or its compiled code) diverge from RetroArch's for Ape Escape's GTE-heavy code?** The interpreter proves the game + glue are fine; the answer is inside our lightrec build.
