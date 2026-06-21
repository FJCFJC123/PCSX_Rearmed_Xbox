# Chunk 2 — Palette Cache (CLUT → HW palette)

**Files:** `xbox/xbox_gpu_dx8_glue.c` (`get_pal_slot`, `fill_pal`, `g_palc`, `PAL_MAX_BINDS`),
`xbox/xbox_gpu_dx8.cpp` (`create_pal_pool`, `xbox_dx8_pal_update`, `D3DPALETTE_256`).

> **Hardware reality + the headline conclusion live in [`../palette-research.md`](../palette-research.md).**
> This chunk is the code-side cost analysis.

## What it is
PS1 4/8-bit textures index a **CLUT** (color lookup table) in VRAM (16 colors for 4-bit, 256 for 8-bit).
We cache CLUT→HW-palette in `g_palc[320]` keyed on the CLUT address, decoupled from the index texture so
one palette is shared by every index that uses it. `xbox_dx8_pal_update` fills a `D3DPalette`; the draw
binds it via `SetPalette(stage, pal)`.

## Hot path / cost model
- A paletted prim needs (index slot, palette slot). `get_pal_slot` finds/decodes the palette.
- **Per-frame BIND tracking:** the first use of a cached palette *this frame* counts as a distinct **bind**.
  `g_pal_binds` is capped at `PAL_MAX_BINDS=192`; the **193rd distinct palette this frame falls back to
  16bpp** (`glue:413`). This is the mechanism that fills the 16bpp pool — and thus the memory hog.
- **Decode cost (miss):** `fill_pal` reads 16 or 256 CLUT entries (BGR555→ARGB8888), entry `0x0000` =
  transparent. Cheap vs a texpage decode.
- **HW load cost (per bind, on the NV2A):** [HW] copying a palette into a palette RAM = **128 clk for
  256-entry, proportional**. Since PS1 prims use 1 palette each and there are only 8 RAMs, **nearly every
  paletted prim triggers a reload** → this 128-clk load is the real per-prim palette cost.

## Theorized limits in play
- **[ASSUMED] `PAL_MAX_BINDS=192`** "under the ~256 NV2A per-frame freeze" — **not a hardware limit**
  (palette whitepaper: no per-frame count cap; 8 on-demand RAMs). Self-imposed guard against reload cost.
- **[ASSUMED] `PAL_POOL_N=320`/`PCACHE_MAX=320`** "under the ~384 object-resource limit that froze the
  64MB console" — a **general resource/memory** ceiling, not palette-RAM.
- **[HW] only 8 palettes active at once; sizes 256/128/64/32; load ∝ size** — XDK whitepaper.

## The lever (from palette-research.md)
1. **`D3DPALETTE_32` for 4-bit texpages** (we currently create *all* as `D3DPALETTE_256`) → **128→16 clk
   loads (8×)**. Direct perf win; needs a size-aware pool (P32 sub-pool for 4-bit, P256 for 8-bit).
2. **Raise `PAL_MAX_BINDS`** once loads are cheap → fewer 16bpp overflows → **shrink the 16bpp pool**
   (the actual memory recovery; see chunk 1).
3. Re-test the real "freeze" thresholds empirically — they're almost certainly higher than 192/384.

## XDK opportunities
*(cross-reference pass — palette-RAM allocation rules, `D3DPALETTE_ALIGNMENT`, push-buffer `SetPalette`
recording, whether `D3DPUSHBUFFER_RUN_USING_CPU_COPY` or pre-recorded palettes reduce per-bind overhead.)*
