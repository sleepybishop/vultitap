#ifndef VULTITAP_PLATFORM_MP_JSON_H
#define VULTITAP_PLATFORM_MP_JSON_H

#include "cmsgpack.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static inline void vt_mp_add_str(cmsgpack *map, const char *key,
                                 const char *val) {
  (void)cmsgpack_add_string_to_map(map, key, val ? val : "");
}

/* attach a caller-owned byte slice as a JSON string (must outlive print) */
static inline void vt_mp_add_str_len(cmsgpack *map, const char *key,
                                     const uint8_t *data, size_t len) {
  cmsgpack *item = cmsgpack_create_nil();
  if (!item) {
    return;
  }
  item->type = CMSGPACK_STRING | CMSGPACK_REF;
  item->valuestring = (char *)(uintptr_t)data;
  item->valueuint = len;
  if (!cmsgpack_add_item_to_map(map, key, item)) {
    cmsgpack_delete(item);
  }
}

static inline void vt_mp_add_bool(cmsgpack *map, const char *key, bool val) {
  (void)cmsgpack_add_bool_to_map(map, key, val ? 1 : 0);
}

static inline void vt_mp_add_u64(cmsgpack *map, const char *key, uint64_t val) {
  (void)cmsgpack_add_uint_to_map(map, key, val);
}

static inline void vt_mp_add_i64(cmsgpack *map, const char *key, int64_t val) {
  (void)cmsgpack_add_int_to_map(map, key, val);
}

static inline cmsgpack *vt_mp_add_array(cmsgpack *map, const char *key) {
  return cmsgpack_add_array_to_map(map, key);
}

static inline cmsgpack *vt_mp_add_map(cmsgpack *map, const char *key) {
  return cmsgpack_add_map_to_map(map, key);
}

static inline bool vt_mp_print_json_line(FILE *out, cmsgpack *item) {
  char *text = cmsgpack_print_unformatted(item);
  if (!text) {
    return false;
  }
  bool ok = fputs(text, out) != EOF && fputc('\n', out) != EOF;
  cmsgpack_free(text);
  return ok;
}

static inline bool vt_mp_render_json(cmsgpack *item, char *dst, size_t cap) {
  if (!item || !dst || !cap) {
    return false;
  }
  char *text = cmsgpack_print_unformatted(item);
  if (!text) {
    return false;
  }
  size_t len = strlen(text);
  bool ok = len < cap;
  if (ok) {
    memcpy(dst, text, len + 1);
  }
  cmsgpack_free(text);
  return ok;
}

/* parse one bounded MsgPack map covering the entire input slice */
static inline cmsgpack *vt_mp_parse_map(const uint8_t *bytes, size_t len) {
  if (!bytes || !len) {
    return NULL;
  }
  const unsigned char *end = NULL;
  cmsgpack *m = cmsgpack_parse_bounded(bytes, len, 4096, &end);
  if (!m || end != bytes + len || !cmsgpack_is_map(m)) {
    cmsgpack_delete(m);
    return NULL;
  }
  return m;
}

static inline bool vt_mp_get_str(cmsgpack *map, const char *key, char *out,
                                 size_t cap) {
  if (!map || !key || !out || !cap) {
    return false;
  }
  cmsgpack *v = cmsgpack_get_map_item_case_sensitive(map, key);
  if (!cmsgpack_is_string(v) || !v->valuestring || v->valueuint >= cap) {
    return false;
  }
  memcpy(out, v->valuestring, (size_t)v->valueuint);
  out[v->valueuint] = '\0';
  return true;
}

static inline bool vt_mp_get_bool(cmsgpack *map, const char *key, bool *out) {
  if (!map || !key || !out) {
    return false;
  }
  cmsgpack *v = cmsgpack_get_map_item_case_sensitive(map, key);
  if (!cmsgpack_is_bool(v)) {
    return false;
  }
  *out = v->valueint != 0;
  return true;
}

static inline bool vt_mp_get_u64(cmsgpack *map, const char *key,
                                 uint64_t *out) {
  if (!map || !key || !out) {
    return false;
  }
  cmsgpack *v = cmsgpack_get_map_item_case_sensitive(map, key);
  return cmsgpack_get_uint(v, out) != 0;
}

static inline cmsgpack *vt_mp_get_map(cmsgpack *map, const char *key) {
  if (!map || !key) {
    return NULL;
  }
  cmsgpack *v = cmsgpack_get_map_item_case_sensitive(map, key);
  return cmsgpack_is_map(v) ? v : NULL;
}

static inline cmsgpack *vt_mp_array_find(cmsgpack *map, const char *array_key,
                                         const char *match_key,
                                         const char *match_val) {
  if (!map || !array_key || !match_key || !match_val) {
    return NULL;
  }
  cmsgpack *arr = cmsgpack_get_map_item_case_sensitive(map, array_key);
  if (!cmsgpack_is_array(arr)) {
    return NULL;
  }
  size_t need = strlen(match_val);
  for (cmsgpack *el = arr->child; el; el = el->next) {
    if (!cmsgpack_is_map(el)) {
      continue;
    }
    cmsgpack *k = cmsgpack_get_map_item_case_sensitive(el, match_key);
    if (cmsgpack_is_string(k) && k->valuestring && k->valueuint == need &&
        memcmp(k->valuestring, match_val, need) == 0) {
      return el;
    }
  }
  return NULL;
}

#endif
