#include "client/launch_args.h"

#include "platform/base.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void set_err(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "invalid launch arguments");
  }
}

static bool parse_fd(const char *text, int *out) {
  if (!text || text[0] < '0' || text[0] > '9' || !out) {
    return false;
  }
  char *end = NULL;
  unsigned long value = strtoul(text, &end, 10);
  if (!end || *end || value > (unsigned long)INT_MAX) {
    return false;
  }
  *out = (int)value;
  return true;
}

int vt_launch_parse_option(int argc, char *const argv[], int *index,
                           vt_launch_target *target, char *err,
                           size_t err_cap) {
  if (!argv || !index || *index < 0 || *index >= argc || !target) {
    set_err(err, err_cap, "invalid launch parser state");
    return -1;
  }
  const char *arg = argv[*index];
  if (!strcmp(arg, "--remember")) {
    if (*index + 1 >= argc || !argv[*index + 1][0]) {
      set_err(err, err_cap, "--remember requires a file path");
      return -1;
    }
    target->remember_path = argv[++(*index)];
    return 1;
  }
  bool invite_file = !strcmp(arg, "--invite-file");
  bool invite_fd = !strcmp(arg, "--invite-fd");
  bool return_file = !strcmp(arg, "--return-file");
  bool return_fd = !strcmp(arg, "--return-fd");
  if (!invite_file && !invite_fd && !return_file && !return_fd) {
    return 0;
  }
  if (target->kind != VT_LAUNCH_NONE) {
    set_err(err, err_cap, "multiple invite or return sources specified");
    return -1;
  }
  if (*index + 1 >= argc) {
    set_err(err, err_cap, "missing argument for launch option");
    return -1;
  }
  const char *val = argv[++(*index)];
  if (invite_file) {
    if (!vt_invite_read(val, &target->invite)) {
      vt_secure_zero(&target->invite, sizeof(target->invite));
      set_err(err, err_cap, "could not read VT1 invite file");
      return -1;
    }
    target->kind = VT_LAUNCH_INVITE;
    return 1;
  }
  if (invite_fd) {
    int fd = -1;
    if (!parse_fd(val, &fd)) {
      set_err(err, err_cap, "invalid --invite-fd descriptor");
      return -1;
    }
    bool ok = vt_invite_read_fd(fd, &target->invite);
    if (fd > 2) {
      close(fd);
    }
    if (!ok) {
      vt_secure_zero(&target->invite, sizeof(target->invite));
      set_err(err, err_cap, "could not read VT1 invite from descriptor");
      return -1;
    }
    target->kind = VT_LAUNCH_INVITE;
    return 1;
  }
  if (return_file) {
    if (!vt_return_record_load(val, &target->return_rec)) {
      vt_return_record_cleanse(&target->return_rec);
      set_err(err, err_cap, "invalid saved return record");
      return -1;
    }
    target->return_file = val;
    target->kind = VT_LAUNCH_RETURN;
    return 1;
  }
  int fd = -1;
  if (!parse_fd(val, &fd)) {
    set_err(err, err_cap, "invalid --return-fd descriptor");
    return -1;
  }
  bool ok = vt_return_record_read_fd(fd, &target->return_rec);
  if (fd > 2) {
    close(fd);
  }
  if (!ok) {
    vt_return_record_cleanse(&target->return_rec);
    set_err(err, err_cap, "invalid saved return record");
    return -1;
  }
  target->kind = VT_LAUNCH_RETURN;
  return 1;
}

bool vt_launch_load_positional(const char *arg, vt_launch_target *target,
                               char *err, size_t err_cap) {
  if (!arg || !*arg || !target || target->kind != VT_LAUNCH_NONE) {
    set_err(err, err_cap, "invalid invite argument");
    return false;
  }
  bool ok = strncmp(arg, "VT1-", 4) == 0
                ? vt_invite_decode(arg, &target->invite)
                : vt_invite_read(arg, &target->invite);
  if (!ok) {
    vt_secure_zero(&target->invite, sizeof(target->invite));
    set_err(err, err_cap, "invalid VT1 invite");
    return false;
  }
  target->kind = VT_LAUNCH_INVITE;
  return true;
}

bool vt_launch_connect(vt_client_runtime *rt, const vt_launch_target *target,
                       char *err, size_t err_cap) {
  if (!rt || !target) {
    set_err(err, err_cap, "invalid launch target");
    return false;
  }
  if (target->kind == VT_LAUNCH_RETURN) {
    return vt_client_connect_return(rt, &target->return_rec, err, err_cap);
  }
  if (target->kind == VT_LAUNCH_INVITE) {
    return vt_client_connect_invite(rt, &target->invite, err, err_cap);
  }
  set_err(err, err_cap, "no invite or return target loaded");
  return false;
}

bool vt_launch_maybe_remember(const vt_client_runtime *rt,
                              const vt_launch_target *target, bool *saved) {
  if (!rt || !target || !target->remember_path || !saved || *saved ||
      !rt->have_welcome) {
    return false;
  }
  vt_return_record rec;
  if (!vt_client_export_return(rt, &rec)) {
    return false;
  }
  bool ok = vt_return_record_save(target->remember_path, &rec);
  vt_return_record_cleanse(&rec);
  if (ok) {
    *saved = true;
  }
  return ok;
}

void vt_launch_target_cleanse(vt_launch_target *target) {
  if (!target) {
    return;
  }
  vt_secure_zero(&target->invite, sizeof(target->invite));
  vt_return_record_cleanse(&target->return_rec);
  target->kind = VT_LAUNCH_NONE;
  target->return_file = NULL;
  target->remember_path = NULL;
}
