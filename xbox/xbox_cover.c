/*
 * xbox_cover.c - PNG/JPG cover decoding for the GUI.
 *
 * RXDK's D3DX decodes cover images to a black texture, and stb_image's PNG
 * decoder hangs on this RXDK/Pentium-III target, so we decode ourselves:
 * Win32-read the file into memory, then PNG via lodepng / JPG+BMP via stb_image
 * -> RGBA. The GUI builds a linear texture from that (the same path the blade
 * art uses, which renders correctly).
 */
#include <xtl.h>
#include <stdlib.h>

/* lodepng (compiled as C in third_party/lodepng/lodepng.c) -- RGBA8, malloc'd out */
extern unsigned lodepng_decode32(unsigned char **out, unsigned *w, unsigned *h,
                                 const unsigned char *in, size_t insize);

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO            /* RXDK can't fopen disc files; we feed memory */
#define STBI_NO_SIMD             /* Xbox CPU is Pentium III: SSE only, NO SSE2 */
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#define STBI_ASSERT(x) ((void)0)
#include "stb_image.h"   /* third_party\stb is on the include path */

/* Decode an image file to a tightly-packed RGBA buffer (w*h*4). Returns the buffer
 * (free with xbox_cover_free) + dimensions, or NULL on failure. */
unsigned char *xbox_cover_decode(const char *path, int *w, int *h)
{
	HANDLE f;
	DWORD sz, rd = 0;
	unsigned char *fb, *px;
	int n = 0;

	f = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (f == INVALID_HANDLE_VALUE) return 0;
	sz = GetFileSize(f, NULL);
	if (sz == 0 || sz > 32u * 1024 * 1024) { CloseHandle(f); return 0; }
	fb = (unsigned char *)malloc(sz);
	if (!fb) { CloseHandle(f); return 0; }
	if (!ReadFile(f, fb, sz, &rd, NULL)) { free(fb); CloseHandle(f); return 0; }
	CloseHandle(f);

	/* PNG -> lodepng (stb's PNG decoder hangs on this RXDK/CPU); else stb (JPG/BMP) */
	if (rd >= 8 && fb[0] == 0x89 && fb[1] == 'P' && fb[2] == 'N' && fb[3] == 'G') {
		unsigned uw = 0, uh = 0, err;
		px = 0;
		err = lodepng_decode32(&px, &uw, &uh, fb, (size_t)rd);
		if (err) { if (px) { free(px); px = 0; } }
		else { *w = (int)uw; *h = (int)uh; }
	} else {
		px = stbi_load_from_memory(fb, (int)rd, w, h, &n, 4);   /* force RGBA */
	}
	free(fb);
	return px;
}

void xbox_cover_free(unsigned char *px)
{
	if (px) free(px);   /* lodepng + stb both malloc; stbi_image_free == free */
}
