# Driver 2 on Old Core with Fixes

V8 is a timing experiment. Enable it only in the profiling configuration. The default build and the original GPU status threshold keep their previous behavior.

## What to test

1. Use the V8 image, select the same US disc 1 from the library and match your video, sound, PGXP and overlay settings. The gate requires SLUS01161, NTSC, Lightrec, real BIOS and normal master clock. The display mode and PGXP setting do not select the gate.
2. Let the automatic boot sample save. Repeat a view like V6 capture 0009. Click R3 once and let the full sample save. Repeat with a busy driving route like 0014. Note which file goes with which scene. Watch for changes in game speed, transitions, controls, HUD and sound.
3. Compare matching workloads. Use V7 for a closer control because it has the same rendering changes. V6 is the historical Xbox baseline. Zero wait_loops means no advance during that window. The experiment runs even between recordings. If anything regresses, switch back to V7 and retain the affected capture.

## Why test the CPU wait first

The six V6 captures after boot contain 3,600 vblanks, 1,760 presentations and 60.736 s of work outside the limiter. Lightrec execution accounted for 45.398 s, GPU commands 10.707 s, compilation 0.658 s and textures 0.047 s. The profiler times scopes exclusively. Lightrec includes callback and geometry work. Do not equate it with compilation. The resyncs field records resets of the frame limiter. Audio drops and SPU desyncs have separate counters.

| V6 file | Vblanks/s | Presentations/s | Pairs over 33.33 ms | Pairs over with no compilation | Audio drops |
| --- | ---: | ---: | ---: | ---: | ---: |
| 0009 | 51.25 | 25.62 | 294/299 | 270 | 34 |
| 0010 | 58.43 | 29.22 | 69/299 | 13 | 4 |
| 0011 | 58.46 | 28.94 | 137/290 | 121 | 5 |
| 0012 | 59.10 | 29.06 | 119/284 | 106 | 7 |
| 0013 | 59.79 | 26.71 | 100/223 | 98 | 0 |
| 0014 | 55.85 | 27.92 | 250/299 | 247 | 19 |

Use a pair only when the next presentation follows in two vblanks. Sum wall_us minus limiter_us starting on the presentation row and ending just before the next presentation. Omit the final incomplete interval. The six recordings also have 60 spans of three to six vblanks. In 0013, 44 of 267 complete spans exceeded two blanks despite near-full emulation speed.

## The repeating wait

On this disc, the callers at 0x5C110 and 0x5C3A4 repeatedly call the routine at 0x903F8 with -1. It returns a vertical blank count. Each caller compares its difference from a stored reference with two, then loops while the difference is smaller. The corresponding return addresses are 0x5C118 and 0x5C3AC. Other calls to the same routine may do different work.

The diagnostic x86 replay of 0009 matched 142 consecutive presentations from Xbox vblanks 9224 through 9506. The V6 comparison checked counts for primitives, lists, words, texture hits, indexed fills and palette fills on every presentation. PC ticks 5623 through 5905 contained 7,700,868 hardware read callbacks. Timer 1 accounted for 4,839,106 and GPU status for 2,420,547. These counts came from host instrumentation. No equivalent console counter was present in V6.

The general GPUSTATUS_POLLING_THRESHOLD option at 42 saved time but changed RAM checksums at 382 of 433 checkpoints despite matching GPU command checksums. Keep it disabled. The narrower V8 path recognizes two consecutive 41-cycle gaps with identical GPU status, the expected register values and opcodes, and two agreeing Timer 1 word reads at a nine-cycle offset in each pass. A mismatched word read resets detection. Stepping and a pending interrupt at the GPU read block the advance. The guard counts only complete periods, leaves at least 123 guest cycles before the next scheduled event, caps each advance at 256 loops, rereads GPU status and retrains. A deadline at or behind the current cycle, a wrap to the next deadline or an implausibly large distance disables advancement for that check. The recognizer monitors word reads only. It relies on the two identified loops, and is not a general idle detector.

## Update boundary

- The only new integration in the vendored PCSX code is a conditional include and a guarded block in libpcsxcore/lightrec/plugin.c, in hw_read_word after the initial read and before the existing polling option. Lightrec code generation stays untouched.
- The Xbox header xbox/xbox_driver2_wait.h owns the decision. xbox_profile.c resets that state for every launch. PS1 Emu.vcxproj defines XP_DRIVER2_WAIT only with both PsxProfile=true and Driver2Wait=true. Omit Driver2Wait for the control.
- When updating PCSX, recheck the callback order, op representation, register mapping, cycle units and next_interupt semantics. If they change, leave this flag off until the comparisons pass again. Avoid applying a general polling threshold alongside it.
- Schema 3 adds wait_batches and wait_loops. A batch is one advance. The second count is the number of guest loop iterations advanced. Multiply by 41 for guest cycles. This is not a measure of milliseconds saved. The 600-row buffer uses 199,200 bytes, up 4,800 bytes. Schemas 1 and 2 remain readable.

## Verification and limitations

Run tests/profile/run.ps1 in a Win32 Visual Studio developer shell. It covers gating, the recognizer, deadlines, a full 600-row sample, invalid measurements and the previous profiler tests. To build the experiment in that shell, use

    msbuild "PS1 Emu.vcxproj" /t:Build /p:Configuration=Release /p:Platform=Win32 /p:PsxProfile=true /p:Driver2Wait=true /p:ProfileBoot=true /p:ProfileTag=oldv8_

The separate Windows x86 harness used scripted input, temporary memory cards, no sound playback and a stubbed device. It checked presentation timing in emulated ticks, a rolling checksum of the consumed GP0 words per presentation, draw statistics, and a 2 MiB RAM checksum, CPU PC and cycle sample every 20 ticks. The V6 guard trial matched across 5,458 presentations and 740 checkpoints. With the V7 renderer and V8 guard, two runs matched their controls across 4,408 and 2,658 presentations and 635 and 460 checkpoints respectively. The replays overlap. On the matched 142-presentation stretch the V8 trials used 58.7% and 56.1% fewer host timestamp ticks around lightrec_execute. This includes nested calls and measurement overhead. A PGXP-off trial saved 11.3% relative to its control in that stretch, with geometry quality implications. V8 retains PGXP.

Only 0009 has a long matched segment. No physical Xbox speedup or full-game compatibility has been verified. Different inputs, audio deadlines, CPU settings or other releases can change the result. The next useful independent renderer experiment is measuring per-list overlay timing overhead and flush reasons in a scene like 0014. V8 makes no renderer changes relative to V7.
