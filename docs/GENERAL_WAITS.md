# V11 cross-game wait detection

V11 defaults to Wait for every disc in this profiler build. No disc identifier, game executable address or return address selects a shortcut. There are no per-game settings. Ordinary builds and previous experiments keep their existing behavior.

Choose a mode with L3 on the game list before launching. Base (0) uses normal hardware mapping. Fast (1) shortens mapping and dispatch for already tagged scalar loads. Wait (2) adds the loop checks below. Every mode starts Lightning pools at 256. The mode stays active outside recordings. R3 starts a recording or stops it early. In game L3 changes the display panel. Allow the automatic boot capture to finish saving before using R3.

## Execution constraints

Fast handles tagged LW, LHU and LBU in the canonical hardware mapping, using the existing device handlers, cycle synchronizations, register writes and load delay handling. First access, uncertain mappings, stores and other opcodes use normal dispatch. No hardware values are cached. Timer 1 and GPU status go to the same functions used by psxHwRead32.

Wait uses the JIT instruction slot to mark candidate loads. The original word must agree with the optimized LW. A dedicated wrapper carries the RAM offset, registers and candidate kind. A snapshot of the dispatch PC or return register alone is insufficient. This implementation assumes single-threaded Lightrec and the existing synchronized Xbox GPU plugin.

* A 5 or 6 instruction GPU status loop has a load, a nop, an optional xor, an and, a branch to the load and an empty delay slot. The base, reference and mask must survive the loop. Only temporary results may change. Recheck live code before advancing. Stay short of the next possible line flag change, GPU busy boundary and scheduled event.
* A 41 cycle VSync(-1) query must match the live function, register saves, timer pair, return path and calling loop. Both Timer 1 reads must agree at the observed cycle. The caller must still be waiting on a RAM counter compared with a RAM baseline. Two comparison forms are accepted. The returned value on this path does not depend on GPU status or elapsed timer value. Keep executing the current iteration after the advance so its stack and register results reflect the new time. Reject intervening timeout work, other branch delay instructions and non-RAM pointers.
* Require two consecutive matching periods, the same status, site, return register and scheduled deadline. Reset on another hardware callback outside the pattern or when dispatch resumes. Decline waits with pending interrupts, invalid time distances, a different cycle scale, stepping, isolated RAM, interpreter execution or higher PGXP modes. Leave three whole periods before the relevant boundary. Advance at most 256 iterations, refresh status and return through the standard transition. No event is serviced by the shortcut.

## Capture and diagnosis

Use the [V10 recording procedure](COMBINED_PROFILING.md) with the V11 mode switch and oldv11_ files. Schema 6 retains the earlier columns and adds run_mode, fast_reads, wait_batches, wait_cycles, gpu_loops and vsync_loops. The Python report supports --waits-csv for one row per recorded vblank. Other exports use run_mode when available. A GPU loop skips one hardware callback and a VSync loop skips three. The internal status refresh calls a handler directly and is outside the guest callback count. The sampled read records the original read before advancing. Counts in wait_cycles measure guest cycles advanced. Use lightrec_us for CPU time, check limiter and frame presentation separately, and compare like scenes on the same hardware.

Reproduce the Xbox profiler from a configured Win32 RXDK build prompt.

```bat
msbuild "PS1 Emu.vcxproj" /t:Rebuild /p:Configuration=Release /p:Platform=Win32 /p:PsxProfile=true /p:ProfileBoot=true /p:ProfileJit=true /p:ProfileCombined=true /p:ProfileGeneral=true /p:ProfileTag=oldv11_
```

Run `tests/profile/run.ps1` from a Win32 MSVC developer prompt. Synthetic tests exercise relocated code, changed caller and delay slots, mismatched timer results, stale deadlines, interrupts, register aliasing, cycle limits, mode selection and analyzer checks. Check real games in Base, Fast and Wait before enabling this experiment in a regular release. A matching short replay cannot establish full-game timing or audio correctness.
