#define _XOPEN_SOURCE 700

#include "launcher/dispatch.h"
#include "platform/ini.h"
#include "platform/platform.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/crypto.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static void set_err(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "dispatch failed");
  }
}

static bool copy_str(char *dst, size_t cap, const char *src) {
  if (!dst || !cap || !src) {
    return false;
  }
  size_t len = strlen(src);
  if (len >= cap) {
    return false;
  }
  memcpy(dst, src, len + 1);
  return true;
}

static bool find_executable(const char *candidate, char *out, size_t cap) {
  if (!candidate || !*candidate || !out || !cap) {
    return false;
  }
  if (strchr(candidate, '/')) {
    if (access(candidate, X_OK) != 0) {
      return false;
    }
    char resolved[PATH_MAX];
    const char *src = realpath(candidate, resolved) ? resolved : candidate;
    return copy_str(out, cap, src);
  }
  /* check sibling directory of vultitap launcher first */
  char exe[PATH_MAX];
  if (vt_executable_path(exe, sizeof(exe))) {
    char *slash = strrchr(exe, '/');
    if (slash) {
      *slash = '\0';
      char sibling[PATH_MAX];
      int n = snprintf(sibling, sizeof(sibling), "%s/%s", exe, candidate);
      if (n > 0 && (size_t)n < sizeof(sibling) && access(sibling, X_OK) == 0) {
        return copy_str(out, cap, sibling);
      }
    }
  }
  /* search PATH */
  const char *path_env = getenv("PATH");
  if (!path_env || !*path_env) {
    return false;
  }
  const char *p = path_env;
  while (*p) {
    const char *colon = strchr(p, ':');
    size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
    char full[PATH_MAX];
    int n =
        dlen ? snprintf(full, sizeof(full), "%.*s/%s", (int)dlen, p, candidate)
             : snprintf(full, sizeof(full), "./%s", candidate);
    if (n > 0 && (size_t)n < sizeof(full) && access(full, X_OK) == 0) {
      return copy_str(out, cap, full);
    }
    if (!colon) {
      break;
    }
    p = colon + 1;
  }
  return false;
}

static vt_client_handler *find_or_add_handler(vt_handler_registry *reg,
                                              const char *name) {
  for (size_t i = 0; i < reg->count; i++) {
    if (!strcmp(reg->entries[i].name, name)) {
      return &reg->entries[i];
    }
  }
  if (reg->count >= VT_MAX_HANDLERS) {
    return NULL;
  }
  vt_client_handler *h = &reg->entries[reg->count++];
  memset(h, 0, sizeof(*h));
  (void)copy_str(h->name, sizeof(h->name), name);
  return h;
}

typedef struct {
  vt_handler_registry *reg;
  enum { SEC_NONE = 0, SEC_HANDLER, SEC_DEFAULTS } section;
  vt_client_handler *cur;
  struct {
    char profile[VT_INVITE_PROFILE_SIZE];
    char name[VT_HANDLER_NAME_MAX];
  } defaults[VT_MAX_HANDLERS];
  size_t default_count;
} handlers_ini_ctx;

static bool handlers_ini_cb(void *opaque, unsigned line_no, vt_ini_event ev,
                            const char *sec, const char *key, const char *val) {
  (void)line_no;
  (void)sec;
  handlers_ini_ctx *c = opaque;
  if (ev == VT_INI_BAD_SECTION) {
    c->section = SEC_NONE;
    c->cur = NULL;
    return true;
  }
  if (ev == VT_INI_SECTION) {
    if (!strcmp(key, "defaults")) {
      c->section = SEC_DEFAULTS;
      c->cur = NULL;
    } else if (!strncmp(key, "handler.", 8) && key[8]) {
      c->section = SEC_HANDLER;
      c->cur = find_or_add_handler(c->reg, key + 8);
    } else {
      c->section = SEC_NONE;
      c->cur = NULL;
    }
    return true;
  }
  if (ev != VT_INI_KV) {
    return true;
  }
  if (c->section == SEC_HANDLER && c->cur) {
    if (!strcmp(key, "profile")) {
      (void)copy_str(c->cur->profile, sizeof(c->cur->profile), val);
    } else if (!strcmp(key, "executable")) {
      (void)copy_str(c->cur->executable, sizeof(c->cur->executable), val);
    }
  } else if (c->section == SEC_DEFAULTS) {
    size_t slot = c->default_count;
    for (size_t i = 0; i < c->default_count; i++) {
      if (!strcmp(c->defaults[i].profile, key)) {
        slot = i;
        break;
      }
    }
    if (slot < VT_MAX_HANDLERS) {
      if (slot == c->default_count) {
        c->default_count++;
      }
      (void)copy_str(c->defaults[slot].profile,
                     sizeof(c->defaults[slot].profile), key);
      (void)copy_str(c->defaults[slot].name, sizeof(c->defaults[slot].name),
                     val);
    }
  }
  return true;
}

void vt_handlers_load(const char *store_dir, vt_handler_registry *reg) {
  memset(reg, 0, sizeof(*reg));
  vt_client_handler *av = find_or_add_handler(reg, "vultitap-client");
  if (av) {
    (void)copy_str(av->profile, sizeof(av->profile), "av-v1");
    (void)copy_str(av->executable, sizeof(av->executable), "vultitap-client");
  }

  if (!store_dir || !*store_dir) {
    return;
  }
  char path[600];
  int n = snprintf(path, sizeof(path), "%s/handlers.ini", store_dir);
  if (n <= 0 || (size_t)n >= sizeof(path)) {
    return;
  }
  handlers_ini_ctx ctx = {.reg = reg};
  (void)vt_ini_parse_file(path, 65536, handlers_ini_cb, &ctx, NULL);
  for (size_t d = 0; d < ctx.default_count; d++) {
    for (size_t i = 0; i < reg->count; i++) {
      if (!strcmp(reg->entries[i].profile, ctx.defaults[d].profile) &&
          !strcmp(reg->entries[i].name, ctx.defaults[d].name)) {
        reg->entries[i].preferred = true;
      }
    }
  }
}

bool vt_handlers_select(const vt_handler_registry *reg, const char *profile,
                        const char *client_override, char *exec_out,
                        size_t exec_cap, char *name_out, size_t name_cap,
                        char *err, size_t err_cap) {
  if (!reg || !exec_out || !exec_cap) {
    set_err(err, err_cap, "invalid handler selection");
    return false;
  }
  exec_out[0] = '\0';
  if (name_out && name_cap) {
    name_out[0] = '\0';
  }
  if (client_override && *client_override) {
    /* match registered handler name first, then direct executable path/name */
    for (size_t i = 0; i < reg->count; i++) {
      if (!strcmp(reg->entries[i].name, client_override)) {
        if (find_executable(reg->entries[i].executable, exec_out, exec_cap)) {
          if (name_out && name_cap) {
            (void)copy_str(name_out, name_cap, reg->entries[i].name);
          }
          return true;
        }
        if (err && err_cap) {
          snprintf(err, err_cap,
                   "client handler '%s' (%s) is not installed locally",
                   reg->entries[i].name, reg->entries[i].executable);
        }
        return false;
      }
    }
    if (find_executable(client_override, exec_out, exec_cap)) {
      if (name_out && name_cap) {
        (void)copy_str(name_out, name_cap, client_override);
      }
      return true;
    }
    if (err && err_cap) {
      snprintf(err, err_cap, "client executable '%s' is not available",
               client_override);
    }
    return false;
  }

  const char *wanted = profile && *profile ? profile : "av-v1";
  const vt_client_handler *registered_match = NULL;
  /* check preferred handler for wanted profile first */
  for (int pass = 0; pass < 2; pass++) {
    for (size_t i = 0; i < reg->count; i++) {
      const vt_client_handler *h = &reg->entries[i];
      if (strcmp(h->profile, wanted) != 0) {
        continue;
      }
      if (!registered_match) {
        registered_match = h;
      }
      if (pass == 0 && !h->preferred) {
        continue;
      }
      if (find_executable(h->executable, exec_out, exec_cap)) {
        if (name_out && name_cap) {
          (void)copy_str(name_out, name_cap, h->name);
        }
        return true;
      }
    }
  }
  if (err && err_cap) {
    if (registered_match) {
      snprintf(err, err_cap,
               "Profile '%s' requires client '%s'. Install it locally and "
               "reopen this invite.",
               wanted, registered_match->name);
    } else {
      snprintf(err, err_cap,
               "No installed client handler supports profile '%s'. Install a "
               "compatible client locally and reopen this invite.",
               wanted);
    }
  }
  return false;
}

bool vt_dispatch_load_invite(const char *token_or_path, int fd,
                             vt_invite *invite,
                             char canonical[VT_INVITE_TEXT_SIZE], char *err,
                             size_t err_cap) {
  if (!invite || !canonical) {
    set_err(err, err_cap, "invalid invite buffer");
    return false;
  }
  bool ok = false;
  if (fd >= 0) {
    ok = vt_invite_read_fd(fd, invite);
  } else if (token_or_path && *token_or_path) {
    ok = strncmp(token_or_path, "VT1-", 4) == 0
             ? vt_invite_decode(token_or_path, invite)
             : vt_invite_read(token_or_path, invite);
  }
  if (!ok || !vt_invite_encode(invite, canonical)) {
    OPENSSL_cleanse(invite, sizeof(*invite));
    OPENSSL_cleanse(canonical, VT_INVITE_TEXT_SIZE);
    set_err(err, err_cap, "invalid VT1 invite");
    return false;
  }
  return true;
}

static bool spawn_with_fd(const char *exec_path, const char *flag, int read_fd,
                          int extra_argc, char *const extra_argv[],
                          bool wait_exit, int *exit_code_out, char *err,
                          size_t err_cap) {
  /* ensure read end is inherited cleanly (no FD_CLOEXEC) */
  int flags = fcntl(read_fd, F_GETFD);
  if (flags >= 0) {
    (void)fcntl(read_fd, F_SETFD, flags & ~FD_CLOEXEC);
  }
  char fd_str[16];
  snprintf(fd_str, sizeof(fd_str), "%d", read_fd);
  size_t total_args = 3 + (extra_argc > 0 ? (size_t)extra_argc : 0);
  char **argv = calloc(total_args + 1, sizeof(*argv));
  if (!argv) {
    close(read_fd);
    set_err(err, err_cap, "out of memory");
    return false;
  }
  argv[0] = (char *)exec_path;
  argv[1] = (char *)flag;
  argv[2] = fd_str;
  for (int i = 0; i < extra_argc; i++) {
    argv[3 + i] = extra_argv[i];
  }
  argv[total_args] = NULL;

  posix_spawnattr_t attr;
  int rc = -1;
  pid_t pid = -1;
  if (posix_spawnattr_init(&attr) == 0) {
    sigset_t empty;
    sigemptyset(&empty);
    short sflags = POSIX_SPAWN_SETSIGMASK;
    if (!wait_exit) {
      sflags |= POSIX_SPAWN_SETPGROUP;
      (void)posix_spawnattr_setpgroup(&attr, 0);
    }
    if (posix_spawnattr_setflags(&attr, sflags) == 0 &&
        posix_spawnattr_setsigmask(&attr, &empty) == 0) {
      rc = posix_spawnp(&pid, exec_path, NULL, &attr, argv, environ);
    }
    posix_spawnattr_destroy(&attr);
  }
  free(argv);
  close(read_fd);
  if (rc != 0 || pid <= 0) {
    if (err && err_cap) {
      snprintf(err, err_cap, "could not launch %s: %s", exec_path,
               strerror(rc > 0 ? rc : errno));
    }
    return false;
  }
  if (wait_exit) {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (exit_code_out) {
      if (WIFEXITED(status)) {
        *exit_code_out = WEXITSTATUS(status);
      } else if (WIFSIGNALED(status)) {
        *exit_code_out = 128 + WTERMSIG(status);
      } else {
        *exit_code_out = 1;
      }
    }
  } else if (exit_code_out) {
    *exit_code_out = 0;
  }
  return true;
}

bool vt_dispatch_spawn(const char *exec_path, const char *canonical_token,
                       int extra_argc, char *const extra_argv[], bool wait_exit,
                       int *exit_code_out, char *err, size_t err_cap) {
  if (!exec_path || !*exec_path || !canonical_token || !*canonical_token) {
    set_err(err, err_cap, "invalid dispatch spawn arguments");
    return false;
  }
  int pfd[2];
  if (pipe(pfd) != 0) {
    set_err(err, err_cap, "could not create invite pipe");
    return false;
  }
  /* write end must not leak into child */
  (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
  size_t tlen = strlen(canonical_token);
  size_t written = 0;
  bool write_ok = true;
  while (written < tlen) {
    ssize_t w = write(pfd[1], canonical_token + written, tlen - written);
    if (w < 0 && errno == EINTR) {
      continue;
    }
    if (w <= 0) {
      write_ok = false;
      break;
    }
    written += (size_t)w;
  }
  if (write_ok) {
    const char nl = '\n';
    ssize_t w;
    do {
      w = write(pfd[1], &nl, 1);
    } while (w < 0 && errno == EINTR);
    if (w != 1) {
      write_ok = false;
    }
  }
  close(pfd[1]);
  if (!write_ok) {
    close(pfd[0]);
    set_err(err, err_cap, "could not write invite to pipe");
    return false;
  }
  return spawn_with_fd(exec_path, "--invite-fd", pfd[0], extra_argc, extra_argv,
                       wait_exit, exit_code_out, err, err_cap);
}

bool vt_dispatch_spawn_return(const char *exec_path,
                              const vt_return_record *record, int extra_argc,
                              char *const extra_argv[], bool wait_exit,
                              int *exit_code_out, char *err, size_t err_cap) {
  if (!exec_path || !*exec_path || !record || !vt_return_record_valid(record)) {
    set_err(err, err_cap, "invalid return dispatch arguments");
    return false;
  }
  int pfd[2];
  if (pipe(pfd) != 0) {
    set_err(err, err_cap, "could not create return pipe");
    return false;
  }
  (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
  bool write_ok = vt_return_record_write_fd(pfd[1], record);
  close(pfd[1]);
  if (!write_ok) {
    close(pfd[0]);
    set_err(err, err_cap, "could not write return record to pipe");
    return false;
  }
  return spawn_with_fd(exec_path, "--return-fd", pfd[0], extra_argc, extra_argv,
                       wait_exit, exit_code_out, err, err_cap);
}
