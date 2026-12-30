#ifndef VT_ADMIN_PUSH_APP_H
#define VT_ADMIN_PUSH_APP_H

#include "qlinq.h"

#include <stdbool.h>
#include <stdint.h>

/* Optional approval runs after hashing and before sending the same open file.
 */
typedef bool (*vt_upload_approval)(void *context, const char *sha,
                                   uint64_t bytes);
int vt_admin_push_app(const qlinq_endpoint_config_t *, const char *app,
                      const char *path, vt_upload_approval approve,
                      void *context);

#endif
