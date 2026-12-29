#define _GNU_SOURCE

#include "host/display.h"
#include "ipc/wire.h"
#include "platform/platform.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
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

static const uint64_t observer_ready_timeout_ns = UINT64_C(10000000000);
static const uint64_t poll_interval_ns = UINT64_C(50000000);
static const uint64_t waiting_restart_base_ns = UINT64_C(250000000);
static const uint64_t waiting_stable_ns = UINT64_C(5000000000);
enum { WAITING_CRASH_LIMIT = 5 };

typedef struct display_child {
  pid_t pid;
  uint64_t deadline;
  struct display_child *next;
} display_child;

struct vt_display_supervisor {
  display_child *children;
  vt_display_config config;
  bool observer_pending;
  vt_observer_def pending_observer;
  vt_invites *pending_invites;
  vt_display_state state;
  char observer_id[VT_CATALOG_ID_MAX];
  uint64_t observer_generation;
  uint64_t start_deadline_ns;
  pid_t waiting_pid;
  int waiting_ready_fd;
  bool waiting_ready;
  uint64_t waiting_ready_since_ns;
  uint64_t waiting_restart_at_ns;
  unsigned waiting_crash_count;
  pid_t observer_pid;
  int observer_ready_fd;
  int observer_err_fd;
  char observer_err[128];
  char invite_path[600];
  uint64_t ready_count;
  uint64_t crash_count;
  char last_error[160];
};

static void close_fd(int *fd) {
  if (*fd >= 0) {
    close(*fd);
    *fd = -1;
  }
}

static bool is_exclusive_display(const vt_display_config *cfg);
static bool has_retired(const vt_display_supervisor *sup);

static void retire_child(vt_display_supervisor *sup, pid_t *pid) {
  if (*pid <= 0)
    return;
  uint64_t grace_ns = is_exclusive_display(&sup->config) ? UINT64_C(500000000)
                                                         : UINT64_C(200000000);
  for (display_child *c = sup->children; c; c = c->next) {
    if (c->pid != *pid)
      continue;
    if (!c->deadline) {
      kill(-c->pid, SIGTERM);
      kill(c->pid, SIGTERM);
      c->deadline = vt_ipc_now() + grace_ns;
    }
    break;
  }
  *pid = -1;
}

static void forget_child(vt_display_supervisor *sup, pid_t pid) {
  display_child **link = &sup->children;
  while (*link) {
    display_child *c = *link;
    if (c->pid == pid) {
      /* leader has exited; stop any remaining descendants */
      kill(-pid, SIGKILL);
      *link = c->next;
      free(c);
      return;
    }
    link = &c->next;
  }
}

static void reap_retired(vt_display_supervisor *sup, uint64_t now) {
  display_child **link = &sup->children;
  while (*link) {
    display_child *c = *link;
    if (!c->deadline) {
      link = &c->next;
      continue;
    }
    pid_t result = waitpid(c->pid, NULL, WNOHANG);
    if (result == c->pid || (result < 0 && errno == ECHILD)) {
      kill(-c->pid, SIGKILL);
      *link = c->next;
      free(c);
      continue;
    }
    if (now >= c->deadline) {
      kill(-c->pid, SIGKILL);
      kill(c->pid, SIGKILL);
    }
    link = &c->next;
  }
}

static bool resolve_waiting_bin(const vt_display_config *cfg, char *out,
                                size_t cap) {
  if (cfg->waiting_bin[0]) {
    snprintf(out, cap, "%s", cfg->waiting_bin);
    return access(out, X_OK) == 0;
  }
  char exe[480];
  if (!vt_executable_path(exe, sizeof(exe))) {
    return false;
  }
  char *slash = strrchr(exe, '/');
  if (!slash) {
    return false;
  }
  *slash = '\0';
  int n = snprintf(out, cap, "%s/vultitap-client", exe);
  return n > 0 && (size_t)n < cap && access(out, X_OK) == 0;
}

static void drain_observer_stderr(vt_display_supervisor *sup) {
  if (!sup || sup->observer_err_fd < 0) {
    return;
  }
  char buf[512];
  for (;;) {
    ssize_t n = read(sup->observer_err_fd, buf, sizeof(buf));
    if (n <= 0) {
      if (n == 0 ||
          (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        close_fd(&sup->observer_err_fd);
      }
      break;
    }
    /* keep the last non-empty printable line */
    const char *p = buf;
    const char *end = buf + n;
    while (p < end) {
      const char *nl = memchr(p, '\n', (size_t)(end - p));
      const char *line_end = nl ? nl : end;
      while (p < line_end && (*p == ' ' || *p == '\t' || *p == '\r')) {
        p++;
      }
      while (line_end > p && (line_end[-1] == ' ' || line_end[-1] == '\t' ||
                              line_end[-1] == '\r')) {
        line_end--;
      }
      if (line_end > p) {
        size_t out = 0;
        for (const char *c = p;
             c < line_end && out + 1 < sizeof(sup->observer_err); c++) {
          unsigned char ch = (unsigned char)*c;
          sup->observer_err[out++] = (ch >= 32 && ch < 127) ? (char)ch : ' ';
        }
        while (out > 0 && sup->observer_err[out - 1] == ' ') {
          out--;
        }
        sup->observer_err[out] = '\0';
      }
      p = nl ? nl + 1 : end;
    }
  }
}

static pid_t spawn_display_child(vt_display_supervisor *sup, char *const argv[],
                                 int ready_write_fd, int err_write_fd,
                                 const char *display_driver,
                                 bool local_observer) {
  display_child *child = calloc(1, sizeof(*child));
  if (!child)
    return -1;
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0) {
    free(child);
    return -1;
  }
  posix_spawnattr_t attr;
  if (posix_spawnattr_init(&attr) != 0) {
    posix_spawn_file_actions_destroy(&actions);
    free(child);
    return -1;
  }
  int child_ready_fd = fcntl(ready_write_fd, F_DUPFD_CLOEXEC, 10);
  int child_err_fd =
      err_write_fd >= 0 ? fcntl(err_write_fd, F_DUPFD_CLOEXEC, 10) : -1;
  if (child_ready_fd < 0 || (err_write_fd >= 0 && child_err_fd < 0)) {
    if (child_ready_fd >= 0) {
      close(child_ready_fd);
    }
    if (child_err_fd >= 0) {
      close(child_err_fd);
    }
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    free(child);
    return -1;
  }
  sigset_t empty_mask, default_sigs;
  sigemptyset(&empty_mask);
  sigfillset(&default_sigs);

  /* build child environment inheriting host display/audio vars */
  size_t env_total = 0;
  if (environ) {
    for (char **p = environ; *p; p++) {
      env_total++;
    }
  }
  char **envp = malloc((env_total + 4) * sizeof(*envp));
  if (!envp) {
    close(child_ready_fd);
    if (child_err_fd >= 0) {
      close(child_err_fd);
    }
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    free(child);
    return -1;
  }
  size_t envc = 0;
  if (environ) {
    for (char **p = environ; *p; p++) {
      if (!strncmp(*p, "VULTITAP_READY_FD=", 18) ||
          !strncmp(*p, "VULTITAP_LOCAL_OBSERVER=", 24) ||
          (display_driver && *display_driver &&
           (!strncmp(*p, "SDL_VIDEO_DRIVER=", 17) ||
            !strncmp(*p, "SDL_VIDEODRIVER=", 16)))) {
        continue;
      }
      envp[envc++] = *p;
    }
  }
  char ready_env[64];
  snprintf(ready_env, sizeof(ready_env), "VULTITAP_READY_FD=5");
  envp[envc++] = ready_env;
  char obs_env[64];
  if (local_observer) {
    snprintf(obs_env, sizeof(obs_env), "VULTITAP_LOCAL_OBSERVER=1");
    envp[envc++] = obs_env;
  }
  char drv_env[96];
  if (display_driver && *display_driver) {
    snprintf(drv_env, sizeof(drv_env), "SDL_VIDEO_DRIVER=%s", display_driver);
    envp[envc++] = drv_env;
  }
  envp[envc] = NULL;

  pid_t pid = -1;
  int stderr_src = child_err_fd >= 0 ? child_err_fd : STDIN_FILENO;
  if (posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP |
                                          POSIX_SPAWN_SETSIGMASK |
                                          POSIX_SPAWN_SETSIGDEF) == 0 &&
      posix_spawnattr_setpgroup(&attr, 0) == 0 &&
      posix_spawnattr_setsigmask(&attr, &empty_mask) == 0 &&
      posix_spawnattr_setsigdefault(&attr, &default_sigs) == 0 &&
      posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                       O_RDWR, 0) == 0 &&
      posix_spawn_file_actions_adddup2(&actions, STDIN_FILENO, STDOUT_FILENO) ==
          0 &&
      posix_spawn_file_actions_adddup2(&actions, stderr_src, STDERR_FILENO) ==
          0 &&
      posix_spawn_file_actions_adddup2(&actions, child_ready_fd, 5) == 0 &&
      vt_spawn_configure_close(&attr, &actions, 6) &&
      posix_spawn(&pid, argv[0], &actions, &attr, argv, envp) != 0) {
    pid = -1;
  }
  free(envp);
  close(child_ready_fd);
  if (child_err_fd >= 0) {
    close(child_err_fd);
  }
  posix_spawnattr_destroy(&attr);
  posix_spawn_file_actions_destroy(&actions);
  if (pid > 0) {
    child->pid = pid;
    child->next = sup->children;
    sup->children = child;
  } else
    free(child);
  return pid;
}

static void start_waiting_screen(vt_display_supervisor *sup) {
  if (!sup->config.enabled || sup->state == VT_DISPLAY_UNAVAILABLE) {
    return;
  }
  if (sup->waiting_pid > 0) {
    return;
  }
  if (is_exclusive_display(&sup->config) &&
      (has_retired(sup) || sup->observer_pending || sup->observer_pid > 0))
    return;
  char bin[512];
  if (!resolve_waiting_bin(&sup->config, bin, sizeof(bin))) {
    sup->state = VT_DISPLAY_UNAVAILABLE;
    snprintf(sup->last_error, sizeof(sup->last_error),
             "waiting screen binary unavailable");
    return;
  }
  int pfd[2];
  if (pipe(pfd) != 0) {
    return;
  }
  (void)fcntl(pfd[0], F_SETFL, O_NONBLOCK);
  (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
  (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
  char *argv[] = {bin, "--waiting-screen", NULL};
  pid_t pid = spawn_display_child(sup, argv, pfd[1], -1,
                                  sup->config.display_driver, false);
  close(pfd[1]);
  if (pid <= 0) {
    close(pfd[0]);
    sup->state = VT_DISPLAY_UNAVAILABLE;
    snprintf(sup->last_error, sizeof(sup->last_error),
             "could not start waiting screen");
    return;
  }
  sup->waiting_pid = pid;
  sup->waiting_ready_fd = pfd[0];
  sup->waiting_ready = false;
  sup->waiting_ready_since_ns = 0;
  sup->waiting_restart_at_ns = 0;
  if (sup->observer_pid <= 0) {
    sup->state = VT_DISPLAY_WAITING;
  }
}

static void stop_waiting_screen(vt_display_supervisor *sup) {
  close_fd(&sup->waiting_ready_fd);
  retire_child(sup, &sup->waiting_pid);
  sup->waiting_ready = false;
  sup->waiting_ready_since_ns = 0;
  sup->waiting_restart_at_ns = 0;
}

static void revoke_local_observer_auth(vt_invites *invites,
                                       vt_net_host *net_host) {
  if (net_host) {
    vt_net_host_revoke_local_observer(net_host);
  } else if (invites) {
    (void)vt_invites_revoke_local_observer(invites);
  }
}

static void cleanup_observer_locked(vt_display_supervisor *sup,
                                    vt_net_host *net_host) {
  revoke_local_observer_auth(sup->pending_invites, net_host);
  sup->observer_pending = false;
  sup->pending_invites = NULL;
  close_fd(&sup->observer_ready_fd);
  close_fd(&sup->observer_err_fd);
  sup->observer_err[0] = '\0';
  retire_child(sup, &sup->observer_pid);
  if (sup->invite_path[0]) {
    unlink(sup->invite_path);
    sup->invite_path[0] = '\0';
  }
  sup->observer_id[0] = '\0';
  sup->observer_generation = 0;
  sup->start_deadline_ns = 0;
}

vt_display_supervisor *vt_display_create(const vt_display_config *config) {
  vt_display_supervisor *sup = calloc(1, sizeof(*sup));
  if (!sup) {
    return NULL;
  }
  if (config) {
    sup->config = *config;
  }
  sup->waiting_pid = -1;
  sup->observer_pid = -1;
  sup->waiting_ready_fd = -1;
  sup->observer_ready_fd = -1;
  sup->observer_err_fd = -1;
  sup->state = sup->config.enabled ? VT_DISPLAY_WAITING : VT_DISPLAY_DISABLED;
  if (sup->config.enabled) {
    start_waiting_screen(sup);
  }
  return sup;
}

static bool is_exclusive_display(const vt_display_config *cfg) {
  const char *forced = getenv("VULTITAP_DISPLAY_EXCLUSIVE");
  if (forced && *forced) {
    return !strcmp(forced, "1") || !strcmp(forced, "true");
  }
  const char *drv = (cfg && cfg->display_driver[0])
                        ? cfg->display_driver
                        : getenv("SDL_VIDEO_DRIVER");
  if (!drv || !*drv) {
    drv = getenv("SDL_VIDEODRIVER");
  }
  if (drv && *drv) {
    return !strcmp(drv, "kmsdrm") || !strcmp(drv, "directfb") ||
           !strcmp(drv, "fbcon") || !strcmp(drv, "rpi") ||
           !strcmp(drv, "vivante");
  }
  const char *wl = getenv("WAYLAND_DISPLAY");
  const char *x11 = getenv("DISPLAY");
  return (!wl || !*wl) && (!x11 || !*x11);
}

static bool has_retired(const vt_display_supervisor *sup) {
  for (const display_child *c = sup->children; c; c = c->next) {
    if (c->deadline) {
      return true;
    }
  }
  return false;
}

static void drain_retired(vt_display_supervisor *sup) {
  uint64_t deadline = vt_ipc_now() + UINT64_C(500000000);
  while (has_retired(sup) && vt_ipc_now() < deadline) {
    reap_retired(sup, vt_ipc_now());
    if (has_retired(sup)) {
      poll(NULL, 0, 5);
    }
  }
  display_child **link = &sup->children;
  while (*link) {
    display_child *c = *link;
    if (!c->deadline) {
      link = &c->next;
      continue;
    }
    kill(-c->pid, SIGKILL);
    kill(c->pid, SIGKILL);
    while (waitpid(c->pid, NULL, 0) < 0 && errno == EINTR) {
    }
    *link = c->next;
    free(c);
  }
}

void vt_display_destroy(vt_display_supervisor *sup, vt_net_host *net_host) {
  if (!sup) {
    return;
  }
  cleanup_observer_locked(sup, net_host);
  stop_waiting_screen(sup);
  /* destruction runs after the service loop; allow graceful exit, then reap */
  drain_retired(sup);
  free(sup);
}

static size_t split_args(char *copy, char *out[], size_t max) {
  size_t count = 0;
  char *p = copy;
  while (*p && count < max) {
    while (*p && isspace((unsigned char)*p)) {
      p++;
    }
    if (!*p) {
      break;
    }
    if (*p == '\'' || *p == '"') {
      char quote = *p++;
      out[count++] = p;
      while (*p && *p != quote) {
        p++;
      }
      if (*p == quote) {
        *p++ = '\0';
      }
    } else {
      out[count++] = p;
      while (*p && !isspace((unsigned char)*p)) {
        p++;
      }
      if (*p) {
        *p++ = '\0';
      }
    }
  }
  return count;
}

static bool launch_observer(vt_display_supervisor *sup,
                            const vt_observer_def *observer,
                            vt_invites *invites, vt_net_host *net_host,
                            char *err, size_t err_cap) {
  int pfd[2];
  if (pipe(pfd) != 0) {
    unlink(sup->invite_path);
    sup->invite_path[0] = '\0';
    revoke_local_observer_auth(invites, net_host);

    if (err && err_cap) {
      snprintf(err, err_cap, "pipe failed");
    }
    return false;
  }
  (void)fcntl(pfd[0], F_SETFL, O_NONBLOCK);
  (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
  (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);

  char args_copy[VT_CATALOG_ARGS_MAX];
  snprintf(args_copy, sizeof(args_copy), "%s", observer->args);
  char *argv[40];
  size_t argc = 0;
  argv[argc++] = (char *)observer->executable;
  argv[argc++] = sup->invite_path;
  argc += split_args(args_copy, argv + argc, 36);
  argv[argc] = NULL;

  int efd[2] = {-1, -1};
  if (pipe(efd) == 0) {
    (void)fcntl(efd[0], F_SETFL, O_NONBLOCK);
    (void)fcntl(efd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(efd[1], F_SETFD, FD_CLOEXEC);
  }
  sup->observer_err[0] = '\0';
  pid_t pid = spawn_display_child(sup, argv, pfd[1], efd[1],
                                  sup->config.display_driver, true);
  close(pfd[1]);
  if (efd[1] >= 0) {
    close(efd[1]);
  }
  if (pid <= 0) {
    close(pfd[0]);
    if (efd[0] >= 0) {
      close(efd[0]);
    }
    unlink(sup->invite_path);
    sup->invite_path[0] = '\0';
    revoke_local_observer_auth(invites, net_host);

    if (err && err_cap) {
      snprintf(err, err_cap, "could not launch observer process");
    }
    return false;
  }

  sup->observer_pid = pid;
  sup->observer_ready_fd = pfd[0];
  sup->observer_err_fd = efd[0];
  sup->observer_pending = false;
  sup->start_deadline_ns = vt_ipc_now() + observer_ready_timeout_ns;
  return true;
}

bool vt_display_attach_observer(vt_display_supervisor *sup,
                                const vt_observer_def *observer,
                                uint64_t generation, const char *app_id,
                                vt_invites *invites, vt_net_host *net_host,
                                char *err, size_t err_cap) {
  if (!sup || !sup->config.enabled) {
    if (err && err_cap) {
      snprintf(err, err_cap, "local display is disabled");
    }
    return false;
  }
  if (sup->state == VT_DISPLAY_UNAVAILABLE) {
    if (err && err_cap) {
      snprintf(err, err_cap, "local display is unavailable");
    }
    return false;
  }
  if (!observer || !observer->executable[0] || !invites || !generation) {
    if (err && err_cap) {
      snprintf(err, err_cap, "invalid observer or inactive app");
    }
    return false;
  }
  if (!vt_catalog_executable_available(observer->executable)) {
    if (err && err_cap) {
      snprintf(err, err_cap, "observer executable not found: %s",
               observer->executable);
    }
    return false;
  }

  /* queue exclusive handoff: polling reaps the previous owner before spawn */
  bool exclusive = is_exclusive_display(&sup->config);
  cleanup_observer_locked(sup, net_host);
  if (exclusive) {
    stop_waiting_screen(sup);
  } else {
    start_waiting_screen(sup);
    if (sup->state == VT_DISPLAY_UNAVAILABLE) {
      if (err && err_cap) {
        snprintf(err, err_cap, "local display became unavailable");
      }
      return false;
    }
  }

  char token[VT_INVITE_TEXT_SIZE];
  if (!vt_invites_create_local_observer(invites, generation, app_id, token)) {
    if (exclusive) {
      sup->state = VT_DISPLAY_WAITING;
      start_waiting_screen(sup);
    }
    if (err && err_cap) {
      snprintf(err, err_cap, "could not create local observer attachment");
    }
    return false;
  }
  const char *dir = sup->config.state_dir[0] ? sup->config.state_dir : "/tmp";
  snprintf(sup->invite_path, sizeof(sup->invite_path),
           "%s/.local-observer-%ld-%llu.vti", dir, (long)getpid(),
           (unsigned long long)generation);
  unlink(sup->invite_path);
  bool wrote = vt_invite_write_file(sup->invite_path, token);
  vt_secure_zero(token, sizeof(token));
  if (!wrote) {
    sup->invite_path[0] = '\0';
    revoke_local_observer_auth(invites, net_host);
    if (exclusive) {
      sup->state = VT_DISPLAY_WAITING;
      start_waiting_screen(sup);
    }
    if (err && err_cap) {
      snprintf(err, err_cap, "could not stage local observer credential");
    }
    return false;
  }

  sup->pending_observer = *observer;
  sup->pending_invites = invites;
  sup->observer_pending = true;
  snprintf(sup->observer_id, sizeof(sup->observer_id), "%s", observer->id);
  sup->observer_generation = generation;
  sup->start_deadline_ns = 0;
  sup->last_error[0] = '\0';
  sup->state = VT_DISPLAY_STARTING;
  if (exclusive && has_retired(sup))
    return true;
  if (launch_observer(sup, observer, invites, net_host, err, err_cap))
    return true;
  cleanup_observer_locked(sup, net_host);
  sup->state = VT_DISPLAY_WAITING;
  start_waiting_screen(sup);
  return false;
}

void vt_display_stop_observer(vt_display_supervisor *sup,
                              vt_net_host *net_host) {
  if (!sup) {
    return;
  }
  cleanup_observer_locked(sup, net_host);
  if (sup->config.enabled && sup->state != VT_DISPLAY_UNAVAILABLE) {
    sup->state = VT_DISPLAY_WAITING;
    start_waiting_screen(sup);
  }
}

void vt_display_on_app_change(vt_display_supervisor *sup, const char *app_id,
                              uint64_t generation,
                              const vt_observer_def *observer,
                              vt_invites *invites, vt_net_host *net_host) {
  if (!sup || !sup->config.enabled) {
    return;
  }
  if (app_id && *app_id && observer && sup->state != VT_DISPLAY_UNAVAILABLE) {
    if (!is_exclusive_display(&sup->config)) {
      vt_display_stop_observer(sup, net_host);
    }
    char err[160];
    if (!vt_display_attach_observer(sup, observer, generation, app_id, invites,
                                    net_host, err, sizeof(err))) {
      snprintf(sup->last_error, sizeof(sup->last_error), "%s", err);
      if (is_exclusive_display(&sup->config)) {
        vt_display_stop_observer(sup, net_host);
      }
    }
    return;
  }
  vt_display_stop_observer(sup, net_host);
}

static bool poll_ready_pipe(int *fd, bool *eof) {
  *eof = false;
  if (*fd < 0) {
    return false;
  }
  char buf[64];
  ssize_t n = read(*fd, buf, sizeof(buf) - 1);
  if (n > 0) {
    buf[n] = '\0';
    if (strstr(buf, "READY") != NULL) {
      close_fd(fd);
      return true;
    }
  } else if (n == 0) {
    close_fd(fd);
    *eof = true;
  }
  return false;
}

uint64_t vt_display_poll(vt_display_supervisor *sup, vt_net_host *net_host,
                         uint64_t now_ns) {
  if (!sup || !sup->config.enabled) {
    return UINT64_MAX;
  }
  reap_retired(sup, now_ns);
  if (sup->observer_pending && !has_retired(sup)) {
    char err[160];
    if (!launch_observer(sup, &sup->pending_observer, sup->pending_invites,
                         net_host, err, sizeof(err))) {
      snprintf(sup->last_error, sizeof(sup->last_error), "%s", err);
      cleanup_observer_locked(sup, net_host);
      sup->state = VT_DISPLAY_WAITING;
      start_waiting_screen(sup);
    }
  }
  if (sup->waiting_pid > 0) {
    bool eof = false;
    if (poll_ready_pipe(&sup->waiting_ready_fd, &eof)) {
      sup->waiting_ready = true;
      sup->waiting_ready_since_ns = now_ns;
    }
    if (sup->waiting_ready && sup->waiting_crash_count &&
        sup->waiting_ready_since_ns &&
        now_ns - sup->waiting_ready_since_ns >= waiting_stable_ns) {
      sup->waiting_crash_count = 0;
    }
    int status = 0;
    pid_t res = waitpid(sup->waiting_pid, &status, WNOHANG);
    if (res > 0 || (res < 0 && errno == ECHILD)) {
      forget_child(sup, sup->waiting_pid);
      sup->waiting_pid = -1;
      close_fd(&sup->waiting_ready_fd);
      bool clean_exit =
          res > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
      if (!sup->waiting_ready && !clean_exit) {
        sup->state = VT_DISPLAY_UNAVAILABLE;
        snprintf(sup->last_error, sizeof(sup->last_error),
                 "local display unavailable (waiting screen exited)");
        cleanup_observer_locked(sup, net_host);
      } else if (sup->state == VT_DISPLAY_WAITING) {
        sup->waiting_crash_count++;
        if (sup->waiting_crash_count >= WAITING_CRASH_LIMIT) {
          sup->state = VT_DISPLAY_UNAVAILABLE;
          snprintf(sup->last_error, sizeof(sup->last_error),
                   "local display unavailable (waiting screen exited "
                   "repeatedly)");
          cleanup_observer_locked(sup, net_host);
        } else {
          sup->waiting_restart_at_ns =
              now_ns + waiting_restart_base_ns * sup->waiting_crash_count;
        }
      }
    }
  } else if (sup->state == VT_DISPLAY_WAITING &&
             now_ns >= sup->waiting_restart_at_ns) {
    start_waiting_screen(sup);
  }

  if (sup->observer_pid > 0) {
    drain_observer_stderr(sup);
    bool eof = false;
    if (sup->state == VT_DISPLAY_STARTING &&
        poll_ready_pipe(&sup->observer_ready_fd, &eof)) {
      sup->state = VT_DISPLAY_ACTIVE;
      sup->ready_count++;
      sup->waiting_crash_count = 0;
      stop_waiting_screen(sup);
    }
    int status = 0;
    pid_t res = waitpid(sup->observer_pid, &status, WNOHANG);
    if (res > 0 || (res < 0 && errno == ECHILD)) {
      drain_observer_stderr(sup);
      forget_child(sup, sup->observer_pid);
      sup->observer_pid = -1;
      sup->crash_count++;
      if (sup->observer_err[0]) {
        snprintf(sup->last_error, sizeof(sup->last_error),
                 "local observer %.32s exited unexpectedly: %.96s",
                 sup->observer_id, sup->observer_err);
      } else {
        snprintf(sup->last_error, sizeof(sup->last_error),
                 "local observer %.64s exited unexpectedly", sup->observer_id);
      }
      cleanup_observer_locked(sup, net_host);
      if (sup->state != VT_DISPLAY_UNAVAILABLE) {
        sup->state = VT_DISPLAY_WAITING;
        start_waiting_screen(sup);
      }
    } else if (sup->state == VT_DISPLAY_STARTING && sup->start_deadline_ns &&
               now_ns >= sup->start_deadline_ns) {
      drain_observer_stderr(sup);
      sup->crash_count++;
      if (sup->observer_err[0]) {
        snprintf(
            sup->last_error, sizeof(sup->last_error),
            "local observer %.32s timed out waiting for first frame: %.80s",
            sup->observer_id, sup->observer_err);
      } else {
        snprintf(sup->last_error, sizeof(sup->last_error),
                 "local observer %.64s timed out waiting for first frame",
                 sup->observer_id);
      }
      cleanup_observer_locked(sup, net_host);
      if (sup->state != VT_DISPLAY_UNAVAILABLE) {
        sup->state = VT_DISPLAY_WAITING;
        start_waiting_screen(sup);
      }
    }
  }
  if (sup->state == VT_DISPLAY_UNAVAILABLE && !sup->children) {
    return UINT64_MAX;
  }
  return now_ns + (has_retired(sup) ? UINT64_C(10000000) : poll_interval_ns);
}

size_t vt_display_poll_fds(const vt_display_supervisor *sup, int fds[2]) {
  size_t count = 0;
  if (!sup || !sup->config.enabled) {
    return 0;
  }
  if (sup->waiting_ready_fd >= 0) {
    fds[count++] = sup->waiting_ready_fd;
  }
  if (sup->observer_ready_fd >= 0) {
    fds[count++] = sup->observer_ready_fd;
  }
  return count;
}

const char *vt_display_state_name(vt_display_state state) {
  switch (state) {
  case VT_DISPLAY_DISABLED:
    return "disabled";
  case VT_DISPLAY_WAITING:
    return "waiting";
  case VT_DISPLAY_STARTING:
    return "starting";
  case VT_DISPLAY_ACTIVE:
    return "active";
  case VT_DISPLAY_UNAVAILABLE:
    return "unavailable";
  }
  return "unknown";
}

void vt_display_get_status(const vt_display_supervisor *sup,
                           vt_display_status *out) {
  *out = (vt_display_status){.waiting_pid = -1, .observer_pid = -1};
  if (!sup) {
    return;
  }
  out->state = sup->state;
  snprintf(out->observer_id, sizeof(out->observer_id), "%s", sup->observer_id);
  out->observer_generation = sup->observer_generation;
  out->waiting_pid = sup->waiting_pid;
  out->observer_pid = sup->observer_pid;
  out->ready_count = sup->ready_count;
  out->crash_count = sup->crash_count;
  snprintf(out->last_error, sizeof(out->last_error), "%s", sup->last_error);
}
