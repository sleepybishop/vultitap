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

typedef struct vt_control_server vt_control_server;
typedef struct vt_control_async vt_control_async;

typedef struct {
  vt_session *session;
  vt_control_async *async;
  vt_catalog_store *catalog;
  /* owner-maintained definitions, reloaded strictly for each remote deploy */
  vt_catalog_store *approved;
  struct {
    uint64_t since;
    char key[256];
  } deploy_artifacts[2 * VT_CATALOG_MAX_APPS];
  vt_artifact_store *artifacts;
  const char *approved_path;
  vt_host_profile *profile;
  vt_net_host *network;
  vt_invites *invites;
  const char *bind_address;
  const char *advertise_address;
  const char *tls_name;
  vt_operators *operators;
  vt_display_supervisor *display;
  bool (*start_checkpoint)(void *context, const char *path, bool load);
  void (*on_select_started)(void *context, const char *app_id,
                            const char *observer_override);
  void (*on_shutdown)(void *context);
  void *context;
  const char *checkpoint_result;
  char last_notice[VT_NOTICE_MAX + 1];
  vt_notice_level last_notice_level;
} vt_control_env;

bool vt_control_load_approvals(vt_catalog_store *, const char *, char *,
                               size_t);

/* paired QLINQ operators have session authority unless granted owner role */
size_t vt_control_execute_remote(vt_control_env *env, bool owner,
                                 const char *command, uint8_t *reply,
                                 size_t reply_cap);
size_t vt_control_execute_owner_mp(vt_control_env *env, const char *command,
                                   uint8_t *reply, size_t reply_cap);
void vt_control_execute_owner(vt_control_env *env, const char *command,
                              char *reply, size_t reply_cap);

/* private AF_UNIX local control socket server */
vt_control_server *vt_control_server_open(const char *socket_path);
void vt_control_server_close(vt_control_server *);
size_t vt_control_server_fill_poll(const vt_control_server *,
                                   struct pollfd *fds, size_t cap);
void vt_control_server_service(vt_control_server *, vt_control_env *,
                               const struct pollfd *fds, size_t nfds);

vt_control_async *vt_control_async_create(void);
void vt_control_async_destroy(vt_control_async *);
void vt_control_async_poll(vt_control_async *, vt_control_server *,
                           vt_control_env *);
bool vt_control_async_has_waiting(const vt_control_async *);

#endif
