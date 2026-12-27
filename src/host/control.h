#ifndef VULTITAP_HOST_CONTROL_H
#define VULTITAP_HOST_CONTROL_H

#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "host/artifact.h"
#include "host/catalog_store.h"
#include "host/display.h"
#include "host/provision.h"
#include "host/session.h"

#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
  vt_session *session;
  vt_catalog_store *catalog;
  /* owner-maintained definitions, reloaded strictly for each remote deploy */
  vt_catalog_store *approved;
  vt_artifact_store *artifacts;
  const char *approved_path;
  vt_host_profile *profile;
  vt_net_host *network;
  vt_invites *invites;
  vt_operators *operators;
  vt_display_supervisor *display;
  bool (*start_checkpoint)(void *context, const char *path, bool load);
  void (*on_select_started)(void *context, const char *app_id,
                            const char *observer_override);
  void (*on_shutdown)(void *context);
  void *context;
  char last_notice[VT_NOTICE_MAX + 1];
  vt_notice_level last_notice_level;
} vt_control_env;

bool vt_control_load_approvals(vt_catalog_store *, const char *, char *,
                               size_t);

/* execute one typed management command and write a single-line JSON reply */
void vt_control_execute(vt_control_env *env, const char *command, char *reply,
                        size_t reply_cap);

/* paired QLINQ operators have session authority, never device ownership */
void vt_control_execute_operator(vt_control_env *env, const char *command,
                                 char *reply, size_t reply_cap);

/* private AF_UNIX local control socket server */
typedef struct vt_control_server vt_control_server;

vt_control_server *vt_control_server_open(const char *socket_path);
void vt_control_server_close(vt_control_server *);
size_t vt_control_server_fill_poll(const vt_control_server *,
                                   struct pollfd *fds, size_t cap);
void vt_control_server_service(vt_control_server *, vt_control_env *,
                               const struct pollfd *fds, size_t nfds);

#endif
