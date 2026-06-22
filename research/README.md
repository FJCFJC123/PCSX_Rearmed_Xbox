# PS1-emu → Original Xbox (NV2A/RXDK) — Performance & Optimization Research

In-depth passthrough of the renderer/emulator, split into **performance chunks**. Each chunk has its
own deep-dive `.md` here. The goal: understand every hot path, document **every theorized/assumed limit**
(many are empirical guesses, not proven walls), then cross-reference the **XboxSDK docs** for missed
optimization paths.

Related root doc: [`../palette-research.md`](../palette-research.md) — the NV2A palette-hardware reality
(8 RAMs, on-demand load, no per-frame count wall).

**→ [`xdk-findings.md`](xdk-findings.md) — the XDK cross-reference pass: missed/under-used optimizations,
ranked. Headline: the "~256/~384 freeze" is the default 512 KB push-buffer (`SetPushBufferSize`), not a
hardware wall.** Each chunk's "XDK opportunities" section is consolidated there.

## Chunks
| # | chunk | file | primary cost |
|---|-------|------|--------------|
| 1 | Texture cache (16bpp + P8 index pools) | [texture-cache.md](texture-cache.md) | cache misses → re-decode/upload |
| 2 | Palette cache (CLUT → HW palette) | [palette-cache.md](palette-cache.md) | per-frame palette binds/loads |
| 3 | Renderer batching (flush_batch / state cache) | [renderer-batching.md](renderer-batching.md) | draw-call count |
| 4 | VRAM-RT / framebuffer feedback (NV-B) | [vram-rt.md](vram-rt.md) | 2nd per-frame geometry pass |
| 5 | Present / swap chain (FLIP + comp-RT) | [present-swapchain.md](present-swapchain.md) | resolution-bound copy/flip |
| 6 | lightrec JIT + fast-mem | [lightrec-jit.md](lightrec-jit.md) | emulation CPU (the real ceiling) |
| 7 | Timing / wall-clock limiter | [timing-limiter.md](timing-limiter.md) | spin vs throttle |
| 8 | Memory layout (128MB upper bank / 64MB budget) | [memory-layout.md](memory-layout.md) | footprint / OOM |
| 9 | GTE / PGXP | [gte-pgxp.md](gte-pgxp.md) | per-vertex CPU + PGXP cache |
| 10 | Audio (DirectSound) | [audio.md](audio.md) | buffer / drop-on-full |

**Forward-looking deep dives:**
- [hardware-spu.md](hardware-spu.md) — feasibility of driving the Xbox MCP as a hardware SPU.
- [spu-hardware-plan.md](spu-hardware-plan.md) — **full PS1 SPU spec + APU mapping + full-hw vs hybrid + phased plan.**

---

## CATALOGUE OF THEORIZED / ASSUMED LIMITS

Legend: **[ASSUMED]** = empirical guess in a comment, not proven hardware; **[VERIFIED]** = confirmed by
XDK docs or measurement; **[HW]** = real hardware fact.

### Palette / texture
- **[ASSUMED] `PAL_MAX_BINDS = 192`/frame** "under the ~256 NV2A per-frame freeze" — `xbox_gpu_dx8_glue.c:305`.
  Palette whitepaper shows **no per-frame count limit** (8 on-demand RAMs). → likely too conservative. See palette-research.md.
- **[ASSUMED] "384 froze the 64MB console"** (palettes); `PAL_POOL_N=320` "under the ~384 object-resource limit" — `xbox_gpu_dx8.cpp:353,360`. Likely a **general resource/memory** ceiling, not palette-specific.
- **[HW] 8 palette RAMs; load = 128 clk/256-entry, proportional; sizes 256/128/64/32** — XboxSDK whitepaper. We create ALL as `D3DPALETTE_256` (wasteful for 4-bit).
- **[ASSUMED] `IDX_POOL_N = 192`** "working set ~30-60 texpages; 192 ample, frees ~8MB for JIT" — `xbox_gpu_dx8.cpp:350`.
- **[ASSUMED] 16bpp pool ~104 (64MB) / ~296 (128MB)**; `TEX_POOL_N=512` "hard ceiling" — `xbox_gpu_dx8.cpp:310`.
- **[VERIFIED] 128+ misses/frame → ~4fps** (re-decode every page) — `xbox_gpu_dx8_glue.c:292` (measured class of bug).
- **[ASSUMED] cover/texture sizes must be 16-aligned or "hang the GPU"** — `xbox_gui.cpp:581`.

### Render target / NV2A
- **[ASSUMED→partly VERIFIED] "Xbox render-target path was hanging the NV2A"** — `xbox_gpu_dx8.cpp:5`; RTT spike: **A1R5G5B5 RT hangs, X1R5G5B5 works** (see ps1-dx8-rtt-spike memory). CopyRects on *active* RTs also failed (tiling).
- **[VERIFIED] per-primitive DrawPrimitiveUP ≈ 4 fps; batching required** — `xbox_gpu_dx8.cpp:11`. Batch "shatters ~4 prims/draw" under painter's order — `:405`.

### Memory / kernel
- **[VERIFIED] MmAllocateContiguousMemoryEx caps at MAX_USABLE_PFN (64MB-128KB, imm 0x3FDF)**; we rewrite to 0x7FCF (128MB) under CR0.WP — `xbox_gpu_dx8.cpp:32-50`. "CR0.WP write faults / hung us before."
- **[VERIFIED] PS1 RAM = 8MB full commit** (fast-mem aliases upper 6MB but doesn't free them) — `xbox_fastmem.c`.
- **[VERIFIED] CODE_BUFFER_SIZE = 8MB** (lightrec) — `mem.h`.
- **[ASSUMED] 64MB budget "OOM at 63/64MB used was the freeze; ~8MB JIT headroom"** — `xbox_gpu_dx8.cpp` pool comments.

### Timing / emulation
- **[VERIFIED] Ape Escape ~8fps open world** = lightrec counter-read-twice idiom (+ palette-ceiling misses) — `xbox_frametime.c:40-43`.
- **[VERIFIED] GetTickCount ~1ms; Sleep unusable (coarse quantum); throttle disengages → ~2x free-run** — `xbox_frametime.c:15-22`.

### Display / audio
- **[ASSUMED] OVERSCAN_CROP_DIV=18, VRAM_STALE_CLEAR_DIV=10** — `xbox_gpu_dx8_glue.c:954,959`.
- **[ASSUMED] interlace h-jitter fuse; >32px = real res change** — `xbox_gpu_dx8_glue.c:973`.
- **[ASSUMED] sound buffer ~133ms, drop-on-full not block** — `xbox_sound.c:22,94`.

> Each chunk file expands the relevant entries with the data flow, the cost model, and (later) the XDK
> opportunities. The **[ASSUMED]** entries are the highest-value targets — several may be recoverable headroom.
