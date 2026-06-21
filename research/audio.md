# Chunk 10 — Audio (DirectSound / dfsound SPU)

**Files:** `xbox/xbox_sound.c` (DirectSound buffer, submit/drop), `third_party/pcsx_rearmed/plugins/
dfsound/*` (the software SPU: `spu.c`, `dma.c`, `freeze.c`, `registers.c`), `xbox/xbox_spu_wire.c`.

## What it is
The PS1 SPU is emulated in software (**dfsound**) and the mixed PCM is pushed to a **DirectSound**
streaming buffer. The buffer must live in the **low 64 MB** (audio DMA can't reach the upper bank — this is
why the texture cache is forced to the upper bank on 128 MB; chunk 8).

## Hot path / cost model
- `BUF_BYTES = FRAME_BYTES × 8` ≈ **133 ms** of buffering — "underrun margin (buffer size isn't the lag)".
- **Drop-on-full, not block** (`xbox_sound.c:94`): if the write would pass the play cursor (buffer would
  overflow), the chunk is **dropped** rather than blocking — blocking would fight the wall-clock limiter.
  Underruns in slow scenes glitch audio (a symptom of CPU-bound frames, chunk 6/7).
- Master clock is **wall-clock, not sound-driven** (`2a677f5`) — the SPU follows the frame limiter.

## Theorized limits in play
- **[HW] audio DMA reaches only low 64 MB** → buffer placement constraint (drives the upper-bank cache).
- **[ASSUMED] ~133 ms buffer; drop-on-full** — tuned margins, not hardware limits.

## Optimization candidates (pre-XDK)
1. **Audio glitches are a symptom, not a cause** — they track CPU-bound frames (underruns). Fixing the
   emulation ceiling (chunk 6) is the real fix; the buffer/drop policy is already correct.
2. Buffer size is a latency/safety tradeoff, not a perf or memory lever (small).

## XDK opportunities
*(cross-reference — DirectSound buffer placement/flags on Xbox, `DSound`/`XAudio` mixing cost, whether
hardware voice mixing offloads any SPU work from the CPU — potentially relevant if SPU mixing is a
measurable CPU slice.)*
