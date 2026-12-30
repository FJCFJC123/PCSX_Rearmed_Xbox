/*
 * xbox_hwspu.c - hybrid hardware SPU (Phase 3), branch hard-spu.
 *
 * All 24 PS1 ADPCM voices play on NV2A DirectSound hardware voices; dfsound
 * stays the "brain" (registers / SPU RAM / ADSR state / ENDX / IRQ) but its
 * expensive per-sample software mix is bypassed for these voices (see spu.c
 * do_channels: when enabled it advances each voice cheaply via do_samples_skip +
 * SkipADSR instead of decode+interp+MixADSR+mix_chan). That bypass is the CPU
 * win; here we drive the hardware muscle.
 *
 * Per voice: decode its PS1-ADPCM region -> PCM once at key-on, upload to a
 * DSound secondary buffer, SetFrequency from pitch (hardware SRC), L/R level via
 * SetMixBinVolumes from the ADSR envelope * voice L/R volume, hardware loop.
 *
 * Still software (dfsound, audible via the normal mix): NOISE voices, FMOD/pitch-
 * mod voices, and CD/XA audio. Reverb on voices and the voice capture buffers
 * (ch 1/3) are not reproduced here yet -> Phase 4 / known limitations.
 *
 * No floating point: the RXDK runtime has no __ftol2_sse, so double->long casts
 * (e.g. from log10) don't link. Volume uses an integer dB table below.
 */
#include <xtl.h>

/* match dfsound's view of CALLBACK (stdafx.h #defines it empty) so the SPUInfo
 * function-pointer fields lay out identically to spu.c's definition. */
#undef CALLBACK
#define CALLBACK
#include "../third_party/pcsx_rearmed/plugins/dfsound/externals.h"

#include "xbox_hwspu.h"
#include "xbox_profile.h"
#include "../third_party/pcsx_rearmed/plugins/dfsound/registers.h"
#include "../third_party/pcsx_rearmed/plugins/dfsound/spu_config.h"

/* device is owned by xbox_sound.c (only one DirectSound object on Xbox). */
extern LPDIRECTSOUND xbox_sound_device(void);
extern int           xbox_sound_reverb_ok(void);   /* GP-DSP I3DL2 reverb armed? */
extern void          xbox_sound_set_i3dl2(const DSI3DL2LISTENER *lis);

/* cached once (reverb image is downloaded at SPUopen, before any voice) */
static int reverb_avail(void)
{
 static int v = -1;
 if (v < 0) v = xbox_sound_reverb_ok();
 return v;
}

/* mixbin assignment for a reverb-capable voice: dry L/R + a send to the I3DL2
 * reverb effect (muted until the voice's PS1 reverb bit is set). */
static DSMIXBINVOLUMEPAIR g_cre_pairs[3] = {
 { DSMIXBIN_FRONT_LEFT, 0 }, { DSMIXBIN_FRONT_RIGHT, 0 }, { DSMIXBIN_I3DL2, -10000 }
};
static const DSMIXBINS g_cre_mixbins = { 3, g_cre_pairs };

int xbox_hwspu_enabled = 0;        /* off by default; GUI Audio > "HW SPU" controls it */
int xbox_hwspu_solo    = 0;        /* unused in Phase 3 (sw mix carries noise/fmod/CD) */

/* voices whose SPU-RAM source got overwritten while playing (streaming audio):
 * a set bit makes do_channels keep that voice in the SOFTWARE mix (correct for
 * evolving data) instead of the stale hardware snapshot. STICKY for the session
 * once set -- streaming engines re-key per buffer swap, so re-adopting the voice
 * to hardware on each key-on caused stale-snapshot pop-in/out. Reset only on a
 * full app relaunch (soft reset), which re-zeroes this. */
unsigned int xbox_hwspu_sw_mask = 0;

int          xbox_hwspu_diag_ch      = -1;
int          xbox_hwspu_diag_samples = 0;
unsigned int xbox_hwspu_diag_freq    = 0;
unsigned int xbox_hwspu_diag_keyons  = 0;

#define NVOICE        24
#define SPU_RAM_BYTES (512 * 1024)
/* Cap decoded length. The old 0x8000 (~0.74s) truncated long voice lines mid-word
 * -> "cuts in and out". Bound it to the WHOLE SPU RAM instead: 512KB / 16-byte
 * blocks * 28 samples = 917504 samples (~20.8s) is the largest a single sample can
 * possibly be, so no sample is ever truncated. Normal samples stop early at their
 * loop-end flag (costs nothing); g_pcm scratch is ~1.79MB. */
#define MAX_PCM       (SPU_RAM_BYTES / 16 * 28)   /* 917504 samples, full SPU RAM */

static LPDIRECTSOUNDBUFFER g_vbuf[NVOICE];   /* one hardware voice per PS1 voice */
static unsigned int        g_start[NVOICE];  /* voice source range in SPU RAM (bytes) */
static unsigned int        g_end[NVOICE];
/* A PS1 voice whose pitch is set to 0 stops where it is and stays keyed on;
 * games pause sounds this way (Alien Resurrection's pause menu). The hardware
 * voice has no 0 Hz, so it is paused instead and resumed when the pitch
 * comes back. */
static unsigned char       g_frozen[NVOICE];
static short               g_pcm[MAX_PCM];   /* scratch decode buffer */

/* PS1-ADPCM block filter table (matches dfsound decode_block_data). */
static const int s_filter[16][2] = {
 {   0,   0 }, {  60,   0 }, { 115, -52 }, {  98, -55 }, { 122, -60 }
};

static __inline int clamp16(int v)
{
 if (v < -32768) return -32768;
 if (v >  32767) return  32767;
 return v;
}

/* Q15 linear ratio (0..32767 == 0..1.0) -> DirectSound dB (hundredths, <=0),
 * integer only. Entry k = round(2000*log10((k+1)/32)); index = x>>10 (0..31).
 * x==0 -> full mute. dB is additive, so env_dB + voiceVol_dB composes cleanly. */
static const LONG s_lin_db[32] = {
 -3010, -2408, -2056, -1806, -1612, -1454, -1320, -1204,
 -1102, -1010,  -928,  -852,  -782,  -718,  -658,  -602,
  -549,  -500,  -453,  -408,  -366,  -325,  -287,  -250,
  -214,  -180,  -148,  -116,   -86,   -56,   -28,     0
};

static LONG lin_db_q15(int x)
{
 if (x <= 0)     return -10000;        /* DSBVOLUME_MIN */
 if (x > 32767)  x = 32767;
 /* Preserve the quiet end of releases below the original -30 dB floor. */
 {
  LONG db=0;
  while (x < 16384) { x <<= 1; db -= 602; }
  return db + s_lin_db[x >> 10];
 }
}

static unsigned int pitch_to_freq(int raw_pitch)
{
 unsigned int f;
 raw_pitch &= 0x3fff;
 if (raw_pitch == 0)
  raw_pitch = 0x1000;                  /* avoid a 0 Hz voice */
 f = (unsigned int)(((unsigned __int64)44100 * raw_pitch) >> 12);
 if (f < 100)               f = 100;
 if (f > DSBFREQUENCY_MAX)  f = DSBFREQUENCY_MAX;
 return f;
}

/* Decode the voice's ADPCM starting at pCurr into g_pcm. Returns sample count.
 * Sets *repeats non-zero if the loop should sustain (loop-repeat flag),
 * *loop_start to the sample index of the loop-start block (-1 if none), and
 * *src_bytes to the number of SPU-RAM bytes consumed (for change tracking). */
static int decode_voice(const unsigned char *start, int *repeats,
  int *loop_start, int *src_bytes)
{
 const unsigned char *ram = spu.spuMemC;
 const unsigned char *p   = start;
 int outn = 0, s1 = 0, s2 = 0;
 int i;

 *repeats    = 0;
 *loop_start = -1;
 *src_bytes  = 0;
 if (!p || (p - ram) < 0 || (p - ram) + 16 > SPU_RAM_BYTES)
  return 0;

 while (outn + 28 <= MAX_PCM)
  {
   int predict = p[0] >> 4;
   int shift   = p[0] & 0x0f;
   int flags   = p[1];

   if (predict > 4) predict = 0;       /* table only defines 0..4 */
   if (flags & 4)                      /* loop start: region begins at this block */
    *loop_start = outn;

   for (i = 0; i < 14; i++)
    {
     int d = p[2 + i];
     int s, fa;

     s  = (int)(signed short)((d & 0x0f) << 12);
     fa = (s >> shift) + ((s1 * s_filter[predict][0]) >> 6)
                       + ((s2 * s_filter[predict][1]) >> 6);
     fa = clamp16(fa); s2 = s1; s1 = fa;
     g_pcm[outn++] = (short)fa;

     s  = (int)(signed short)((d & 0xf0) << 8);
     fa = (s >> shift) + ((s1 * s_filter[predict][0]) >> 6)
                       + ((s2 * s_filter[predict][1]) >> 6);
     fa = clamp16(fa); s2 = s1; s1 = fa;
     g_pcm[outn++] = (short)fa;
    }

   p += 16;
   if (flags & 1)                      /* loop end -> stop decoding */
    {
     *repeats = (flags & 2) ? 1 : 0;
     break;
    }
   if ((p - ram) + 16 > SPU_RAM_BYTES) /* ran off SPU RAM */
    break;
  }

 *src_bytes = (int)(p - start);
 return outn;
}

static void release_voice(int ch)
{
 if (g_vbuf[ch])
  {
   IDirectSoundBuffer_Stop(g_vbuf[ch]);
   IDirectSoundBuffer_Release(g_vbuf[ch]);
   g_vbuf[ch] = NULL;
  }
 g_frozen[ch] = 0;
}

/* Apply ADSR envelope * voice L/R volume to the hardware voice's L/R mixbins. */
/* Match dfsound's master and GUI gain before converting to dB.
 * Hardware mixbins can reproduce magnitude but not signed phase. */
static int master_gain(int sample, unsigned reg)
{
 int gain = (short)regAreaGet(reg);
 if (!(spu.spuCtrl & CTRL_MUTE) || !spu_config.iVolume) return 0;
 gain = (gain >> 1) * spu_config.iVolume >> 10;
 if (gain < 0) gain = -gain;
 if (gain > 65535) gain = 65535;
 return (sample * gain) >> 14;
}
static int voice_update_volume(int ch)
{
 SPUCHAN            *c = &spu.s_chan[ch];
 DSMIXBINVOLUMEPAIR  pr[3];
 DSMIXBINS           mb;
 int env, vl, vr, n;
 LONG edb, ldb, rdb;

 env = c->ADSRX.EnvelopeVol;
 if (env < 0) env = 0; if (env > 32767) env = 32767;
 edb = lin_db_q15(env);

 vl = c->iLeftVolume;  if (vl < 0) vl = -vl; vl <<= 1; if (vl > 32767) vl = 32767;
 vr = c->iRightVolume; if (vr < 0) vr = -vr; vr <<= 1; if (vr > 32767) vr = 32767;

 vl=master_gain(vl,H_SPUcmvolL);
 vr=master_gain(vr,H_SPUcmvolR);
 ldb = edb + lin_db_q15(vl); if (ldb < -10000) ldb = -10000; if (ldb > 0) ldb = 0;
 rdb = edb + lin_db_q15(vr); if (rdb < -10000) rdb = -10000; if (rdb > 0) rdb = 0;

 pr[0].dwMixBin = DSMIXBIN_FRONT_LEFT;  pr[0].lVolume = ldb;
 pr[1].dwMixBin = DSMIXBIN_FRONT_RIGHT; pr[1].lVolume = rdb;
 n = 2;
 if (reverb_avail()) {
  /* PS1 reverb-enabled voices send to the I3DL2 effect (DSP); others muted. */
  LONG send = c->bRVBActive ? (ldb > rdb ? ldb : rdb) : -10000;
  pr[2].dwMixBin = DSMIXBIN_I3DL2; pr[2].lVolume = send;
  n = 3;
 }
 mb.dwMixBinCount = (DWORD)n;
 mb.lpMixBinVolumePairs = pr;
 return SUCCEEDED(IDirectSoundBuffer_SetMixBinVolumes(g_vbuf[ch], &mb));
}

static void build_voice(int ch)
{
 SPUCHAN      *c = &spu.s_chan[ch];
 LPDIRECTSOUND ds = xbox_sound_device();
 WAVEFORMATEX  wf;
 DSBUFFERDESC  desc;
 void         *p1, *p2; DWORD b1, b2;
 int           repeats, loop_start, src_bytes, n;
 unsigned int  freq;

 if (!ds || !c->iRawPitch)
  return;

 n = decode_voice(c->pCurr, &repeats, &loop_start, &src_bytes);
 if (n < 28)
  return;

 release_voice(ch);
 g_start[ch] = (unsigned int)(c->pCurr - spu.spuMemC);
 g_end[ch]   = g_start[ch] + (unsigned int)src_bytes;

 memset(&wf, 0, sizeof(wf));
 wf.wFormatTag      = WAVE_FORMAT_PCM;
 wf.nChannels       = 1;
 wf.nSamplesPerSec  = 44100;
 wf.wBitsPerSample  = 16;
 wf.nBlockAlign     = 2;
 wf.nAvgBytesPerSec = 44100 * 2;

 memset(&desc, 0, sizeof(desc));
 desc.dwSize        = sizeof(desc);
 desc.dwFlags       = DSBCAPS_CTRLVOLUME | DSBCAPS_CTRLFREQUENCY;
 desc.dwBufferBytes = n * 2;
 desc.lpwfxFormat   = &wf;
 /* reverb-capable: assign dry L/R + I3DL2 send bins; else default mono (L/R). */
 desc.lpMixBins     = reverb_avail() ? &g_cre_mixbins : NULL;

 if (FAILED(IDirectSound_CreateSoundBuffer(ds, &desc, &g_vbuf[ch], NULL)))
  { g_vbuf[ch] = NULL; return; }

 if (SUCCEEDED(IDirectSoundBuffer_Lock(g_vbuf[ch], 0, n * 2, &p1, &b1, &p2, &b2, 0)))
  {
   if (p1) memcpy(p1, (unsigned char *)g_pcm, b1);
   if (p2) memcpy(p2, (unsigned char *)g_pcm + b1, b2);
   IDirectSoundBuffer_Unlock(g_vbuf[ch], p1, b1, p2, b2);
  }

 else { release_voice(ch); return; }
 freq = pitch_to_freq(c->iRawPitch);
 if (FAILED(IDirectSoundBuffer_SetFrequency(g_vbuf[ch], freq)) ||
     FAILED(IDirectSoundBuffer_SetVolume(g_vbuf[ch], 0)) ||
     !voice_update_volume(ch) ||
     FAILED(IDirectSoundBuffer_SetCurrentPosition(g_vbuf[ch], 0)) ||
     (repeats && loop_start>0 && loop_start<n &&
      FAILED(IDirectSoundBuffer_SetLoopRegion(g_vbuf[ch],(DWORD)loop_start*2,(DWORD)(n-loop_start)*2))) ||
     FAILED(IDirectSoundBuffer_Play(g_vbuf[ch],0,0,repeats ? DSBPLAY_LOOPING : 0))) {
  release_voice(ch);
  return;
 }

 xbox_hwspu_diag_ch      = ch;
 xbox_hwspu_diag_samples = n;
 xbox_hwspu_diag_freq    = freq;
 xbox_hwspu_diag_keyons++;
}

void xbox_hwspu_keyon(int ch)
{
 SPUCHAN *c;

 if (!xbox_hwspu_enabled)
  return;
 release_voice(ch);  /* never leave the old note active across key-on */
 if (xbox_hwspu_sw_mask & (1u << ch))  /* known streaming channel: stay in software */
  return;
 c = &spu.s_chan[ch];
 if (c->bNoise || c->bFMod)            /* noise / pitch-mod stay software-only */
  return;

 build_voice(ch);
 if (!g_vbuf[ch]) {
  /* do_channels visits the new channel immediately after key-on. */
  xbox_hwspu_sw_mask |= 1u << ch;
#ifdef XP_GENERAL
  XP_INC(hw_fallbacks);
#endif
 }
}

/* dfsound wrote [addr, addr+len) of SPU RAM (DMA). Any playing hardware voice
 * whose source overlaps is a streaming voice (evolving data); evict it back to
 * the software mixer so it stays correct -- the hardware snapshot is now stale. */
void xbox_hwspu_ram_written(unsigned int addr, unsigned int len)
{
 int ch;
 if (!xbox_hwspu_enabled)
  return;
 for (ch = 0; ch < NVOICE; ch++)
  {
   if (!g_vbuf[ch])
    continue;
   if ((addr < g_end[ch] && g_start[ch] < addr + len) ||
       (len > SPU_RAM_BYTES - addr && g_start[ch] < len - (SPU_RAM_BYTES - addr)))   /* ranges overlap */
    {
     xbox_hwspu_sw_mask |= (1u << ch);
     release_voice(ch);
    }
  }
}

/* Dynamic reverb: map the PS1 SPU reverb state -> an I3DL2 environment and re-arm
 * it when the game changes its reverb (per-area/scene), so reverb tracks the game
 * instead of one fixed room. Approximate (I3DL2 != the PS1 comb/all-pass network)
 * but it follows the game's intent. Runs entirely on the GP DSP -> still no CPU.
 *
 * Mapping (v1, TUNE on hardware):
 *  - decay time  <- reverb working-area size (0x40000 - StartAddr): bigger = longer.
 *  - reverb level <- PS1 reverb output volume (rvb VolLeft/VolRight).
 *  Other params left at the dsstdfx default-room values for now. */
static void update_reverb_env(void)
{
 static int last_start = -2, last_vl = 0x7fffffff, last_vr = 0x7fffffff;
 int start, vl, vr, size, rv, r2;
 DSI3DL2LISTENER lis;

 if (!reverb_avail() || !spu.rvb)
  return;

 start = spu.rvb->StartAddr;
 vl    = spu.rvb->VolLeft;
 vr    = spu.rvb->VolRight;
 if (start == last_start && vl == last_vl && vr == last_vr)
  return;                              /* unchanged -> don't re-arm every frame */
 last_start = start; last_vl = vl; last_vr = vr;

 size = (start > 0 && start < 0x40000) ? (0x40000 - start) : 0;
 rv = vl < 0 ? -vl : vl;
 r2 = vr < 0 ? -vr : vr;
 if (r2 > rv) rv = r2;
 if (rv > 32767) rv = 32767;

 /* dsstdfx default-room baseline */
 lis.lRoom = -1000;            lis.lRoomHF = -100;
 lis.flRoomRolloffFactor = 0.0f;
 lis.flDecayTime = 1.0f;       lis.flDecayHFRatio = 0.83f;
 lis.lReflections = -2602;     lis.flReflectionsDelay = 0.007f;
 lis.lReverb = 200;            lis.flReverbDelay = 0.011f;
 lis.flDiffusion = 100.0f;     lis.flDensity = 100.0f;
 lis.flHFReference = 5000.0f;

 if (size > 0) {
  /* float math only (no float->int cast -> no __ftol2_sse). K=0.6 = tuning knob. */
  float dt = (float)size / 22050.0f * 0.6f;
  if (dt < 0.2f)  dt = 0.2f;
  if (dt > 12.0f) dt = 12.0f;
  lis.flDecayTime = dt;
 }
 /* reverb return level from PS1 reverb output volume, integer mB (-10000..+200) */
 lis.lReverb = -10000 + (rv * 10200) / 32767;
 if (lis.lReverb < -10000) lis.lReverb = -10000;
 if (lis.lReverb > 2000)   lis.lReverb = 2000;

 xbox_sound_set_i3dl2(&lis);
}

void xbox_hwspu_frame(void)
{
 int ch;

 if (!xbox_hwspu_enabled)
  {
   for (ch = 0; ch < NVOICE; ch++)
    if (g_vbuf[ch]) release_voice(ch);
   xbox_hwspu_solo = 0;
   return;
  }

 for (ch = 0; ch < NVOICE; ch++)
  {
   if (!g_vbuf[ch])
    continue;
   if (!(spu.dwChannelsAudible & (1u << ch)))   /* dfsound retired the voice */
    {
     release_voice(ch);
     continue;
    }
   if (!(spu.s_chan[ch].iRawPitch & 0x3fff))
    {
     if (!g_frozen[ch])
      {
       IDirectSoundBuffer_Pause(g_vbuf[ch], DSBPAUSE_PAUSE);
       g_frozen[ch] = 1;
      }
     continue;
    }
   IDirectSoundBuffer_SetFrequency(g_vbuf[ch], pitch_to_freq(spu.s_chan[ch].iRawPitch));
   voice_update_volume(ch);
   if (g_frozen[ch])
    {
     IDirectSoundBuffer_Pause(g_vbuf[ch], DSBPAUSE_RESUME);
     g_frozen[ch] = 0;
    }
  }

 update_reverb_env();                            /* track PS1 reverb changes (DSP) */
}
