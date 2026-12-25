#ifndef VULTITAP_ROVER_H
#define VULTITAP_ROVER_H

#include "apps/app.h"
#include <stdatomic.h>

/* borrowed through vt_config.options; zero enables all feeds */
typedef struct {
  atomic_int mode;
} vt_rover_config;

extern const vt_app_ops_v1 vt_rover_ops;
bool vt_rover_set_mode(vt_rover_config *, const char *mode);

#endif
