# Research — Hardware SPU: offload PS1 sound to the Xbox MCP/APU

**Idea (user):** the PS1 SPU is emulated in software (dfsound) and mixes 24 voices on the CPU at 44.1 kHz.
The Xbox MCP ("SoundStorm"/NVAPU) is a powerful hardware audio DSP — could we drive it as a *hardware* SPU
and lift those cycles off the CPU?

**Verdict: the hardware is a near-ideal match and the idea is sound.** It's a real, consistent CPU win,
but a substantial accuracy-risky rewrite. Details below. Source: `XboxSDK.chm` (`xbox_audio_hardware`,
`xbox_adpcm_overview`, `xbox_available_dsp_effect_images`, palette/DSound pages).

## Why the hardware fits the SPU almost exactly
The MCP **Voice Processor (VP)** is a fixed-function DSP with **256 hardware voices** (PS1 needs 24). Per
voice it does, *in silicon*, the exact work dfsound does per output sample on the CPU:
- **SRC + pitch-shifting** — the costly resample (PS1 per-voice pitch / pitch-mod). ← the big offload.
- **Six-stage DAHDSR envelope** (delay/attack/hold/decay/sustain/release) ×2 per voice — a **superset of
  PS1's 4-stage ADSR**; PS1 ADSR maps to a subset.
- Per-voice **DLS-2 filter** (low-pass + resonance) + parametric EQ + 2 LFOs.
- **Loop processing in the Setup Engine** (hardware) — PS1 voice loop.
- Scale + **submix** (mixing) → the VP mixes all voices for free.

**Global Processor (GP):** Motorola 56300 programmable DSP @133 MHz → **reverb/effects** (PS1 reverb).
**Encode Processor (EP):** final mixdown / Dolby Digital. **Setup Engine:** converts memory data to 24-bit
PCM + handles addressing/loops.

So mapping the 24 PS1 voices → 24 of 256 hardware voices offloads **all per-output-sample mixing, SRC,
enveloping, filtering and looping to the APU**. That's the bulk of dfsound's CPU cost.

## The friction points (ranked by difficulty)
1. **ADPCM format mismatch (manageable).** PS1-ADPCM (4-bit, 28-sample blocks, own filter coeffs, loop
   anywhere) ≠ Xbox-ADPCM (4-bit, **64-sample loop boundaries**, MCP-decoded). So either:
   - **Decode PS1-ADPCM → PCM on SPU-RAM write** (DMA), feed PCM to the hardware voice. Decode is *one-time
     per upload*, not per output sample → the expensive part is still offloaded. PCM is bigger but the PS1
     SPU RAM is only 512 KB (≈2 MB decoded) — fine. **Simplest, recommended.**
   - Or transcode PS1-ADPCM → Xbox-ADPCM (3.5:1, hardware-decoded) — smaller, but the 64-sample loop
     constraint fights PS1 loop points. More work.
2. **PS1 ADSR → DAHDSR mapping (moderate).** PS1's specific attack/decay/sustain/release rates + linear/
   exponential modes mapped onto the Xbox envelope params. Approximate; per-voice on key-on.
3. **PS1 reverb (easy-approx / hard-exact).** GP DSP effect images exist (Echo, Chorus, I3DL2 reverb, …);
   a custom `.scr` image can be authored. An I3DL2/echo approximation is easy; bit-exact PS1 reverb on the
   56300 is a real DSP-programming project.
4. **★ Register / timing sync (the real risk).** Games poll SPU state — `ENDX` (voice ended), the SPU IRQ
   (fires at a SPU-RAM address / on loop), current envelope level, playback position. Hardware voices run
   asynchronously with latency, so reflecting their state back into the emulated SPU registers accurately
   is the hard part. Games that read envelope/position precisely (some sequencers) could glitch.

## Recommended architecture (hybrid)
Decouple **accuracy (software register model)** from **perf (hardware mix)**:
1. Keep a **lightweight software SPU register model** — answers game polls (key-on/off, `ENDX`, IRQ) and
   tracks voice lifecycle. Cheap: **no per-sample mixing**, just bookkeeping.
2. **Drive 24 hardware DSound voices** from that model: decode PS1-ADPCM→PCM on SPU-RAM write; set pitch /
   volume(L,R) / ADSR→DAHDSR / loop per the SPU registers; the VP does SRC + envelope + mix.
3. **Reverb** via a GP DSP effect image (I3DL2/echo first; custom `.scr` for fidelity later).
4. Feed the SPU IRQ / `ENDX` from voice-position callbacks / the setup engine's loop events.

## Honest cost/benefit
- **Benefit:** a **consistent CPU slice freed for every game** (the 24-voice 44.1 kHz mix), which could push
  borderline-60 fps games over the line. The hardware is otherwise idle — pure upside in principle.
- **BUT:** the dominant CPU cost is **lightrec** (CPU emulation), not the SPU. So this is a *secondary*
  perf lever — fixing the lightrec hot spots (e.g. the Ape Escape counter idiom, chunk 6) yields more.
- **Effort:** HIGH — a new SPU backend replacing dfsound's mixer, plus the accuracy work (ADSR/reverb/
  register sync). Risk of audio regressions on SPU-precise games.

## Suggested first step (prototype, low commitment)
Map **one or a few voices** to hardware DSound voices with PCM (decoded PS1-ADPCM) + pitch + volume +
ADSR, alongside dfsound, and A/B the CPU `SPN`/overlay delta + audio fidelity on a simple game. If the CPU
saving is real and the fidelity holds, expand to all 24 + reverb. Cheap way to de-risk before the full
rewrite.

## XDK references
`xbox_audio_hardware_dxaudio.htm`, `xbox_adpcm_overview_dxaudio.htm`,
`xbox_creating_directsound_buffers_for_xbox_adpcm_dxaudio.htm`, `xbox_available_dsp_effect_images_dxaudio.htm`,
`xbox_creating_a_dsp_effects_image_dxaudio.htm`, `whitepaper_audio.htm`. (See chunk [audio.md](audio.md).)
