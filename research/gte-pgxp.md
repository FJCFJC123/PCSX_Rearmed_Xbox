# Chunk 9 — GTE / PGXP (per-vertex precision)

**Files:** `xbox/xbox_pgxp.c` (modes, vertex cache `s_vcache`, RAM shadow `s_ram`), `third_party/pcsx_rearmed/
libpcsxcore/gte*.c`, the GTE hooks that feed `nx,ny`/`w` to the renderer glue.

## What it is
The GTE is the PS1's fixed-point geometry coprocessor (emulated in the core). **PGXP** ("Precision Geometry
Transform Pipeline") is our anti-wobble layer: it tracks higher-precision vertex positions/depths to fix
the PS1's integer-vertex jitter and (in higher modes) give perspective-correct texturing.

## Modes + cost
| mode | what | allocates | console |
|------|------|-----------|---------|
| OFF | none | nothing | all |
| GEOMETRY | de-wobble via GTE-tier cache | `s_vcache` (small, `PGXP_VC_BITS_SMALL`) | all (incl. 64 MB) |
| MEMORY | address-matched depth via lightrec hooks | `s_vcache` (big) + **`s_ram` ≈ 10.5 MB** | **128 MB only** (gated) |
| FULL | taint-analysis CPU tracking | as MEMORY + more | 128 MB only |

- **`s_ram` = `PGXP_RAM_WORDS(512K) × sizeof(pgxp_value)(20 B)` ≈ 10.5 MB** — the address-keyed RAM shadow,
  allocated **only for mode ≥ MEMORY**, and **hidden on 64 MB** (`Gate PGXP Memory/Full to 128MB consoles`).
- **[CORRECTION] PGXP is NOT the 64 MB balloon** — on 64 MB you only get GEOMETRY (light `s_vcache`). The
  user measured Memory-vs-Geometry ≈ 3 MB difference on 128 MB. So PGXP is off the suspect list for 64 MB.
- `pgxp_value` = `{float x,y,z; uint value; uint flags}` = 20 B. `s_vcache` is mode-adaptive
  (`PGXP_VC_BITS_SMALL`/`BIG`), zeroed on each mode change.

## Per-frame CPU cost
- GTE/PGXP run **per vertex** in the core (CPU), feeding screen coords + the homogeneous `w` (for PGXP
  perspective) into the glue. This is part of the CPU/emulation load (chunk 6/7), not the renderer.

## Theorized limits in play
- **[VERIFIED] Memory/Full gated to 128 MB** (allocation + GUI hidden).
- **[ASSUMED] `s_vcache` size tiers** — collision-crack avoidance vs 64 MB bootability.

## Optimization candidates (pre-XDK)
1. **`pgxp_value` packing** — 20 B could drop to 16 B (pack flags, or drop unused `z` precision) → −2 MB on
   the 128 MB Memory shadow. Minor, 128 MB-only.
2. Not a 64 MB lever (geometry mode is already light).

## XDK opportunities
*(low relevance — PGXP is CPU-side; the XDK pass here is mostly about whether GTE-heavy code benefits from
any documented CPU/cache hints. Likely skip.)*
