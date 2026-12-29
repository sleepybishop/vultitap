#ifndef VULTITAP_PLATFORM_JSON_H
#define VULTITAP_PLATFORM_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* encode one byte for printable ASCII JSON output; returns 1, 2, or 6 */
static inline size_t vt_json_escape_byte(unsigned char c, char out[7]) {
  static const char hex[] = "0123456789abcdef";
  switch (c) {
  case '"':
    out[0] = '\\';
    out[1] = '"';
    return 2;
  case '\\':
    out[0] = '\\';
    out[1] = '\\';
    return 2;
  case '\b':
    out[0] = '\\';
    out[1] = 'b';
    return 2;
  case '\f':
    out[0] = '\\';
    out[1] = 'f';
    return 2;
  case '\n':
    out[0] = '\\';
    out[1] = 'n';
    return 2;
  case '\r':
    out[0] = '\\';
    out[1] = 'r';
    return 2;
  case '\t':
    out[0] = '\\';
    out[1] = 't';
    return 2;
  default:
    if (c < 0x20 || c >= 0x7f) {
      out[0] = '\\';
      out[1] = 'u';
      out[2] = '0';
      out[3] = '0';
      out[4] = hex[c >> 4];
      out[5] = hex[c & 0x0f];
      return 6;
    }
    out[0] = (char)c;
    return 1;
  }
}

/* encode next UTF-8 sequence from a NUL-terminated JSON string; returns 1..6 */
static inline size_t vt_json_escape_next(const unsigned char *p,
                                         size_t *consumed, char out[7]) {
  unsigned char b = p[0];
  if (b < 0x80) {
    *consumed = 1;
    return vt_json_escape_byte(b, out);
  }
  if (b >= 0xc2 && b <= 0xdf && (p[1] & 0xc0) == 0x80) {
    memcpy(out, p, 2);
    *consumed = 2;
    return 2;
  }
  if (b >= 0xe0 && b <= 0xef && (p[1] & 0xc0) == 0x80 &&
      (p[2] & 0xc0) == 0x80) {
    uint32_t cp = ((uint32_t)(b & 0x0f) << 12) |
                  ((uint32_t)(p[1] & 0x3f) << 6) | (p[2] & 0x3f);
    if (cp >= 0x800 && !(cp >= 0xd800 && cp <= 0xdfff)) {
      memcpy(out, p, 3);
      *consumed = 3;
      return 3;
    }
  }
  if (b >= 0xf0 && b <= 0xf4 && (p[1] & 0xc0) == 0x80 &&
      (p[2] & 0xc0) == 0x80 && (p[3] & 0xc0) == 0x80) {
    uint32_t cp = ((uint32_t)(b & 0x07) << 18) |
                  ((uint32_t)(p[1] & 0x3f) << 12) |
                  ((uint32_t)(p[2] & 0x3f) << 6) | (p[3] & 0x3f);
    if (cp >= 0x10000 && cp <= 0x10ffff) {
      memcpy(out, p, 4);
      *consumed = 4;
      return 4;
    }
  }
  memcpy(out, "\\ufffd", 6);
  *consumed = 1;
  return 6;
}

static inline bool vt_json_fputs(FILE *stream, const char *s) {
  if (!stream || fputc('"', stream) == EOF) {
    return false;
  }
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p;) {
    char esc[7];
    size_t consumed = 0;
    size_t n = vt_json_escape_next(p, &consumed, esc);
    if (fwrite(esc, 1, n, stream) != n) {
      return false;
    }
    p += consumed;
  }
  return fputc('"', stream) != EOF;
}

#endif
