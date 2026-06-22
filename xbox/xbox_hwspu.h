/*
 * xbox_hwspu.h - hybrid hardware-SPU prototype (branch hard-spu).
 *
 * Phase 1: mirror ONE active PS1 voice onto an NV2A DirectSound hardware voice
 * (decode PS1-ADPCM -> PCM, SetFrequency from pitch, volume from the ADSR
 * envelope), running alongside dfsound. When active it "solos" -- the software
 * mix is muted -- so the single hardware-driven voice is unambiguous proof the
 * voice-processor path works before we move all 24 voices over (Phase 3).
 *
 * See research/hardware-spu-implementation.md for the full plan.
 */
#ifndef XBOX_HWSPU_H
#define XBOX_HWSPU_H

#ifdef __cplusplus
extern "C" {
#endif

/* runtime toggle (read by the dfsound hooks in spu.c) */
extern int xbox_hwspu_enabled;
/* set by the per-frame update when a hardware voice is actually driving audio;
 * read by xbox_sound.c xdsound_feed() to mute the software mix (solo). */
extern int xbox_hwspu_solo;

/* voices forced to the software mixer (streaming audio); do_channels checks this */
extern unsigned int xbox_hwspu_sw_mask;

/* called from dfsound StartSound() at key-on (builds that voice's hardware buffer) */
void xbox_hwspu_keyon(int ch);
/* called once per output frame from SPUasync() to update pitch/volume/lifecycle */
void xbox_hwspu_frame(void);
/* called from dfsound SPUwriteDMAMem(): SPU RAM [addr,addr+len) was overwritten */
void xbox_hwspu_ram_written(unsigned int addr, unsigned int len);

/* diagnostics (read by an overlay later): last adopted channel, decoded sample
 * count, current source frequency, and a key-on counter. */
extern int          xbox_hwspu_diag_ch;
extern int          xbox_hwspu_diag_samples;
extern unsigned int xbox_hwspu_diag_freq;
extern unsigned int xbox_hwspu_diag_keyons;

#ifdef __cplusplus
}
#endif

#endif /* XBOX_HWSPU_H */
