# Chunk 4 — VRAM-RT / Framebuffer Feedback (NV-B1..B4)

**Files:** `xbox/xbox_gpu_dx8.cpp` (`g_frt`, `g_frt_copy`, `rt_flush`, `rt_push_cmd`, `xbox_dx8_rt_fill/
upload/copy`, `xbox_dx8_draw_tris_fb`, the dirty map), `xbox/xbox_gpu_dx8_glue.c` (feedback detection in
`get_texture`, the `TEX_FROMRT` branches in `tri`/`sprite`). Branch: `vram-rt-nv2a-separate`.

## What it is
PS1 games sometimes **read the framebuffer back as a texture** (loaders compositing an off-screen scene,
RTT effects). Our renderer draws geometry to the **backbuffer/`g_comp`, not `gpu.vram`**, so those reads
got stale VRAM (the loader legal-text bleed). Fix: a **private 1024×512 X1R5G5B5 render target `g_frt`**
that mirrors VRAM (geometry + fills + uploads + copies), and routing framebuffer-feedback reads to sample
it instead of the cache. `g_frt_copy` is a snapshot intermediate (a surface can't be CopyRects src+dst).

## Hot path / cost model — **this is the 1080i FPS regression source**
- `rt_flush` (at present) replays the frame's accumulated native-coord commands **into `g_frt`**: this is a
  **second full geometry pass** (every prim drawn again to the RT) + the fills (Clear-rects) + uploads
  (staged blits) + feedback write-backs (RT→RT via the `g_frt_copy` snapshot).
- **The 2nd geometry pass scales with scene complexity** → the user's "FPS drop tied to controller input"
  at 1080i: more active geometry = heavier RT pass. It runs **every frame** (no gate currently — M5 was
  reverted because gating uploads/fills broke loaders).
- NV2A specifics: RT is `D3DFMT_LIN_X1R5G5B5` ([HW] A1R5G5B5 RT **hangs** the NV2A — RTT spike). LIN
  textures sample with **texel UVs**; feedback reads scale normalized→texel. Copies use **CopyRects**
  (only when neither surface is the active RT — the prior tiling failures were on *active* RTs).
- Feedback write-back: the loader is a *chain* (sprite-feedback composites the off-screen scene into the
  display page; a tri-feedback then reads that page) → feedback draws must write back into the RT, via a
  per-frame `CopyRects` snapshot of `g_frt`→`g_frt_copy`.

## Memory cost
- `g_frt` 1 MB + `g_frt_copy` 1 MB + `g_rt_upbuf` 2 MB (upload staging — load-bearing: loaders upload
  ~768 KB–1 MB/frame) + `g_rtv`/`g_rtcmd` ~0.5 MB = **~4.5 MB**. Part of the 64 MB overflow.

## Theorized limits in play
- **[HW] A1R5G5B5 RT hangs NV2A; X1R5G5B5 works** (RTT spike).
- **[VERIFIED] CopyRects can't involve the active render target** (`xbox_gpu_dx8.cpp:5` history + tiling
  failures); we snapshot while `g_frt` is not bound.
- **[ASSUMED] the 2nd-pass cost is acceptable** — disproved at 1080i (needs the M5 gate, redone safely).

## Optimization candidates (pre-XDK)
1. **M5 adaptive gate, done right** — gate only the *expensive* geometry replay to feedback-active scenes,
   while **always** mirroring the cheap one-shot uploads/fills (the M5 regression was gating those). This
   recovers the 1080i gameplay perf without breaking loaders.
2. **`g_rt_upbuf` elimination** (read `gpu.vram` at present) — −2 MB, but the overlapping-write edge case
   made it not worth the risk (user decision). Shelved.
3. **Detect feedback per-scene** (a cheap "did a mode-2-over-rendered read happen recently" flag) to drive
   the gate, instead of running the pass unconditionally.

## XDK opportunities
*(cross-reference — render-target / CopyRects rules, `D3DMULTISAMPLE`/tiling caveats, whether a smaller RT
or a tiled resolve path is documented, push-buffer cost of the RT-switch per frame.)*
