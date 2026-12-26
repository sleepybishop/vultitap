#ifndef VULTITAP_IPC_HELPER_H
#define VULTITAP_IPC_HELPER_H

#include "apps/app.h"

/* run an out-of-process app over UDS v2 (fds 3 control, 4 media);
 * returns EXIT_SUCCESS (0) on clean close or EXIT_FAILURE (1) on error */
int vt_helper_run(const vt_app_ops_v1 *ops, uint32_t adapter_id);

/* parse newline-delimited key=value pairs from vt_config.config_text */
bool vt_app_config_get(const char *config_text, const char *key, char *out,
                       size_t capacity);
bool vt_app_config_bool(const char *config_text, const char *key,
                        bool fallback);
bool vt_app_config_u32(const char *config_text, const char *key, uint32_t *out);

#endif
