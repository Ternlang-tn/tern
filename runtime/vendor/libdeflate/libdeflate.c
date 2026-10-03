// libdeflate, one file: every library source, so the compiler builds it as one object (see
// README.md). The compressor and decompressor each define BITBUF_NBITS their own way.
#include "lib/utils.c"
#include "lib/arm/cpu_features.c"
#include "lib/x86/cpu_features.c"
#include "lib/adler32.c"
#include "lib/crc32.c"
#include "lib/deflate_compress.c"
#undef BITBUF_NBITS
#include "lib/deflate_decompress.c"
#include "lib/gzip_compress.c"
#include "lib/gzip_decompress.c"
#include "lib/zlib_compress.c"
#include "lib/zlib_decompress.c"
