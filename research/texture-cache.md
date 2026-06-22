# Chunk 1 — Texture Cache

**Files:** `xbox/xbox_gpu_dx8_glue.c` (decode/lookup, `get_texture`, `get_texture_16`, `get_idx_slot`,
`get_pal_slot`), `xbox/xbox_gpu_dx8.cpp` (pools, `xbox_dx8_tex_update`, `xbox_dx8_idx_update`).

## What it is
PS1 textures live in VRAM as **texpages** (256×256 texel addressable region, 8-bit UV). The renderer
caches decoded texpages so each textured prim can sample a real GPU texture. There are **three decoupled
caches sharing one LRU clock**:

| cache | array | pool | key | holds |
|-------|-------|------|-----|-------|
| 16bpp | `g_tc[512]` | `g_texpool` (A1R5G5B5, 128 KB/slot) | `(tpage,clut)` | 15-bit direct (mode 2), **paletted overflow**, all modes if no P8 pool |
| P8 index | `g_idxc[384]` | `g_idxpool` (P8, 64 KB/slot) | `tpage` | decoded 4/8-bit indices |
| palette | `g_palc[320]` | `g_palpool` (D3DPALETTE_256) | `clut` | CLUT → HW palette |

**Decoupling** (index keyed on texpage, palette keyed on CLUT) is the central design: one index texture
serves many CLUTs, and palettes (treated as the scarce resource) stay few. `get_texture` returns
`TEX_PALETTED | idxslot | (palslot<<10)` for paletted, or the bare slot for 16bpp, or `-1`.

## Hot path / cost model
- **Hit:** O(n) linear scan of the cache array (up to 512 entries) comparing `key`, bump LRU. Cheap-ish
  but the **linear scan itself is a per-prim cost** (512-entry worst case, every textured prim).
- **Miss → the expensive path:** decode a full **256×256 texpage** from `gpu.vram` (CPU loop, 65 536 texels,
  CLUT lookup per texel for paletted) then **upload** (`xbox_dx8_tex_update`: a `memcpy`/`LockRect` of
  128 KB, or `XGSwizzleRect` for the P8 index). This is the dominant texture cost.
- **[VERIFIED] thrash cliff:** a 64-slot cache gave "128+ misses/frame in menus → re-decoding every page
  every frame → ~4 fps" (`glue:292`). Cache size is the lever against this; pools were grown to ~104/296
  (16bpp) + 192 (idx) to keep the working set (~30–60 texpages) resident.
- **In-frame eviction guard** (`glue:334`): never overwrite a slot already used **this frame** (LRU >
  `g_frame_lru0`) — an in-flight draw may reference it → **NV2A deadlock**. If the pool is full of
  this-frame entries, the prim is **skipped this frame** (transient, self-corrects). This is a correctness
  guard with a perf side-effect (dropped prims under extreme churn).

## Theorized limits in play
- **[ASSUMED] `TEX_POOL_N=512` "hard ceiling"**, 16bpp ~104 (64MB)/~296 (128MB); `ICACHE_MAX=384`,
  `TCACHE_MAX=512`. Sizes are RAM-driven guesses, not hardware.
- **[ASSUMED] cover/texture must be 16-aligned or "hang the GPU"** (`gui:581`) — a real NV2A texture
  pitch/alignment constraint, applied defensively.
- Interacts with the **palette bind ceiling** (chunk 2): a paletted prim that can't get a palette slot
  this frame **falls back to the 16bpp pool** → 16bpp is sized to absorb that overflow (its main bulk).

## Current sizing (memory)
- 64 MB: 16bpp 48–104 × 128 KB (6–13 MB) + idx 192 × 64 KB (12 MB) = ~18–25 MB.
- 128 MB: 16bpp 296 × 128 KB (37 MB, upper bank) + idx 192 × 64 KB (12 MB) = ~49 MB.
- The **16bpp pool is the memory hog** and is mostly a *fallback* (15-bit-direct + paletted overflow).

## Optimization candidates (pre-XDK)
1. **Shrink the 16bpp fallback by reducing paletted overflow** — raise the palette bind ceiling (chunk 2,
   palette-research.md) so paletted prims stop spilling into 16bpp. The biggest memory lever.
2. **Faster cache lookup** — the linear scan is O(pool). A hash/open-addressing keyed on `(tpage,clut)`
   would cut the per-prim hit cost (matters at high prim counts).
3. **Decode cost** — the per-texel CLUT loop is the miss cost; can't avoid the decode, but a dirty-region
   check (only re-decode changed VRAM) could cut redundant decodes (the unified-feed already region-tracks).
4. **P4 is unavailable** (no `D3DFMT_P4`), so 4-bit can't be stored as 4-bit indices — confirmed dead.

## XDK opportunities
*(filled in the cross-reference pass — texture cache fill rates, swizzle coherency, mipmapping for
minified textures, the 8-KB/64-B texture-cache geometry from the palettized whitepaper.)*
