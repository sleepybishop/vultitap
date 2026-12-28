#ifndef VULTITAP_PLATFORM_JSON_H
#define VULTITAP_PLATFORM_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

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

static inline bool vt_json_fputs(FILE *stream, const char *s) {
  if (!stream || fputc('"', stream) == EOF) {
    return false;
  }
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
    char esc[7];
    size_t n = vt_json_escape_byte(*p, esc);
    if (fwrite(esc, 1, n, stream) != n) {
      return false;
    }
  }
  return fputc('"', stream) != EOF;
}

#endif
