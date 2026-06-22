# Chunk 6 — lightrec JIT + fast-mem (the real performance ceiling)

**Files:** `third_party/lightrec/*`, `third_party/pcsx_rearmed/libpcsxcore/lightrec/{plugin,mem}.c`,
`pcsx_stubs.c` (`pcsx_alloc_code_buffer`, RAM/BIOS), `xbox/xbox_fastmem.c` (PTE-aliased RAM),
`pcsx_glue_xbox.c`.

## What it is
The PS1 R3000A CPU is emulated by **lightrec** (a dynamic recompiler / dynarec) targeting **x86-32** (the
Xbox CPU). This is where the **emulation CPU time** is spent — and profiling (`ps1-triplebuffer-tiling`
memory: PRS/FLP/CPU timers) concluded the box is **CPU/emulation-bound and resolution-independent**, so
this chunk, not the renderer, is the true ceiling for hard games.

## Hot path / cost model
- **Code buffer:** `CODE_BUFFER_SIZE = 8 MB` (`mem.h`), allocated via `pcsx_alloc_code_buffer` (`malloc`
  on Xbox). Holds recompiled x86 blocks. Fixed 8 MB footprint.
- **Fast-mem:** `xbox_fastmem.c` PTE-aliases the upper 6 MB of an 8 MB window onto the lower 2 MB so
  lightrec can address the PS1's 4×-mirrored 2 MB RAM with a single masked window (fast load/store path).
  **[VERIFIED] it commits the full 8 MB** (`NtAllocateVirtualMemory` + `memset` 8 MB) and re-points PTEs;
  the orphaned upper 6 MB stays allocated → **PS1 RAM = 8 MB physical** regardless. Self-test gates a
  fallback to a plain 8 MB `malloc`.
- **Block invalidation:** `LIGHTREC_CODE_INV=1` — self-modifying-code detection re-JITs touched blocks.

## Theorized limits in play
- **Ape Escape ~8 fps — UNSOLVED; do not trust prior diagnoses.** Only one fact is verified: it runs
  ~8 fps and **reproduces on the PC D3D9 build on an i9-9900K**, so it is **NOT a CPU-power / 733 MHz
  limit** (a 1000×-faster CPU doesn't help). Everything else previously written about it (a "Timer1 read
  twice" idiom, lightrec cycle granularity, "the interpreter fixes it / too slow for Xbox", vbl-per-flip
  figures) came from **unreliable trial-and-error debugging** and is **explicitly discarded** — do not cite
  or build on it.
- **If revisited:** root-cause from scratch on the PC build (debugger/profiler/RenderDoc) — that's the
  point of having an i9 + the same glue. Make no assumption about whether it's lightrec, the glue, timing,
  or the renderer until measured.
- **[VERIFIED] code buffer 8 MB, RAM 8 MB** — two fixed 16 MB of the budget (chunk 8).
- Build flags: `LIGHTREC_ENABLE_THREADED_COMPILER=0` (single-threaded JIT — the Xbox has 1 core),
  `LIGHTREC_ENABLE_DISASSEMBLER=0`, `LIGHTREC_NO_DEBUG=1`.

## Optimization candidates (pre-XDK)
1. **The Ape Escape counter idiom** — fix the dynarec's counter-read handling (or a targeted block patch)
   so it doesn't spin. Biggest single game-perf win on record. Profile via the PC build.
2. **Code-buffer size** — 8 MB may be larger than needed for PS1 working sets; trimming could free 64 MB
   budget, but risks re-JIT thrash on big games. Measure block churn first.
3. **Fast-mem orphan reclaim** — the upper 6 MB committed-but-aliased could in principle be decommitted to
   save 6 MB, but Xbox VM makes freeing specific frames from a VAD region unreliable (shelved).

## XDK opportunities
*(cross-reference — `MmAllocateContiguousMemoryEx` flags/alignment, write-combine vs cached for the code
buffer, any documented self-modifying-code / I-cache flush requirement, `NtAllocateVirtualMemory` page
behavior for the fast-mem alias.)*
