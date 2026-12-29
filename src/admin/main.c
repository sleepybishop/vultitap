#define _POSIX_C_SOURCE 200809L

#include "admin/push_app.h"
#include "host/provision.h"
#include "ipc/wire.h"
#include "qlinq.h"
#include <fcntl.h>

#include <errno.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static void usage(FILE *out) {
  fputs("usage:\n"
        "  vultitap-admin --socket <control.sock> <command...>\n"
        "  vultitap-admin pair <VTA1-token-or-file> --profile <admin.profile>\n"
        "  vultitap-admin --profile <admin.profile> push-app [--approve] <id> "
        "<local-file> [opts...]\n"
        "  vultitap-admin --profile <admin.profile> <command...>\n",
        out);
}

static bool join_args(int argc, char *argv[], int start, char *out,
                      size_t cap) {
  size_t pos = 0;
  out[0] = '\0';
  for (int i = start; i < argc; i++) {
    const char *arg = argv[i];
    if (strchr(arg, '\n') || strchr(arg, '\r')) {
      return false;
    }
    bool has_dq = strchr(arg, '"') != NULL;
    bool has_sq = strchr(arg, '\'') != NULL;
    if (has_dq && has_sq) {
      return false;
    }
    bool needs_quote = !*arg || strchr(arg, ' ') != NULL ||
                       strchr(arg, '\t') != NULL || has_dq || has_sq;
    const char *q = !needs_quote ? "" : (has_dq ? "'" : "\"");
    int n = snprintf(out + pos, cap - pos, "%s%s%s%s", i > start ? " " : "", q,
                     arg, q);
    if (n < 0 || pos + (size_t)n >= cap) {
      return false;
    }
    pos += (size_t)n;
  }
  return pos > 0;
}

static bool reply_is_ok(const char *reply) {
  return reply && strncmp(reply, "{\"ok\":true", 10) == 0;
}

/* only a preflight check can ask for another attempt; a lost reply or
 * transport error must never replay a command that could have executed */
static bool reply_checking(const char *reply) {
  static const char prefix[] = "{\"ok\":false,\"checking\":true,";
  return !strncmp(reply, prefix, sizeof(prefix) - 1);
}

enum { ADMIN_CHECKING = 2 };
static int run_local_socket(const char *sock_path, const char *command,
                            uint64_t deadline) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    perror("socket");
    return EXIT_FAILURE;
  }
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  if (strlen(sock_path) >= sizeof(addr.sun_path)) {
    fputs("socket path too long\n", stderr);
    close(fd);
    return EXIT_FAILURE;
  }
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    perror(sock_path);
    close(fd);
    return EXIT_FAILURE;
  }
  char line[8192];
  int n = snprintf(line, sizeof(line), "%s\n", command);
  if (n <= 0 || (size_t)n >= sizeof(line)) {
    close(fd);
    return EXIT_FAILURE;
  }
  size_t sent = 0;
  while (sent < (size_t)n) {
    ssize_t w = write(fd, line + sent, (size_t)n - sent);
    if (w < 0 && errno == EINTR) {
      continue;
    }
    if (w <= 0) {
      perror("write");
      close(fd);
      return EXIT_FAILURE;
    }
    sent += (size_t)w;
  }
  char reply[16386];
  size_t got = 0;
  while (got + 1 < sizeof(reply)) {
    ssize_t r = read(fd, reply + got, sizeof(reply) - 1 - got);
    if (r < 0 && errno == EINTR) {
      continue;
    }
    if (r <= 0) {
      break;
    }
    got += (size_t)r;
    reply[got] = '\0';
    if (strchr(reply, '\n')) {
      break;
    }
  }
  close(fd);
  if (!got) {
    fputs("no reply from host control socket\n", stderr);
    return EXIT_FAILURE;
  }
  if (reply_checking(reply) && vt_ipc_now() < deadline)
    return ADMIN_CHECKING;
  fputs(reply, stdout);
  if (reply[got - 1] != '\n') {
    putchar('\n');
  }
  return reply_is_ok(reply) ? EXIT_SUCCESS : EXIT_FAILURE;
}

static qlinq_endpoint_config_t admin_config(const vt_admin_profile *p,
                                            const uint8_t *auth,
                                            size_t auth_size,
                                            unsigned idle_ms) {
  qlinq_endpoint_config_t cfg = {
      .bind_addresses = {"0.0.0.0"},
      .bind_address_count = 1,
      .remote_addresses = {p->address},
      .remote_address_count = 1,
      .port = p->port,
      .idle_timeout_ms = idle_ms,
      .security = {.trust_store_pem = {.data = p->trust, .size = p->trust_size},
                   .tls_server_name = p->tls_name,
                   .verify_peer = true,
                   .shared_secret = (const char *)auth,
                   .shared_secret_size = auth_size}};
  if (strchr(p->address, ':'))
    cfg.bind_addresses[0] = "::";
  return cfg;
}
static int run_qlinq_admin(const vt_admin_profile *profile,
                           const uint8_t *auth_bytes, size_t auth_size,
                           const char *command, bool *connected_out) {
  if (connected_out) {
    *connected_out = false;
  }
  qlinq_context_t *ctx = qlinq_context_create(NULL);
  if (!ctx) {
    fputs("could not create QLINQ context\n", stderr);
    return EXIT_FAILURE;
  }
  qlinq_endpoint_config_t cfg =
      admin_config(profile, auth_bytes, auth_size, 5000);
  qlinq_endpoint_t *ep = qlinq_connect(ctx, &cfg);
  if (!ep) {
    fputs("could not connect to host\n", stderr);
    qlinq_context_destroy(ctx);
    return EXIT_FAILURE;
  }
  qlinq_stream_t *req = qlinq_publish(ep, &vt_net_admin_request_stream);
  qlinq_stream_t *resp = qlinq_subscribe(ep, &vt_net_admin_response_stream);
  if (!req || !resp) {
    fputs("could not open admin streams\n", stderr);
    qlinq_endpoint_close(ep);
    qlinq_context_destroy(ctx);
    return EXIT_FAILURE;
  }

  uint64_t deadline = vt_ipc_now() + UINT64_C(8000000000);
  uint64_t req_id = 1, retry_at = 0;
  bool ready = false;
  bool sent = false;
  bool got_reply = false;
  int rc = EXIT_FAILURE;
  while (vt_ipc_now() < deadline) {
    int timeout = vt_ipc_poll_ms(deadline);
    if (timeout > 20) {
      timeout = 20;
    }
    if (qlinq_service(ctx, timeout) < QLINQ_STATUS_OK) {
      break;
    }
    qlinq_event_t ev;
    while (qlinq_next_event(ctx, &ev)) {
      if (ev.type == QLINQ_EVENT_PEER_READY) {
        ready = true;
        if (connected_out) {
          *connected_out = true;
        }
      } else if (ev.type == QLINQ_EVENT_PEER_DISCONNECTED) {
        qlinq_event_release(&ev);
        goto done;
      } else if (ev.type == QLINQ_EVENT_RECORD && ev.stream == resp &&
                 ev.record.data && ev.record.size >= 8 &&
                 vt_get64(ev.record.data) == req_id) {
        size_t len = ev.record.size - 8;
        char *text = malloc(len + 1);
        if (text) {
          if (len) {
            memcpy(text, (const uint8_t *)ev.record.data + 8, len);
          }
          text[len] = '\0';
          if (reply_checking(text) &&
              vt_ipc_now() + UINT64_C(200000000) < deadline) {
            sent = false;
            ++req_id;
            retry_at = vt_ipc_now() + UINT64_C(100000000);
            free(text);
            qlinq_event_release(&ev);
            continue;
          }
          printf("%s\n", text);
          rc = reply_is_ok(text) ? EXIT_SUCCESS : EXIT_FAILURE;
          free(text);
        }
        got_reply = true;
        qlinq_event_release(&ev);
        goto done;
      }
      qlinq_event_release(&ev);
    }
    if (ready && !sent && vt_ipc_now() >= retry_at) {
      size_t clen = strlen(command);
      uint8_t *buf = malloc(8 + clen);
      if (!buf) {
        break;
      }
      vt_put64(buf, req_id);
      if (clen) {
        memcpy(buf + 8, command, clen);
      }
      qlinq_record_t rec = {.sequence = req_id,
                            .group_id = req_id,
                            .data = buf,
                            .size = 8 + clen,
                            .priority = 128};
      qlinq_send_result_t sres = qlinq_stream_send(req, &rec);
      free(buf);
      if (sres == QLINQ_SEND_SENT || sres == QLINQ_SEND_BUFFERED) {
        sent = true;
      }
    }
  }
done:
  if (!got_reply) {
    fputs("admin request failed or timed out\n", stderr);
  } else if (rc == EXIT_SUCCESS && !strcmp(command, "shutdown") &&
             qlinq_endpoint_shutdown(ep, "shutdown reply received") ==
                 QLINQ_STATUS_OK) {
    /* a delayed ACK can outlive this process; tell the host it can exit */
    (void)qlinq_endpoint_pump_tx(ep);
  }
  qlinq_endpoint_close(ep);
  qlinq_context_destroy(ctx);
  return rc;
}

/* prepare a private sibling file before redeeming the single-use token;
 * keep an existing working profile intact until pairing succeeds */
static char *stage_profile(const char *path, const vt_admin_profile *profile) {
  struct stat st;
  if (!*path ||
      (lstat(path, &st) == 0 ? !S_ISREG(st.st_mode) : errno != ENOENT))
    return NULL;
  static const char suffix[] = ".pair.XXXXXX";
  size_t len = strlen(path);
  char *pending = malloc(len + sizeof(suffix));
  if (!pending)
    return NULL;
  memcpy(pending, path, len);
  memcpy(pending + len, suffix, sizeof(suffix));
  int fd = mkstemp(pending);
  if (fd < 0) {
    free(pending);
    return NULL;
  }
  close(fd);
  if (!vt_admin_profile_save(pending, profile)) {
    unlink(pending);
    free(pending);
    return NULL;
  }
  return pending;
}

static bool hash_local_file(const char *path, char sha_hex[65],
                            uint64_t *bytes_out) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
    close(fd);
    return false;
  }
  EVP_MD_CTX *md = EVP_MD_CTX_new();
  if (!md || EVP_DigestInit_ex(md, EVP_sha256(), NULL) != 1) {
    EVP_MD_CTX_free(md);
    close(fd);
    return false;
  }
  uint8_t buf[65536];
  uint64_t total = 0;
  bool ok = true;
  for (;;) {
    ssize_t r = read(fd, buf, sizeof(buf));
    if (r < 0 && errno == EINTR) {
      continue;
    }
    if (r < 0) {
      ok = false;
      break;
    }
    if (r == 0) {
      break;
    }
    if (EVP_DigestUpdate(md, buf, (size_t)r) != 1) {
      ok = false;
      break;
    }
    total += (uint64_t)r;
  }
  unsigned char digest[32];
  unsigned dlen = 0;
  if (ok && (total != (uint64_t)st.st_size ||
             EVP_DigestFinal_ex(md, digest, &dlen) != 1 || dlen != 32)) {
    ok = false;
  }
  EVP_MD_CTX_free(md);
  close(fd);
  if (!ok) {
    return false;
  }
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < 32; i++) {
    sha_hex[i * 2] = hex[digest[i] >> 4];
    sha_hex[i * 2 + 1] = hex[digest[i] & 0x0f];
  }
  sha_hex[64] = '\0';
  *bytes_out = total;
  return true;
}

static bool has_vtap_suffix(const char *path) {
  size_t len = path ? strlen(path) : 0;
  return len >= 5 && strcmp(path + len - 5, ".vtap") == 0;
}

int main(int argc, char *argv[]) {
  if (argc < 2 || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) {
    usage(stdout);
    return argc < 2 ? EXIT_FAILURE : EXIT_SUCCESS;
  }
  if (!strcmp(argv[1], "--socket")) {
    if (argc < 4) {
      usage(stderr);
      return EXIT_FAILURE;
    }
    char cmd[8192];
    if (!join_args(argc, argv, 3, cmd, sizeof(cmd))) {
      fputs("invalid or overly long command\n", stderr);
      return EXIT_FAILURE;
    }
    uint64_t deadline = vt_ipc_now() + UINT64_C(8000000000);
    int rc;
    while ((rc = run_local_socket(argv[2], cmd, deadline)) == ADMIN_CHECKING)
      poll(NULL, 0, 100);
    return rc;
  }
  if (!strcmp(argv[1], "pair")) {
    if (argc != 5 || strcmp(argv[3], "--profile") != 0) {
      usage(stderr);
      return EXIT_FAILURE;
    }
    vt_invite pair;
    bool decoded = strncmp(argv[2], "VTA1-", 5) == 0
                       ? vt_operators_decode_pair(argv[2], &pair)
                       : vt_operators_read_pair(argv[2], &pair);
    if (!decoded) {
      fputs("invalid VTA1 pairing token or file\n", stderr);
      return EXIT_FAILURE;
    }
    vt_admin_profile prof = {.port = pair.port, .trust_size = pair.trust_size};
    snprintf(prof.address, sizeof(prof.address), "%s", pair.address);
    snprintf(prof.tls_name, sizeof(prof.tls_name), "%s", pair.tls_name);
    memcpy(prof.trust, pair.trust, pair.trust_size);
    if (RAND_bytes(prof.key, sizeof(prof.key)) != 1) {
      OPENSSL_cleanse(&pair, sizeof(pair));
      return EXIT_FAILURE;
    }
    char *pending = stage_profile(argv[4], &prof);
    if (!pending) {
      OPENSSL_cleanse(&pair, sizeof(pair));
      OPENSSL_cleanse(&prof, sizeof(prof));
      fputs("could not prepare operator profile, pairing not attempted\n",
            stderr);
      return EXIT_FAILURE;
    }
    uint8_t auth[VT_OPERATOR_AUTH_PAIR_SIZE];
    memcpy(auth, "VTOP", 4);
    memcpy(auth + 4, pair.credential, VT_OPERATOR_KEY_SIZE);
    memcpy(auth + 4 + VT_OPERATOR_KEY_SIZE, prof.key, VT_OPERATOR_KEY_SIZE);
    bool connected = false;
    int rc = run_qlinq_admin(&prof, auth, sizeof(auth), "status", &connected);
    OPENSSL_cleanse(auth, sizeof(auth));
    OPENSSL_cleanse(&pair, sizeof(pair));
    if (!connected) {
      unlink(pending);
    } else if (rc != EXIT_SUCCESS || rename(pending, argv[4]) != 0) {
      fprintf(stderr, "could not finalize pairing, recovery profile at %s\n",
              pending);
      rc = EXIT_FAILURE;
    }
    free(pending);
    OPENSSL_cleanse(&prof, sizeof(prof));
    return rc;
  }
  if (!strcmp(argv[1], "--profile")) {
    if (argc < 4) {
      usage(stderr);
      return EXIT_FAILURE;
    }
    bool push = !strcmp(argv[3], "push-app");
    vt_admin_profile prof;
    if (!vt_admin_profile_load(argv[2], &prof)) {
      if (push)
        puts("{\"ok\":false,\"error\":\"could not load operator profile\"}");
      else
        fputs("could not load operator profile\n", stderr);
      return EXIT_FAILURE;
    }
    uint8_t auth[VT_OPERATOR_AUTH_KEY_SIZE];
    memcpy(auth, "VTAD", 4);
    memcpy(auth + 4, prof.key, VT_OPERATOR_KEY_SIZE);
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
          if (!hash_local_file(file_path, sha_hex, &file_bytes)) {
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
            if (!join_args(ap_argc, ap_argv, 0, cmd, sizeof(cmd))) {
              puts("{\"ok\":false,\"error\":\"approval command too long\"}");
              rc = EXIT_FAILURE;
            } else {
              rc = run_qlinq_admin(&prof, auth, sizeof(auth), cmd, NULL);
              if (rc == EXIT_SUCCESS) {
                char *push_only[2] = {(char *)app_id, (char *)file_path};
                qlinq_endpoint_config_t cfg =
                    admin_config(&prof, auth, sizeof(auth), 30000);
                rc = vt_admin_push_app(&cfg, 2, push_only);
              }
            }
          }
        }
      } else {
        /* never serialize a sender-local path into a remote command */
        qlinq_endpoint_config_t cfg =
            admin_config(&prof, auth, sizeof(auth), 30000);
        rc = vt_admin_push_app(&cfg, p_argc, p_argv);
      }
    } else {
      char cmd[8192];
      if (join_args(argc, argv, 3, cmd, sizeof(cmd)))
        rc = run_qlinq_admin(&prof, auth, sizeof(auth), cmd, NULL);
      else
        fputs("invalid or overly long command\n", stderr);
    }
    OPENSSL_cleanse(auth, sizeof(auth));
    OPENSSL_cleanse(&prof, sizeof(prof));
    return rc;
  }
  usage(stderr);
  return EXIT_FAILURE;
}
