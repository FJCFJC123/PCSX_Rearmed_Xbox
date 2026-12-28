/* Compile the production hardware voice code against a deterministic
 * DirectSound stub. This checks state and gain, not the sound of the DSP. */
#include <stdio.h>
#include <string.h>
#include <assert.h>
typedef long LONG;
typedef unsigned long DWORD;
typedef void *LPDIRECTSOUND, *LPDIRECTSOUNDBUFFER;
typedef struct { DWORD dwMixBin; LONG lVolume; } DSMIXBINVOLUMEPAIR;
typedef struct { DWORD dwMixBinCount; DSMIXBINVOLUMEPAIR *lpMixBinVolumePairs; } DSMIXBINS;
typedef struct { DWORD wFormatTag,nChannels,nSamplesPerSec,wBitsPerSample,nBlockAlign,nAvgBytesPerSec; } WAVEFORMATEX;
typedef struct { DWORD dwSize,dwFlags,dwBufferBytes; WAVEFORMATEX *lpwfxFormat; const DSMIXBINS *lpMixBins; } DSBUFFERDESC;
typedef struct { LONG lRoom,lRoomHF,lReflections,lReverb; float flDecayTime,flRoomRolloffFactor,flDecayHFRatio,flReflectionsDelay,flReverbDelay,flDiffusion,flDensity,flHFReference; } DSI3DL2LISTENER;
enum { DSMIXBIN_FRONT_LEFT,DSMIXBIN_FRONT_RIGHT,DSMIXBIN_I3DL2,DSBFREQUENCY_MAX=100000,DSBPLAY_LOOPING=1,DSBCAPS_CTRLVOLUME=2,DSBCAPS_CTRLFREQUENCY=4,WAVE_FORMAT_PCM=1 };
static int failure,active;
static short space[32];
static LONG lv,rv;
#define SUCCEEDED(x) ((x)>=0)
#define FAILED(x) ((x)<0)
#define IDirectSound_CreateSoundBuffer(d,b,v,u) (failure==1?-1:(*(v)=space,++active,0))
#define IDirectSoundBuffer_Lock(v,o,l,p,b,q,c,u) (failure==2?-1:(*(p)=space,*(b)=(l),*(q)=0,*(c)=0,0))
#define IDirectSoundBuffer_Unlock(...) ((void)0)
#define IDirectSoundBuffer_Play(...) (failure==3?-1:0)
#define IDirectSoundBuffer_SetFrequency(...) (failure==4?-1:0)
#define IDirectSoundBuffer_SetMixBinVolumes(v,m) (lv=(m)->lpMixBinVolumePairs[0].lVolume,rv=(m)->lpMixBinVolumePairs[1].lVolume,failure==5?-1:0)
#define IDirectSoundBuffer_SetVolume(...) 0
#define IDirectSoundBuffer_SetCurrentPosition(...) 0
#define IDirectSoundBuffer_SetLoopRegion(...) 0
#define IDirectSoundBuffer_Release(v) --active
#define IDirectSoundBuffer_Stop(v) ((void)0)
#define __attribute__(x)
#include "../../xbox/xbox_hwspu.c"
SPUInfo spu;
SPUConfig spu_config;
static SPUCHAN chans[24];
static unsigned char ram[512*1024];
LPDIRECTSOUND xbox_sound_device(void){return ram;}
int xbox_sound_reverb_ok(void){return 0;}
void xbox_sound_set_i3dl2(const DSI3DL2LISTENER *l){(void)l;}
int main(void) {
 int i;
 spu.spuMemC=ram;spu.s_chan=chans;
 spu_config.iVolume=1024;spu.spuCtrl=CTRL_MUTE;
 regAreaRef(H_SPUcmvolL)=regAreaRef(H_SPUcmvolR)=0x7ffe;
 chans[0].iRawPitch=4096;chans[0].pCurr=ram+4096;
 chans[0].ADSRX.EnvelopeVol=32767;
 chans[0].iLeftVolume=chans[0].iRightVolume=16383;
 ram[4097]=1;
 xbox_hwspu_enabled=1;
 xbox_hwspu_keyon(0);
 assert(active==1 && lv==0 && rv==0 && !xbox_hwspu_sw_mask);
 for(i=1;i<32768;i++)assert(lin_db_q15(i-1)<=lin_db_q15(i));
 assert(lin_db_q15(1)<-8000 && lin_db_q15(0)==-10000);
 regAreaRef(H_SPUcmvolL)=16384;voice_update_volume(0);
 assert(lv<=-540 && lv>=-650 && !rv);
 spu.spuCtrl=0;voice_update_volume(0);assert(lv==-10000 && rv==-10000);
 spu.spuCtrl=CTRL_MUTE;spu_config.iVolume=0;
 voice_update_volume(0);assert(lv==-10000 && rv==-10000);
 spu_config.iVolume=1024;
 xbox_hwspu_ram_written(SPU_RAM_BYTES-16,32);
 assert(active==1);
 xbox_hwspu_ram_written(SPU_RAM_BYTES-16,8192);
 assert(!active && xbox_hwspu_sw_mask==1);
 for(failure=1;failure<=5;failure++){
    xbox_hwspu_sw_mask=0;xbox_hwspu_keyon(0);
    assert(!active && xbox_hwspu_sw_mask==1);
 }
 failure=0;xbox_hwspu_sw_mask=0;chans[0].iRawPitch=0;
 xbox_hwspu_keyon(0);assert(!active && xbox_hwspu_sw_mask==1);
 puts("Voice routing, release curve, master gain, mute, wrapped DMA and device failures passed.");
 return 0;
}
