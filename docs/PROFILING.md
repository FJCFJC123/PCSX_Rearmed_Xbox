# Xbox performance recorder

Use the recorder to distinguish guest CPU execution, first-use compilation, GPU command handling, audio, input, disc reads and presentation. Compare the same game scene across builds. A capture measures elapsed time in the instrumented code. It cannot directly measure NV2A execution time or hardware occupancy.

The [texture cache investigation](TEXTURE_CACHE.md) covers the persistent MIS and PMS counters, the V3 bounds, the V4 diagnostic fields and a repeatable capture plan.

## Current Xbox release

Open **Video Settings > Debug Overlay**. This uses the existing `diag` entry in `ps1emu.cfg`. Fresh installations start with debugging off. Existing installations retain their previous selection.

- **Off** keeps the screen clear, passes L3 and R3 to the game and disables automatic and manual recording. Normal CPU and wait optimizations stay active.
- **On** shows the recorder and starts a 600-tick boot capture in the standard release. During play, click L3 to cycle performance, memory and recording status alone. Click R3 to start a capture or end the current one early. Both stick axes remain available to the game.
- With debugging on, L3 on the game list cycles Wait, Base and Fast under normal CPU timing. The in-game panel shows the active mode. The main menu always shows Game Directory.
- Wait for **SAVED** before resetting. Hold both triggers plus White and Black for one second to return to the menu. Retrieve `pcsx_*.csv` from the PS1Prof folder on E, F or G. The existing FTP switch remains under Xbox Settings.

The following versioned sections describe earlier profiler builds.

## V10 combined probes

Use the [combined capture guide](COMBINED_PROFILING.md) for the two compiler pool settings and simultaneous compilation, access tag and hardware read measurements. Each recording produces one CSV on the Xbox. The analyzer accepts all five schemas.

## V9 Lightrec compilation across games

See the [V9 capture guide](LIGHTREC_PROFILING.md) for the test route, stage measurements, trace fields, limits and build flags. This experiment has no disc or guest PC allowlist. It disables the V8 wait shortcut. Keep the same settings, record the first visit to a scene and repeat the route without restarting. The V9 format is schema 4.

## V8 Driver 2 wait experiment

The [Driver 2 notes](DRIVER2.md) cover the guard, rebase boundary, host comparisons, counter meanings and console retest. V8 requires both the profiler and the Driver2Wait build property. It keeps V7 rendering behavior. Schema 3 adds the number of advances and the number of guest loop iterations advanced. The default profiler configuration still produces V7.

## V7 blend-mode test

V7 reuses one indexed texture across semitransparency modes. The drawing path still reads the original TPAGE blend mode. Keep the same settings and level. Capture a busy view, a camera sweep and a repeated movement route, and note any change in translucency. Compare texture costs, compilation spikes, work per pair and audio events with the [V6 baseline](TEXTURE_CACHE.md). The CSV remains schema 2.

## V6 index cache test

V6 retains the confirmed V5 menu fix. It narrows index invalidation to VRAM words reachable by the existing texture decoder, including wrapped pages and texture windows. The [V6 comparison](TEXTURE_CACHE.md) gives the baseline and retest procedure. Use the same scene, game settings and overlay. Compare measured workload and watch for stale graphics.

## V5 menu color test

V5 keeps the V4 recorder, controls, schema and cache policy. Its only rendering change is to honor raw-texture mode for GP0 polygons and sprites. For an Xbox comparison, use the same video settings and let the Ape Escape title menu run through several camera movements. Check whether the menu text stays visible, the sky keeps its intended color and the cursor still moves. Record once with R3. Describe any flicker separately because the CSV contains timing and counts only.

In a matching host run, all 400 consecutive pairs of primitive and texture-hit counts agreed with the V4 menu recording. The wide upper sprite received 284 distinct diffuse colors. Four fixed foreground sprites alternated between black and a fixed tint at every presentation. All five used opcode 0x65, which ignores packet RGB. The renderer now sends neutral diffuse (0x808080) to its existing MODULATE2X stage. The replay checked submitted colors and counts. Console testing confirmed that V5 fixed the observed menu flicker and sky colors.

The texture test compiles the renderer's actual command cases and vertex emission against a simulated device. It checks opaque and semitransparent forms of every textured polygon and rectangle opcode, including both triangles of Gouraud quads, across indexed, direct and framebuffer sampling. It also checks that modulated commands retain their original colors.

## Legacy profiler controls

1. Look for **Profiler V10** in green above the game list. Click L3 here to select the experimental 256 pool or the original 1024 pool. Launch the game. The top-right panel stays on in all three display modes. A build with `ProfileBoot=true` begins recording after the first emulated vblank. This captures BIOS, loading and JIT warmup inside the execution loop and excludes earlier disc setup.
2. Let the automatic sample finish. **REC** counts up to 600 emulated vblanks, then **SAVED** shows the file number. This takes about 10 seconds at 60 Hz, 12 at 50 Hz and longer during slowdown. The counter updates when the emulator presents a frame, so it can skip or pause. A disk write can cause a brief hitch after the sample ends.
3. During play, click and release the **right stick (R3)** once to record. Wait for the full window or click R3 again to save early. R3 also stops an active startup sample.
4. Click the **left stick (L3)** to cycle the performance panel, memory panel and status alone. A held click acts once. These two stick clicks are reserved for the profiler. The game receives stick movement as usual. Back remains PS1 Select and has no profiler action. The emulator checks the Xbox controller at every emulated vblank where the game skipped its own pad read.
5. Read the drive and four digits after **SAVED**. For example, **SAVED F:0002** means `F:\PS1Prof\oldv10_0002.csv` with the V10 image. Copy the CSV to the PC. Keep the boot and gameplay samples separate. The recorder skips existing file numbers. During a soft reset it saves completed rows only. A power cut or hang can lose the current sample.

Keep the same resolution, PGXP, BIOS, limiter, SPU, region and overlay settings between runs. Using the status panel alone minimizes extra drawing. The profiler includes the cost of drawing its panels in the display time. The uninstrumented build retains its usual controls.

| Corner label | Meaning |
| --- | --- |
| READY | Idle before the first recording |
| REC | Completed vblanks in this window |
| SAVED | Drive and four-digit file number after the CSV was written and closed |
| LRC / CMP (performance panel) | Mean exclusive Lightrec execution and compilation in microseconds, refreshed every 30 recorded vblanks and held after recording |
| ERROR 1 | No file opened. Read the drive, operation and number beneath the error. |
| ERROR 2 | No drive completed the save. Read the detail line and disregard any incomplete file. |
| ERROR 3 | Scope mismatch or stack limit. Restart the title and investigate instrumentation. |
| ERROR 4 | Invalid clock interval, including a gap longer than 30 seconds. Retry without pausing the machine. |

The existing performance panel uses **REM** for the CPU-minus-geometry residual and **RND** for the renderer time percentage. Neither is the new LRC measurement. The panel is averaged per present, while CSV rows follow emulated vblanks.

## Save locations and errors

Before launch the profiling build tries to add the E drive mapping if missing. It uses the [Xbox data partition](https://xboxdevwiki.net/Hard_Drive#Partitions) and leaves an existing E mapping in place. After the measurement ends, the recorder tries the PS1Prof folder at the root of E, F and G in that order. On an open, write or close failure it retries the same buffered rows on the next drive. The save uses CREATE_NEW to preserve previous files. After a failed write it attempts to remove only the incomplete file it created, once closed.

If all attempts fail, the panel reports the first write or close failure, or the first creation failure if no file opened. For example, **E:DIR 3** means directory creation on E returned system error 3. Record both lines before clicking R3 again. A new recording replaces the previous sample in memory.

| Detail | Number |
| --- | --- |
| DIR, OPEN, WRITE, CLOSE | System error returned by the failed operation |
| SHORT | Number of bytes missing from a partial write |
| LIMIT | The last four-digit file number was reached |

## Read the results

Use Python 3.9 or later. The report uses the standard library and runs locally in a browser. Pass individual files or a directory of captures.

```powershell
python -B tools\profile_report.py oldv10_0002.csv oldv10_0003.csv --out compare.html --json compare.json --jit-csv blocks.csv
```

The reader checks schema, window length, sequential vblanks, consistent metadata and the sum of exclusive times before reporting. The comparison includes vblank rate, Present calls per second, p50/p95/p99 wall times, peak cost and missed-budget counts. A late interval is more than one millisecond above 1000/60 or 1000/50 ms. This tolerance accounts for the legacy millisecond limiter. It is an analysis convention. The raw durations remain available.

**Work** subtracts only the measured limiter scope. It includes Present waits and driver stalls. **Late shift** is the mean in late intervals minus the mean in other intervals of the same recording. A large positive value helps locate a candidate. Inspect the ten slowest intervals and their event counts before changing code. Full comparison requires the same scene and hardware. The report checks recorded settings but cannot check matching input, camera, saves, actual video mode or audio configuration.

## Texture timing from V4 onward

The analyzer accepts CSV schemas 1 through 4. From schema 2 onward, index unpack, batch flush, lock, swizzle, unlock and palette fill times are included in the original texture total. The main probe overhead is included in other_us. The extra fields are sub-totals. Sum only the original exclusive timing columns to reproduce wall_us. Peak index use and capacity are gauges sampled on index refills.

## What the probes measure

Every row spans one `EmuUpdate` boundary to the next, immediately after the limiter. This follows the VBlankStart path in `psxcounters.c`. In this path the GPU callback precedes EmuUpdate and the SPU callback follows it. A vblank can contain zero presents. Counts belong to the interval in which the event is recorded. Present-time batch counts can cover earlier vblanks. The fields ending in `_us` use microseconds. `max_compile_us` is a separate diagnostic and is excluded from the sum.

| Fields | Exact coverage and interpretation |
| --- | --- |
| lightrec_us, lr_calls | Entries to lightrec_execute and elapsed time excluding nested probes. Uninstrumented callbacks and first-pass interpretation inside the dispatcher can remain here. PCSX interpreter execution falls in other_us. |
| predecode_us, compile_us | Preparing a missing block and emitting a block. The wrapper handles early failure exits. |
| blocks, recompiled, code_bytes, compile_fail, invalidate_all | Successful emits, those replacing an existing JIT context, emitted bytes, failed emits and full LUT invalidations. Emitted bytes are cumulative work rather than live heap usage. |
| max_compile_pc, max_compile_us | PS1 block address and duration of the longest individual compile in this interval. Addresses are decimal unsigned values in the CSV and hexadecimal in the report. This only samples the longest compile. |
| reg_temp_fail, reg_in_fail, reg_out_fail, reg_fail_pc | The three allocation failure returns in Lightrec regcache.c and the last failing compile's guest PC. Investigate any nonzero count even if the frame appears fast. |
| reg_stores | Dirty-register stores emitted by clean_reg. A compile-time measure. It cannot count how often the resulting machine instructions later run. |
| gp0_us, lists, words, prims | Renderer command list parsing and rendering, excluding measured children. Counts cover list calls, words consumed and primitive counter increments. |
| texture_us, tex_hits, tex16_miss, index_miss, pal_miss | Time spent refilling new slots, including decode and update. Lookups and palette hit expansions stay with the caller. Hits combine 16-bit and index hits. |
| pal_fallback, tex_skips | Failed paletted path falling back to 16-bit and draw helpers rejecting a negative texture handle. |
| vram_us, tex_invalid, pal_invalid, uploads | renderer_update_caches including overlap scans, invalidations of live direct/index and palette entries, and counted upload blits. |
| display_us, replay_us, blit_us, present_us | Setup, tail flush, overlay and reopening the scene, VRAM RT replay path, backbuffer copy and Present call. These are CPU-side elapsed durations. |
| flushes, feedback, flips | Batch count drained per present, feedback-gated replay requests and Present calls. These are not physical display scanouts. |
| spu_us, mixes, audio_out_us, audio_bytes | Existing timed do_samples call and the DirectSound work/lock path. Bytes count successful buffer lock submissions. |
| audio_drops, spu_desync | Buffer-full skips or lock failures and the existing SPU desync path. These do not measure all audible underruns. |
| input_us, pad_reads, cd_us, sectors, cdda_reads, cd_errors | Input time includes fallback Xbox controller samples. The pad counter counts only PS1 port 1 reads. Disc counts include attempted synchronous track and CDDA reads, even on cache hits. |
| limiter_us, resyncs, other_us | Pacer elapsed time, drift resets and all elapsed time outside tracked scopes. A high residual warrants more targeted probes. |

The schema also records the build tag, disc ID, PAL/NTSC, interpreter flag, HLE, selected master clock, active PGXP mode, requested video mode, aspect setting, requested hardware SPU flag, RAM size, window length and starting position in the emulated run.

## Optimization checks for Old Core

| Observation to test | Source path and next experiment |
| --- | --- |
| Register failures or expensive recompiles | Inspect regcache.c and the failing PC first. The two fixes in 43042ea release the input register against out_reg in rec_load_direct and release tmp and tmp2 in rec_mtc0. Compare cold and warm runs of the same section. A zero count covers only observed paths. |
| High vram_us with few actual invalidations | In xbox_gpu_dx8_glue.c the three loops in renderer_update_caches visit 512 + 384 + 1,024 possible entries per update. Try limiting iteration to active slots or tracking touched pages. Validate animated palettes and framebuffer feedback before accepting a change. |
| High gp0_us with many hits or short lists | The direct, indexed and palette lookups scan their respective pools. The original renderer also reads QPC twice per list. Test a lookup index or moving legacy timing out of short lists in separate experiments. |
| High texture_us plus pal_fallback | Check PAL_MAX_BINDS and protection against evicting an in-frame slot. Distinguish repeated CLUT uploads from direct texture decode. |
| High replay_us or present_us | Split feedback scenes from ordinary frames. Match resolution and scanout mode, then compare 480p with 720p at the same camera. A blocking Present alone cannot identify a fill-rate limit. |
| High limiter_us during smooth frames | The limiter intentionally waits. Compare time outside the limiter and tail latency before considering any pacing changes. |
| High audio or disc costs | Line up spikes with CD requests, mix bursts, discarded chunks and desyncs. Compare streaming with warmed reads. |

## Build and regression checks

From a Visual Studio x86 developer prompt with RXDK installed, use the standard Release configuration below. It includes the general wait optimizations and the optional recorder. Set /p:ProfileBoot=false for manual capture only. Set /p:PsxProfile=false for a build without the profiler and its general wait path. Keep BIOS and disc images outside source control.

```powershell
msbuild "PS1 Emu.vcxproj" /t:Build /p:Configuration=Release /p:Platform=Win32
.\tests\profile\run.ps1
```

The host tests feed deterministic nested intervals and faults through the actual recorder, exercise its Win32 file creation loop and TSC clock with paths redirected to scratch space, then check the generated CSV and analyzer. The file test simulates missing drives, access denial, full media, a short write during a 600-row save, and close failure. It verifies drive selection and recovery. The controller test runs the actual input and recording code with simulated button holds, missing game polls, controller reconnection and analog movement. The fixtures are synthetic. Hardware performance and compatibility require real recordings.

The fixed row buffer uses 194,400 bytes in V4 through V7 and 199,200 bytes in V8. V9 uses 274,752 bytes for the rows and attempt records combined. V10 uses 879,008 bytes for rows, attempts, tags and hardware samples. Each version also uses an 8 KiB output buffer, state and code. Capture adds timing overhead. Scope changes read the non-serializing x86 TSC and the recorder uses one QPC interval per emulated vblank to scale those relative shares. Very short scopes can be noisy. The implementation assumes one emulation thread, synchronous SPU and non-threaded compilation as configured for this Xbox port. Disk writes and formatting happen after the measured window, so a save can briefly pause play and affect the next emulated interval. Leave a gap before the next recording.
