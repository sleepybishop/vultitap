#define _POSIX_C_SOURCE 200809L

#include "admin/client.h"
#include "admin/push_app.h"
#include "host/provision.h"

#include <openssl/crypto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(FILE *out) {
  fputs("usage:\n"
        "  vultitap-admin --socket <control.sock> <command...>\n"
        "  vultitap-admin pair <VTA1-token-or-file> --profile <admin.profile>\n"
        "  vultitap-admin --profile <admin.profile> push-app [--approve] <id> "
        "<local-file> [opts...]\n"
        "  vultitap-admin --profile <admin.profile> <command...>\n",
        out);
}

static bool has_vtap_suffix(const char *path) {
  size_t len = path ? strlen(path) : 0;
  return len >= 5 && strcmp(path + len - 5, ".vtap") == 0;
}

static int print_reply(bool got_reply, const vt_admin_reply *reply,
                       const char *err) {
  if (!got_reply) {
    fprintf(stderr, "%s\n", err && *err ? err : "admin request failed");
    return EXIT_FAILURE;
  }
  if (!vt_admin_reply_print_json(reply, stdout)) {
    fputs("could not format admin reply\n", stderr);
    return EXIT_FAILURE;
  }
  return vt_admin_reply_ok(reply) ? EXIT_SUCCESS : EXIT_FAILURE;
}

typedef struct {
  const vt_admin_profile *profile;
  int argc;
  char **argv;
} approval;

static bool approve_upload(void *opaque, const char *sha, uint64_t bytes) {
  const approval *a = opaque;
  char sha_arg[80], bytes_arg[48];
  snprintf(sha_arg, sizeof(sha_arg), "sha256=%s", sha);
  snprintf(bytes_arg, sizeof(bytes_arg), "bytes=%llu",
           (unsigned long long)bytes);
  char *args[32] = {"approve-app", a->argv[0], sha_arg, bytes_arg};
  int count = 4;
  bool infer_format = has_vtap_suffix(a->argv[1]);
  for (int i = 2; i < a->argc; i++) {
    if (!strncmp(a->argv[i], "format=", 7)) {
      infer_format = false;
    }
  }
  if (infer_format) {
    args[count++] = "format=vtap-v1";
  }
  if (a->argc - 2 > (int)(sizeof(args) / sizeof(*args)) - count) {
    puts("{\"ok\":false,\"error\":\"too many approval options\"}");
    return false;
  }
  for (int i = 2; i < a->argc; i++) {
    args[count++] = a->argv[i];
  }
  char cmd[8192], err[512];
  vt_admin_reply reply = {0};
  if (!vt_admin_join_args(count, args, 0, cmd, sizeof(cmd))) {
    puts(
        "{\"ok\":false,\"error\":\"invalid or overly long approval command\"}");
    return false;
  }
  bool got = vt_admin_exec_profile(a->profile, cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                                   &reply, err, sizeof(err));
  return print_reply(got, &reply, err) == EXIT_SUCCESS;
}

static int push_app(const vt_admin_profile *profile, int argc, char **argv) {
  bool approve = argc && !strcmp(argv[0], "--approve");
  if (approve) {
    argv++;
    argc--;
  }
  if (argc < 2 || (!approve && argc != 2)) {
    puts("{\"ok\":false,\"error\":\"usage: push-app [--approve] <id> "
         "<local-file> [opts...]\"}");
    return EXIT_FAILURE;
  }
  uint8_t auth[VT_OPERATOR_AUTH_KEY_SIZE];
  vt_admin_profile_auth(profile, auth);
  qlinq_endpoint_config_t cfg =
      vt_admin_endpoint_config(profile, auth, sizeof(auth), 30000);
  approval a = {profile, argc, argv};
  int rc = vt_admin_push_app(&cfg, argv[0], argv[1],
                             approve ? approve_upload : NULL, &a);
  OPENSSL_cleanse(auth, sizeof(auth));
  return rc;
}

int main(int argc, char *argv[]) {
  if (argc < 2 || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) {
    usage(stdout);
    return argc < 2 ? EXIT_FAILURE : EXIT_SUCCESS;
  }
  vt_admin_reply reply = {0};
  char err[512];
  if (!strcmp(argv[1], "--socket")) {
    if (argc < 4) {
      usage(stderr);
      return EXIT_FAILURE;
    }
    char cmd[8192];
    if (!vt_admin_join_args(argc, argv, 3, cmd, sizeof(cmd))) {
      fputs("invalid or overly long command\n", stderr);
      return EXIT_FAILURE;
    }
    bool got = vt_admin_exec_local(argv[2], cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                                   &reply, err, sizeof(err));
    return print_reply(got, &reply, err);
  }
  if (!strcmp(argv[1], "pair")) {
    if (argc != 5 || strcmp(argv[3], "--profile") != 0) {
      usage(stderr);
      return EXIT_FAILURE;
    }
    char recovery[600];
    bool ok =
        vt_admin_pair(argv[2], argv[4], VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply,
                      recovery, sizeof(recovery), err, sizeof(err));
    if (reply.len) {
      (void)vt_admin_reply_print_json(&reply, stdout);
    }
    if (!ok) {
      if (err[0]) {
        fprintf(stderr, "%s\n", err);
      }
      return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
  }
  if (!strcmp(argv[1], "--profile")) {
    if (argc < 4) {
      usage(stderr);
      return EXIT_FAILURE;
    }
    bool push = !strcmp(argv[3], "push-app");
    vt_admin_profile prof;
    if (!vt_admin_profile_load(argv[2], &prof)) {
      if (push) {
        puts("{\"ok\":false,\"error\":\"could not load operator profile\"}");
      } else {
        fputs("could not load operator profile\n", stderr);
      }
      return EXIT_FAILURE;
    }
    int rc = EXIT_FAILURE;
    if (push) {
      rc = push_app(&prof, argc - 4, argv + 4);
    } else {
      char cmd[8192];
      if (vt_admin_join_args(argc, argv, 3, cmd, sizeof(cmd))) {
        bool got = vt_admin_exec_profile(
            &prof, cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply, err, sizeof(err));
        rc = print_reply(got, &reply, err);
      } else {
        fputs("invalid or overly long command\n", stderr);
      }
    }
    OPENSSL_cleanse(&prof, sizeof(prof));
    return rc;
  }
  usage(stderr);
  return EXIT_FAILURE;
}
