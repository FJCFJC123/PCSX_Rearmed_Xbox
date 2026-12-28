# Persistent texture misses on Xbox

## Why MIS can stay high

The three caches hold different things. A P8 draw can reuse the same index page with a different palette. A direct texture has its own pool. The renderer first looks for the requested key among **valid** slots. Only after a failed lookup does it choose a free slot or an eligible least recently used (LRU) victim. A free slot makes refilling possible. It does not contain a valid answer to the lookup.

| Overlay | Meaning in this build |
| --- | --- |
| SLT | Allocated index capacity when P8 is active, otherwise direct texture capacity. It stays constant as slots fill. |
| HIT | Index and direct lookups that reused a valid key. Palette hits are excluded. |
| MIS | Index and direct refills selected since the previous presentation. A rejected lookup that could not select a slot is excluded. |
| PMS | Palette misses that selected a slot. Upgrades from 16 to 256 entries on a hit are separate. |
| UPL | Display-region blits. Other VRAM writes can invalidate textures even when UPL is zero. |

The counts reset at presentation. A CSV row ends at an emulated vblank. Compare totals over the same span when the game presents every other vblank.

## V7 shared index data across blend modes

For the indexed path, get_idx_slot now keys the page on TPAGE bits 0 through 4, depth bits 7 and 8, and the complete E2 texture window. TPAGE bits 5 and 6 only select the semitransparency mode. Two requests differing in just those bits read the same VRAM words and extract the same indices. Each draw still passes the full page to blend_of. The Xbox backend still flushes a batch when its blend mode, texture or palette changes. V6 invalidation, palette handling, direct textures, framebuffer feedback and Lightrec are unchanged.

The recorder still checks for equivalent live keys. V7 can report an alias if two E2 values differ only in offset bits outside the mask. These are still separate cache keys. The test suite checks reuse under all four blend modes, page and depth separation, write invalidation, E2 isolation and behavior when just one slot is available. Texture tests also check a polygon overriding the prior blend mode and a sprite inheriting it.

### V6 Xbox results

All seven Ape Escape captures have 600 vblanks. File 0001 is the boot sample. Files 0002 through 0007 cover 1,800 gameplay presentations. The tester reported no new flicker. A pre-existing flicker remains open.

| Metric | V5 gameplay | V6 gameplay |
| --- | ---: | ---: |
| Presentations per second | 29.84 | 29.94 |
| Primitives per presentation | 1,072 | 1,073 |
| Texture lookups per presentation | 396.76 | 390.44 |
| Index refills per presentation | 13.06 | 5.50 |
| Texture ms per presentation | 9.17 | 3.87 |
| Refills after broad loss only | 10,797 | 0 |
| Index evictions | 0 | 0 |
| Peak live index slots of 288 | 30 | 35 |
| Mean work per complete pair, ms | 26.68 | 21.14 |
| 95th percentile work, ms | 33.74 | 25.58 |
| Pairs over 33.33 ms | 85 of 1,499 | 8 of 1,798 |
| Audio drops / resyncs | 4 / 2 | 0 / 0 |

V5 uses 0003 through 0007. Work combines a presenting row and its following non-presenting row minus limiter time. Exclude incomplete edges only for pair statistics. These are similar workloads under the same settings, with different camera paths. Grouping pairs by 50 primitives and 20 texture lookups produced 104 shared groups. Weighting each group by the smaller count across versions gave 25.14 versus 20.45 ms of mean work. This comparison does not establish matched game state or actual missed display refreshes.

Six of the eight V6 over-budget pairs contain compilation. In file 0003 at vblanks 7249, 7251 and 7563 a single replacement at guest PC 0x80043C54 consumed 15.99 to 16.41 ms apiece. In separate headless turns to the left and right, Lightrec tagged previously unobserved memory accesses and recompiled a 526-operation block at that PC once per run. This supports a possible cause. The console recorder does not log those tags. Further work should measure trigger counts and cost before changing compiler behavior.

### V7 host experiment

Of the 9,907 V6 index refills, 4,174 occurred while an equivalent key was live. The Xbox alias metric combines blend modes and unused window bits. In the scripted gameplay interval, E2 was zero throughout. Its 31 distinct page keys represented 19 unique pages after excluding the blend bits. Over 1,400 presentations and 2,200,690 primitives, index fills fell from 9,381 to 5,085. Both builds made the same ordered requests. The host draw records agreed byte for byte on tick, band, command word, prior page, path, palette slot, triangle count, blend and the recorded vertex fields. The temporary cache slot number is deliberately excluded. This is a host refill count. Verify performance and transparency on the console.

## V6 indexed texture invalidation

Old Core Fixes V6 changes only the write test for cached 4-bit and 8-bit index pages. In an unmasked 256-texel row the decoder reads 64 and 128 VRAM words respectively. The page origin comes from the key. An 8-bit page starting at x = 960 reads 960 through 1023 and 0 through 63. Writes may wrap independently on each axis. A write immediately after the last source word has no effect.

The E2 texture window fixes selected coordinate bits. The production test shifts the X mask and offset into word coordinates and keeps Y in rows. For each axis, the write is made relative to the page on a circular interval. A wrapped part starting at zero only has to reach the lowest possible offset. The non-wrapping part uses an interval comparison for unmasked axes and tests fixed bits within the intersecting range for masked axes. The window comes from the cached key even if E2 has changed. An actual overlap invalidates the entry even if the written value is identical.

In V6 the pool sizes, raw keys, palette and direct caches, draw code, V5 raw-color fix, controls and CSV schema are unchanged. The check runs whether profiling is on or off. The profiler still uses its independent V4 overlap calculation for observing broad invalidations and checking potentially missed wrapped writes.

### Xbox baseline and controlled host check

Ape Escape SCUS94423 on 128 MB, NTSC, real BIOS, Lightrec, PGXP Geometry, 720p requested and 16âˆ¶9. Files 0001 and 0002 are boot runs. Each gameplay file spans 600 vblanks and 300 presentations.

| V5 capture | Index refills | After broad invalidation only | Texture ms per present | Peak slots of 288 | Audio drops |
| --- | ---: | ---: | ---: | ---: | ---: |
| 0003 | 4,832 | 2,708 | 11.47 | 28 | 4 |
| 0004 | 3,955 | 2,330 | 9.23 | 30 | 0 |
| 0005 | 3,598 | 2,008 | 8.35 | 30 | 0 |
| 0006 | 3,755 | 1,829 | 8.78 | 26 | 0 |
| 0007 | 3,452 | 1,922 | 8.02 | 29 | 0 |

Every presenting gameplay row recorded at least one refill after a broad invalidation with no subsequent observed source overlap. These accounted for 10,797 of 19,592 refills (55.11%). No live slot was evicted. The 6,201 equivalent-key observations overlap the other counts. V6 leaves key normalization for a separate experiment.

A local headless run of the shared renderer on Windows used identical scripted input in V5 and V6. The full sequence had 1,056,567 identical ordered index requests by key and tick. Index fills fell from 27,805 to 11,155. The gameplay interval at host ticks 4800â€“7599 had 1,400 presentations, 2,200,690 primitives and 23,620 versus 9,381 index fills. At each fill and first reuse after a VRAM notification, a separate decoder checked the 65,536 indices against current VRAM. All 44,662 page comparisons passed in each version. This is a separate scripted run. It cannot measure Xbox frame time or verify GPU texture contents.

### Console comparison

Keep the same video settings and overlay. Prioritize the high-load view from V5 capture 0003, then a camera sweep and a repeatable movement route. Record once per scene with R3 and wait for SAVED. Note any stale textures or incorrect animation during transitions. Compare similar primitive and lookup counts before comparing index misses, texture time, wall time less limiter time, and audio drops. Check the wrap, lock, fallback and skip counters. A lower MIS count alone cannot show a frame-time improvement.

### Tests

The host suite compares both production and profiler checks to enumerated decoder addresses in 30,000 cases. It tests full and empty writes, exclusive edges, two-axis wrapping, texture windows with nonzero offsets, changing the active window and reusing a page while recording is off. In the word-64 fixture the 4-bit page now hits and only the 8-bit page refills. The direct and palette policies remain unchanged.

## Original V4 and V5 reproduction

A 256-texel row at 4 bits per texel reads 64 words of PS1 VRAM. At 8 bits per texel it reads 128 words. The V4 and V5 index invalidation loop checks 256 words for either mode, covering the full page height even when a texture window masks rows or columns.

The original host test used the production lookups and invalidation loops with an eight-slot index pool.

1. Fill a 4-bit and an 8-bit page at the same origin. Confirm a repeated 4-bit request hits.
2. Write one word at x = 64, y = 0. The 4-bit page reads words 0Ã¢â‚¬â€œ63. The 8-bit page reads words 0Ã¢â‚¬â€œ127.
3. Both entries become invalid. Both lookups miss on reuse with six other slots still free. Only the 8-bit source included the written word.
4. Repeat and write x = 0 before reuse. Now both refills have a source overlap. The probe correctly withdraws the 4-bit candidate.

A palette holding 16 entries can also be dropped by the 256-word CLUT check. Separately, the raw index key includes blend bits and unused texture-window offset bits. Two keys can therefore decode the same addresses. V4 observes both behaviors and keeps the shipping decisions unchanged.

## Earlier Ape Escape baseline

Old Core Fixes V3, gameplay capture 0002, SCUS94423, vblanks 4174Ã¢â‚¬â€œ4773. The run had 300 presentations. Every presenting row had index misses and exactly three palette invalidations. Non-presenting rows had neither.

| Measurement | Result |
| --- | ---: |
| Index refills | 4,074 |
| Direct refills | 0 |
| Texture invalidations, index and direct combined | 4,077 |
| Palette refills / invalidations | 923 / 900 |
| Maximum index replacements of live slots | 230 |
| Minimum index fills into vacant slots | 3,844 (94.35%) |
| Maximum palette replacements of live slots | 26 |

**How the bound works.** When a live slot is replaced the pool must be full. At the last such event, live entries equal initial live entries plus fills minus invalidations minus replacements. Initial occupancy cannot exceed capacity. Therefore replacements cannot exceed cumulative fills minus cumulative invalidations at that event.

To cover unknown order within each vblank, add its fills, record the running peak, then subtract its invalidations. In V3 the index peak using the combined invalidation count is 22. This 128 MB build with P8 active has at most 208 direct slots, and recorded no direct refills. At most 208 invalidations could have come from prior direct entries. Adding 208 to 22 gives 230. The palette counter is separate and peaks at 26. This bounds replacements during the capture. It cannot prove why a key was missing, how many misses were avoidable or how many free slots existed before a write.

## V4 capture plan

Keep the same save, video settings and overlays. After the boot sample, click R3 once per run and let each reach SAVED. The Xbox skips existing file numbers. Write down the drive, file number and scene.

1. Stand still with the camera fixed after the scene has settled. Keep normal animation running.
2. Repeat the same slow route or camera move that showed the slowdown.
3. Repeat that route without restarting or reloading. This gives a warm comparison.
4. Optionally repeat the stationary run in another game showing persistent MIS or PMS.

Copy the oldv4_ CSVs to Captures and run Analyze captures.cmd. In Performance.html find the Texture cache section for each file. Compare per presentation when the two samples have different numbers of flips. Keep oldv3_ and oldv4_ results separate when assessing speed. V4 adds diagnostic work and a larger capture buffer.

## Reading the measurements

- **Vacant fills vs replacements.** idx_evict counts overwrites of valid index entries. Subtract it from index_miss to get vacant fills. idx_peak and idx_capacity report occupancy immediately after selection on refills only. Zero means no refill sampled them. idx_blocked counts requests denied by the in-frame eviction guard. Separate counters cover palette and direct replacements.
- **Earlier key loss.** idx_after_broad counts reloads of the same raw key after a conservative invalidation, with no reported source overlap through the reload. idx_after_write includes real overlaps at or after invalidation. idx_after_evict counts returns of replaced keys. The remainder has no retained history. The 128-entry history starts empty for every capture and idx_history_lost counts discarded records. The history follows keys across slot reuse.
- **Geometry.** idx_invalid splits the index portion out of tex_invalid. idx_wide counts discarded pages missed by the write after accounting for source width and wrap. idx_masked covers writes inside the page but excluded by the E2 texture window. idx_wrap_missed counts possible false negatives in the current overlap test. pal_wide counts palette invalidations outside the filled span. idx_alias counts misses with an equivalent decoded address map already live, independent of prior loss.
- **Cost.** The detailed timers cover index unpack, in-flight batch flush, lock, swizzle, unlock and palette miss fill. Direct work and residual bookkeeping remain in texture_us. Palette hit upgrades stay with the caller. cache_probe_us measures the main history and footprint checks within other_us. The analyzer retains the original timing totals. Do not add the breakdown to them again.
- **Limits.** An overlapping write may store the same bytes. The probe sees calls to renderer_update_caches and cannot certify changes made elsewhere. Alias and broad counts can overlap. A predicted reuse still needs a correctness test for wrapped pages, texture windows, animated palettes and in-flight GPU references before changing cache policy.

The original decision was whether the fixed-camera run repeatedly reloads untouched pages. If idx_after_broad is high, test narrower invalidation against the old decoder. If idx_after_write dominates, measure identical rewrites and which substage is expensive. If idx_evict and idx_after_evict are both high, inspect the working set and pool sizes.

## Code map

| Location | Responsibility |
| --- | --- |
| third_party/pcsx_rearmed/plugins/gpulib/gpu.c | VRAM transfers, VRAM copies and full refresh notifications |
| xbox/xbox_gpu_dx8_glue.c | get_idx_slot, get_texture_16, get_pal_slot, renderer_update_caches and the diagnostic handoff |
| xbox/xbox_gpu_dx8.cpp | Allocated pool sizes, SLT, MIS, PMS, and xbox_dx8_idx_update |
| xbox/xbox_cache_probe.h | Profile-only address checks and pending-key history |
| tests/profile/cache_test.c | Host reproduction and 30,000 comparisons to enumerated decoder addresses |
| tools/profile_report.py | V3 bounds and V4 measurements |
