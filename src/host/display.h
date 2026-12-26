#ifndef VULTITAP_HOST_DISPLAY_H
#define VULTITAP_HOST_DISPLAY_H

#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "host/catalog_store.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef enum {
  VT_DISPLAY_DISABLED = 0,
  VT_DISPLAY_WAITING,
  VT_DISPLAY_STARTING,
  VT_DISPLAY_ACTIVE,
  VT_DISPLAY_UNAVAILABLE,
} vt_display_state;

typedef struct {
  bool enabled;
  char waiting_bin[512];
  char display_driver[64];
  char state_dir[512];
} vt_display_config;

typedef struct {
  vt_display_state state;
  char observer_id[VT_CATALOG_ID_MAX];
  uint64_t observer_generation;
  pid_t waiting_pid;
  pid_t observer_pid;
  uint64_t ready_count;
  uint64_t crash_count;
  char last_error[160];
} vt_display_status;

typedef struct vt_display_supervisor vt_display_supervisor;

vt_display_supervisor *vt_display_create(const vt_display_config *config);
void vt_display_destroy(vt_display_supervisor *, vt_net_host *);

/* attach or replace local observer without disturbing the active app;
 * on exclusive displays success queues startup while poll advances handoff
 * and reports asynchronous startup failures through display status */
bool vt_display_attach_observer(vt_display_supervisor *,
                                const vt_observer_def *observer,
                                uint64_t generation, const char *app_id,
                                vt_invites *invites, vt_net_host *net_host,
                                char *err, size_t err_cap);
/* stop current local observer and restore the waiting screen */
void vt_display_stop_observer(vt_display_supervisor *, vt_net_host *net_host);
/* called on app switch or unload: retires old observer, launches new default
 * observer (or restores waiting screen if observer is NULL) */
void vt_display_on_app_change(vt_display_supervisor *, const char *app_id,
                              uint64_t generation,
                              const vt_observer_def *observer,
                              vt_invites *invites, vt_net_host *net_host);
/* poll child lifecycles and readiness pipes; returns next wake deadline */
uint64_t vt_display_poll(vt_display_supervisor *, vt_net_host *net_host,
                         uint64_t now_ns);
/* optional readiness fds for host poll loop */
size_t vt_display_poll_fds(const vt_display_supervisor *, int fds[2]);
const char *vt_display_state_name(vt_display_state);
void vt_display_get_status(const vt_display_supervisor *, vt_display_status *);

#endif
