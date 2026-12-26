#include "apps/rover.h"
#include "ipc/helper.h"

int main(void) { return vt_helper_run(&vt_rover_ops, 2); }
