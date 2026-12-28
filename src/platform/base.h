#ifndef VULTITAP_PLATFORM_BASE_H
#define VULTITAP_PLATFORM_BASE_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

static inline bool vt_str_copy(char *dst, size_t cap, const char *src) {
  if (!dst || !cap) {
    return false;
  }
  if (!src) {
    dst[0] = '\0';
    return false;
  }
  size_t len = strlen(src);
  if (len >= cap) {
    memmove(dst, src, cap - 1);
    dst[cap - 1] = '\0';
    return false;
  }
  memmove(dst, src, len + 1);
  return true;
}

bool vt_random_bytes(void *buf, size_t size);
void vt_secure_zero(void *buf, size_t size);
bool vt_config_path(char *buf, size_t cap, const char *filename);

#endif
