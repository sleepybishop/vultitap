#define _GNU_SOURCE

#include "platform/base.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>

bool vt_random_bytes(void *buf, size_t size) {
  if (!buf && size) {
    return false;
  }
  unsigned char *bytes = buf;
  size_t filled = 0;
  while (filled < size) {
    ssize_t count = getrandom(bytes + filled, size - filled, 0);
    if (count > 0) {
      filled += (size_t)count;
    } else if (count < 0 && errno != EINTR) {
      return false;
    }
  }
  return true;
}

void vt_secure_zero(void *buf, size_t size) {
  if (buf && size) {
    explicit_bzero(buf, size);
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
    written = snprintf(buf, cap, "%s/.config/vultitap/%s", home, filename);
  }
  return written > 0 && (size_t)written < cap;
}
