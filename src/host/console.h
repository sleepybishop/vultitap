#ifndef VULTITAP_HOST_CONSOLE_H
#define VULTITAP_HOST_CONSOLE_H

#include "host/runtime.h"

#include <stdbool.h>

/* execute one interactive console line; returns false on stop/shutdown */
bool vt_host_console_run(vt_host_runtime *host, char *line);

#endif
