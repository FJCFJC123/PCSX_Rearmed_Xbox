# Chunk 7 — Timing / Wall-clock Frame Limiter

**Files:** `xbox/xbox_frametime.c` (`xbox_frame_limit`, the interval, the spin), present-path CPU/PRS/FLP
timers in `xbox/xbox_gpu_dx8.cpp`.

## What it is
The master clock is a **wall-clock limiter** (a port of PCSX-ReARMed's `pl_frame_limit`) — NOT
sound-driven. It paces the emulator to ~NTSC 60 (`g_interval_us ≈ 16667 µs`) by busy-checking
`GetTickCount`/`KeTickCount` (a ~1 ms cheap interrupt-updated memory read).

## Hot path / cost model
- **`Sleep` is unusable** ([VERIFIED] coarse scheduler quantum over-sleeps) → the limiter **busy-spins**
  (or yields finely) until the target time. The spin is *idle* time (subtracted in the CPU-work overlay
  metric), so it doesn't represent real load — but on a frame that's CPU-bound the spin is zero (no
  headroom) and FPS drops below 60.
- **Throttle disengage:** when behind, the limiter lets emulated time **free-run up to ~2×** rather than
  accumulating debt — prevents a death spiral but means heavy scenes run "as fast as they can."
- The `SPN` overlay row = limiter headroom ms (high = GPU/CPU has slack; ~0 = bound).

## Theorized limits in play
- **[VERIFIED] GetTickCount ~1 ms granularity; Sleep over-sleeps; ~2× free-run on disengage** (`:15-22`).
- This chunk is **diagnostic, not a bottleneck** — it reveals where time goes (CPU vs PRS vs FLP vs spin),
  which is how we know the box is CPU/emulation-bound.

## Optimization candidates (pre-XDK)
1. **Not a perf lever itself** — but the `SPN`/`CPU` split is the instrument for every other chunk. Keep it.
2. A finer timer (QPC, already used for PRS/FLP) for the limiter could reduce spin jitter, but GetTickCount
   is intentionally cheap; marginal.

## XDK opportunities
*(cross-reference — `KeQueryPerformanceCounter` vs `KeTickCount` cost, vblank-callback timing,
`D3DDevice_BlockUntilVerticalBlank` as a pacing primitive vs the busy-spin.)*
