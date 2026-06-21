# Chunk 5 — Present / Swap Chain (FLIP triple-buffer + comp-RT)

**Files:** `main.cpp` (present params, `BackBufferCount`, `SwapEffect`), `xbox/xbox_gpu_dx8.cpp`
(`ensure_comp_rt`, `g_comp`/`g_comp_tex`, `begin_frame`, `present_comp_quad`, `xbox_dx8_present`, the
PRS/FLP/CPU timers). Introduced by `dadd870` "Triple buffering: FLIP swap chain + persistent compositing RT".

## What it is
The renderer composites the whole frame into a **persistent off-screen RT `g_comp`** (full backbuffer
size), then at present **draws `g_comp` onto the rotating FLIP backbuffer** as a 1:1 fullscreen quad and
flips. Why `g_comp` exists: the **FLIP swap chain does NOT preserve backbuffer contents** across flips, but
the renderer relies on persistence (PS1 double-buffer re-show, mid-frame 2D uploads), so persistence lives
in `g_comp` instead. The old pre-`dadd870` path was `BackBufferCount=1` + `SwapEffect=COPY` (persistent
backbuffer, no comp).

## Hot path / cost model
- **PRS** (overlay) = time to copy `g_comp`→backbuffer (the fullscreen-quad blit).
- **FLP** = `Present()`/flip (vblank wait). Triple-buffering lets `Present` queue ahead instead of stalling
  a whole vblank when a frame overruns one refresh — "the double-buffered COPY cliff that hurt 1080i".
- Both PRS and FLP are **resolution-bound** (grow with backbuffer size). At 1080i they're large; at 480
  small. Profiling concluded the box is CPU/emulation-bound and resolution-*independent* otherwise (the
  triple-buffer/tiling work is shelved per `ps1-triplebuffer-tiling` memory).

## Memory cost — **and the regression the user flagged**
- `g_comp` = `g_fb_w × g_fb_h × 4` (480: 1.2 MB / 720p: 3.7 MB / 1080i: 8.3 MB).
- FLIP `BackBufferCount=2` = 3 framebuffers (2 back + 1 front) vs the old COPY = 2.
- **[FOUND] These are UNCONDITIONAL** — `main.cpp` sets `BackBufferCount=2`/`FLIP` for *every* candidate
  mode incl. SD 640×480, and `ensure_comp_rt` always creates `g_comp`. So **64 MB/480 pays ~+2.4 MB**
  (extra backbuffer + comp) that, by its own comment, only benefits HD. This is a real regression vs the
  6–8 MB-free baseline.

## Theorized limits in play
- **[ASSUMED→VERIFIED] "Xbox render-target path was hanging the NV2A"** (`xbox_gpu_dx8.cpp:5`) → present
  uses a **fullscreen-quad blit, not CopyRects**, to avoid involving the active RT.
- **[ASSUMED] triple-buffer benefits all modes** — false; it's an HD/overrun lever. SD ran fine on COPY.

## Optimization candidates (pre-XDK) — HIGH VALUE
1. **Gate FLIP triple-buffer + `g_comp` to HD (720p/1080i); use COPY double-buffer (no comp) on SD 480.**
   Recovers ~2.4 MB on 64 MB, zero downside. Touches: `main.cpp` swap params (per-candidate), `ensure_comp_rt`
   (HD-only), present (plain `Present` on SD), and `rt_flush` (restore the actual current RT, not hardcoded
   `g_comp`, when there's no comp). This is the cleanest single memory win for 64 MB.
2. At HD, the comp-RT is the big VRAM item (8.3 MB at 1080i) — inherent to the persistence model; the
   triple FLIP buffers (3×8.3 = 25 MB) dominate 1080i (accepted "near max").

## XDK opportunities
*(cross-reference — `D3DSWAPEFFECT_FLIP` vs COPY semantics, whether a 2-deep FLIP suffices, present
gamma/overlay, tiled surfaces for faster comp blit, the documented vblank/flip queueing behavior.)*
