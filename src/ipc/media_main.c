#include "apps/media/media.h"
#include "ipc/helper.h"

int main(void) { return vt_helper_run(&vt_media_ops, 2); }
