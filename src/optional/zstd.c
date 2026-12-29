#include "media/compact.h"

#include <zstd.h>

bool vt_compact_available(void) { return true; }

size_t vt_compact_encode(vt_compact_encoder **encoder, uint8_t *dst, size_t cap,
                         const uint8_t *src, size_t size) {
  if (!encoder || !dst || !src) {
    return 0;
  }
  if (!*encoder) {
    *encoder = (vt_compact_encoder *)ZSTD_createCCtx();
    if (!*encoder)
      return 0;
  }
  size_t written =
      ZSTD_compressCCtx((ZSTD_CCtx *)*encoder, dst, cap, src, size, 1);
  return ZSTD_isError(written) ? 0 : written;
}

void vt_compact_close(vt_compact_encoder *encoder) {
  ZSTD_freeCCtx((ZSTD_CCtx *)encoder);
}

bool vt_compact_decode(uint8_t *dst, size_t expected, const uint8_t *src,
                       size_t size) {
  if (!dst || !src || !expected) {
    return false;
  }
  size_t decoded = ZSTD_decompress(dst, expected, src, size);
  return !ZSTD_isError(decoded) && decoded == expected;
}

size_t vt_compact_decode_bound(uint8_t *dst, size_t cap, const uint8_t *src,
                               size_t size) {
  if (!dst || !src || !cap) {
    return 0;
  }
  size_t decoded = ZSTD_decompress(dst, cap, src, size);
  return ZSTD_isError(decoded) ? 0 : decoded;
}
