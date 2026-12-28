# V9 · Lightrec compile tracing

## Xbox capture plan

Use the green Profiler V9 label to confirm the build. Keep PGXP, clock, BIOS, region, audio, resolution and overlay settings fixed between runs. Use Lightrec for JIT measurements.

1. Let the automatic boot sample finish. Record its number separately.
2. Tap R3 just before entering a level, turning into a busy area or triggering a repeatable hitch. Wait for SAVED and let the save hitch pass.
3. Repeat the same route without restarting the emulator. Use the same camera when possible. This second pass helps distinguish new code from repeated compilation. Avoid a new load if the scene allows it.
4. Repeat in a different game if practical. Note the file numbers, scene and anything you heard or saw. L3 changes the display. Back stays mapped to Select.

V9 retains the V7 renderer and PGXP settings. The Driver 2 V8 shortcut and general GPU status polling shortcut are off. Driver 2 can run more slowly than V8. Compare within V9 first. V7 provides the closest older control.

Each recording writes one oldv9_####.csv file in the PS1Prof directory on the drive shown on screen. The normal window is 600 emulated vblanks. R3 during recording stops it early. Load captures with the updated tool, keeping generated reports outside the input directory.

    python -B tools\profile_report.py Captures --out Performance.html --json Performance.json --jit-csv "JIT blocks.csv"

Use the Lightrec traces table at the top of the HTML to jump to a file. The optional PC export gives one row per recorded attempt. It does not require copying a second file from the console.

## Reading a hitch

- Look at the vblank with the most compile time. Compare total compilation with the longest individual attempt. A large total can represent many small blocks.
- Compare the five stages below. Check predecode separately. Inspect replacement cost and repeated guest PCs. A first execution can tag accesses before the block ever had native code, so a request alone does not establish a replacement.
- Check frame-limiter resets, the following limiter interval, audio drops and GP0 work before attributing a stall to compilation. The next row may be absent at the end of the window. Counter timing alone cannot prove causality.
- When reproducing, use the same disc and game region. Guest PCs have meaning within the particular executable and its loaded overlays. Recording history starts over in each file.

| Stage | Measured boundaries |
| --- | --- |
| Build | Compile entry through setup, intermediate instruction generation and branch patching. Computed as the remainder after the other stages. |
| Realize | GNU Lightning jit_realize call. |
| Buffer | Data setup, code size estimate, allocation, any recovery and jit_set_code. |
| Emit | GNU Lightning jit_emit call. |
| Finish | Post-emission work, lookup table installation, covered block cleanup and release of any old compiled function. Includes failure cleanup after jit_emit. |

The five stages add up to compile_us in each row. Do not add the sub-times a second time. An early failure can end during any stage. predecode_us remains its own exclusive timer. Interpreted first passes remain in the execution scope except where another timer is active. Recording adds four clock reads on a normal compile. No timing reads were added to ordinary generated instructions or hardware reads.

## Schema 4

The existing schema 2 counters remain available. The V8 wait counters belong to schema 3 only. Four times are stored as jit_realize_us, jit_buffer_us, jit_emit_us and jit_finish_us.

| Count | Meaning |
| --- | --- |
| jit_prepares | Calls to prepare a block when a lookup needs one. |
| jit_first_pass | Interpreter passes taken to collect information before a synchronous compile. |
| jit_stale | Cached blocks found outdated by a lookup after a guest code fingerprint mismatch. |
| jit_retag | Transitions into the compile-requested state when Lightrec learns an I/O access mode. Multiple tags may share a request. |
| jit_covered | Existing blocks unregistered when the new block covers their entry points. |
| jit_alloc_retry | First allocation failures that triggered a code buffer cleanup and retry. |
| jit_omitted | Individual attempt records omitted after the fixed buffer filled. Timings, counters and the peak still cover the entire window. |

jit_trace stores attempts in completion order. Each record has six colon-separated uppercase hexadecimal fields. A vertical bar separates records. The field is empty when no details are available. The widths are 8, 8, 8, 4, 8 and 2 digits.

| Field | Meaning |
| --- | --- |
| PC | Guest entry address |
| Block hash | Existing Lightrec fingerprint of the guest block, captured before compilation |
| Time | Microseconds rounded per attempt using that vblank's measured clock ratio |
| Guest ops | Lightrec nb_ops at entry |
| Output bytes | Native code size on success, zero on failure |
| Flags | Bit 0 had old JIT state, bit 1 compile requested, bit 2 failed, bit 3 fully tagged at entry |

The expanded CSV includes the comparison with the previous fingerprint at the same PC in that capture. A match is evidence of similar input. It cannot demonstrate identical guest state. A different fingerprint can also result from changed block length. Neither observation alone identifies an invalidation cause. The recompiled counter includes successful replacements only. Attempt flags include failures. Small differences between summed attempts and aggregate times come from independent rounding.

## Maintenance and tests

Enable PsxProfile and ProfileJit together. Leave Driver2Wait off. The project rejects combining the two experiments. Without ProfileJit the JIT probes compile away. No dispatch, compiler optimization, cache policy, clock, GPU status threshold or generated instruction changes are required.

    msbuild "PS1 Emu.vcxproj" /t:Build /p:Configuration=Release /p:Platform=Win32 /p:PsxProfile=true /p:ProfileJit=true /p:ProfileTag=oldv9_ /p:ProfileBoot=true
    .\tests\profile\run.ps1

The V9 change inside third_party is confined to lightrec/lightrec.c. Search for XP_JIT_ when updating. Recheck the input fields, synchronous compile wrapper, tagging and cache transitions, and the jit_realize and jit_emit boundaries. The recorder assumes one emulation thread and a non-threaded compiler. Do not share its timing stack with a background compiler.

The 600 frame records and 2,048 attempt records occupy 274,752 bytes. The existing 8 KiB write buffer streams long rows in pieces. The recorder allocates no trace memory and writes no files during measured intervals. The longest possible trace field is 90,111 characters. Soft reset exports completed rows only. A new capture resets the attempt buffer. The test suite covers repeat addresses, changed fingerprints, early compiler failures, overflow, capture restart, malformed data, the legacy formats and the HTML, JSON and expanded CSV outputs.

## Validation before hardware testing

Headless Windows x86 runs with Spyro and Driver 2 recorded 4,242 compile attempts in six windows without omissions. Presentation statistics matched a separate build without the recorder across 678 and 1,758 presentations respectively. The test used scripted input, simulated drawing and silent audio. It verifies the data path and aggregate draw counts. It does not establish Xbox performance or check rendered pixels or sound.
