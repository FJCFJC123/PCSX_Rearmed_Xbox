/*
 * pc_sound.c - DirectSound output backend for dfsound (PC build).
 *
 * Implements dfsound's tiny out_driver (init/finish/busy/feed) + SetupSound().
 * dfsound mixes 16-bit stereo PCM at 44100 Hz and calls out_current->feed()
 * each frame; we stream it into a looping DirectSound secondary buffer. The
 * Xbox build will get an equivalent DSound backend behind this same interface.
 */
#define DIRECTSOUND_VERSION 0x0800
#include <windows.h>
#include <dsound.h>
#include <stdio.h>
#include <stdlib.h>

#include "out.h"

#define SPU_RATE   44100
#define SPU_CH     2
#define SPU_BPS    2                       /* bytes per sample (16-bit) */
#define FRAME_BYTES (SPU_RATE * SPU_CH * SPU_BPS / 60)
#define BUF_BYTES  (FRAME_BYTES * 8)       /* ~8 frames of slack */

static LPDIRECTSOUND8       g_ds;
static LPDIRECTSOUNDBUFFER  g_buf;
static DWORD                g_write;       /* our running write offset */
static int                  g_started;

static int dsound_init(void)
{
	WAVEFORMATEX wf;
	DSBUFFERDESC desc;
	void *p1, *p2; DWORD b1, b2;

	if (FAILED(DirectSoundCreate8(NULL, &g_ds, NULL))) {
		printf("[sound] DirectSoundCreate8 failed\n");
		return -1;
	}
	IDirectSound8_SetCooperativeLevel(g_ds, GetDesktopWindow(), DSSCL_PRIORITY);

	ZeroMemory(&wf, sizeof(wf));
	wf.wFormatTag = WAVE_FORMAT_PCM;
	wf.nChannels = SPU_CH;
	wf.nSamplesPerSec = SPU_RATE;
	wf.wBitsPerSample = SPU_BPS * 8;
	wf.nBlockAlign = SPU_CH * SPU_BPS;
	wf.nAvgBytesPerSec = SPU_RATE * wf.nBlockAlign;

	ZeroMemory(&desc, sizeof(desc));
	desc.dwSize = sizeof(desc);
	desc.dwFlags = DSBCAPS_GLOBALFOCUS | DSBCAPS_GETCURRENTPOSITION2;
	desc.dwBufferBytes = BUF_BYTES;
	desc.lpwfxFormat = &wf;

	if (FAILED(IDirectSound8_CreateSoundBuffer(g_ds, &desc, &g_buf, NULL))) {
		printf("[sound] CreateSoundBuffer failed\n");
		return -1;
	}
	/* clear to silence */
	if (SUCCEEDED(IDirectSoundBuffer_Lock(g_buf, 0, BUF_BYTES, &p1, &b1, &p2, &b2, 0))) {
		if (p1) memset(p1, 0, b1);
		if (p2) memset(p2, 0, b2);
		IDirectSoundBuffer_Unlock(g_buf, p1, b1, p2, b2);
	}
	g_write = FRAME_BYTES * 2;             /* start a couple frames ahead */
	g_started = 0;
	printf("[sound] DirectSound ready (%d Hz stereo, %d-byte buffer)\n",
	       SPU_RATE, BUF_BYTES);
	return 0;
}

static void dsound_finish(void)
{
	if (g_buf) { IDirectSoundBuffer_Stop(g_buf); IDirectSoundBuffer_Release(g_buf); g_buf = NULL; }
	if (g_ds)  { IDirectSound8_Release(g_ds); g_ds = NULL; }
}

static int dsound_busy(void)
{
	return 0;                              /* iTempo off -> not consulted */
}

/* PS1_WAV=<file>: also write everything the SPU mixes to a WAV file, so a test
 * run's sound can be examined afterwards (works with PS1_MUTE). */
static FILE *g_wav;
static unsigned g_wav_bytes;
static void wav_header(void)
{
	unsigned v; unsigned short w;
	fseek(g_wav, 0, SEEK_SET);
	fwrite("RIFF", 1, 4, g_wav); v = 36 + g_wav_bytes; fwrite(&v, 4, 1, g_wav);
	fwrite("WAVEfmt ", 1, 8, g_wav); v = 16; fwrite(&v, 4, 1, g_wav);
	w = 1; fwrite(&w, 2, 1, g_wav); w = SPU_CH; fwrite(&w, 2, 1, g_wav);
	v = SPU_RATE; fwrite(&v, 4, 1, g_wav); v = SPU_RATE * SPU_CH * SPU_BPS; fwrite(&v, 4, 1, g_wav);
	w = SPU_CH * SPU_BPS; fwrite(&w, 2, 1, g_wav); w = SPU_BPS * 8; fwrite(&w, 2, 1, g_wav);
	fwrite("data", 1, 4, g_wav); fwrite(&g_wav_bytes, 4, 1, g_wav);
}
static void wav_close(void)
{
	if (g_wav) { wav_header(); fclose(g_wav); g_wav = NULL; }
}

static void dsound_feed(void *data, int bytes)
{
	void *p1, *p2; DWORD b1, b2, play;
	int spin;
	if (g_wav && bytes > 0) { fwrite(data, 1, bytes, g_wav); g_wav_bytes += bytes; }
	if (!g_buf || bytes <= 0)
		return;
	if (bytes > BUF_BYTES)
		bytes = BUF_BYTES;

	/* Throttle: wait until the buffer has drained enough that writing `bytes`
	 * won't lap the play cursor. This makes audio the master clock -> the
	 * emulator runs at real-time (correct pitch, no overrun crunch). Bounded
	 * spin so we never deadlock if playback stalls. */
	for (spin = 0; g_started && spin < 1000; spin++) {
		DWORD buffered;
		if (FAILED(IDirectSoundBuffer_GetCurrentPosition(g_buf, &play, NULL)))
			break;
		buffered = (g_write - play + BUF_BYTES) % BUF_BYTES; /* unplayed ahead */
		if ((int)buffered + bytes <= BUF_BYTES - FRAME_BYTES)
			break;                       /* room to write */
		Sleep(1);
	}

	if (SUCCEEDED(IDirectSoundBuffer_Lock(g_buf, g_write, bytes,
	                                      &p1, &b1, &p2, &b2, 0))) {
		const unsigned char *src = (const unsigned char *)data;
		if (p1) memcpy(p1, src, b1);
		if (p2) memcpy(p2, src + b1, b2);
		IDirectSoundBuffer_Unlock(g_buf, p1, b1, p2, b2);
		g_write = (g_write + bytes) % BUF_BYTES;
	}

	if (!g_started) {
		IDirectSoundBuffer_Play(g_buf, 0, 0, DSBPLAY_LOOPING);
		g_started = 1;
	}
}

static struct out_driver g_dsound_driver = {
	"dsound", dsound_init, dsound_finish, dsound_busy, dsound_feed
};

struct out_driver *out_current;

void SetupSound(void)
{
	out_current = &g_dsound_driver;
	if (getenv("PS1_WAV") && (g_wav = fopen(getenv("PS1_WAV"), "wb")) != NULL) {
		wav_header();
		atexit(wav_close);
	}
	/* PS1_MUTE: no device, so feed() returns at once. Silent, and the run is
	 * no longer paced by audio, so unattended tests go as fast as the PC can. */
	if (getenv("PS1_MUTE")) return;
	out_current->init();
}
