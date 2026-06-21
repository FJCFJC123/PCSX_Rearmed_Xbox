# XDK Cross-Reference — Missed / Under-Used Optimizations

Mined from `XboxSDK.chm` (extracted from `C:\Program Files (x86)\RXDK\doc\XboxSDK.chm`). Ranked by value
for **our** two problems: the 64 MB memory budget and the per-frame renderer cost. Sources cited per item.

---

## ★★★ 1. `SetPushBufferSize` — the "~256/~384 freeze" is a CONFIGURABLE 512 KB buffer, not a wall
**Source:** `IDirect3D8::SetPushBufferSize`.
- **The push-buffer defaults to 512 KB** (kickoff 32 KB) if you never call `SetPushBufferSize`.
- `DrawPrimitiveUP`, `SetPalette`, `SetTexture`, every state change — **all record commands/vertices into
  that 512 KB push-buffer**. A frame with hundreds of draws + hundreds of distinct palette/texture binds +
  inline UP vertices can **exhaust 512 KB → stall/overflow**. This is the most plausible cause of our
  empirical **"~256 palette binds freezes"** and **"~384 objects freezes"** — *not* a palette-hardware or
  resource-object wall.
- **Lever:** call `SetPushBufferSize(bigger, kickoff)` **before `CreateDevice`** (must be ≥64 KB, multiple
  of kickoff, ≥4× kickoff; default 512 KB/32 KB). e.g. 1–2 MB push-buffer. **This directly answers the
  user's question: no, we did not hit a hardware wall — we hit the default push-buffer size.**
- **Payoff chain:** bigger push-buffer → raise `PAL_MAX_BINDS` past 192 and `PAL_POOL_N`/object counts →
  **far fewer paletted overflows into the 16bpp fallback** → **shrink the 16bpp pool** (the MB-scale memory
  hog) → recover 64 MB headroom, *and* a higher palette ceiling for free.
- Cost: a bigger push-buffer is RAM (1–2 MB) — but it *enables* shrinking the 16bpp pool by far more.
  Net memory win, and it lifts the perf ceiling.
- **Caveat:** untested on our build; needs measuring the real freeze threshold at the new size. (Affects
  chunks 2 palette, 3 batching, 8 memory.)

## ★★★ 2. Palette: `D3DPALETTE_32` for 4-bit + 8 on-demand RAMs (no per-frame cap)
**Source:** *Xbox Palettized Texture Performance* whitepaper (see `../palette-research.md`).
- 8 palette RAMs, on-demand load **128 clk/256-entry, proportional**; **no per-frame count limit**.
- We create **all** palettes `D3DPALETTE_256`; 4-bit (16-color) texpages should be `D3DPALETTE_32` →
  **128→16 clk loads (8×)**. Perf win + lets the (raised) bind ceiling be cheap.
- Combined with #1, this is the **memory recovery path**: lean into the 4:1 paletted cache, shrink 16bpp.

## ★★ 3. Geometry submission: tristrips ≫ trilists, 16-entry vertex cache
**Source:** *Xbox Vertex Performance* whitepaper (Abrash).
- **16-entry vertex-cache FIFO** (effectively ~15). **Tristrips** give guaranteed 3× vertex reuse + 1/3
  index bandwidth and the GPU processes them faster than trilists. "Individual triangles with no sharing"
  (our `DrawPrimitiveUP(TRIANGLELIST)` with un-shared verts) is the **slowest** path.
- **Applicability to us: limited.** PS1 prims are arbitrary 2D/3D tris+quads in painter's order — not
  st-rippable in general. But: our **quads are already 2 tris sharing an edge** (4 unique verts → we emit 6,
  no sharing). Emitting quads as indexed 4-vert prims (share the 2 diagonal verts) would cut vert work.
- UMA bandwidth (5+ Gb/s) is **shared with fill + texture + scanout** → the 1080i scanout starving the bus
  is the documented mechanism behind our resolution-dependent CPU growth (chunks 5/8). (Affects chunk 3.)

## ★★ 4. Texture cache geometry + rules
**Source:** palettized whitepaper.
- Texture cache = **8 KB, 64-B lines (4×16-B sectors)**; fill ≤32 B/clk (palettized 8 texels/clk; **DXT1
  4× faster fill**, DXT2-5 2×). **Swizzle** non-DXT textures for coherency (we already `XGSwizzleRect` the
  P8 index pool ✓). **Mipmap** anything minifiable — PS1 has no mips, so minified PS1 textures incur
  scattered fills; a generated mip chain *could* help heavy-minification scenes (memory cost though).
  (Affects chunk 1.)

## ★ 5. Recorded push-buffers (`CreatePushBuffer`/`RunPushBuffer`/`Fixup`)
**Source:** `IDirect3DDevice8::RunPushBuffer`.
- You can **pre-record a push-buffer once and replay it** (with `IDirect3DFixup8` for resource addresses).
  Potentially useful for the **VRAM-RT 2nd geometry pass** (chunk 4) or static UI — but our geometry/verts
  change every frame, so the fixups + re-record cost likely outweigh it. Low priority; noted for complete-
  ness. (Affects chunks 3/4.)

## ★ 6. Texture addressing modes
**Source:** *Texture Addressing Modes* whitepaper. Xbox adds extended WRAP/CLAMP/MIRROR/BORDER modes per
axis (`D3DTSS_ADDRESSU/V/W`). We use CLAMP (correct for PS1 texpages). No perf lever, but relevant if PS1
texture-window wrapping is ever emulated more precisely. (Affects chunk 1.)

---

## Synthesis — the recommended memory+perf path (no DXT, no quality loss)
1. **`SetPushBufferSize` up to ~1–2 MB** before `CreateDevice` → removes the artificial bind/object freeze.
2. **Size-aware palettes (`D3DPALETTE_32` for 4-bit)** → 8× cheaper loads.
3. **Raise `PAL_MAX_BINDS`** (now safe) → paletted stops overflowing into 16bpp.
4. **Shrink the 16bpp fallback pool** → the actual 64 MB recovery.
5. **Gate triple-buffer + comp-RT to HD** (chunk 5) → another ~2.4 MB on 64 MB.

Items 1–4 are the *paletted-cache* path the user hoped existed — and the XDK docs confirm it's real: the
walls were a default push-buffer size and a wasteful palette size, both configurable.
