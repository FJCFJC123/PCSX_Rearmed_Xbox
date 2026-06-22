# Palette Cache Research — NV2A Hardware Reality vs. Our Assumptions

**Question that started this:** Have we hit a *theoretical* NV2A wall with the paletted-texture
cache, or are our limits self-imposed guesses?

**Answer: No hardware wall.** Our `PAL_MAX_BINDS=192/frame` and `~256/~384` "freeze" numbers are a
self-imposed perf guard and a general resource/memory ceiling — **not** silicon limits. There is real
headroom, and a concrete, quality-free path to recover memory by leaning *harder* on the paletted path.

**Primary source:** `XboxSDK.chm` → *"Xbox Palettized Texture Performance"* by **Mike Abrash**
(Microsoft, 2000). Extracted from `C:\Program Files (x86)\RXDK\doc\XboxSDK.chm`. Corroborated by the
`IDirect3DDevice8::SetPalette` / `CreatePalette` / `D3DPALETTESIZE` reference pages and the
*"Palettes and Push, Vertex, and Index Buffers"* resource-header page.

---

## 1. What the NV2A palette hardware actually is (authoritative)

- **8 internal palette RAMs.** Each can hold a full 256-entry (8888) palette. They operate in parallel
  → up to **8 palettized texels looked up per clock**.
- **"Only eight palettes can ever be active"** at one instant. *Active* = "a texture using that palette
  is currently being read by a texture unit." This is a **per-instant** limit (one draw), **not per-frame**.
- **Palettes load on-demand** into the 8 RAMs. When a P8 texture is drawn and its palette isn't resident,
  it's copied in. **Cost = 128 clocks for a 256-entry palette, proportional to entry count.**
  (256→128 clk, 128→64 clk, 64→32 clk, **32→16 clk**.) Replication to multiple RAMs while copying is free.
- **No cap on distinct palettes per frame.** You can churn through thousands across a frame; each switch
  only costs a reload. *Nothing* in the palette hardware freezes at 256.
- **Valid sizes: `D3DPALETTE_256/128/64/32`** (entries). Smaller loads proportionally faster. Smaller does
  **not** let you exceed 8 active — "it is not possible to have sixteen 128-entry palettes rather than eight
  256-entry palettes." Excess palette-RAM is simply unused.
- **4 texture stages** (`SetPalette` Stage 0–3); palette is used only if that stage's texture is `D3DFMT_P8`.
- Multiple *different* palettes in one draw split the 8 RAMs (1→8, 2→4:4, 3→4:2:2, 4→2:2:2:2) and slow
  the per-texture lookup rate. **Irrelevant to us** — PS1 prims use 1 texture / 1 palette per draw, so we
  are never near 8 active simultaneously.
- Texture cache itself: 8 KB, 64 B lines, fills ≤32 B/clk (palettized = 8 texels/clk; DXT1 = 4× faster).
  Palettes are a **D3DResource** (`Common`/`Data`/`Lock` header); data must be contiguous write-combined,
  aligned `D3DPALETTE_ALIGNMENT` (64). The size lives in the top nibble of `Common`.

## 2. Our current implementation (the gap)

- `create_pal_pool()` creates **every** palette as `D3DPALETTE_256` (1 KB each) — see
  `xbox/xbox_gpu_dx8.cpp`. Even though the glue (`xbox/xbox_gpu_dx8_glue.c`, `get_pal_slot`/`fill_pal`)
  *knows* the texpage mode: **mode 0 = 4-bit = 16 colors** (`ncol=16`), mode 1 = 8-bit = 256 colors.
- So **every 4-bit palette load pays the full 128-clock reload for 16 useful colors** — 8× more than needed.
  PS1 content is overwhelmingly 4-bit, so this is the common case.
- `PAL_POOL_N = 320` (cross-frame palette cache), `PAL_MAX_BINDS = 192/frame` (per-frame distinct binds),
  `IDX_POOL_N = 192` (P8 index textures). 16bpp fallback pool absorbs paletted overflow + 15-bit-direct.

## 3. Why our "limits" were misdiagnosed

- **`PAL_MAX_BINDS=192/frame`** — there is no such hardware limit. It's a self-imposed guard against
  *reload cost* (each distinct palette bound that isn't resident = a reload). Almost certainly **too
  conservative**, especially once loads are made cheaper (see §4).
- **"~384 objects froze the 64 MB console"** — palettes are `D3DResource` objects (header + contiguous
  data). That ceiling is a **general resource-count / memory** pressure (textures + buffers + palettes all
  count), worse on 64 MB — **not** a palette-specific or palette-RAM limit.
- **The 256-binds "freeze"** is not in the hardware docs. Most likely push-buffer growth / resource churn /
  a perf cliff misread as a freeze, not a palette-count wall.

## 4. The actionable levers (quality-free)

1. **Size-aware palettes: `D3DPALETTE_32` for 4-bit texpages** (the majority).
   - Palette load **128 → 16 clocks (8×)** — direct perf win on `PMS`/paletted-heavy scenes.
   - Needs the pool made size-aware (a P32 sub-pool for 4-bit, P256 for 8-bit), since `D3DPALETTESIZE` is
     fixed at `CreatePalette` time.
   - Direct palette-RAM/memory saving is tiny (~280 KB; palettes are small) — the value is the **8× cheaper
     load**, not the bytes.
2. **Raise `PAL_MAX_BINDS` well past 192.** With cheap loads, more distinct palettes/frame is affordable →
   **far fewer overflows into the 16bpp fallback**.
3. **Shrink the 16bpp fallback pool** (the actual MB-scale memory hog) toward just the *15-bit-direct*
   working set, once paletted stops overflowing into it. **This is the memory recovery** — achieved by
   leaning into the 4:1-compressed paletted path, **no DXT, no quality loss**.

## 5. Bonus facts worth remembering

- DXT1 fills the texture cache **4× faster** than palettized (and DXT2-5 2×). DXT is *not* a wall either —
  but it's lossy (4 colors/4×4 block) and the encode is ~4.7 ms/256×256 on our CPU (measured), so it's only
  viable on the rarely-filled fallback, not the primary cache.
- "Use mipmapping for any texture that could be minified" + "swizzle for cache coherency" are the two big
  texture-cache rules from the whitepaper. We currently swizzle the P8 index pool (`XGSwizzleRect`); we do
  **not** mipmap (PS1 has no mips) — minified PS1 textures may incur scattered cache fills.

---

*Generated 2026-06-21 from the live RXDK XboxSDK.chm. See the broader optimization passthrough in `research/`.*
