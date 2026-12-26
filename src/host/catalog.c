#include "apps/pattern/pattern.h"
#include "host/session.h"

#include <sys/stat.h>
#include <unistd.h>

bool vt_catalog_executable_available(const char *path) {
  struct stat st;
  return path && *path && stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
         access(path, X_OK) == 0;
}

const vt_catalog_entry vt_builtin_catalog[] = {
    {"dual-pad",
     &vt_pattern_ops,
     {.width = 256, .height = 224, .layout = VT_LAYOUT_DUAL_PAD}},
    {"quad-pad",
     &vt_pattern_ops,
     {.width = 256, .height = 224, .layout = VT_LAYOUT_QUAD_PAD}},
};

const size_t vt_builtin_catalog_count =
    sizeof(vt_builtin_catalog) / sizeof(*vt_builtin_catalog);
