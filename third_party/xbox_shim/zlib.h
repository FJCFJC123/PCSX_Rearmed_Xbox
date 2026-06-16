#ifndef _XBOX_SHIM_ZLIB_H
#define _XBOX_SHIM_ZLIB_H
/*
 * Minimal <zlib.h> shim for the Xbox/RXDK build. PCSX's HLE BIOS uses
 * uncompress() only to decompress the built-in Japanese fonts (cosmetic).
 * Save-states / compressed disc images would need real zlib later; for the
 * PS-EXE-boot milestone a stub (in the PCSX glue) is sufficient.
 */
typedef unsigned char  Bytef;
typedef unsigned long  uLong;
typedef unsigned long  uLongf;

#define Z_OK            0
#define Z_DATA_ERROR  (-3)
#define Z_NULL          0
#define Z_NO_FLUSH      0

int uncompress(Bytef *dest, uLongf *destLen, const Bytef *source, uLong sourceLen);

/* inflate API: cdriso.c references it for compressed .Z disc images, which we
 * don't use (plain .bin/.cue). Declared so cdriso compiles; stubbed at link
 * (the compressed read path is never selected for an uncompressed image). */
typedef unsigned int uInt;
typedef struct z_stream_s {
	unsigned char *next_in;  uInt avail_in;  uLong total_in;
	unsigned char *next_out; uInt avail_out; uLong total_out;
	char *msg; void *state;
	void *(*zalloc)(void *, uInt, uInt);
	void  (*zfree)(void *, void *);
	void *opaque;
	int data_type; uLong adler; uLong reserved;
} z_stream;
int inflateInit2(z_stream *strm, int windowBits);
int inflateReset(z_stream *strm);
int inflate(z_stream *strm, int flush);
int inflateEnd(z_stream *strm);

/* gzip stream API (used by PCSX save-states; stubbed for now). */
typedef void *gzFile;
gzFile gzopen(const char *path, const char *mode);
int    gzread(gzFile file, void *buf, unsigned len);
int    gzwrite(gzFile file, const void *buf, unsigned len);
int    gzclose(gzFile file);
long   gzseek(gzFile file, long offset, int whence);

#endif /* _XBOX_SHIM_ZLIB_H */
