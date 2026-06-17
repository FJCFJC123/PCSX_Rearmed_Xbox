/* zstd.h shim implementation - see zstd.h. All ops report failure so the zstd
 * CHD codec is effectively unsupported (never reached for cdlz/cdzl/cdfl discs). */
#include "zstd.h"

ZSTD_DStream *ZSTD_createDStream(void) { return 0; }
size_t ZSTD_initDStream(ZSTD_DStream *zds) { (void)zds; return (size_t)-1; }
size_t ZSTD_decompressStream(ZSTD_DStream *zds, ZSTD_outBuffer *o, ZSTD_inBuffer *i)
{ (void)zds; (void)o; (void)i; return (size_t)-1; }
size_t ZSTD_freeDStream(ZSTD_DStream *zds) { (void)zds; return 0; }
unsigned ZSTD_isError(size_t code) { (void)code; return 1; }
