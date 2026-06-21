# Chunk 8 — Memory Layout (128 MB upper-bank technique / 64 MB budget)

**Files:** `xbox/xbox_gpu_dx8.cpp` (`patch_kernel_128mb`, `create_tex_pool` upper-bank alloc,
`xbox_vram_alloc`), `pcsx_stubs.c` (core RAM/BIOS/code), `xbox/xbox_fastmem.c`, `main.cpp` (swap chain).

## What it is
The Original Xbox has 64 MB (retail) or 128 MB (debug/modded). On 128 MB, the kernel's
`MmAllocateContiguousMemoryEx` **caps allocations at MAX_USABLE_PFN (64 MB-128 KB)** via a hardcoded
`mov reg, 0x3FDF`. We run ring-0 and **rewrite that immediate to 0x7FCF (128 MB)** under CR0.WP
(`patch_kernel_128mb`) — grimdoomer's Halo-2 trick — then put the **whole texture cache in the upper 64 MB**
(`MmAllocateContiguousMemoryEx 0x04000000–0x07FFFFFF`, write-combined) so the low 64 MB (the only RAM the
**audio DMA** can reach) stays free.

## Allocation map (measured/derived)

### 128 MB / 480 (≈ 90 MB used)
| item | size |
|------|------|
| 16bpp pool (upper bank) 296 × 128 KB | 37 MB |
| P8 idx pool 192 × 64 KB (low) | 12.6 MB |
| PS1 RAM (fast-mem full 8 MB commit) | 8 MB |
| lightrec code buffer | 8 MB |
| FLIP triple backbuffers + `g_comp` (480) | ~4.8 MB |
| VRAM-RT (`g_frt`+`g_frt_copy`+`g_rt_upbuf`+`g_rtv`/`g_rtcmd`) | ~4.5 MB |
| `g_vram_tex` + `gpu.vram` | 2 MB |
| palettes 320 × 1 KB + BIOS + scratch + audio + kernel reserve | ~13 MB |

### 64 MB / 480 (overflows ~66 MB → freeze before BIOS)
Same as above but 16bpp pool ≈ 48–104 × 128 KB (no upper bank — all in low 64 MB). The cache shrinks to
~23 MB, but the **fixed core costs (RAM 8 + code 8 = 16 MB)** + framebuffers + VRAM-RT + kernel reserve
push past 64 MB.

## The regression that broke 64 MB (since the 6–8 MB-free baseline)
1. **Triple-buffer + comp-RT, ungated** (`dadd870`): ~+2.4 MB on 64 MB/480 — should be HD-only (chunk 5).
2. **VRAM-RT** (NV-B): ~+4.5 MB (chunk 4).
3. PGXP is **not** it — geometry mode is light; the 10.5 MB Memory-mode shadow is **128 MB-only**.

## Theorized limits in play
- **[VERIFIED] kernel 64 MB contiguous cap (0x3FDF→0x7FCF)**; CR0.WP write "hung us before" if not handled.
- **[ASSUMED] "OOM at 63/64 MB = freeze; leave ~8 MB JIT headroom"** — the 64 MB budget rule.
- **[ASSUMED] "384 objects froze the 64 MB console"** — general resource ceiling (chunk 2).
- **[HW] audio DMA reaches only the low 64 MB** → cache forced to upper bank on 128 MB.

## Optimization candidates (pre-XDK) — ranked for 64 MB
1. **Gate triple-buffer + comp-RT to HD** (chunk 5): ~+2.4 MB. Cleanest.
2. **Shrink 16bpp fallback via the palette levers** (chunks 1/2 + palette-research.md): MB-scale.
3. **e5f3661** (16bpp 104→48) already applied locally: −7 MB.
4. Trim `IDX_POOL_N` 192→160 if still tight: −2 MB (raises MIS slightly).

## XDK opportunities
*(cross-reference — `MmQueryAllocationSize`/`MmGetPhysicalAddress` accounting, `XGetVideoFlags` mode
costs, whether the kernel reserve / debug-monitor footprint differs retail vs debug, contiguous vs
non-contiguous allocation rules.)*
