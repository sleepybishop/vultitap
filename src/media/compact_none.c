#include "media/compact.h"

bool vt_compact_available(void) { return false; }

size_t vt_compact_encode(vt_compact_encoder **encoder, uint8_t *dst, size_t cap,
                         const uint8_t *src, size_t size) {
  (void)encoder;
  (void)dst;
  (void)cap;
  (void)src;
  (void)size;
  return 0;
}

void vt_compact_close(vt_compact_encoder *encoder) { (void)encoder; }

bool vt_compact_decode(uint8_t *dst, size_t expected, const uint8_t *src,
                       size_t size) {
  (void)dst;
  (void)expected;
  (void)src;
  (void)size;
  return false;
}

size_t vt_compact_decode_bound(uint8_t *dst, size_t cap, const uint8_t *src,
                               size_t size) {
  (void)dst;
  (void)cap;
  (void)src;
  (void)size;
  return 0;
}
