#ifndef VULTITAP_IPC_HELPER_H
#define VULTITAP_IPC_HELPER_H

#include "apps/app.h"

/* run an out-of-process app over UDS v2 (fds 3 control, 4 media);
 * returns EXIT_SUCCESS (0) on clean close or EXIT_FAILURE (1) on error */
int vt_helper_run(const vt_app_ops_v1 *ops, uint32_t adapter_id);

/* parse newline-delimited key=value pairs and command tokens from
 * vt_config.config_text */
bool vt_app_config_get(const char *config_text, const char *key, char *out,
                       size_t capacity);
bool vt_app_config_bool(const char *config_text, const char *key,
                        bool fallback);
bool vt_app_config_u32(const char *config_text, const char *key, uint32_t *out);
bool vt_app_config_u64(const char *config_text, const char *key, uint64_t *out);
bool vt_app_config_has_word(const char *config_text, const char *word);

/* resolve a read-only file relative to the app bundle root (parent of bin/
 * for .vtap bundles, or the executable directory otherwise); returns true
 * only when the path stays inside the bundle and is readable */
bool vt_app_bundle_path(const char *rel_path, char *out, size_t capacity);

#endif
