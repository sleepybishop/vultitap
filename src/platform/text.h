#ifndef VULTITAP_PLATFORM_TEXT_H
#define VULTITAP_PLATFORM_TEXT_H

#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* split whitespace-delimited tokens in place, respecting single/double quotes
 */
static inline size_t vt_split_quoted_args(char *line, char *argv[],
                                          size_t max_args) {
  size_t argc = 0;
  char *p = line;
  while (*p && argc < max_args) {
    while (*p && isspace((unsigned char)*p)) {
      p++;
    }
    if (!*p) {
      break;
    }
    if (*p == '\'' || *p == '"') {
      char quote = *p++;
      char *dst = p;
      argv[argc++] = dst;
      while (*p && *p != quote) {
        if (quote == '"' && *p == '\\' && (p[1] == '"' || p[1] == '\\')) {
          p++;
        }
        *dst++ = *p++;
      }
      if (*p == quote) {
        p++;
      }
      *dst = '\0';
    } else {
      argv[argc++] = p;
      while (*p && !isspace((unsigned char)*p)) {
        p++;
      }
      if (*p) {
        *p++ = '\0';
      }
    }
  }
  return argc;
}

/* strict UTF-8 text without embedded NUL bytes */
static inline bool vt_utf8_text_valid(const uint8_t *s, size_t n) {
  size_t i = 0;
  while (i < n) {
    uint8_t b = s[i];
    if (b == 0) {
      return false;
    }
    if (b < 0x80) {
      i++;
    } else if (b >= 0xc2 && b <= 0xdf) {
      if (i + 1 >= n || (s[i + 1] & 0xc0) != 0x80) {
        return false;
      }
      i += 2;
    } else if (b >= 0xe0 && b <= 0xef) {
      if (i + 2 >= n || (s[i + 1] & 0xc0) != 0x80 ||
          (s[i + 2] & 0xc0) != 0x80) {
        return false;
      }
      uint32_t cp = ((uint32_t)(b & 0x0f) << 12) |
                    ((uint32_t)(s[i + 1] & 0x3f) << 6) | (s[i + 2] & 0x3f);
      if (cp < 0x800 || (cp >= 0xd800 && cp <= 0xdfff)) {
        return false;
      }
      i += 3;
    } else if (b >= 0xf0 && b <= 0xf4) {
      if (i + 3 >= n || (s[i + 1] & 0xc0) != 0x80 ||
          (s[i + 2] & 0xc0) != 0x80 || (s[i + 3] & 0xc0) != 0x80) {
        return false;
      }
      uint32_t cp = ((uint32_t)(b & 0x07) << 18) |
                    ((uint32_t)(s[i + 1] & 0x3f) << 12) |
                    ((uint32_t)(s[i + 2] & 0x3f) << 6) | (s[i + 3] & 0x3f);
      if (cp < 0x10000 || cp > 0x10ffff) {
        return false;
      }
      i += 4;
    } else {
      return false;
    }
  }
  return true;
}

#endif
