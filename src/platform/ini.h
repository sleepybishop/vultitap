#ifndef VULTITAP_PLATFORM_INI_H
#define VULTITAP_PLATFORM_INI_H

#include <stdbool.h>
#include <stddef.h>

enum { VT_INI_LINE_MAX = 1024 };

typedef enum {
  VT_INI_SECTION = 1,
  VT_INI_KV,
  VT_INI_BAD_SECTION,
  VT_INI_BAD_LINE,
  VT_INI_LINE_TOO_LONG,
} vt_ini_event;

typedef bool (*vt_ini_fn)(void *ctx, unsigned line_no, vt_ini_event ev,
                          const char *section, const char *key,
                          const char *val);

/* trim leading and trailing ASCII whitespace in place */
char *vt_trim_ws(char *s);

/* parse INI text in memory; stops immediately when cb returns false */
bool vt_ini_parse(const char *text, vt_ini_fn cb, void *ctx);

/* parse an INI regular file (bounded by max_bytes); returns false if the
 * file could not be opened or if cb returned false. sets *err_no on open
 * failure (0 when cb aborted parsing). */
bool vt_ini_parse_file(const char *path, size_t max_bytes, vt_ini_fn cb,
                       void *ctx, int *err_no);

#endif
