# Hardware SPU — Implementation Plan (branch `hard-spu`)

Concrete, code-grounded plan for the **hybrid SPU**: keep dfsound's register/timing/IRQ model
("brain") in software, offload the per-sample 24-voice resample+envelope+mix ("muscle") to the
Xbox NV2A APU via DirectSound hardware voices.

Grounded in: `research/hardware-spu.md` + `research/spu-hardware-plan.md` (architecture), the jsgroth
PS1-SPU blog parts 1-4 (ADPCM / ADSR / reverb / noise+PMON+IRQ+capture — *not guaranteed 100% accurate*,
EDIT note on part 2 says its envelope algorithm is outdated), and the actual source below.

## Why this is worth doing (Phase 0 — DONE)
User already profiled dfsound's software mix: **~1500 µs typical, ~2500 µs spikes** in some titles.
That's the slice we're moving to otherwise-idle audio hardware. (Caveat from the research: SPU is a
*secondary* lever vs lightrec, but the spikes are real and the hardware is free.)

## Feasibility — CONFIRMED
RXDK `dsound.h` (`C:\Program Files (x86)\RXDK\xbox\include\dsound.h`) exposes the full NV2A
voice-processor API per `IDirectSoundBuffer`:
- `SetFrequency(dwFrequency)` — hardware SRC / pitch  ← **the big offload** (line 1836)
- `SetEG(LPCDSENVELOPEDESC)` — hardware DAHDSR envelope generator (1840)
- `SetFilter(LPCDSFILTERDESC)` — DLS2 low-pass + resonance (1841)
- `SetLFO(LPCDSLFODESC)` (1839), `SetPitch(lPitch)` semitone form (1838)
- `SetMixBins` / `SetMixBinVolumes(LPCDSMIXBINS)` — per-voice L/R submix (1844-45)
- `SetLoopRegion(dwLoopStart, dwLoopLength)` — hardware loop (1867)
- `XAudioCreateAdpcmFormat` / `XBOXADPCMWAVEFORMAT` — HW Xbox-ADPCM decode (1357, 848)

So every "muscle" feature the research wants exists on this toolchain.

## Current audio architecture (what we're augmenting)
- Core drives it: `psxcounters` → `SPU_async(cycle,1)` → `SPUasync` → `do_samples()` each frame.
- **Software mix (the cost):** `third_party/pcsx_rearmed/plugins/dfsound/spu.c`
  - `do_samples()` @1009 → `do_channels()` @627 → per audible voice:
    - `do_samples_adpcm()` (ADPCM decode + Gaussian SRC/interp),
    - `MixADSR()` @657 (per-sample envelope multiply),
    - `mix_chan()` / `mix_chan_rvb()` @684-687 (accumulate into `spu.SSumLR`),
  - `do_samples_finish()` @1103 (main vol, CD mix, clamp → `spu.pS` PCM).
  - key-on: `StartSound(ch)` @147, triggered from `spu.dwNewChannel` mask @637.
- **Output sink:** `do_samples_finish` PCM → `out_current->feed()` → `xbox/xbox_sound.c`
  `xdsound_feed()` → ONE looping stereo `IDirectSoundBuffer` (DSound used as a dumb PCM sink today;
  no hardware voices in play).
- **Wire-up:** `xbox/xbox_spu_wire.c` binds dfsound's `SPU*` fns to the core's `SPU_*` pointers and
  calls `SPUinit()`/`SPUopen()` (→ `SetupSound()`). `spu_config` knobs set here.

## Voice/SPU state we read (the "brain", keep in software)
`plugins/dfsound/externals.h`:
- `SPUCHAN spu.s_chan[24]` (@101): `iRawPitch` (0..0x3fff), `iLeftVolume/iRightVolume`, `ADSRX`
  (envelope state+level `EnvelopeVol`), `pCurr`/`pLoop` (SPU-RAM ptrs), `bNoise`, `bFMod`, `bReverb`.
- `SPUInfo spu` (@195): `spuMemC` (512KB SPU RAM), `regArea[0x400]`, `dwNewChannel` (key-on),
  `dwChannelsAudible`, `pSpuIrq`, reverb `rvb`, XA/CDDA feeds.
- ADPCM block format & decode: jsgroth part 1 (16-byte block: shift/filter byte + flags byte + 28
  4-bit samples; filters 0-4; loop flags bit0=end bit1=repeat bit2=start). dfsound already decodes
  in `decode_block`/`do_samples_adpcm` — reuse that logic to produce PCM on upload/loop.

## Target architecture (hybrid)
```
        game writes SPU regs / DMA
                 │
   dfsound register+RAM+IRQ model  (software "brain" — UNCHANGED)
        s_chan[], spuMem[], dwNewChannel, ENDX, IRQ_ADDR, ADSR state
                 │ (per frame, in SPUasync)
        xbox_hwspu.c  driver  ── reads s_chan[]/regArea ──┐
                 │                                         │
   24× IDirectSoundBuffer (NV2A voices)                    │
   per voice: PCM(decoded PS1-ADPCM) + SetFrequency(pitch) │
   + SetMixBinVolumes(L,R) + SetEG/volume(ADSR) + loop     │
                 │                                         │
        NV2A VP does SRC+envelope+mix+ (GP reverb)         │
                 ▼                                         │
            final stereo out                    ENDX/IRQ answered from model
```
Decision (per research, recommended): **decode PS1-ADPCM → PCM on upload** (one-time, ~2MB shadow of
the 512KB SPU RAM, fits the 64MB budget) rather than transcode to Xbox-ADPCM (64-sample loop
boundaries fight PS1 loop points). Drive the **software ADSR level → `SetVolume`/`SetMixBinVolumes`
per frame** first (cheap, exact-ish, keeps ENVX answerable); move to hardware `SetEG` later if the
per-frame update cost or fidelity warrants.

## Stays in software (the ✗/◐ rows — research §C/§D)
- `IRQ_ADDR` on read-pointer (streaming sync) — dfsound already models it (`do_samples` @1057,
  `check_irq_io`); keep. **Highest correctness risk** for hardware playback (HW voice hides its read ptr).
- `PMON` pitch-mod (inter-voice feedback) and `NON` noise (LFSR) — few voices, compute in software
  and mix their output in, or special-route. jsgroth part 4 has both algorithms.
- Exact Gaussian interp + bit-exact reverb — HW approximates; acceptable, A/B later.

## Phased plan
- **Phase 0 — baseline.** DONE (profiled 1500-2500 µs).
- **Phase 1 — single-voice HW prototype (de-risk, NEXT).** New `xbox/xbox_hwspu.c`, gated by a
  toggle, runs ALONGSIDE dfsound. Mirror ONE active voice to a DSound buffer: on key-on
  (`StartSound`/`dwNewChannel`) decode its ADPCM region → PCM, create buffer, `SetFrequency`
  (44100*pitch/0x1000), `SetVolume` from `ADSRX.EnvelopeVol`, `Play` looping via `SetLoopRegion`.
  A/B the CPU `SPN` overlay delta + listen on a simple game (Spyro). Proves toolchain at ~zero risk.
- **Phase 2 — SW register/timing core validation.** Confirm ENDX/IRQ_ADDR still correct while a voice
  plays on hardware (shadow first). dfsound already owns this — mostly verification.
- **Phase 3 — all 24 voices on hardware.** Driver maps s_chan[] → 24 buffers each frame; decode-on-
  write to PCM; dfsound's software mix disabled (do_channels mix path bypassed). Handle voice-end → ENDX.
- **Phase 4 — reverb on the GP DSP** (effect image; I3DL2/echo approx → custom `.scr` if needed).
- **Phase 5 — PMON/NON in software**, verify IRQ_ADDR streaming games still sync.
- **Phase 6 — validate + measure.** Spread test (Spyro, Crash, a streaming/XA game, a sequenced-music
  game). Confirm CPU recovered (overlay), no audio regressions. keep/revert decision.

## Notes / gotchas
- `xbox_spu_wire.c` does NOT include plugins.h (name clash); new driver should follow the same
  inline-extern style or be a separate TU.
- Build: MSBuild Release|Win32 (see [ps1-multitrack-cue-xbox] memory). xemu run is user-driven.
- spu.c currently carries leftover Test-Drive debug instrumentation (`[rel]` logging @658-671,
  `xbox_spu_rel_cnt`) in shared code — ignore / strip-later, not part of this work.
- Keep all HW-SPU work behind a runtime toggle so the software path stays the reference until Phase 6.
