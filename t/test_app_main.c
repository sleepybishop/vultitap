#include "ipc/helper.h"
#include "test_app.h"

int main(void) { return vt_helper_run(&vt_test_app_ops, 1); }
