#define __STDC_WANT_LIB_EXT1__ 1
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif

#include "platform/base.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool vt_random_bytes(void *buf, size_t size) {
  if (!buf && size) {
    return false;
  }
  if (size) {
    arc4random_buf(buf, size);
  }
  return true;
}

void vt_secure_zero(void *buf, size_t size) {
  if (buf && size) {
    (void)memset_s(buf, size, 0, size);
  }
}

bool vt_config_path(char *buf, size_t cap, const char *filename) {
  if (!buf || !cap || !filename || !*filename) {
    return false;
  }
  const char *xdg = getenv("XDG_CONFIG_HOME");
  int written;
  if (xdg && xdg[0] == '/') {
    written = snprintf(buf, cap, "%s/vultitap/%s", xdg, filename);
  } else {
    const char *home = getenv("HOME");
    if (!home || !*home) {
      return false;
    }
    written = snprintf(buf, cap, "%s/Library/Application Support/Vultitap/%s",
                       home, filename);
  }
  return written > 0 && (size_t)written < cap;
}
