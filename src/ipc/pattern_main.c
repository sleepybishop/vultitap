#include "apps/pattern/pattern.h"
#include "ipc/helper.h"

int main(void) { return vt_helper_run(&vt_pattern_ops, 1); }
