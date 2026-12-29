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

static int print_reply(bool got_reply, const char *reply, const char *err) {
  if (!got_reply) {
    fprintf(stderr, "%s\n", err && *err ? err : "admin request failed");
    return EXIT_FAILURE;
  }
  printf("%s\n", reply);
  return vt_admin_reply_ok(reply) ? EXIT_SUCCESS : EXIT_FAILURE;
}

int main(int argc, char *argv[]) {
  if (argc < 2 || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) {
    usage(stdout);
    return argc < 2 ? EXIT_FAILURE : EXIT_SUCCESS;
  }
  char reply[VT_ADMIN_REPLY_MAX];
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
                                   reply, sizeof(reply), err, sizeof(err));
    return print_reply(got, reply, err);
  }
  if (!strcmp(argv[1], "pair")) {
    if (argc != 5 || strcmp(argv[3], "--profile") != 0) {
      usage(stderr);
      return EXIT_FAILURE;
    }
    char recovery[600];
    bool ok = vt_admin_pair(argv[2], argv[4], VT_ADMIN_DEFAULT_TIMEOUT_MS,
                            reply, sizeof(reply), recovery, sizeof(recovery),
                            err, sizeof(err));
    if (reply[0]) {
      printf("%s\n", reply);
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
    uint8_t auth[VT_OPERATOR_AUTH_KEY_SIZE];
    vt_admin_profile_auth(&prof, auth);
    int rc = EXIT_FAILURE;
    if (push) {
      int p_argc = argc - 4;
      char **p_argv = argv + 4;
      if (p_argc >= 1 && !strcmp(p_argv[0], "--approve")) {
        if (p_argc < 3) {
          puts("{\"ok\":false,\"error\":\"usage: push-app --approve <id> "
               "<local-file> [opts...]\"}");
          rc = EXIT_FAILURE;
        } else {
          const char *app_id = p_argv[1];
          const char *file_path = p_argv[2];
          char sha_hex[65];
          uint64_t file_bytes = 0;
          if (!vt_admin_hash_file(file_path, sha_hex, &file_bytes)) {
            puts("{\"ok\":false,\"error\":\"could not read local artifact\"}");
            rc = EXIT_FAILURE;
          } else {
            bool has_fmt = false;
            for (int i = 3; i < p_argc; i++) {
              if (!strncmp(p_argv[i], "format=", 7)) {
                has_fmt = true;
              }
            }
            char sha_arg[80], bytes_arg[48];
            snprintf(sha_arg, sizeof(sha_arg), "sha256=%s", sha_hex);
            snprintf(bytes_arg, sizeof(bytes_arg), "bytes=%llu",
                     (unsigned long long)file_bytes);
            char *ap_argv[40];
            int ap_argc = 0;
            ap_argv[ap_argc++] = "approve-app";
            ap_argv[ap_argc++] = (char *)app_id;
            ap_argv[ap_argc++] = sha_arg;
            ap_argv[ap_argc++] = bytes_arg;
            if (!has_fmt && has_vtap_suffix(file_path)) {
              ap_argv[ap_argc++] = "format=vtap-v1";
            }
            for (int i = 3; i < p_argc && ap_argc < 39; i++) {
              ap_argv[ap_argc++] = p_argv[i];
            }
            char cmd[8192];
            if (!vt_admin_join_args(ap_argc, ap_argv, 0, cmd, sizeof(cmd))) {
              puts("{\"ok\":false,\"error\":\"approval command too long\"}");
              rc = EXIT_FAILURE;
            } else {
              bool got = vt_admin_exec_qlinq_auth(
                  &prof, auth, sizeof(auth), cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                  reply, sizeof(reply), NULL, err, sizeof(err));
              rc = print_reply(got, reply, err);
              if (rc == EXIT_SUCCESS) {
                char *push_only[2] = {(char *)app_id, (char *)file_path};
                qlinq_endpoint_config_t cfg =
                    vt_admin_endpoint_config(&prof, auth, sizeof(auth), 30000);
                rc = vt_admin_push_app(&cfg, 2, push_only);
              }
            }
          }
        }
      } else {
        /* never serialize a sender-local path into a remote command */
        qlinq_endpoint_config_t cfg =
            vt_admin_endpoint_config(&prof, auth, sizeof(auth), 30000);
        rc = vt_admin_push_app(&cfg, p_argc, p_argv);
      }
    } else {
      char cmd[8192];
      if (vt_admin_join_args(argc, argv, 3, cmd, sizeof(cmd))) {
        bool got = vt_admin_exec_qlinq_auth(
            &prof, auth, sizeof(auth), cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, reply,
            sizeof(reply), NULL, err, sizeof(err));
        rc = print_reply(got, reply, err);
      } else {
        fputs("invalid or overly long command\n", stderr);
      }
    }
    OPENSSL_cleanse(auth, sizeof(auth));
    OPENSSL_cleanse(&prof, sizeof(prof));
    return rc;
  }
  usage(stderr);
  return EXIT_FAILURE;
}
