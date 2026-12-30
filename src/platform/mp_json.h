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

#endif
