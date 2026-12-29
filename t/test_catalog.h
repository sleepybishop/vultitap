#ifndef VULTITAP_TEST_CATALOG_H
#define VULTITAP_TEST_CATALOG_H

#include "host/session.h"
#include "pattern.h"
#include "platform/platform.h"

#include <limits.h>
#include <string.h>

static const vt_catalog_entry vt_test_catalog[] = {
    {"dual-pad",
     &vt_pattern_ops,
     {.width = 256, .height = 224, .config_text = "layout=dual-pad\n"}},
    {"quad-pad",
     &vt_pattern_ops,
     {.width = 256, .height = 224, .config_text = "layout=quad-pad\n"}},
};

static const size_t vt_test_catalog_count =
    sizeof(vt_test_catalog) / sizeof(*vt_test_catalog);

static inline const char *vt_test_pattern_helper(char buf[PATH_MAX]) {
  static const char name[] = "vultitap-pattern";
  if (!vt_executable_path(buf, PATH_MAX)) {
    return NULL;
  }
  char *base = strrchr(buf, '/');
  if (!base || (size_t)(base + 1 - buf) + sizeof(name) > PATH_MAX) {
    return NULL;
  }
  memcpy(base + 1, name, sizeof(name));
  return buf;
}

#endif
