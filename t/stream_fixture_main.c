#include "ipc/helper.h"
#include "stream_fixture.h"

int main(void) { return vt_helper_run(&vt_stream_fixture_ops, 2); }
