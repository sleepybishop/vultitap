#define _XOPEN_SOURCE 700

#include "launcher/manage.h"
#include "admin/client.h"
#include "apps/app.h"
#include "ipc/record.h"
#include "platform/mp_json.h"

#include <openssl/crypto.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>

static void set_err(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "host management failed");
  }
}

static bool extract_host_error(const vt_admin_reply *reply,
                               const char *fallback, char *err,
                               size_t err_cap) {
  char msg[256];
  if (vt_admin_reply_get_str(reply, "error", msg, sizeof(msg)) && msg[0]) {
    set_err(err, err_cap, msg);
  } else {
    set_err(err, err_cap, fallback);
  }
  return false;
}

bool vt_manage_exec(const vt_host_store *store, const char *host_query,
                    const char *command, uint64_t timeout_ms,
                    vt_admin_reply *reply, char *err, size_t err_cap) {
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
  bool ok =
      vt_admin_exec_profile(&prof, command, timeout_ms, reply, err, err_cap);
  OPENSSL_cleanse(&prof, sizeof(prof));
  return ok;
}

static void fill_run_on_status(const vt_admin_reply *status_reply,
                               vt_run_on_result *result) {
  cmsgpack_arena_t *arena = cmsgpack_arena_create(2048);
  if (!arena) {
    return;
  }
  cmsgpack_use_arena(arena);
  cmsgpack *m = vt_mp_parse_map(status_reply->bytes, status_reply->len);
  if (m) {
    (void)vt_mp_get_str(m, "device_id", result->device_id,
                        sizeof(result->device_id));
    (void)vt_mp_get_str(m, "role", result->role, sizeof(result->role));
    (void)vt_mp_get_str(m, "app", result->app_id, sizeof(result->app_id));
    (void)vt_mp_get_str(m, "profile", result->profile, sizeof(result->profile));
    (void)vt_mp_get_str(m, "observer", result->observer,
                        sizeof(result->observer));
    (void)vt_mp_get_str(m, "display_state", result->display_state,
                        sizeof(result->display_state));
    (void)vt_mp_get_u64(m, "generation", &result->generation);
  }
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(arena);
}

static bool query_profile_status(void *ctx, vt_admin_reply *reply, char *err,
                                 size_t err_cap) {
  const vt_admin_profile *prof = ctx;
  return vt_admin_exec_profile(prof, "status", 3000, reply, err, err_cap);
}

static bool reply_has_entry(const vt_admin_reply *reply, const char *array_key,
                            const char *id) {
  cmsgpack_arena_t *arena = cmsgpack_arena_create(4096);
  if (!arena) {
    return false;
  }
  cmsgpack_use_arena(arena);
  cmsgpack *m = vt_mp_parse_map(reply->bytes, reply->len);
  bool found = vt_mp_array_find(m, array_key, "id", id) != NULL;
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(arena);
  return found;
}

static bool reply_find_app(const vt_admin_reply *reply, const char *app_id,
                           bool *active_out, bool *available_out, char *obs_out,
                           size_t obs_cap) {
  cmsgpack_arena_t *arena = cmsgpack_arena_create(4096);
  if (!arena) {
    return false;
  }
  cmsgpack_use_arena(arena);
  cmsgpack *m = vt_mp_parse_map(reply->bytes, reply->len);
  cmsgpack *app = vt_mp_array_find(m, "apps", "id", app_id);
  bool found = app != NULL;
  if (app) {
    if (active_out) {
      (void)vt_mp_get_bool(app, "active", active_out);
    }
    if (available_out) {
      (void)vt_mp_get_bool(app, "available", available_out);
      char state[24] = {0};
      if (vt_mp_get_str(app, "artifact_state", state, sizeof(state)) &&
          !strcmp(state, "checking"))
        *available_out = true; /* select waits only for this app */
    }
    if (obs_out && obs_cap) {
      (void)vt_mp_get_str(app, "observer", obs_out, obs_cap);
    }
  }
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(arena);
  return found;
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

  vt_admin_reply reply = {0};
  vt_admin_reply list_reply = {0};
  vt_admin_reply approved_reply = {0};
  bool ok = false;

  if (!vt_admin_exec_profile(&prof, "status", VT_ADMIN_DEFAULT_TIMEOUT_MS,
                             &reply, err, err_cap)) {
    goto done;
  }
  if (!vt_admin_reply_ok(&reply)) {
    extract_host_error(&reply, "could not query host status", err, err_cap);
    goto done;
  }
  fill_run_on_status(&reply, result);

  bool idle = true;
  (void)vt_admin_reply_get_bool(&reply, "idle", &idle);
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
                             &list_reply, err, err_cap) ||
      !vt_admin_reply_ok(&list_reply)) {
    if (!err || !err_cap || !err[0]) {
      extract_host_error(&list_reply, "could not list host apps", err, err_cap);
    }
    goto done;
  }

  bool already_active = false;
  bool available = false;
  char catalog_observer[VT_INVITE_APP_SIZE] = {0};
  bool in_catalog =
      reply_find_app(&list_reply, app_id, &already_active, &available,
                     catalog_observer, sizeof(catalog_observer));

  /* check approved list if the app is missing from catalog or unavailable */
  if (!in_catalog || !available) {
    if (!vt_admin_exec_profile(&prof, "list-approved",
                               VT_ADMIN_DEFAULT_TIMEOUT_MS, &approved_reply,
                               err, err_cap) ||
        !vt_admin_reply_ok(&approved_reply)) {
      if (!err || !err_cap || !err[0]) {
        extract_host_error(&approved_reply, "could not list approved apps", err,
                           err_cap);
      }
      goto done;
    }
    char approved_obs[VT_INVITE_APP_SIZE] = {0};
    if (!reply_find_app(&approved_reply, app_id, NULL, NULL, approved_obs,
                        sizeof(approved_obs))) {
      if (err && err_cap) {
        snprintf(err, err_cap,
                 "app '%s' is not installed or approved on %s (owner approval "
                 "required)",
                 app_id, host->name[0] ? host->name : host->slug);
      }
      goto done;
    }
    if (approved_obs[0]) {
      if (!reply_has_entry(&list_reply, "observers", approved_obs)) {
        char ocmd[256];
        char *oa[2] = {"deploy-observer", approved_obs};
        if (vt_admin_join_args(2, oa, 0, ocmd, sizeof(ocmd))) {
          if (!vt_admin_exec_profile(&prof, ocmd, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                                     &reply, err, err_cap) ||
              !vt_admin_reply_ok(&reply)) {
            if (!err || !err_cap || !err[0]) {
              extract_host_error(&reply, "could not deploy approved observer",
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
        !vt_admin_exec_profile(&prof, dcmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply,
                               err, err_cap) ||
        !vt_admin_reply_ok(&reply)) {
      if (!err || !err_cap || !err[0]) {
        extract_host_error(&reply, "could not deploy approved app", err,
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
    if (!reply_has_entry(&list_reply, "observers", observer_override)) {
      char ocmd[256];
      char *oa[2] = {"deploy-observer", (char *)observer_override};
      if (vt_admin_join_args(2, oa, 0, ocmd, sizeof(ocmd))) {
        char tmp_err[128];
        (void)vt_admin_exec_profile(&prof, ocmd, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                                    &reply, tmp_err, sizeof(tmp_err));
      }
    }
  }

  if (already_active) {
    if (observer_override && *observer_override) {
      if (!strcmp(observer_override, "none")) {
        if (result->observer[0]) {
          if (!vt_admin_exec_profile(&prof, "observer-stop",
                                     VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply, err,
                                     err_cap) ||
              !vt_admin_reply_ok(&reply)) {
            if (!err || !err_cap || !err[0]) {
              extract_host_error(&reply, "could not stop observer", err,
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
                                   &reply, err, err_cap) ||
            !vt_admin_reply_ok(&reply)) {
          if (!err || !err_cap || !err[0]) {
            extract_host_error(&reply, "could not attach observer", err,
                               err_cap);
          }
          goto done;
        }
      }
    }
    if (vt_admin_exec_profile(&prof, "status", VT_ADMIN_DEFAULT_TIMEOUT_MS,
                              &reply, err, err_cap) &&
        vt_admin_reply_ok(&reply)) {
      fill_run_on_status(&reply, result);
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
      !vt_admin_exec_profile(&prof, scmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply,
                             err, err_cap)) {
    goto done;
  }
  if (!vt_admin_reply_ok(&reply)) {
    extract_host_error(&reply, "app selection failed", err, err_cap);
    goto done;
  }
  uint64_t expected_gen = 0;
  (void)vt_admin_reply_get_u64(&reply, "generation", &expected_gen);
  if (!vt_launcher_wait_selection(query_profile_status, &prof, app_id,
                                  expected_gen, &reply, err, err_cap)) {
    goto done;
  }
  fill_run_on_status(&reply, result);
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
    vt_admin_reply status_reply = {0};
    if (!vt_manage_exec(store, host_query, "status",
                        VT_ADMIN_DEFAULT_TIMEOUT_MS, &status_reply, err,
                        err_cap)) {
      return false;
    }
    if (!vt_admin_reply_ok(&status_reply)) {
      return extract_host_error(&status_reply, "could not query host status",
                                err, err_cap);
    }
    bool idle = true;
    (void)vt_admin_reply_get_bool(&status_reply, "idle", &idle);
    (void)vt_admin_reply_get_str(&status_reply, "app", active_app,
                                 sizeof(active_app));
    (void)vt_admin_reply_get_str(&status_reply, "profile", active_profile,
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
  vt_admin_reply inv_reply = {0};
  if (!vt_manage_exec(store, host_query, icmd, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                      &inv_reply, err, err_cap)) {
    return false;
  }
  if (!vt_admin_reply_ok(&inv_reply)) {
    return extract_host_error(&inv_reply, "could not issue self-join invite",
                              err, err_cap);
  }
  char token[VT_INVITE_TEXT_SIZE];
  if (!vt_admin_reply_get_str(&inv_reply, "token", token, sizeof(token)) ||
      !token[0]) {
    OPENSSL_cleanse(&inv_reply, sizeof(inv_reply));
    set_err(err, err_cap, "host returned no invite token");
    return false;
  }
  OPENSSL_cleanse(&inv_reply, sizeof(inv_reply));

  /* deliver VT1 privately via --invite-fd */
  bool ok = vt_dispatch_spawn(exec_path, token, extra_argc, extra_argv,
                              wait_exit, exit_code_out, err, err_cap);
  OPENSSL_cleanse(token, sizeof(token));
  return ok;
}
