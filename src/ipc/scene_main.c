#include "apps/scene/scene.h"
#include "ipc/helper.h"

int main(void) { return vt_helper_run(&vt_scene_ops, 3); }
