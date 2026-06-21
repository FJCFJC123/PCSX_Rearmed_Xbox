# Chunk 3 — Renderer Batching (flush_batch + state cache)

**Files:** `xbox/xbox_gpu_dx8.cpp` (`flush_batch`, `apply_blend`, the `g_b*` batch state,
`g_applied_*` redundant-state cache, `draw_tris`/`draw_tris_tex`/`draw_tris_pal`).

## What it is
The glue feeds the backend triangles one prim at a time. Issuing **one `DrawPrimitiveUP` per primitive
crushed FPS to ~4** ([VERIFIED] `xbox_gpu_dx8.cpp:11`). So the backend **batches**: it appends verts to a
buffer (`g_bflat` for flat XYZ, `g_btex` for textured XYZRHW) and only emits a `DrawPrimitiveUP` when
something forces a flush:
- **mode change** (flat ↔ textured), **texkind change** (16bpp ↔ paletted ↔ feedback),
- **slot/palette change**, **blend change**, batch full (`BATCH_VTX=8190`), or **present**.

## Hot path / cost model
- **Redundant-state cache** (`g_applied_mode/blend/tex/pal`): `flush_batch` only re-issues a D3D state if
  it actually changed since the last flush — because under PS1 painter's-order the batch "**shatters ~4
  prims/draw**" ([ASSUMED] `:405`), so consecutive flushes usually share state. This keeps SetRenderState/
  SetTexture churn down.
- **The cost is the draw-call count** = number of flushes = number of state transitions in the prim stream.
  Painter's order (no Z-sort, blended 2D) limits batching: a texture/blend change every few prims → ~4
  prims/flush → `DRW` overlay row ≈ prims/4. High prim scenes = many small draws.
- `apply_blend` maps the 4 PS1 semi-transparency modes to NV2A blend states (CONSTANTCOLOR/INVCONSTANT for
  avg/quarter, ONE/ONE for add, REVSUBTRACT for sub) — cached, no-op if unchanged.

## Interaction with other chunks
- Every textured flush binds a cache slot (chunk 1) and, for paletted, a palette (chunk 2) → the
  **palette reload (128 clk)** rides on the flush. Fewer distinct palettes/slots per frame = fewer flushes
  AND fewer reloads.
- The **VRAM-RT pass** (chunk 4) re-runs an equivalent flush loop into the RT (a second set of draws).

## Theorized limits in play
- **[VERIFIED] per-prim draw ≈ 4 fps** → batching mandatory.
- **[ASSUMED] ~4 prims/draw** average shatter under painter's order — drives the `DRW` count.
- `BATCH_VTX=8190` (divisible by 6 and 3) — buffer cap, not a hardware limit.

## Optimization candidates (pre-XDK)
1. **Reduce state transitions** = the only way to raise prims/flush. Options: sort prims by (texpage,clut,
   blend) within a frame where painter's order allows (risky for blended overlaps); or merge prims sharing
   state that are adjacent.
2. **Cut the palette-reload-per-flush** (chunk 2) — biggest indirect win.
3. **Index buffers / pre-recorded push-buffers** — `DrawPrimitiveUP` copies verts into the push-buffer each
   call; a vertex/index buffer or a recorded push-buffer could cut that copy (XDK pass).

## XDK opportunities
*(cross-reference — `DrawIndexedVertices`, vertex/index buffer alignment, push-buffer recording, the
texture-stage pairing/overlap rules from the palettized whitepaper that affect multi-texture draws.)*
