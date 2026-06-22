# Unified Deferred Renderer — Plan (reclaim the hybrid VRAM-RT cost)

## Why
The hybrid VRAM-RT is the proven fix for framebuffer-feedback (Spyro/Crash loaders), but it costs
~5 ms/frame: **recording** (CPU writes a 2nd, native-coord vertex buffer `g_rtv`, ~4 ms) + **replay**
(`rt_flush`, ~1 ms). WC memory already clawed ~2–3 ms off the recording. The branch is only worth keeping if
the rest is recoverable; otherwise we revert `main` and re-solve the loader some other way. This plan
recovers the **remaining duplicate-write cost while keeping the loader fix**, by drawing one geometry stream
twice (screen + RT) instead of building two.

## Honest expectation (set before investing)
- Recovers the **duplicate vertex write** ≈ **2–3 ms**. (The base render's ~6 ms is glue processing — coord
  transform, PGXP, texture-cache lookup — and is *unchanged*. Draw calls are already cheap: Xbox
  `DrawPrimitiveUP` DMAs from UMA, which is why `RTF`≈1 ms, so switching to real VBs buys ~nothing.)
- This game is **emulation-bound**: `LRC` ~14 ms + base GEO ~6 ms + RTF ~1 ms ≈ **21 ms floor ≈ 47 fps**,
  even with the hybrid recording at zero. So the target is "**hybrid viable at the LRC ceiling**," not 60 fps.
  Reaching 60 needs lightrec work (separate, hard), not renderer work.
- Net: from ~42 fps (WC'd) toward the ~47 fps ceiling, with **full-frame correctness + loaders intact**.

## Current architecture (what we're replacing)
- **Screen geometry: immediate + per-batch.** `draw_tris_*` accumulate into `g_btex`(DXVT, textured) /
  `g_bflat`(DXV, flat); `flush_batch` draws to the backbuffer and **resets** the buffer on state change/full.
- **RT geometry: deferred + per-frame.** The same draws *also* write `g_rtv`(RTV, native coords), accumulated
  all frame, plus an ordered command stream `g_rtcmd` (type/texkind/slot/palslot/blend/start/count).
- **Present:** `rt_flush` switches RT once (backbuffer→RT→back) and replays `g_rtcmd` from `g_rtv`.
- The duplicate (`g_btex`/`g_bflat` **and** `g_rtv`) is the cost. They can't share today because the screen
  buffers are transient (per-batch) and the RT needs the whole frame (per-frame).

## New architecture
**Defer the screen render too, so one per-frame accumulator + one command stream feed both passes.**
- `g_btex`/`g_bflat` become **per-frame accumulators** (not reset per batch), **fattened with native coords**
  `nx,ny` (trailing, after the FVF fields). `g_rtv` is **removed**.
- The existing `g_rtcmd` command stream drives **both** replays.
- **Present:**
  1. Replay `g_rtcmd` → **backbuffer** (screen): per cmd set state, `DrawPrimitiveUP` the accumulator with the
     screen FVF (flat `FVF_GEOM` XYZ+ortho; textured `FVF_TEX` XYZRHW). Stride skips the trailing `nx,ny`.
  2. Switch to RT, replay `g_rtcmd` → **RT**: per cmd set state, `DrawPrimitiveUP` the **same** accumulator
     with the **RT vertex shader** (reads `nx,ny` → RT ortho). Switch back.
- One write per vertex (fat), drawn twice. Recording's duplicate write is gone.

### Why deferring the screen is safe
The **in-frame eviction guard** already prevents a texture/palette slot *used this frame* from being
refilled this frame (it's why the present-time RT replay is already correct). So replaying the screen at
present sees the same slot contents the immediate draw would have — output is identical. (If a frame exceeds
the cache, the guard skips prims exactly as today.)

### The RT vertex shader (the one new shader)
- Input attributes from the fat vertex: native pos `nx,ny`, `color`, `u,v`.
- Output: `oPos = mul(float4(nx,ny,0,1), rtOrtho)` (the [0,1024]×[0,512]→clip matrix, set via
  `SetVertexShaderConstant`); `oD0 = color`; `oT0 = u,v`. ~5 instructions.
- Compile with **`XGAssembleShader`** (RXDK) → `CreateVertexShader(decl, fn, &handle, 0)`.
- **Pixel side is untouched** — P8/CLUT sampling, MODULATE2X, blend modes stay fixed-function texture stages.
  Only the vertex *position* moves to the shader. Flat vs textured vs paletted differ only in the stage state
  the replay sets per cmd, exactly as the RT replay does now.

## Files / changes
- `xbox/xbox_gpu_dx8.cpp` (primary): fatten DXV/DXVT with `nx,ny`; make `g_btex`/`g_bflat` per-frame
  accumulators (+ a screen command stream, or reuse `g_rtcmd` for both); remove `g_rtv`; rewrite
  `flush_batch` to *record* (no immediate draw); add a present-time **screen replay** + adapt `rt_flush` to
  replay the same accumulator through the RT vs; build the RT vs (XGAssembleShader) at init; move dirty-map
  marking into the accumulation.
- `xbox/xbox_gpu_dx8_glue.c`: minor — it already fills `nx,ny`; ensure the fat-vertex fields line up. The
  feedback detection (`TEX_FROMRT`) + write-back path adapt to the unified replay.
- The 4 geometry paths (flat, 16bpp-textured, paletted, feedback-writeback) each handled by the per-cmd state
  in the two replays (same set the RT replay uses today).

## Risks
- **Exact-output parity** is the big one: the deferred screen replay must reproduce today's immediate render
  bit-for-bit (state per cmd, draw order, blend, MODULATE2X, the flat XYZ+ortho frustum-clip vs textured
  XYZRHW guard-band distinction). Regressions here hit *all* rendering, not just loaders.
- **Vertex shader correctness:** the RT ortho must match the current fixed-function ortho exactly; XYZRHW
  prims can't feed a vs, which is why only the RT pass (native XYZ via `nx,ny`) uses one — verify clipping.
- **Memory:** the fat accumulators replace `g_btex`+`g_bflat`+`g_rtv`; net roughly flat, but size for the
  frame's worst-case vert count (`RT_VTX`).
- **Feedback chain (loaders):** the sprite-feedback + tri-feedback write-back must still land in the RT at the
  right native coords — re-verify Spyro/Crash loaders after the cutover.

## Phased implementation (each phase builds + is hardware-testable)
Dependency note: dropping `g_rtv` REQUIRES a per-frame source for the RT replay, and the only candidate is the
deferred screen accumulator — so the screen must be deferred *before* `g_rtv` can go. Hence:
1. **RT vertex shader (isolated, perf-neutral).** Build the RT vs (XGAssembleShader) + declaration; make
   `rt_flush` replay `g_rtv` through the vs (native coords in RTV.x,y → RT ortho) instead of fixed-function.
   No data/behaviour change — validates the vs mechanism alone. Loaders must stay correct.
2. **Defer the screen (parity-risk checkpoint, perf-neutral).** Fatten DXV/DXVT with `nx,ny`; make
   `g_btex`/`g_bflat` per-frame accumulators; move the screen draw from `flush_batch` (immediate) to a
   present-time replay of the accumulator. KEEP `g_rtv` (RT unchanged). The risk lives here — verify
   exact-output parity across several games before going further.
3. **Drop `g_rtv` (THE WIN, ~2–3 ms).** Point the RT vs at the fat accumulator's `nx,ny`; delete `g_rtv` + the
   per-draw recording. One buffer feeds both passes. Loaders must still be correct.
4. **Validate + measure** GEO/RTF/FPS on 64 MB + 128 MB, SD + HD, and the Spyro/Crash loaders.

> Phase 1 is safe scaffolding; Phase 2 holds the parity risk (no gain yet); Phase 3 is the payoff. If Phase 2
> can't reach exact parity, we stop and revert cleanly without having touched `g_rtv`.

## Appendix — optional, carefully-gated overclock (NOT the primary fix)
The workload is CPU/memory-bound (GPU-hardware load is tiny), so a GPU *core* OC barely helps. A small bump is
documented here only as a possible last-mile experiment, default OFF:
- **grimdoomer's documented "safe" point: 266 MHz (+33)** — a small, widely-cited-as-safe bump.
- Mechanism: NV2A PLL clock register write, ring-0 (same privilege as the 128 MB kernel patch).
- **Memory clock** (not core) is the broadly-useful one on this UMA box (helps the bandwidth-bound vertex
  writes + lightrec memory access). But it's the riskiest: an unstable memory OC = silent bit errors =
  corrupt emulation/saves, and it's RAM-brand-dependent (per-console, not shippable). Plus heat: the emulator
  already pins the box at 100%.
- If ever attempted: memory only, tiny bump, toggle (default OFF), stability + heat soak test, user accepts
  it's their-console-only. Treat as a separate experiment AFTER the code path.

## Verification
Per phase: build (RXDK Release/Win32), run on hardware/xemu. Check: rendering parity (3D scenes + HUD),
Spyro/Crash **loaders correct**, GEO drops at Phase 2, RTF stable, no regressions on 64/128 MB or 480/720p/1080i.
