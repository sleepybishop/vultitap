#define _POSIX_C_SOURCE 200809L

#include "launcher/json_read.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static const char *skip_ws(const char *p) {
  while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
    p++;
  }
  return p;
}

static const char *parse_string(const char *p, char *out, size_t cap,
                                bool *ok) {
  *ok = false;
  if (!p || *p != '"') {
    return NULL;
  }
  p++;
  size_t len = 0;
  if (out && cap) {
    out[0] = '\0';
  }
  while (*p && *p != '"') {
    char c = *p++;
    if (c == '\\') {
      if (!*p) {
        return NULL;
      }
      char esc = *p++;
      switch (esc) {
      case '"':
      case '\\':
      case '/':
        c = esc;
        break;
      case 'b':
        c = '\b';
        break;
      case 'f':
        c = '\f';
        break;
      case 'n':
        c = '\n';
        break;
      case 'r':
        c = '\r';
        break;
      case 't':
        c = '\t';
        break;
      case 'u': {
        unsigned val = 0;
        for (int i = 0; i < 4; i++) {
          if (!isxdigit((unsigned char)p[i])) {
            return NULL;
          }
          char h = p[i];
          val = (val << 4) | (unsigned)(h >= '0' && h <= '9'   ? h - '0'
                                        : h >= 'a' && h <= 'f' ? 10 + h - 'a'
                                                               : 10 + h - 'A');
        }
        p += 4;
        c = (val >= 0x20 && val < 0x7f) ? (char)val : '?';
        break;
      }
      default:
        return NULL;
      }
    }
    if (out && cap) {
      if (len + 1 >= cap) {
        return NULL;
      }
      out[len++] = c;
    }
  }
  if (*p != '"') {
    return NULL;
  }
  if (out && cap) {
    out[len] = '\0';
  }
  *ok = true;
  return p + 1;
}

static const char *skip_value(const char *p) {
  p = skip_ws(p);
  if (!p || !*p) {
    return NULL;
  }
  if (*p == '"') {
    bool ok = false;
    return parse_string(p, NULL, 0, &ok);
  }
  if (*p == '{' || *p == '[') {
    char open = *p;
    char close = open == '{' ? '}' : ']';
    int depth = 1;
    p++;
    while (*p && depth > 0) {
      if (*p == '"') {
        bool ok = false;
        p = parse_string(p, NULL, 0, &ok);
        if (!ok) {
          return NULL;
        }
        continue;
      }
      if (*p == open) {
        depth++;
      } else if (*p == close) {
        depth--;
      }
      p++;
    }
    return depth == 0 ? p : NULL;
  }
  while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' &&
         *p != '\r' && *p != '\n') {
    p++;
  }
  return p;
}

static const char *find_value(const char *obj, const char *key) {
  if (!obj || !key || !*key) {
    return NULL;
  }
  const char *p = skip_ws(obj);
  if (!p || *p != '{') {
    return NULL;
  }
  p = skip_ws(p + 1);
  while (p && *p && *p != '}') {
    char name[128];
    bool ok = false;
    p = parse_string(p, name, sizeof(name), &ok);
    if (!ok) {
      return NULL;
    }
    p = skip_ws(p);
    if (!p || *p != ':') {
      return NULL;
    }
    p = skip_ws(p + 1);
    if (!strcmp(name, key)) {
      return p;
    }
    p = skip_value(p);
    if (!p) {
      return NULL;
    }
    p = skip_ws(p);
    if (*p == ',') {
      p = skip_ws(p + 1);
    } else if (*p != '}') {
      return NULL;
    }
  }
  return NULL;
}

bool vt_json_get_string(const char *obj, const char *key, char *out,
                        size_t cap) {
  if (!out || !cap) {
    return false;
  }
  out[0] = '\0';
  const char *v = find_value(obj, key);
  if (!v || *v != '"') {
    return false;
  }
  bool ok = false;
  (void)parse_string(v, out, cap, &ok);
  if (!ok) {
    out[0] = '\0';
  }
  return ok;
}

bool vt_json_get_bool(const char *obj, const char *key, bool *out) {
  if (!out) {
    return false;
  }
  const char *v = find_value(obj, key);
  if (!v) {
    return false;
  }
  if (!strncmp(v, "true", 4) &&
      (!v[4] || v[4] == ',' || v[4] == '}' || isspace((unsigned char)v[4]))) {
    *out = true;
    return true;
  }
  if (!strncmp(v, "false", 5) &&
      (!v[5] || v[5] == ',' || v[5] == '}' || isspace((unsigned char)v[5]))) {
    *out = false;
    return true;
  }
  return false;
}

bool vt_json_get_u64(const char *obj, const char *key, uint64_t *out) {
  if (!out) {
    return false;
  }
  const char *v = find_value(obj, key);
  if (!v || !isdigit((unsigned char)*v)) {
    return false;
  }
  errno = 0;
  char *end = NULL;
  unsigned long long val = strtoull(v, &end, 10);
  if (errno != 0 || !end || end == v) {
    return false;
  }
  if (*end && *end != ',' && *end != '}' && !isspace((unsigned char)*end)) {
    return false;
  }
  *out = (uint64_t)val;
  return true;
}

bool vt_json_get_object(const char *obj, const char *key, char *out,
                        size_t cap) {
  if (!out || !cap) {
    return false;
  }
  out[0] = '\0';
  const char *v = find_value(obj, key);
  if (!v || *v != '{') {
    return false;
  }
  const char *end = skip_value(v);
  if (!end) {
    return false;
  }
  size_t len = (size_t)(end - v);
  if (len + 1 > cap) {
    return false;
  }
  memcpy(out, v, len);
  out[len] = '\0';
  return true;
}

bool vt_json_array_find_object(const char *obj, const char *array_key,
                               const char *match_key, const char *match_val,
                               char *out, size_t cap) {
  if (!out || !cap || !match_key || !match_val) {
    return false;
  }
  out[0] = '\0';
  const char *v = find_value(obj, array_key);
  if (!v || *v != '[') {
    return false;
  }
  const char *p = skip_ws(v + 1);
  while (p && *p && *p != ']') {
    const char *elem = p;
    const char *end = skip_value(p);
    if (!end) {
      return false;
    }
    if (*elem == '{') {
      size_t len = (size_t)(end - elem);
      if (len + 1 <= cap) {
        memcpy(out, elem, len);
        out[len] = '\0';
        char got[256];
        if (vt_json_get_string(out, match_key, got, sizeof(got)) &&
            !strcmp(got, match_val)) {
          return true;
        }
        out[0] = '\0';
      }
    }
    p = skip_ws(end);
    if (*p == ',') {
      p = skip_ws(p + 1);
    } else if (*p != ']') {
      return false;
    }
  }
  return false;
}
