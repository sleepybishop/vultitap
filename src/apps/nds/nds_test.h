#ifndef VULTITAP_NDS_TEST_H
#define VULTITAP_NDS_TEST_H

#include "apps/app.h"

#include <stdatomic.h>

typedef struct {
  atomic_bool pause_bottom;
} vt_nds_test_config;

extern const vt_app_ops_v1 vt_nds_test_ops;

#endif
