#include "platform/ini.h"
#include "platform/file.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

char *vt_trim_ws(char *s) {
  if (!s) {
    return s;
  }
  while (*s && isspace((unsigned char)*s)) {
    s++;
  }
  size_t len = strlen(s);
  while (len && isspace((unsigned char)s[len - 1])) {
    s[--len] = '\0';
  }
  return s;
}

static bool parse_line(char *buf, unsigned line_no, char section[128],
                       vt_ini_fn cb, void *ctx) {
  char *line = vt_trim_ws(buf);
  if (!*line || *line == '#' || *line == ';') {
    return true;
  }
  if (*line == '[') {
    size_t slen = strlen(line);
    if (slen < 3 || line[slen - 1] != ']') {
      section[0] = '\0';
      return cb(ctx, line_no, VT_INI_BAD_SECTION, section, line, NULL);
    }
    line[slen - 1] = '\0';
    char *name = vt_trim_ws(line + 1);
    if (!*name || strlen(name) >= 128) {
      section[0] = '\0';
      return cb(ctx, line_no, VT_INI_BAD_SECTION, section, name, NULL);
    }
    memcpy(section, name, strlen(name) + 1);
    return cb(ctx, line_no, VT_INI_SECTION, section, section, NULL);
  }
  char *eq = strchr(line, '=');
  if (!eq) {
    return cb(ctx, line_no, VT_INI_BAD_LINE, section, line, NULL);
  }
  *eq = '\0';
  char *key = vt_trim_ws(line);
  char *val = vt_trim_ws(eq + 1);
  if (!*key) {
    return cb(ctx, line_no, VT_INI_BAD_LINE, section, key, val);
  }
  return cb(ctx, line_no, VT_INI_KV, section, key, val);
}

bool vt_ini_parse(const char *text, vt_ini_fn cb, void *ctx) {
  if (!cb) {
    return false;
  }
  const char *p = text ? text : "";
  char section[128] = {0};
  unsigned line_no = 0;
  while (*p) {
    line_no++;
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    const char *start = p;
    p = nl ? nl + 1 : p + len;
    if (len >= VT_INI_LINE_MAX) {
      if (!cb(ctx, line_no, VT_INI_LINE_TOO_LONG, section, NULL, NULL)) {
        return false;
      }
      continue;
    }
    char buf[VT_INI_LINE_MAX];
    memcpy(buf, start, len);
    buf[len] = '\0';
    if (!parse_line(buf, line_no, section, cb, ctx)) {
      return false;
    }
  }
  return true;
}

bool vt_ini_parse_file(const char *path, size_t max_bytes, vt_ini_fn cb,
                       void *ctx, int *err_no) {
  if (err_no) {
    *err_no = 0;
  }
  if (!path || !*path || !cb) {
    if (err_no) {
      *err_no = EINVAL;
    }
    return false;
  }
  errno = 0;
  FILE *f =
      vt_file_open_read(path, max_bytes ? max_bytes : 256 * 1024, true, NULL);
  if (!f) {
    if (err_no) {
      *err_no = errno ? errno : EINVAL;
    }
    return false;
  }
  char section[128] = {0};
  char buf[VT_INI_LINE_MAX];
  unsigned line_no = 0;
  bool ok = true;
  while (fgets(buf, sizeof(buf), f)) {
    line_no++;
    size_t len = strlen(buf);
    if (len == sizeof(buf) - 1 && buf[len - 1] != '\n') {
      int ch;
      while ((ch = fgetc(f)) != EOF && ch != '\n') {
      }
      if (!cb(ctx, line_no, VT_INI_LINE_TOO_LONG, section, NULL, NULL)) {
        ok = false;
        break;
      }
      continue;
    }
    if (!parse_line(buf, line_no, section, cb, ctx)) {
      ok = false;
      break;
    }
  }
  bool read_err = ferror(f) != 0;
  if (fclose(f) != 0 || read_err) {
    if (err_no && ok) {
      *err_no = EIO;
    }
    return false;
  }
  return ok;
}
