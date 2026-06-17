/*
 * zstd.h - minimal Zstandard shim for the RXDK build.
 *
 * libchdr references zstd for the (newer, non-default) CHD `cdzs`/`cdzstd`
 * codecs. PS1 CHDs from redump use cdlz/cdzl/cdfl, so zstd is effectively never
 * present in our discs. These stubs let libchdr compile; if a zstd-compressed
 * CHD is ever opened, codec init fails cleanly (createDStream -> NULL) and the
 * extractor reports the disc as unsupported rather than crashing.
 *
 * Drop in the real zstd later (single-file amalgamation) to gain cdzs support.
 */
#ifndef ZSTD_SHIM_H
#define ZSTD_SHIM_H

#include <stddef.h>

typedef struct ZSTD_DStream_s ZSTD_DStream;
typedef struct { const void *src; size_t size; size_t pos; } ZSTD_inBuffer;
typedef struct { void *dst;       size_t size; size_t pos; } ZSTD_outBuffer;

ZSTD_DStream *ZSTD_createDStream(void);
size_t        ZSTD_initDStream(ZSTD_DStream *zds);
size_t        ZSTD_decompressStream(ZSTD_DStream *zds, ZSTD_outBuffer *output, ZSTD_inBuffer *input);
size_t        ZSTD_freeDStream(ZSTD_DStream *zds);
unsigned      ZSTD_isError(size_t code);

#endif /* ZSTD_SHIM_H */
