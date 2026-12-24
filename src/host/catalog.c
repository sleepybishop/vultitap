#include "host/session.h"
#include "apps/pattern/pattern.h"

const vt_catalog_entry vt_builtin_catalog[] = {
    {"dual-pad", &vt_pattern_ops, {256, 224, VT_LAYOUT_DUAL_PAD}},
    {"keyboard-pointer", &vt_pattern_ops, {256, 224, VT_LAYOUT_KEYBOARD_POINTER}},
};

const size_t vt_builtin_catalog_count = sizeof(vt_builtin_catalog) / sizeof(*vt_builtin_catalog);
