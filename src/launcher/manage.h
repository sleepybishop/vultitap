#ifndef VULTITAP_LAUNCHER_MANAGE_H
#define VULTITAP_LAUNCHER_MANAGE_H

#include "admin/client.h"
#include "launcher/dispatch.h"
#include "launcher/hosts.h"
#include "launcher/run_here.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
  char device_id[VT_DEVICE_ID_SIZE];
  char role[16];
  char app_id[VT_INVITE_APP_SIZE];
  char profile[VT_INVITE_PROFILE_SIZE];
  char observer[VT_INVITE_APP_SIZE];
  char display_state[32];
  uint64_t generation;
  bool deployed;
  bool reused_app;
  bool displaced_declined;
} vt_run_on_result;

/* execute one management command against a paired known host; returns true
 * when a host reply was received in reply (even if ok:false) */
bool vt_manage_exec(const vt_host_store *store, const char *host_query,
                    const char *command, uint64_t timeout_ms,
                    vt_admin_reply *reply, char *err, size_t err_cap);

/* run an installed or owner-approved app on a paired host: skips restart if
 * exact revision is already active, confirms before displacing a different
 * live app, deploys an approved build if missing, and waits for startup */
bool vt_manage_run_on(const vt_host_store *store, const char *host_query,
                      const char *app_id, const char *observer_override,
                      bool replace, vt_run_here_confirm_fn confirm_replace,
                      void *confirm_ctx, vt_run_on_result *result, char *err,
                      size_t err_cap);

/* self-join a paired host as player or watcher: resolves the compatible local
 * client before issuing one fresh VT1, then spawns it privately via
 * --invite-fd */
bool vt_manage_join(const vt_host_store *store, const vt_handler_registry *reg,
                    const char *host_query, const char *app_id, bool player,
                    uint32_t seat_hint, const char *client_override,
                    bool replace, vt_run_here_confirm_fn confirm_replace,
                    void *confirm_ctx, int extra_argc, char *const extra_argv[],
                    bool wait_exit, int *exit_code_out, char *err,
                    size_t err_cap);

#endif
