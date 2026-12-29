#ifndef VULTITAP_LAUNCHER_JSON_READ_H
#define VULTITAP_LAUNCHER_JSON_READ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* extract a top-level string field from a JSON object */
bool vt_json_get_string(const char *obj, const char *key, char *out,
                        size_t cap);

/* extract a top-level boolean field from a JSON object */
bool vt_json_get_bool(const char *obj, const char *key, bool *out);

/* extract a top-level unsigned integer field from a JSON object */
bool vt_json_get_u64(const char *obj, const char *key, uint64_t *out);

/* copy a top-level nested JSON object value into out */
bool vt_json_get_object(const char *obj, const char *key, char *out,
                        size_t cap);

/* find the first object inside top-level array_key whose match_key string
 * equals match_val, copying that element object into out */
bool vt_json_array_find_object(const char *obj, const char *array_key,
                               const char *match_key, const char *match_val,
                               char *out, size_t cap);

#endif
