#define _XOPEN_SOURCE 700

#include "launcher/run_here.h"
#include "admin/client.h"
#include "ipc/record.h"
#include "platform/ini.h"
#include "platform/mp_json.h"
#include "platform/platform.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static void set_err(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "run-here failed");
  }
}

static bool copy_str(char *dst, size_t cap, const char *src) {
  if (!dst || !cap || !src) {
    return false;
  }
  size_t n = strlen(src);
  if (n >= cap) {
    return false;
  }
  memcpy(dst, src, n + 1);
  return true;
}

static bool resolve_rel_path(const char *base_dir, const char *raw, char *out,
                             size_t cap) {
  if (!raw || !*raw || !out || !cap) {
    return false;
  }
  char joined[PATH_MAX];
  if (raw[0] == '/') {
    if (!copy_str(joined, sizeof(joined), raw)) {
      return false;
    }
  } else {
    int n = snprintf(joined, sizeof(joined), "%s/%s",
                     base_dir && *base_dir ? base_dir : ".", raw);
    if (n <= 0 || (size_t)n >= sizeof(joined)) {
      return false;
    }
  }
  char resolved[PATH_MAX];
  if (realpath(joined, resolved)) {
    return copy_str(out, cap, resolved);
  }
  return copy_str(out, cap, joined);
}

static bool mkdir_p(const char *path, mode_t mode) {
  if (!path || !*path) {
    return false;
  }
  char tmp[512];
  if (!copy_str(tmp, sizeof(tmp), path)) {
    return false;
  }
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return false;
      }
      *p = '/';
    }
  }
  if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
    return false;
  }
  return true;
}

static bool default_state_dir(char *out, size_t cap) {
  const char *env = getenv("VULTITAP_STATE_DIR");
  if (env && *env) {
    return copy_str(out, cap, env);
  }
#if defined(__APPLE__)
  const char *home = getenv("HOME");
  if (!home || !*home) {
    return false;
  }
  int n = snprintf(out, cap, "%s/Library/Application Support/Vultitap/device",
                   home);
  return n > 0 && (size_t)n < cap;
#else
  const char *xdg = getenv("XDG_STATE_HOME");
  if (xdg && *xdg) {
    int n = snprintf(out, cap, "%s/vultitap/device", xdg);
    return n > 0 && (size_t)n < cap;
  }
  const char *home = getenv("HOME");
  if (!home || !*home) {
    return false;
  }
  int n = snprintf(out, cap, "%s/.local/state/vultitap/device", home);
  return n > 0 && (size_t)n < cap;
#endif
}

static void find_host_binary(const char *override, char *out, size_t cap) {
  if (override && *override && copy_str(out, cap, override)) {
    return;
  }
  char exe[PATH_MAX];
  if (vt_executable_path(exe, sizeof(exe))) {
    char *slash = strrchr(exe, '/');
    if (slash) {
      *slash = '\0';
      int n = snprintf(out, cap, "%s/vultitap-host", exe);
      if (n > 0 && (size_t)n < cap && access(out, X_OK) == 0) {
        return;
      }
    }
  }
  (void)copy_str(out, cap, "vultitap-host");
}

static void read_last_log_line(const char *log_path, char *out, size_t cap) {
  if (!out || !cap) {
    return;
  }
  out[0] = '\0';
  FILE *f = fopen(log_path, "r");
  if (!f) {
    return;
  }
  char line[512];
  while (fgets(line, sizeof(line), f)) {
    char *t = vt_trim_ws(line);
    if (*t) {
      (void)copy_str(out, cap, t);
    }
  }
  fclose(f);
}

typedef struct {
  const char *path;
  const char *base_dir;
  vt_run_here_spec *spec;
  char *err;
  size_t err_cap;
  enum { RH_SEC_NONE = 0, RH_SEC_APP, RH_SEC_OBS } section;
} shortcut_ini_ctx;

static bool shortcut_ini_cb(void *opaque, unsigned lineno, vt_ini_event ev,
                            const char *sec_name, const char *key,
                            const char *val) {
  (void)sec_name;
  shortcut_ini_ctx *c = opaque;
  if (ev == VT_INI_LINE_TOO_LONG) {
    if (c->err && c->err_cap) {
      snprintf(c->err, c->err_cap, "%s:%u: line too long", c->path, lineno);
    }
    return false;
  }
  if (ev == VT_INI_BAD_SECTION) {
    if (c->err && c->err_cap) {
      snprintf(c->err, c->err_cap, "%s:%u: invalid section header", c->path,
               lineno);
    }
    return false;
  }
  if (ev == VT_INI_BAD_LINE) {
    if (c->err && c->err_cap) {
      snprintf(c->err, c->err_cap, "%s:%u: expected key = value", c->path,
               lineno);
    }
    return false;
  }
  if (ev == VT_INI_SECTION) {
    if (!strcmp(key, "app")) {
      c->section = RH_SEC_APP;
    } else if (!strncmp(key, "app.", 4) && key[4]) {
      c->section = RH_SEC_APP;
      if (!copy_str(c->spec->app_id, sizeof(c->spec->app_id), key + 4)) {
        set_err(c->err, c->err_cap, "app id too long");
        return false;
      }
    } else if (!strcmp(key, "observer")) {
      c->section = RH_SEC_OBS;
      c->spec->has_observer = true;
    } else if (!strncmp(key, "observer.", 9) && key[9]) {
      c->section = RH_SEC_OBS;
      c->spec->has_observer = true;
      if (!copy_str(c->spec->observer_id, sizeof(c->spec->observer_id),
                    key + 9)) {
        set_err(c->err, c->err_cap, "observer id too long");
        return false;
      }
    } else {
      if (c->err && c->err_cap) {
        snprintf(c->err, c->err_cap, "%s:%u: unsupported section [%s]", c->path,
                 lineno, key);
      }
      return false;
    }
    return true;
  }
  bool ok = true;
  if (c->section == RH_SEC_APP) {
    if (!strcmp(key, "id")) {
      ok = copy_str(c->spec->app_id, sizeof(c->spec->app_id), val);
    } else if (!strcmp(key, "executable") || !strcmp(key, "helper")) {
      ok = resolve_rel_path(c->base_dir, val, c->spec->helper_path,
                            sizeof(c->spec->helper_path));
    } else if (!strcmp(key, "type")) {
      if (strcmp(val, "helper") != 0) {
        set_err(c->err, c->err_cap,
                "only type = helper is supported in shortcuts");
        ok = false;
      }
    } else if (!strcmp(key, "profile")) {
      ok = copy_str(c->spec->profile, sizeof(c->spec->profile), val);
    } else if (!strcmp(key, "observer")) {
      ok = copy_str(c->spec->app_observer, sizeof(c->spec->app_observer), val);
    } else if (!strncmp(key, "config.", 7) && key[7]) {
      if (c->spec->config_count >= VT_RUN_HERE_MAX_CONFIGS) {
        set_err(c->err, c->err_cap, "too many config entries in shortcut");
        ok = false;
      } else {
        int n = snprintf(c->spec->configs[c->spec->config_count],
                         sizeof(c->spec->configs[0]), "%s=%s", key, val);
        if (n <= 0 || (size_t)n >= sizeof(c->spec->configs[0])) {
          set_err(c->err, c->err_cap, "config entry too long");
          ok = false;
        } else {
          c->spec->config_count++;
        }
      }
    } else {
      if (c->err && c->err_cap) {
        snprintf(c->err, c->err_cap, "%s:%u: unknown app key '%s'", c->path,
                 lineno, key);
      }
      ok = false;
    }
  } else if (c->section == RH_SEC_OBS) {
    if (!strcmp(key, "id")) {
      ok = copy_str(c->spec->observer_id, sizeof(c->spec->observer_id), val);
    } else if (!strcmp(key, "executable")) {
      ok = resolve_rel_path(c->base_dir, val, c->spec->observer_exec,
                            sizeof(c->spec->observer_exec));
    } else if (!strcmp(key, "profile")) {
      ok = copy_str(c->spec->observer_profile,
                    sizeof(c->spec->observer_profile), val);
    } else if (!strcmp(key, "args")) {
      ok =
          copy_str(c->spec->observer_args, sizeof(c->spec->observer_args), val);
    } else {
      if (c->err && c->err_cap) {
        snprintf(c->err, c->err_cap, "%s:%u: unknown observer key '%s'",
                 c->path, lineno, key);
      }
      ok = false;
    }
  } else {
    set_err(c->err, c->err_cap, "key outside [app] or [observer] section");
    ok = false;
  }
  if (!ok && c->err && !c->err[0]) {
    set_err(c->err, c->err_cap, "shortcut field too long");
  }
  return ok;
}

bool vt_run_here_load_shortcut(const char *path, vt_run_here_spec *spec,
                               char *err, size_t err_cap) {
  if (!path || !*path || !spec) {
    set_err(err, err_cap, "missing shortcut path");
    return false;
  }
  memset(spec, 0, sizeof(*spec));
  char base_dir[PATH_MAX];
  char abs_shortcut[PATH_MAX];
  const char *src_path = realpath(path, abs_shortcut) ? abs_shortcut : path;
  if (!copy_str(base_dir, sizeof(base_dir), src_path)) {
    set_err(err, err_cap, "shortcut path too long");
    return false;
  }
  char *slash = strrchr(base_dir, '/');
  if (slash) {
    if (slash == base_dir) {
      base_dir[1] = '\0';
    } else {
      *slash = '\0';
    }
  } else {
    (void)copy_str(base_dir, sizeof(base_dir), ".");
  }
  shortcut_ini_ctx ctx = {
      .path = path,
      .base_dir = base_dir,
      .spec = spec,
      .err = err,
      .err_cap = err_cap,
  };
  int err_no = 0;
  if (!vt_ini_parse_file(path, 65536, shortcut_ini_cb, &ctx, &err_no)) {
    if (err_no && err && err_cap && !err[0]) {
      snprintf(err, err_cap, "could not open %s: %s", path, strerror(err_no));
    }
    return false;
  }
  if (!spec->app_id[0] || !spec->helper_path[0]) {
    set_err(err, err_cap, "shortcut requires app id and executable/helper");
    return false;
  }
  if (spec->has_observer &&
      (!spec->observer_id[0] || !spec->observer_exec[0])) {
    set_err(err, err_cap, "observer section requires id and executable");
    return false;
  }
  if (spec->has_observer && !spec->app_observer[0]) {
    (void)copy_str(spec->app_observer, sizeof(spec->app_observer),
                   spec->observer_id);
  }
  return true;
}

static bool spawn_local_host(const char *host_bin, const char *state_dir,
                             const vt_run_here_options *opts, pid_t *pid_out,
                             char *log_path, size_t log_cap, char *err,
                             size_t err_cap) {
  int ln = snprintf(log_path, log_cap, "%s/host.log", state_dir);
  if (ln <= 0 || (size_t)ln >= log_cap) {
    set_err(err, err_cap, "state directory path too long");
    return false;
  }
  int log_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if (log_fd < 0) {
    if (err && err_cap) {
      snprintf(err, err_cap, "could not open %s: %s", log_path,
               strerror(errno));
    }
    return false;
  }

  char port_buf[16] = {0};
  const char *argv[24];
  size_t argc = 0;
  argv[argc++] = host_bin;
  argv[argc++] = "--state-dir";
  argv[argc++] = state_dir;
  if (opts->port > 0) {
    snprintf(port_buf, sizeof(port_buf), "%u", (unsigned)opts->port);
    argv[argc++] = "--port";
    argv[argc++] = port_buf;
  }
  if (opts->bind_address && *opts->bind_address) {
    argv[argc++] = "--bind";
    argv[argc++] = opts->bind_address;
  }
  if (opts->advertise_address && *opts->advertise_address) {
    argv[argc++] = "--advertise";
    argv[argc++] = opts->advertise_address;
  }
  if (opts->tls_name && *opts->tls_name) {
    argv[argc++] = "--tls-name";
    argv[argc++] = opts->tls_name;
  }
  if (opts->display) {
    argv[argc++] = "--local-display";
  }
  if (opts->display_driver && *opts->display_driver) {
    argv[argc++] = "--display-driver";
    argv[argc++] = opts->display_driver;
  }
  argv[argc] = NULL;

  posix_spawnattr_t attr;
  posix_spawn_file_actions_t actions;
  if (posix_spawnattr_init(&attr) != 0) {
    close(log_fd);
    set_err(err, err_cap, "posix_spawnattr_init failed");
    return false;
  }
  if (posix_spawn_file_actions_init(&actions) != 0) {
    posix_spawnattr_destroy(&attr);
    close(log_fd);
    set_err(err, err_cap, "posix_spawn_file_actions_init failed");
    return false;
  }
  sigset_t empty;
  sigemptyset(&empty);
  pid_t pid = -1;
  int rc = -1;
  if (posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP |
                                          POSIX_SPAWN_SETSIGMASK) == 0 &&
      posix_spawnattr_setpgroup(&attr, 0) == 0 &&
      posix_spawnattr_setsigmask(&attr, &empty) == 0 &&
      posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                       O_RDONLY, 0) == 0 &&
      posix_spawn_file_actions_adddup2(&actions, log_fd, STDOUT_FILENO) == 0 &&
      posix_spawn_file_actions_adddup2(&actions, log_fd, STDERR_FILENO) == 0) {
    rc = posix_spawnp(&pid, host_bin, &actions, &attr, (char *const *)argv,
                      environ);
  }
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attr);
  close(log_fd);
  if (rc != 0 || pid <= 0) {
    if (err && err_cap) {
      snprintf(err, err_cap, "could not start %s: %s", host_bin,
               strerror(rc > 0 ? rc : errno));
    }
    return false;
  }
  *pid_out = pid;
  return true;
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

static bool wait_for_local_host(const char *sock_path, pid_t host_pid,
                                const char *log_path, vt_admin_reply *reply,
                                char *err, size_t err_cap) {
  uint64_t deadline = vt_ipc_now() + UINT64_C(5000000000);
  while (vt_ipc_now() < deadline) {
    char tmp_err[128];
    if (vt_admin_exec_local(sock_path, "status", 500, reply, tmp_err,
                            sizeof(tmp_err)) &&
        vt_admin_reply_ok(reply)) {
      return true;
    }
    if (host_pid > 0) {
      int st = 0;
      pid_t w = waitpid(host_pid, &st, WNOHANG);
      if (w == host_pid) {
        char last[256];
        read_last_log_line(log_path, last, sizeof(last));
        if (err && err_cap) {
          if (last[0]) {
            snprintf(err, err_cap, "local host exited during startup: %s",
                     last);
          } else {
            snprintf(err, err_cap, "local host exited during startup");
          }
        }
        return false;
      }
    }
    poll(NULL, 0, 50);
  }
  set_err(err, err_cap, "timed out waiting for local host control socket");
  return false;
}

static void fill_status_result(const vt_admin_reply *status_reply,
                               vt_run_here_result *result) {
  cmsgpack_arena_t *arena = cmsgpack_arena_create(2048);
  if (!arena) {
    return;
  }
  cmsgpack_use_arena(arena);
  cmsgpack *m = vt_mp_parse_map(status_reply->bytes, status_reply->len);
  if (m) {
    (void)vt_mp_get_str(m, "device_id", result->device_id,
                        sizeof(result->device_id));
    (void)vt_mp_get_str(m, "app", result->app_id, sizeof(result->app_id));
    (void)vt_mp_get_str(m, "observer", result->observer,
                        sizeof(result->observer));
    (void)vt_mp_get_str(m, "display_state", result->display_state,
                        sizeof(result->display_state));
    (void)vt_mp_get_u64(m, "generation", &result->generation);
  }
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(arena);
}

static bool query_local_status(void *ctx, vt_admin_reply *reply, char *err,
                               size_t err_cap) {
  const char *sock = ctx;
  return vt_admin_exec_local(sock, "status", 2000, reply, err, err_cap);
}

bool vt_launcher_wait_selection(vt_status_query_fn query_status, void *ctx,
                                const char *app_id, uint64_t expected_gen,
                                vt_admin_reply *final_reply, char *err,
                                size_t err_cap) {
  uint64_t deadline =
      vt_ipc_now() + (uint64_t)(VT_IPC_OPEN_TIMEOUT_MS + 5000) * 1000000ULL;
  bool finished = false;
  bool started_ok = false;
  char sel_error[256] = {0};
  char notice[256] = {0};
  while (vt_ipc_now() < deadline) {
    if (!query_status(ctx, final_reply, err, err_cap)) {
      return false;
    }
    if (!vt_admin_reply_ok(final_reply)) {
      return extract_host_error(final_reply, "status check failed", err,
                                err_cap);
    }
    char sel_app[VT_INVITE_APP_SIZE] = {0};
    char sel_res[32] = {0};
    uint64_t sel_gen = 0;
    cmsgpack_arena_t *arena = cmsgpack_arena_create(2048);
    if (arena) {
      cmsgpack_use_arena(arena);
      cmsgpack *m = vt_mp_parse_map(final_reply->bytes, final_reply->len);
      cmsgpack *sel = vt_mp_get_map(m, "selection");
      if (sel) {
        (void)vt_mp_get_str(sel, "app", sel_app, sizeof(sel_app));
        (void)vt_mp_get_str(sel, "result", sel_res, sizeof(sel_res));
        (void)vt_mp_get_u64(sel, "generation", &sel_gen);
        (void)vt_mp_get_str(sel, "error", sel_error, sizeof(sel_error));
      }
      (void)vt_mp_get_str(m, "last_notice", notice, sizeof(notice));
      cmsgpack_use_arena(NULL);
      cmsgpack_arena_destroy(arena);
    }
    bool gen_matches =
        !expected_gen || sel_gen == expected_gen || sel_gen > expected_gen;
    if (!strcmp(sel_app, app_id) && gen_matches && sel_res[0] &&
        strcmp(sel_res, "pending") != 0) {
      finished = true;
      started_ok = strcmp(sel_res, "ok") == 0;
      break;
    }
    poll(NULL, 0, 50);
  }
  if (!finished) {
    set_err(err, err_cap, "timed out waiting for app startup");
    return false;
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
    return false;
  }
  bool idle = false;
  char active_app[VT_INVITE_APP_SIZE] = {0};
  (void)vt_admin_reply_get_bool(final_reply, "idle", &idle);
  (void)vt_admin_reply_get_str(final_reply, "app", active_app,
                               sizeof(active_app));
  if (idle || strcmp(active_app, app_id) != 0) {
    if (err && err_cap) {
      if (notice[0]) {
        snprintf(err, err_cap, "app failed after startup (%s)", notice);
      } else {
        snprintf(err, err_cap, "app failed after startup");
      }
    }
    return false;
  }
  return true;
}

bool vt_run_here_exec(const vt_run_here_spec *spec,
                      const vt_run_here_options *opts,
                      vt_run_here_result *result, char *err, size_t err_cap) {
  if (err && err_cap) {
    err[0] = '\0';
  }
  if (!spec || !spec->app_id[0] || !spec->helper_path[0] || !opts || !result) {
    set_err(err, err_cap, "invalid run-here arguments");
    return false;
  }
  memset(result, 0, sizeof(*result));
  if (opts->state_dir && *opts->state_dir) {
    if (!copy_str(result->state_dir, sizeof(result->state_dir),
                  opts->state_dir)) {
      set_err(err, err_cap, "state directory path too long");
      return false;
    }
  } else if (!default_state_dir(result->state_dir, sizeof(result->state_dir))) {
    set_err(err, err_cap, "could not determine device state directory");
    return false;
  }
  if (!mkdir_p(result->state_dir, 0700)) {
    if (err && err_cap) {
      snprintf(err, err_cap, "could not create state directory %s: %s",
               result->state_dir, strerror(errno));
    }
    return false;
  }
  int sn = snprintf(result->control_socket, sizeof(result->control_socket),
                    "%s/control.sock", result->state_dir);
  if (sn <= 0 || (size_t)sn >= sizeof(result->control_socket)) {
    set_err(err, err_cap, "control socket path too long");
    return false;
  }

  vt_admin_reply reply = {0};
  char tmp_err[256];
  if (vt_admin_exec_local(result->control_socket, "status", 1500, &reply,
                          tmp_err, sizeof(tmp_err)) &&
      vt_admin_reply_ok(&reply)) {
    result->reused_host = true;
  } else {
    char host_bin[PATH_MAX];
    find_host_binary(opts->host_bin, host_bin, sizeof(host_bin));
    pid_t host_pid = -1;
    char log_path[600];
    if (!spawn_local_host(host_bin, result->state_dir, opts, &host_pid,
                          log_path, sizeof(log_path), err, err_cap)) {
      return false;
    }
    if (!wait_for_local_host(result->control_socket, host_pid, log_path, &reply,
                             err, err_cap)) {
      return false;
    }
    uint64_t winner_pid = 0;
    result->reused_host = !vt_admin_reply_get_u64(&reply, "pid", &winner_pid) ||
                          winner_pid != (uint64_t)host_pid;
  }

  uint64_t running_port = 0;
  if (opts->port && (!vt_admin_reply_get_u64(&reply, "port", &running_port) ||
                     running_port != opts->port)) {
    set_err(err, err_cap,
            "requested --port conflicts with the running host. Restart the "
            "host with the requested port");
    return false;
  }
  const char *requested[] = {opts->bind_address, opts->advertise_address,
                             opts->tls_name};
  const char *fields[] = {"bind", "advertise", "tls_name"};
  for (size_t i = 0; i < 3; i++) {
    char actual[512];
    if (requested[i] && requested[i][0] &&
        (!vt_admin_reply_get_str(&reply, fields[i], actual, sizeof(actual)) ||
         strcmp(actual, requested[i]) != 0)) {
      if (err && err_cap) {
        snprintf(err, err_cap, "requested --%s conflicts with the running host",
                 i == 2 ? "tls-name" : fields[i]);
      }
      return false;
    }
  }
  fill_status_result(&reply, result);
  bool idle = true;
  (void)vt_admin_reply_get_bool(&reply, "idle", &idle);
  if (!idle && result->app_id[0] && strcmp(result->app_id, spec->app_id) != 0) {
    bool allow = opts->replace;
    if (!allow && opts->confirm_replace) {
      allow = opts->confirm_replace(opts->confirm_ctx, result->app_id,
                                    spec->app_id);
    }
    if (!allow) {
      result->displaced_declined = true;
      if (err && err_cap) {
        snprintf(err, err_cap,
                 "another app '%s' is currently running (pass --replace to "
                 "switch)",
                 result->app_id);
      }
      return false;
    }
  }

  /* register optional observer before the app referencing it */
  if (spec->has_observer) {
    char prof_arg[VT_INVITE_PROFILE_SIZE + 16];
    char args_arg[sizeof(spec->observer_args) + 16];
    char *oargv[8];
    int oargc = 0;
    oargv[oargc++] = "deploy-observer";
    oargv[oargc++] = (char *)spec->observer_id;
    oargv[oargc++] = (char *)spec->observer_exec;
    if (spec->observer_profile[0]) {
      snprintf(prof_arg, sizeof(prof_arg), "profile=%s",
               spec->observer_profile);
      oargv[oargc++] = prof_arg;
    }
    if (spec->observer_args[0]) {
      snprintf(args_arg, sizeof(args_arg), "args=%s", spec->observer_args);
      oargv[oargc++] = args_arg;
    }
    char cmd[8192];
    if (!vt_admin_join_args(oargc, oargv, 0, cmd, sizeof(cmd))) {
      set_err(err, err_cap, "observer deployment command too long");
      return false;
    }
    if (!vt_admin_exec_local(result->control_socket, cmd,
                             VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply, err,
                             err_cap)) {
      return false;
    }
    if (!vt_admin_reply_ok(&reply)) {
      return extract_host_error(&reply, "observer deployment failed", err,
                                err_cap);
    }
  }

  /* register the trusted app through the owner socket */
  char helper_arg[sizeof(spec->helper_path) + 16];
  char prof_arg[VT_INVITE_PROFILE_SIZE + 16];
  char obs_arg[VT_INVITE_APP_SIZE + 16];
  snprintf(helper_arg, sizeof(helper_arg), "helper:%s", spec->helper_path);
  char *aargv[VT_RUN_HERE_MAX_CONFIGS + 8];
  int aargc = 0;
  aargv[aargc++] = "deploy-app";
  aargv[aargc++] = (char *)spec->app_id;
  aargv[aargc++] = helper_arg;
  if (spec->profile[0]) {
    snprintf(prof_arg, sizeof(prof_arg), "profile=%s", spec->profile);
    aargv[aargc++] = prof_arg;
  }
  if (spec->app_observer[0]) {
    snprintf(obs_arg, sizeof(obs_arg), "observer=%s", spec->app_observer);
    aargv[aargc++] = obs_arg;
  }
  for (size_t i = 0; i < spec->config_count; i++) {
    aargv[aargc++] = (char *)spec->configs[i];
  }
  char deploy_cmd[8192];
  if (!vt_admin_join_args(aargc, aargv, 0, deploy_cmd, sizeof(deploy_cmd))) {
    set_err(err, err_cap, "app deployment command too long");
    return false;
  }
  if (!vt_admin_exec_local(result->control_socket, deploy_cmd,
                           VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply, err, err_cap)) {
    return false;
  }
  if (!vt_admin_reply_ok(&reply)) {
    return extract_host_error(&reply, "app deployment failed", err, err_cap);
  }

  /* check whether the exact requested app and revision are already running */
  if (!vt_admin_exec_local(result->control_socket, "list",
                           VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply, err, err_cap) ||
      !vt_admin_reply_ok(&reply)) {
    if (!err || !err_cap || !err[0]) {
      return extract_host_error(&reply, "could not list host apps", err,
                                err_cap);
    }
    return false;
  }
  bool already_active = false;
  cmsgpack_arena_t *list_arena = cmsgpack_arena_create(4096);
  if (list_arena) {
    cmsgpack_use_arena(list_arena);
    cmsgpack *m = vt_mp_parse_map(reply.bytes, reply.len);
    cmsgpack *app = vt_mp_array_find(m, "apps", "id", spec->app_id);
    if (app) {
      (void)vt_mp_get_bool(app, "active", &already_active);
    }
    cmsgpack_use_arena(NULL);
    cmsgpack_arena_destroy(list_arena);
  }

  const char *want_observer =
      opts->observer_override && *opts->observer_override
          ? opts->observer_override
          : (spec->app_observer[0] ? spec->app_observer : "none");

  if (already_active) {
    /* keep the live app running without restarting; only adjust observer if
     * an explicit override or default differs */
    if (opts->observer_override && *opts->observer_override) {
      if (!strcmp(opts->observer_override, "none")) {
        if (result->observer[0]) {
          if (!vt_admin_exec_local(result->control_socket, "observer-stop",
                                   VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply, err,
                                   err_cap)) {
            return false;
          }
          if (!vt_admin_reply_ok(&reply)) {
            return extract_host_error(&reply, "observer stop failed", err,
                                      err_cap);
          }
        }
      } else if (strcmp(result->observer, opts->observer_override) != 0) {
        char ocmd[256];
        char *oa[2] = {"observer-attach", (char *)opts->observer_override};
        if (!vt_admin_join_args(2, oa, 0, ocmd, sizeof(ocmd))) {
          set_err(err, err_cap, "observer command too long");
          return false;
        }
        if (!vt_admin_exec_local(result->control_socket, ocmd,
                                 VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply, err,
                                 err_cap)) {
          return false;
        }
        if (!vt_admin_reply_ok(&reply)) {
          return extract_host_error(&reply, "observer attach failed", err,
                                    err_cap);
        }
      }
    }
    if (vt_admin_exec_local(result->control_socket, "status",
                            VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply, err,
                            err_cap) &&
        vt_admin_reply_ok(&reply)) {
      fill_status_result(&reply, result);
    }
    result->reused_app = true;
  } else {
    char sel_cmd[512];
    char *sargv[3] = {"select", (char *)spec->app_id, (char *)want_observer};
    if (!vt_admin_join_args(3, sargv, 0, sel_cmd, sizeof(sel_cmd))) {
      set_err(err, err_cap, "select command too long");
      return false;
    }
    if (!vt_admin_exec_local(result->control_socket, sel_cmd,
                             VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply, err,
                             err_cap)) {
      return false;
    }
    if (!vt_admin_reply_ok(&reply)) {
      return extract_host_error(&reply, "app selection failed", err, err_cap);
    }
    uint64_t expected_gen = 0;
    (void)vt_admin_reply_get_u64(&reply, "generation", &expected_gen);
    if (!vt_launcher_wait_selection(query_local_status, result->control_socket,
                                    spec->app_id, expected_gen, &reply, err,
                                    err_cap)) {
      return false;
    }
    fill_status_result(&reply, result);
    result->reused_app = false;
  }

  /* only update the boot default after confirmed startup */
  if (opts->set_default) {
    char dcmd[256];
    char *da[2] = {"default-app", (char *)spec->app_id};
    if (!vt_admin_join_args(2, da, 0, dcmd, sizeof(dcmd)) ||
        !vt_admin_exec_local(result->control_socket, dcmd,
                             VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply, err,
                             err_cap) ||
        !vt_admin_reply_ok(&reply)) {
      if (!err || !err_cap || !err[0]) {
        return extract_host_error(&reply, "could not save default app", err,
                                  err_cap);
      }
      return false;
    }
  }
  return true;
}
