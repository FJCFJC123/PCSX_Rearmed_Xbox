# Plan — Hardware SPU Emulation on the Xbox APU (MCP)

Goal: move the PS1 SPU's per-sample mixing off the CPU onto the Xbox MCP audio hardware (Voice Processor +
Global Processor DSP), freeing cycles for lightrec. This doc lays out (A) the **full PS1 SPU spec** we must
satisfy, (B) the **Xbox APU mapping**, (C) what a **full hardware** emulation looks like + where it breaks,
(D) the **hybrid split** (recommended), and (E) a **phased implementation plan** with risks and tests.

**References:**
- jsgroth "PS1 SPU" series — https://jsgroth.dev/blog/posts/ps1-spu-part-1/ (canonical implementer's
  walkthrough; the site is Anubis-protected so paste it in-session if we want its exact tables/diagrams).
- no$psx "Sound Processing Unit (SPU)" register map (the authoritative bit-field reference).
- XDK: `xbox_audio_hardware_dxaudio`, `xbox_adpcm_overview_dxaudio`, `xbox_available_dsp_effect_images_dxaudio`,
  `whitepaper_audio` (extracted from `XboxSDK.chm`). See [hardware-spu.md](hardware-spu.md) + [audio.md](audio.md).

> NOTE: the PS1 register/bit details below are from established hardware docs (no$psx-class) and should be
> re-verified against jsgroth/no$psx during implementation — do not treat exact offsets as gospel here.

---

## A. Full PS1 SPU specification (the thing we must reproduce)

### A.1 Topology
- **24 ADPCM voices**, mixed to **stereo 44 100 Hz**.
- **512 KB dedicated SPU RAM** (separate from the 2 MB main RAM). Holds ADPCM sample data, the reverb
  working area, and the CD/external capture buffers.
- Output chain: 24 voices → (per-voice ADSR + L/R volume) → main mix → + CD audio + external in →
  reverb network (on reverb-enabled voices) → main volume → DAC (stereo).

### A.2 ADPCM sample format
- Samples stored in **16-byte blocks** = `[shift/filter byte][flags byte][14 data bytes]`.
  - 14 data bytes = **28 4-bit nibbles = 28 samples/block**.
  - shift/filter byte: low nibble = **shift** (right-shift amount), high nibble = **filter index** (0–4).
  - Decode per sample: `s = sign_extend(nibble) << (12-shift)` then a **2-tap IIR filter**
    `s += (k0·prev1 + k1·prev2) >> 6`, where `(k0,k1)` come from a 5-entry **filter coefficient table**.
- **Flags byte** bits: `bit0 = loop/segment end`, `bit1 = repeat`, `bit2 = loop start`.
  - On a block with the **end** flag: jump playback to the voice's **repeat address**; if **repeat** is
    also set → sustain/loop, else → force the voice to **release** (and set its `ENDX` bit).
  - A block with **loop start** sets the voice's repeat address to that block.

### A.3 Per-voice state/registers (base `0x1F801C00 + v*0x10`)
- `VolL` / `VolR` (+0/+2): 16-bit; either a fixed volume or a **sweep** (see A.6).
- `Pitch` (+4): sample-rate / pitch; **0x1000 = 44 100 Hz** (1:1). 0x2000 = +1 octave, etc.; clamped.
- `ADPCM Start Addr` (+6): start address in SPU RAM (units of 8 bytes).
- `ADSR lo` (+8): Attack Rate/Mode, Decay Rate, Sustain Level.
- `ADSR hi` (+A): Sustain Rate/Mode/Direction, Release Rate/Mode.
- `ENVX` (+C): current envelope level (read-back), 0–0x7FFF.
- `Repeat/Loop Addr` (+E): loop point (set by hardware on loop-start blocks, or by the CPU).

### A.4 ADSR envelope (per voice)
- Stages: **Attack → Decay → Sustain → Release**, level range 0–0x7FFF.
  - **Attack**: linear or exponential, programmable rate, up to peak (0x7FFF).
  - **Decay**: exponential, down to **Sustain Level**.
  - **Sustain**: hold at sustain level with a programmable rate + direction (inc/dec) + mode (lin/exp).
  - **Release**: linear or exponential, down to 0 (on key-off).
- The envelope steps on a fixed cadence; "exponential" modes scale the step by the current level.

### A.5 Keying + status
- `KON` (`0x1F801D88`, 24-bit): write 1 to bit v → **key on** voice v (restart from start addr, attack).
- `KOFF` (`0x1F801D8C`, 24-bit): write 1 → **key off** voice v (enter release).
- `ENDX` (`0x1F801D9C`, read, 24-bit): bit v set when voice v hit an end-flag block. Games poll this.
- `PMON` (`0x1F801D90`): **pitch modulation** enable — voice v's pitch is modulated by voice v-1's output.
- `NON` (`0x1F801D94`): **noise** enable — voice v plays the SPU noise generator instead of its ADPCM.
- `EON` (`0x1F801D98`): **reverb** enable per voice (its output is fed into the reverb network).

### A.6 Volume sweeps
- A voice/main volume can be a **fixed** value or a **sweep** (linear/exponential, inc/dec, rate) — same
  cadence machinery as ADSR. Used for fades and panning.

### A.7 Pitch interpolation
- The SPU resamples each voice with a **4-tap Gaussian interpolation** (a 512-entry Gauss table indexed by
  the fractional pitch counter). This is a defining sonic characteristic — naive linear interp sounds off.

### A.8 Noise
- A global LFSR noise generator at a rate from `SPUCNT`; `NON` voices output noise (still enveloped/volumed).

### A.9 Reverb
- A **working area** in SPU RAM at base `mBASE` (`0x1F801DA2`), sized to the top of SPU RAM.
- ~32 reverb registers (`0x1F801DC0–0x1F801DFF`): all-pass + comb + IIR network coefficients and the
  L/R same/diff/comb/all-pass buffer offsets (`dAPF1/2`, `vIIR`, `vCOMB1-4`, `vWALL`, `vAPF1/2`,
  `mLSAME/mRSAME`, `mLCOMB1-4/mRCOMB1-4`, `mLAPF1/2/mRAPF1/2`, `vLIN/vRIN`).
- `vLOUT`/`vROUT` (`0x1F801D84/86`): reverb output volume into the main mix.
- The algorithm is a fixed FIR/IIR + comb + 2 all-pass stages running at 22 050 Hz (half rate) over the
  working buffer. Games select presets by writing the coefficient set + `mBASE`.

### A.10 Mixing globals
- `MVOL_L/R` (`0x1F801D80/82`): main volume. `CD Vol L/R`, `Extern Vol L/R`: CD audio + external input
  levels mixed in. CD audio is fed from the CDROM (XA-ADPCM / CD-DA) into the SPU mix.

### A.11 Control / status / transfer / IRQ / timing
- `SPUCNT` (`0x1F801DAA`): enable, mute, reverb-master-enable, IRQ enable, noise rate, transfer mode,
  CD-audio enable/reverb, external enable/reverb.
- `SPUSTAT` (`0x1F801DAE`): mode/transfer/DMA status flags.
- **Transfer:** CPU loads SPU RAM via `Transfer Addr` (`0x1DA6`) + `Transfer FIFO` (`0x1DA8`), or via the
  **SPU DMA channel** (manual/DMA transfer modes in `SPUCNT`/`Transfer Control` `0x1DAC`).
- **IRQ:** if enabled, the SPU raises an interrupt when a voice's **read pointer** (or the transfer addr)
  crosses **`IRQ_ADDR`** (`0x1F801DA4`). Games use this for streaming/sync. **Hard to reproduce with
  hardware voices.**
- **Timing:** the SPU runs free at 44 100 Hz, asynchronous to the CPU; the CPU interacts via the registers,
  the IRQ, and DMA. Many games key voices and poll `ENDX`/IRQ each frame; a few poll `ENVX`/position finely.

---

## B. Xbox APU (MCP) mapping

| PS1 SPU feature | Xbox hardware | fit |
|---|---|---|
| 24 voices | Voice Processor: **256 hw voices** | ★ trivial headroom |
| per-voice pitch / sample-rate | VP **SRC + pitch-shift** | ★ direct (interp differs, A.7) |
| ADSR envelope | VP **6-stage DAHDSR** ×2/voice | ★ superset; needs PS1→DAHDSR param mapping |
| per-voice L/R volume + sweep | VP voice volume + envelope/LFO | ★ direct |
| loop (start/repeat/end) | Setup Engine **hardware loop** | ◐ Xbox-ADPCM loops on 64-sample bounds; PCM loops free |
| ADPCM decode | MCP decodes **Xbox-ADPCM**; or feed **PCM** | ◐ PS1-ADPCM ≠ Xbox-ADPCM → transcode/decode on upload |
| mixing (24→stereo) | VP **submix** | ★ free |
| reverb | **GP DSP** (Motorola 56300) effect image | ◐ approximate (I3DL2/echo) easy; exact = DSP project |
| main vol / CD in / extern | VP voices/submixes + EP | ★ |
| Gaussian interp (A.7) | VP uses its **own** SRC interpolation | ✗ won't bit-match PS1 (subtle quality diff) |
| pitch modulation `PMON` (A.5) | VP **multipass** could chain, but inter-voice mod is not native | ✗ likely software |
| noise `NON` (A.8) | no PS1-matching LFSR noise voice | ✗ software fallback |
| `IRQ_ADDR` on read pointer (A.11) | hw voices don't expose a read-addr IRQ | ✗ software model |
| `ENDX` / key on-off / `ENVX` read-back | derive from voice callbacks / software model | ◐ depends on poll precision |

Legend: ★ maps cleanly · ◐ maps with work/approximation · ✗ stays in software.

---

## C. Full-hardware approach (sampled) — and where it breaks
"Everything on the APU": each PS1 voice = a hardware DSound voice; ADSR→DAHDSR; loop via Setup Engine;
reverb on the GP; the EP does the final mixdown. The VP/GP run autonomously; the CPU just programs voices.

**What's great:** ~zero per-sample CPU; 256 voices; hardware loop/mix/reverb; even Dolby Digital out.

**Where it breaks (the ✗/◐ rows):**
1. **Gaussian interpolation** — the VP's SRC isn't the PS1 Gauss filter, so resampled tone differs subtly
   (most noticeable on held/pitched samples). Acceptable for many; audiophile-inaccurate.
2. **Pitch modulation (`PMON`)** — voice v modulated by voice v-1's *output* is an inter-voice feedback the
   VP doesn't do natively. Full-hw would need multipass tricks or just gets it wrong.
3. **Noise (`NON`)** — no matching hw noise; full-hw approximates or drops it.
4. **`IRQ_ADDR`** — games that set an SPU IRQ on a sample address (streaming sync) can't be served by a hw
   voice that hides its read pointer → those games desync/hang. **This is the dealbreaker for "pure hw."**
5. **Register read-back fidelity** — `ENDX`/`ENVX`/current position must reflect hw voice state with
   latency; precise pollers glitch.
6. **ADPCM** — still must transcode PS1-ADPCM (the decode is one-time on upload, fine).

**Conclusion:** a *pure* hardware SPU is attractive but **fails on `IRQ_ADDR`, `PMON`, `NON`, and exact
interpolation/reverb** — i.e. it would break a non-trivial set of games. Good for a tech demo, risky as the
only path.

---

## D. Hybrid split (recommended) — software brain, hardware muscle
Keep a **lightweight software SPU core** that owns *correctness/timing* and offload only the *expensive
DSP* to the APU.

**Software (cheap — no per-sample 24-voice mix):**
- The full **register file + state machine**: `KON/KOFF/ENDX/SPUCNT/SPUSTAT`, transfer/DMA into SPU RAM,
  `IRQ_ADDR` tracking (compute when a voice's read pointer would cross it → raise the SPU IRQ on schedule),
  `ENVX`/position read-back (modelled, not sampled).
- **ADPCM management**: on SPU-RAM write/DMA, decode affected regions PS1-ADPCM→PCM into a shadow buffer.
- **The ✗ cases**: `PMON` and `NON` voices computed in software (few voices, cheap) OR routed specially.

**Hardware (the muscle):**
- Map each active voice → a DSound hw voice fed the decoded PCM; program pitch / L,R volume /
  ADSR→DAHDSR / loop from the register file; the **VP does SRC + envelope + mix**.
- **Reverb** on the **GP** (effect image) using the PS1 reverb coefficients (approx first).
- CD audio in as a hw voice/submix.

**Why this wins:** the per-output-sample 24-voice resample+envelope+mix (dfsound's hot loop) moves to
hardware, while the software keeps the parts that *must* be exact (IRQ timing, register polls, PMON/NON).
Accuracy is decoupled from perf.

---

## E. Phased implementation plan

**Phase 0 — Instrument + baseline.** Measure dfsound's actual CPU slice (add an SPU-mix timer to the
overlay, like the DXT probe). Confirm it's worth offloading (it's *secondary* to lightrec — quantify).

**Phase 1 — Single-voice hw prototype (de-risk).** Alongside dfsound, route ONE simple voice to a DSound
hw voice: decode its PS1-ADPCM→PCM, set pitch+vol+ADSR(→DAHDSR), play. A/B the CPU delta + listen for
fidelity. Proves the toolchain (DSound hw voices, PCM upload, param mapping) with near-zero risk.

**Phase 2 — Software SPU register/timing core.** Build/extract the lightweight register+state model
(KON/KOFF/ENDX/IRQ_ADDR/transfer/DMA), driven by the existing SPU register writes. Keep dfsound as the
audio output for now; just shadow the state. Validates IRQ/ENDX timing against real games before audio moves.

**Phase 3 — Move all 24 voices to hardware.** Driver maps the register model → 24 hw voices each frame
(key on/off, pitch, vol, ADSR, loop). Decode-on-write to PCM. dfsound disabled. Handle voice-end → ENDX.

**Phase 4 — Reverb on the GP.** Load a reverb effect image; map PS1 reverb coeffs (approx). Then iterate
toward fidelity (custom `.scr` only if needed).

**Phase 5 — The ✗ cases.** PMON/NON voices in software (mix their few outputs in, or special-route);
verify IRQ_ADDR-driven games (streaming) still sync.

**Phase 6 — Validate + measure.** Regression-test a spread (Spyro, Crash, a streaming/XA game, a
sequenced-music game). Confirm CPU recovered (overlay) and no audio regressions. Decide keep/revert.

## F. Risks / open questions
- **Is the CPU saving worth the rewrite?** (Phase 0 answers this. SPU is secondary to lightrec.)
- **DSound hw-voice param update rate / API overhead** at 24 voices, many key-ons/frame — measure.
- **IRQ_ADDR fidelity** with hardware playback — the highest-risk correctness item (Phase 2 isolates it).
- **Interpolation/reverb audible mismatch** — acceptable? (subjective; A/B in Phase 1/4.)
- **PS1-ADPCM→PCM memory** (~2 MB decoded shadow vs 512 KB SPU RAM) — fits, but confirm in the 64 MB budget.

## G. Recommendation
Do **Phase 0 first** (cheap, decides the whole thing), then **Phase 1** (single-voice prototype) before any
commitment. The hybrid (D) is the target architecture; full-hardware (C) is documented as the ceiling but
rejected as the sole path because of `IRQ_ADDR`/`PMON`/`NON`/interpolation.
