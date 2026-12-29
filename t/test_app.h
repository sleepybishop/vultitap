#ifndef VULTITAP_TEST_APP_H
#define VULTITAP_TEST_APP_H

#include "apps/app.h"
#include <stdatomic.h>

enum { VT_TEST_STREAMS_WIDTH = 8, VT_TEST_STREAMS_HEIGHT = 4 };

typedef struct {
  atomic_bool pause_bottom;
} vt_test_dual_config;

extern const vt_app_ops_v1 vt_test_app_ops;

#endif
