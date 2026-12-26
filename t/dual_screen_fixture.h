#ifndef VULTITAP_TEST_DUAL_SCREEN_FIXTURE_H
#define VULTITAP_TEST_DUAL_SCREEN_FIXTURE_H

#include "apps/app.h"
#include <stdatomic.h>

typedef struct {
  atomic_bool pause_bottom;
} vt_dual_fixture_config;

extern const vt_app_ops_v1 vt_dual_fixture_ops;

#endif
