/*
 * xbox_gui_audio.c - tiny DirectSound interface for the front-end GUI.
 *
 * Plays 3 menu SFX (move / confirm / back) + an ambient loop, all native Xbox
 * ADPCM (format 0x0069, hardware-decoded). The GUI owns its own DirectSound
 * while the menu is up and releases it on launch, so the emulator's SPU output
 * (xbox_sound.c) creates its own device cleanly at boot. DirectSoundDoWork()
 * must be pumped each frame (xbox_gui_audio_pump) for the mixer to advance.
 *
 * WAVs ship beside the XBE in D:\gui\ (with the textures).
 */
#include <xtl.h>
#include <stdlib.h>
#include <string.h>

static LPDIRECTSOUND       g_gds;
static LPDIRECTSOUNDBUFFER g_sfx[3];   /* 0 = move, 1 = confirm, 2 = back */
static LPDIRECTSOUNDBUFFER g_amb;

/* load a WAV (any format DSound accepts, here Xbox ADPCM) into a static buffer */
static LPDIRECTSOUNDBUFFER load_wav(const char *path)
{
	HANDLE h; DWORD fsz, rd = 0, off;
	BYTE *fb, *fmt = 0, *data = 0; DWORD datasz = 0;
	DSBUFFERDESC desc; LPDIRECTSOUNDBUFFER b = 0;
	void *p1, *p2; DWORD b1, b2;

	h = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (h == INVALID_HANDLE_VALUE) return 0;
	fsz = GetFileSize(h, NULL);
	if (fsz < 44 || fsz > 8u * 1024 * 1024) { CloseHandle(h); return 0; }
	fb = (BYTE *)malloc(fsz);
	if (!fb) { CloseHandle(h); return 0; }
	ReadFile(h, fb, fsz, &rd, NULL); CloseHandle(h);
	if (rd < 12 || memcmp(fb, "RIFF", 4) || memcmp(fb + 8, "WAVE", 4)) { free(fb); return 0; }

	for (off = 12; off + 8 <= rd; ) {                 /* walk chunks for fmt + data */
		DWORD sz = *(DWORD *)(fb + off + 4);
		if      (!memcmp(fb + off, "fmt ", 4)) fmt  = fb + off + 8;
		else if (!memcmp(fb + off, "data", 4)) { data = fb + off + 8; datasz = sz; }
		off += 8 + sz + (sz & 1);                     /* chunks are word-aligned */
	}
	if (!fmt || !data || !datasz || datasz > fsz) { free(fb); return 0; }

	memset(&desc, 0, sizeof(desc));
	desc.dwSize = sizeof(desc);
	desc.dwFlags = DSBCAPS_CTRLVOLUME;
	desc.dwBufferBytes = datasz;
	desc.lpwfxFormat = (WAVEFORMATEX *)fmt;           /* fmt chunk == WAVEFORMATEX (+ADPCM extra) */
	desc.lpMixBins = NULL;
	if (FAILED(IDirectSound_CreateSoundBuffer(g_gds, &desc, &b, NULL))) { free(fb); return 0; }

	if (SUCCEEDED(IDirectSoundBuffer_Lock(b, 0, datasz, &p1, &b1, &p2, &b2, 0))) {
		if (p1) memcpy(p1, data, b1);
		if (p2) memcpy(p2, data + b1, b2);
		IDirectSoundBuffer_Unlock(b, p1, b1, p2, b2);
	}
	free(fb);
	return b;
}

void xbox_gui_audio_init(void)
{
	if (g_gds) return;
	if (FAILED(DirectSoundCreate(NULL, &g_gds, NULL))) { g_gds = 0; return; }
	g_sfx[0] = load_wav("D:\\gui\\menu_move.wav");
	g_sfx[1] = load_wav("D:\\gui\\menu_confirm.wav");
	g_sfx[2] = load_wav("D:\\gui\\menu_back.wav");
	g_amb    = load_wav("D:\\gui\\menu_ambientloop.wav");
	if (g_amb) {
		IDirectSoundBuffer_SetVolume(g_amb, -1000);   /* ambient sits under the SFX */
		IDirectSoundBuffer_Play(g_amb, 0, 0, DSBPLAY_LOOPING);
	}
}

void xbox_gui_audio_sfx(int id)
{
	if (!g_gds || id < 0 || id > 2 || !g_sfx[id]) return;
	IDirectSoundBuffer_SetCurrentPosition(g_sfx[id], 0);   /* retrigger from the start */
	IDirectSoundBuffer_Play(g_sfx[id], 0, 0, 0);
}

void xbox_gui_audio_pump(void)
{
	if (g_gds) DirectSoundDoWork();                        /* advance the Xbox mixer */
}

void xbox_gui_audio_shutdown(void)
{
	int i;
	if (!g_gds) return;
	if (g_amb) { IDirectSoundBuffer_Stop(g_amb); IDirectSoundBuffer_Release(g_amb); g_amb = 0; }
	for (i = 0; i < 3; i++)
		if (g_sfx[i]) { IDirectSoundBuffer_Stop(g_sfx[i]); IDirectSoundBuffer_Release(g_sfx[i]); g_sfx[i] = 0; }
	IDirectSound_Release(g_gds); g_gds = 0;
}
