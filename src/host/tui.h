#ifndef VULTITAP_HOST_TUI_H
#define VULTITAP_HOST_TUI_H

#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "host/session.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct vt_host_tui vt_host_tui;

typedef struct {
  vt_session *session;
  const struct vt_catalog_store *catalog;
  vt_net_host *network;
  vt_invites *invites;
  const char *address;
  const char *bind_address;
  uint16_t port;
  bool invite_mode;
  void (*on_select_started)(void *context, const char *app_id,
                            const char *observer_override);
  bool (*start_checkpoint)(void *context, const char *path, bool load);
  void *context;
} vt_host_tui_config;

vt_host_tui *vt_host_tui_open(const vt_host_tui_config *config);
void vt_host_tui_close(vt_host_tui *);
void vt_host_tui_toast(vt_host_tui *, bool error, const char *message);
/* process available stdin bytes; returns false when operator requests stop */
bool vt_host_tui_input(vt_host_tui *, uint64_t now_ns);
/* redraw if dirty or periodic refresh is due; returns next redraw wake in ns */
uint64_t vt_host_tui_draw(vt_host_tui *, uint64_t now_ns);

#endif
