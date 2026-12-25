#ifndef VULTITAP_NDS_H
#define VULTITAP_NDS_H

#include "apps/app.h"
#include <stdatomic.h>

/* optional vt_config.options; worker logs paths to stderr while host
 * consumes these notices on the UI thread after each transition */
enum {
  VT_NDS_SAVE_UNAVAILABLE = 1,
  VT_NDS_SAVE_RECOVERED = 2,
  VT_NDS_SAVE_FAILED = 4,
};
typedef struct {
  atomic_uint notices;
} vt_nds_status;

extern const vt_app_ops_v1 vt_nds_ops;

#endif
