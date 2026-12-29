#define _XOPEN_SOURCE 700

#include "launcher/manage.h"
#include "admin/client.h"
#include "apps/app.h"
#include "ipc/record.h"
#include "launcher/json_read.h"

#include <openssl/crypto.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>

static void set_err(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "host management failed");
  }
}

static bool extract_host_error(const char *reply, const char *fallback,
                               char *err, size_t err_cap) {
  char msg[256];
  if (vt_json_get_string(reply, "error", msg, sizeof(msg)) && msg[0]) {
    set_err(err, err_cap, msg);
  } else {
    set_err(err, err_cap, fallback);
  }
  return false;
}

bool vt_manage_exec(const vt_host_store *store, const char *host_query,
                    const char *command, uint64_t timeout_ms, char *reply,
                    size_t reply_cap, char *err, size_t err_cap) {
  const vt_known_host *host = vt_hosts_find_const(store, host_query);
  if (!host) {
    if (err && err_cap) {
      snprintf(err, err_cap, "unknown host '%s'", host_query ? host_query : "");
    }
    return false;
  }
  vt_admin_profile prof;
  if (!vt_hosts_load_profile(store, host, &prof, err, err_cap)) {
    return false;
  }
  bool ok = vt_admin_exec_profile(&prof, command, timeout_ms, reply, reply_cap,
                                  err, err_cap);
  OPENSSL_cleanse(&prof, sizeof(prof));
  return ok;
}

static void fill_run_on_status(const char *status_json,
                               vt_run_on_result *result) {
  (void)vt_json_get_string(status_json, "device_id", result->device_id,
                           sizeof(result->device_id));
  (void)vt_json_get_string(status_json, "role", result->role,
                           sizeof(result->role));
  (void)vt_json_get_string(status_json, "app", result->app_id,
                           sizeof(result->app_id));
  (void)vt_json_get_string(status_json, "profile", result->profile,
                           sizeof(result->profile));
  (void)vt_json_get_string(status_json, "observer", result->observer,
                           sizeof(result->observer));
  (void)vt_json_get_string(status_json, "display_state", result->display_state,
                           sizeof(result->display_state));
  (void)vt_json_get_u64(status_json, "generation", &result->generation);
}

bool vt_manage_run_on(const vt_host_store *store, const char *host_query,
                      const char *app_id, const char *observer_override,
                      bool replace, vt_run_here_confirm_fn confirm_replace,
                      void *confirm_ctx, vt_run_on_result *result, char *err,
                      size_t err_cap) {
  if (err && err_cap) {
    err[0] = '\0';
  }
  if (!store || !host_query || !*host_query || !app_id || !*app_id || !result) {
    set_err(err, err_cap, "invalid run-on arguments");
    return false;
  }
  memset(result, 0, sizeof(*result));
  const vt_known_host *host = vt_hosts_find_const(store, host_query);
  if (!host) {
    if (err && err_cap) {
      snprintf(err, err_cap, "unknown host '%s'", host_query);
    }
    return false;
  }
  vt_admin_profile prof;
  if (!vt_hosts_load_profile(store, host, &prof, err, err_cap)) {
    return false;
  }

  char reply[VT_ADMIN_REPLY_MAX];
  char list_reply[VT_ADMIN_REPLY_MAX];
  char approved_reply[VT_ADMIN_REPLY_MAX];
  bool ok = false;

  if (!vt_admin_exec_profile(&prof, "status", VT_ADMIN_DEFAULT_TIMEOUT_MS,
                             reply, sizeof(reply), err, err_cap)) {
    goto done;
  }
  if (!vt_admin_reply_ok(reply)) {
    extract_host_error(reply, "could not query host status", err, err_cap);
    goto done;
  }
  fill_run_on_status(reply, result);

  bool idle = true;
  (void)vt_json_get_bool(reply, "idle", &idle);
  if (!idle && result->app_id[0] && strcmp(result->app_id, app_id) != 0) {
    bool allow = replace;
    if (!allow && confirm_replace) {
      allow = confirm_replace(confirm_ctx, result->app_id, app_id);
    }
    if (!allow) {
      result->displaced_declined = true;
      if (err && err_cap) {
        snprintf(err, err_cap,
                 "another app '%s' is currently running on %s (pass --replace "
                 "to switch)",
                 result->app_id, host->name[0] ? host->name : host->slug);
      }
      goto done;
    }
  }

  if (!vt_admin_exec_profile(&prof, "list", VT_ADMIN_DEFAULT_TIMEOUT_MS,
                             list_reply, sizeof(list_reply), err, err_cap) ||
      !vt_admin_reply_ok(list_reply)) {
    if (!err || !err_cap || !err[0]) {
      extract_host_error(list_reply, "could not list host apps", err, err_cap);
    }
    goto done;
  }

  char app_obj[1024];
  bool in_catalog = vt_json_array_find_object(list_reply, "apps", "id", app_id,
                                              app_obj, sizeof(app_obj));
  bool already_active = false;
  bool available = false;
  char catalog_observer[VT_INVITE_APP_SIZE] = {0};
  if (in_catalog) {
    (void)vt_json_get_bool(app_obj, "active", &already_active);
    (void)vt_json_get_bool(app_obj, "available", &available);
    (void)vt_json_get_string(app_obj, "observer", catalog_observer,
                             sizeof(catalog_observer));
  }

  /* check approved list if the app is missing from catalog or unavailable */
  if (!in_catalog || !available) {
    if (!vt_admin_exec_profile(&prof, "list-approved",
                               VT_ADMIN_DEFAULT_TIMEOUT_MS, approved_reply,
                               sizeof(approved_reply), err, err_cap) ||
        !vt_admin_reply_ok(approved_reply)) {
      if (!err || !err_cap || !err[0]) {
        extract_host_error(approved_reply, "could not list approved apps", err,
                           err_cap);
      }
      goto done;
    }
    char approved_obj[1024];
    if (!vt_json_array_find_object(approved_reply, "apps", "id", app_id,
                                   approved_obj, sizeof(approved_obj))) {
      if (err && err_cap) {
        snprintf(err, err_cap,
                 "app '%s' is not installed or approved on %s (owner approval "
                 "required)",
                 app_id, host->name[0] ? host->name : host->slug);
      }
      goto done;
    }
    char approved_obs[VT_INVITE_APP_SIZE] = {0};
    (void)vt_json_get_string(approved_obj, "observer", approved_obs,
                             sizeof(approved_obs));
    if (approved_obs[0]) {
      char obs_obj[512];
      if (!vt_json_array_find_object(list_reply, "observers", "id",
                                     approved_obs, obs_obj, sizeof(obs_obj))) {
        char ocmd[256];
        char *oa[2] = {"deploy-observer", approved_obs};
        if (vt_admin_join_args(2, oa, 0, ocmd, sizeof(ocmd))) {
          if (!vt_admin_exec_profile(&prof, ocmd, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                                     reply, sizeof(reply), err, err_cap) ||
              !vt_admin_reply_ok(reply)) {
            if (!err || !err_cap || !err[0]) {
              extract_host_error(reply, "could not deploy approved observer",
                                 err, err_cap);
            }
            goto done;
          }
        }
      }
      if (!catalog_observer[0]) {
        snprintf(catalog_observer, sizeof(catalog_observer), "%s",
                 approved_obs);
      }
    }
    char dcmd[256];
    char *da[2] = {"deploy-app", (char *)app_id};
    if (!vt_admin_join_args(2, da, 0, dcmd, sizeof(dcmd)) ||
        !vt_admin_exec_profile(&prof, dcmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, reply,
                               sizeof(reply), err, err_cap) ||
        !vt_admin_reply_ok(reply)) {
      if (!err || !err_cap || !err[0]) {
        extract_host_error(reply, "could not deploy approved app", err,
                           err_cap);
      }
      goto done;
    }
    result->deployed = true;
    already_active = false;
  }

  /* deploy explicitly requested observer if it is approved but not yet deployed
   */
  if (observer_override && *observer_override &&
      strcmp(observer_override, "none") != 0) {
    char obs_obj[512];
    if (!vt_json_array_find_object(list_reply, "observers", "id",
                                   observer_override, obs_obj,
                                   sizeof(obs_obj))) {
      char ocmd[256];
      char *oa[2] = {"deploy-observer", (char *)observer_override};
      if (vt_admin_join_args(2, oa, 0, ocmd, sizeof(ocmd))) {
        char tmp_err[128];
        (void)vt_admin_exec_profile(&prof, ocmd, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                                    reply, sizeof(reply), tmp_err,
                                    sizeof(tmp_err));
      }
    }
  }

  if (already_active) {
    if (observer_override && *observer_override) {
      if (!strcmp(observer_override, "none")) {
        if (result->observer[0]) {
          if (!vt_admin_exec_profile(&prof, "observer-stop",
                                     VT_ADMIN_DEFAULT_TIMEOUT_MS, reply,
                                     sizeof(reply), err, err_cap) ||
              !vt_admin_reply_ok(reply)) {
            if (!err || !err_cap || !err[0]) {
              extract_host_error(reply, "could not stop observer", err,
                                 err_cap);
            }
            goto done;
          }
        }
      } else if (strcmp(result->observer, observer_override) != 0) {
        char ocmd[256];
        char *oa[2] = {"observer-attach", (char *)observer_override};
        if (!vt_admin_join_args(2, oa, 0, ocmd, sizeof(ocmd)) ||
            !vt_admin_exec_profile(&prof, ocmd, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                                   reply, sizeof(reply), err, err_cap) ||
            !vt_admin_reply_ok(reply)) {
          if (!err || !err_cap || !err[0]) {
            extract_host_error(reply, "could not attach observer", err,
                               err_cap);
          }
          goto done;
        }
      }
    }
    if (vt_admin_exec_profile(&prof, "status", VT_ADMIN_DEFAULT_TIMEOUT_MS,
                              reply, sizeof(reply), err, err_cap) &&
        vt_admin_reply_ok(reply)) {
      fill_run_on_status(reply, result);
    }
    result->reused_app = true;
    ok = true;
    goto done;
  }

  const char *obs_arg = observer_override && *observer_override
                            ? observer_override
                            : (catalog_observer[0] ? catalog_observer : "none");
  char scmd[256];
  char *sa[3] = {"select", (char *)app_id, (char *)obs_arg};
  if (!vt_admin_join_args(3, sa, 0, scmd, sizeof(scmd)) ||
      !vt_admin_exec_profile(&prof, scmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, reply,
                             sizeof(reply), err, err_cap)) {
    goto done;
  }
  if (!vt_admin_reply_ok(reply)) {
    extract_host_error(reply, "app selection failed", err, err_cap);
    goto done;
  }
  uint64_t expected_gen = 0;
  (void)vt_json_get_u64(reply, "generation", &expected_gen);

  uint64_t deadline =
      vt_ipc_now() + (uint64_t)(VT_IPC_OPEN_TIMEOUT_MS + 5000) * 1000000ULL;
  bool finished = false;
  bool started_ok = false;
  char sel_error[256] = {0};
  char notice[256] = {0};
  while (vt_ipc_now() < deadline) {
    if (!vt_admin_exec_profile(&prof, "status", 3000, reply, sizeof(reply), err,
                               err_cap)) {
      goto done;
    }
    if (!vt_admin_reply_ok(reply)) {
      extract_host_error(reply, "status check failed", err, err_cap);
      goto done;
    }
    char sel_obj[512];
    char sel_app[VT_INVITE_APP_SIZE] = {0};
    char sel_res[32] = {0};
    uint64_t sel_gen = 0;
    if (vt_json_get_object(reply, "selection", sel_obj, sizeof(sel_obj))) {
      (void)vt_json_get_string(sel_obj, "app", sel_app, sizeof(sel_app));
      (void)vt_json_get_string(sel_obj, "result", sel_res, sizeof(sel_res));
      (void)vt_json_get_u64(sel_obj, "generation", &sel_gen);
      (void)vt_json_get_string(sel_obj, "error", sel_error, sizeof(sel_error));
    }
    (void)vt_json_get_string(reply, "last_notice", notice, sizeof(notice));
    bool gen_matches =
        !expected_gen || sel_gen == expected_gen || sel_gen > expected_gen;
    if (!strcmp(sel_app, app_id) && gen_matches && sel_res[0] &&
        strcmp(sel_res, "pending") != 0) {
      finished = true;
      started_ok = strcmp(sel_res, "ok") == 0;
      fill_run_on_status(reply, result);
      break;
    }
    poll(NULL, 0, 50);
  }
  if (!finished) {
    set_err(err, err_cap, "timed out waiting for app startup");
    goto done;
  }
  if (!started_ok) {
    if (err && err_cap) {
      if (sel_error[0] && notice[0] && strcmp(sel_error, notice) != 0) {
        snprintf(err, err_cap, "%s (%s)", sel_error, notice);
      } else if (sel_error[0]) {
        snprintf(err, err_cap, "%s", sel_error);
      } else if (notice[0]) {
        snprintf(err, err_cap, "%s", notice);
      } else {
        snprintf(err, err_cap, "app startup failed");
      }
    }
    goto done;
  }
  result->reused_app = false;
  ok = true;

done:
  OPENSSL_cleanse(&prof, sizeof(prof));
  return ok;
}

bool vt_manage_join(const vt_host_store *store, const vt_handler_registry *reg,
                    const char *host_query, const char *app_id, bool player,
                    uint32_t seat_hint, const char *client_override,
                    bool replace, vt_run_here_confirm_fn confirm_replace,
                    void *confirm_ctx, int extra_argc, char *const extra_argv[],
                    bool wait_exit, int *exit_code_out, char *err,
                    size_t err_cap) {
  if (err && err_cap) {
    err[0] = '\0';
  }
  if (!store || !reg || !host_query || !*host_query) {
    set_err(err, err_cap, "invalid join arguments");
    return false;
  }
  char active_app[VT_INVITE_APP_SIZE] = {0};
  char active_profile[VT_INVITE_PROFILE_SIZE] = {0};

  if (app_id && *app_id) {
    vt_run_on_result r = {0};
    if (!vt_manage_run_on(store, host_query, app_id, NULL, replace,
                          confirm_replace, confirm_ctx, &r, err, err_cap)) {
      return false;
    }
    snprintf(active_app, sizeof(active_app), "%s", r.app_id);
    snprintf(active_profile, sizeof(active_profile), "%s", r.profile);
  } else {
    char status_reply[VT_ADMIN_REPLY_MAX];
    if (!vt_manage_exec(store, host_query, "status",
                        VT_ADMIN_DEFAULT_TIMEOUT_MS, status_reply,
                        sizeof(status_reply), err, err_cap)) {
      return false;
    }
    if (!vt_admin_reply_ok(status_reply)) {
      return extract_host_error(status_reply, "could not query host status",
                                err, err_cap);
    }
    bool idle = true;
    (void)vt_json_get_bool(status_reply, "idle", &idle);
    (void)vt_json_get_string(status_reply, "app", active_app,
                             sizeof(active_app));
    (void)vt_json_get_string(status_reply, "profile", active_profile,
                             sizeof(active_profile));
    if (idle || !active_app[0]) {
      set_err(err, err_cap,
              "no app is currently running on this host (pass an app id or run "
              "one first)");
      return false;
    }
  }

  /* resolve local client handler BEFORE issuing a single-use VT1 */
  char exec_path[512];
  char handler_name[VT_HANDLER_NAME_MAX];
  if (!vt_handlers_select(reg, active_profile, client_override, exec_path,
                          sizeof(exec_path), handler_name, sizeof(handler_name),
                          err, err_cap)) {
    return false;
  }

  /* issue one fresh single-use VT1 for self-join */
  char seat_arg[16];
  char *iargv[5];
  int iargc = 0;
  iargv[iargc++] = "invite";
  iargv[iargc++] = player ? "player" : "watch";
  iargv[iargc++] = active_app[0] ? active_app : "-";
  if (player && seat_hint >= 1 && seat_hint <= VT_MAX_ENDPOINTS) {
    snprintf(seat_arg, sizeof(seat_arg), "%u", (unsigned)seat_hint);
    iargv[iargc++] = seat_arg;
  }
  char icmd[256];
  if (!vt_admin_join_args(iargc, iargv, 0, icmd, sizeof(icmd))) {
    set_err(err, err_cap, "invite command too long");
    return false;
  }
  char inv_reply[VT_ADMIN_REPLY_MAX];
  if (!vt_manage_exec(store, host_query, icmd, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                      inv_reply, sizeof(inv_reply), err, err_cap)) {
    return false;
  }
  if (!vt_admin_reply_ok(inv_reply)) {
    return extract_host_error(inv_reply, "could not issue self-join invite",
                              err, err_cap);
  }
  char token[VT_INVITE_TEXT_SIZE];
  if (!vt_json_get_string(inv_reply, "token", token, sizeof(token)) ||
      !token[0]) {
    OPENSSL_cleanse(inv_reply, sizeof(inv_reply));
    set_err(err, err_cap, "host returned no invite token");
    return false;
  }
  OPENSSL_cleanse(inv_reply, sizeof(inv_reply));

  /* deliver VT1 privately via --invite-fd */
  bool ok = vt_dispatch_spawn(exec_path, token, extra_argc, extra_argv,
                              wait_exit, exit_code_out, err, err_cap);
  OPENSSL_cleanse(token, sizeof(token));
  return ok;
}
