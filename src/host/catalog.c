#include "apps/pattern/pattern.h"
#include "host/session.h"
#include "ipc/adapter.h"

const vt_catalog_entry vt_builtin_catalog[] = {
    {"dual-pad",
     &vt_pattern_ops,
     {.width = 256, .height = 224, .layout = VT_LAYOUT_DUAL_PAD}},
    {"keyboard-pointer",
     &vt_pattern_ops,
     {.width = 256, .height = 224, .layout = VT_LAYOUT_KEYBOARD_POINTER}},
    {"pattern-uds",
     &vt_uds_ops,
     {.width = 256, .height = 224, .layout = VT_LAYOUT_DUAL_PAD}},
    {"keyboard-pointer-uds",
     &vt_uds_ops,
     {.width = 256, .height = 224, .layout = VT_LAYOUT_KEYBOARD_POINTER}},
    {"quad-pad",
     &vt_pattern_ops,
     {.width = 256, .height = 224, .layout = VT_LAYOUT_QUAD_PAD}},
};

const size_t vt_builtin_catalog_count =
    sizeof(vt_builtin_catalog) / sizeof(*vt_builtin_catalog);
