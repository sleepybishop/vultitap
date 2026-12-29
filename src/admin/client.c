#define _POSIX_C_SOURCE 200809L

#include "admin/client.h"
#include "ipc/wire.h"

#include <errno.h>
#include <fcntl.h>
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

static void set_err(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "admin request failed");
  }
}

static bool reply_checking(const char *reply) {
  static const char prefix[] = "{\"ok\":false,\"checking\":true,";
  return reply && !strncmp(reply, prefix, sizeof(prefix) - 1);
}

bool vt_admin_reply_ok(const char *reply) {
  return reply && strncmp(reply, "{\"ok\":true", 10) == 0;
}

bool vt_admin_join_args(int argc, char *const argv[], int start, char *out,
                        size_t cap) {
  if (!out || !cap || start < 0 || start >= argc) {
    return false;
  }
  size_t pos = 0;
  out[0] = '\0';
  for (int i = start; i < argc; i++) {
    const char *arg = argv[i];
    if (!arg || strchr(arg, '\n') || strchr(arg, '\r')) {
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

qlinq_endpoint_config_t vt_admin_endpoint_config(const vt_admin_profile *p,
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
  if (strchr(p->address, ':')) {
    cfg.bind_addresses[0] = "::";
  }
  return cfg;
}

void vt_admin_profile_auth(const vt_admin_profile *profile,
                           uint8_t auth[VT_OPERATOR_AUTH_KEY_SIZE]) {
  memcpy(auth, "VTAD", 4);
  memcpy(auth + 4, profile->key, VT_OPERATOR_KEY_SIZE);
}

bool vt_admin_hash_file(const char *path, char sha_hex[65],
                        uint64_t *bytes_out) {
  if (!path || !*path || !sha_hex || !bytes_out) {
    return false;
  }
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

static int exec_local_once(const char *sock_path, const char *command,
                           uint64_t deadline, char *reply, size_t reply_cap,
                           char *err, size_t err_cap) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    set_err(err, err_cap, strerror(errno));
    return -1;
  }
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  if (strlen(sock_path) >= sizeof(addr.sun_path)) {
    set_err(err, err_cap, "socket path too long");
    close(fd);
    return -1;
  }
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    if (errno == EINPROGRESS) {
      struct pollfd pfd = {.fd = fd, .events = POLLOUT};
      int pr = poll(&pfd, 1, vt_ipc_poll_ms(deadline));
      int so_err = 0;
      socklen_t so_len = sizeof(so_err);
      if (pr <= 0 ||
          getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 ||
          so_err != 0) {
        set_err(err, err_cap,
                pr == 0 ? "timed out connecting to host control socket"
                        : strerror(so_err ? so_err : errno));
        close(fd);
        return -1;
      }
    } else {
      if (err && err_cap) {
        snprintf(err, err_cap, "%s: %s", sock_path, strerror(errno));
      }
      close(fd);
      return -1;
    }
  }
  char line[8192];
  int n = snprintf(line, sizeof(line), "%s\n", command);
  if (n <= 0 || (size_t)n >= sizeof(line)) {
    set_err(err, err_cap, "command too long");
    close(fd);
    return -1;
  }
  size_t sent = 0;
  while (sent < (size_t)n) {
    struct pollfd pfd = {.fd = fd, .events = POLLOUT};
    int pr = poll(&pfd, 1, vt_ipc_poll_ms(deadline));
    if (pr < 0 && errno == EINTR) {
      continue;
    }
    if (pr <= 0) {
      set_err(err, err_cap,
              pr == 0 ? "timed out writing host control socket"
                      : strerror(errno));
      close(fd);
      return -1;
    }
    ssize_t w = write(fd, line + sent, (size_t)n - sent);
    if (w < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue;
    }
    if (w <= 0) {
      set_err(err, err_cap, w < 0 ? strerror(errno) : "control socket closed");
      close(fd);
      return -1;
    }
    sent += (size_t)w;
  }
  size_t got = 0;
  reply[0] = '\0';
  while (got + 1 < reply_cap) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    int pr = poll(&pfd, 1, vt_ipc_poll_ms(deadline));
    if (pr < 0 && errno == EINTR) {
      continue;
    }
    if (pr <= 0) {
      if (pr == 0) {
        set_err(err, err_cap, "timed out waiting for host control socket");
      }
      break;
    }
    ssize_t r = read(fd, reply + got, reply_cap - 1 - got);
    if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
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
    if (!err || !err_cap || !err[0]) {
      set_err(err, err_cap, "no reply from host control socket");
    }
    return -1;
  }
  while (got && (reply[got - 1] == '\n' || reply[got - 1] == '\r')) {
    reply[--got] = '\0';
  }
  if (reply_checking(reply) && vt_ipc_now() < deadline) {
    return 1;
  }
  return 0;
}

bool vt_admin_exec_local(const char *socket_path, const char *command,
                         uint64_t timeout_ms, char *reply, size_t reply_cap,
                         char *err, size_t err_cap) {
  if (reply && reply_cap) {
    reply[0] = '\0';
  }
  if (err && err_cap) {
    err[0] = '\0';
  }
  if (!socket_path || !*socket_path || !command || !*command || !reply ||
      reply_cap < 2) {
    set_err(err, err_cap, "invalid local admin request");
    return false;
  }
  if (!timeout_ms) {
    timeout_ms = VT_ADMIN_DEFAULT_TIMEOUT_MS;
  }
  uint64_t deadline = vt_ipc_now() + timeout_ms * UINT64_C(1000000);
  int rc;
  while ((rc = exec_local_once(socket_path, command, deadline, reply, reply_cap,
                               err, err_cap)) == 1) {
    poll(NULL, 0, 100);
  }
  return rc == 0;
}

bool vt_admin_exec_qlinq_auth(const vt_admin_profile *profile,
                              const uint8_t *auth, size_t auth_size,
                              const char *command, uint64_t timeout_ms,
                              char *reply, size_t reply_cap,
                              bool *connected_out, char *err, size_t err_cap) {
  if (connected_out) {
    *connected_out = false;
  }
  if (reply && reply_cap) {
    reply[0] = '\0';
  }
  if (err && err_cap) {
    err[0] = '\0';
  }
  if (!profile || !auth || !auth_size || !command || !*command || !reply ||
      reply_cap < 2) {
    set_err(err, err_cap, "invalid admin request");
    return false;
  }
  if (!timeout_ms) {
    timeout_ms = VT_ADMIN_DEFAULT_TIMEOUT_MS;
  }
  qlinq_context_t *ctx = qlinq_context_create(NULL);
  if (!ctx) {
    set_err(err, err_cap, "could not create QLINQ context");
    return false;
  }
  qlinq_endpoint_config_t cfg =
      vt_admin_endpoint_config(profile, auth, auth_size, 5000);
  qlinq_endpoint_t *ep = qlinq_connect(ctx, &cfg);
  if (!ep) {
    set_err(err, err_cap, "could not connect to host");
    qlinq_context_destroy(ctx);
    return false;
  }
  qlinq_stream_t *req = qlinq_publish(ep, &vt_net_admin_request_stream);
  qlinq_stream_t *resp = qlinq_subscribe(ep, &vt_net_admin_response_stream);
  if (!req || !resp) {
    set_err(err, err_cap, "could not open admin streams");
    qlinq_endpoint_close(ep);
    qlinq_context_destroy(ctx);
    return false;
  }

  uint64_t deadline = vt_ipc_now() + timeout_ms * UINT64_C(1000000);
  uint64_t req_id = 1, retry_at = 0;
  bool ready = false;
  bool sent = false;
  bool got_reply = false;
  bool reply_overflow = false;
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
      } else if (ev.type == QLINQ_EVENT_PEER_DISCONNECTED ||
                 ev.type == QLINQ_EVENT_PEER_REJECTED ||
                 ev.type == QLINQ_EVENT_ERROR) {
        if (ev.type == QLINQ_EVENT_PEER_REJECTED) {
          set_err(err, err_cap, "admin authentication rejected by host");
        } else if (ev.type == QLINQ_EVENT_ERROR && ev.message &&
                   ev.message[0]) {
          set_err(err, err_cap, ev.message);
        }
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
          if (len + 1 <= reply_cap) {
            memcpy(reply, text, len + 1);
            got_reply = true;
          } else {
            reply_overflow = true;
          }
          free(text);
        }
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
  if (reply_overflow) {
    set_err(err, err_cap, "admin reply exceeded buffer");
  } else if (!got_reply) {
    set_err(err, err_cap, "admin request failed or timed out");
  } else if (vt_admin_reply_ok(reply) && !strcmp(command, "shutdown") &&
             qlinq_endpoint_shutdown(ep, "shutdown reply received") ==
                 QLINQ_STATUS_OK) {
    /* a delayed ACK can outlive this process; tell the host it can exit */
    (void)qlinq_endpoint_pump_tx(ep);
  }
  qlinq_endpoint_close(ep);
  qlinq_context_destroy(ctx);
  return got_reply;
}

bool vt_admin_exec_profile(const vt_admin_profile *profile, const char *command,
                           uint64_t timeout_ms, char *reply, size_t reply_cap,
                           char *err, size_t err_cap) {
  if (!profile) {
    set_err(err, err_cap, "missing operator profile");
    return false;
  }
  uint8_t auth[VT_OPERATOR_AUTH_KEY_SIZE];
  vt_admin_profile_auth(profile, auth);
  bool ok =
      vt_admin_exec_qlinq_auth(profile, auth, sizeof(auth), command, timeout_ms,
                               reply, reply_cap, NULL, err, err_cap);
  OPENSSL_cleanse(auth, sizeof(auth));
  return ok;
}

/* prepare a private sibling file before redeeming the single-use token;
 * keep an existing working profile intact until pairing succeeds */
static char *stage_profile(const char *path, const vt_admin_profile *profile) {
  struct stat st;
  if (!path || !*path ||
      (lstat(path, &st) == 0 ? !S_ISREG(st.st_mode) : errno != ENOENT)) {
    return NULL;
  }
  static const char suffix[] = ".pair.XXXXXX";
  size_t len = strlen(path);
  char *pending = malloc(len + sizeof(suffix));
  if (!pending) {
    return NULL;
  }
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

bool vt_admin_pair(const char *token_or_path, const char *profile_path,
                   uint64_t timeout_ms, char *reply, size_t reply_cap,
                   char *recovery_out, size_t recovery_cap, char *err,
                   size_t err_cap) {
  if (reply && reply_cap) {
    reply[0] = '\0';
  }
  if (recovery_out && recovery_cap) {
    recovery_out[0] = '\0';
  }
  if (err && err_cap) {
    err[0] = '\0';
  }
  if (!token_or_path || !*token_or_path || !profile_path || !*profile_path ||
      !reply || reply_cap < 2) {
    set_err(err, err_cap, "invalid pairing arguments");
    return false;
  }
  vt_invite pair;
  bool decoded = strncmp(token_or_path, "VTA1-", 5) == 0
                     ? vt_operators_decode_pair(token_or_path, &pair)
                     : vt_operators_read_pair(token_or_path, &pair);
  if (!decoded) {
    set_err(err, err_cap, "invalid VTA1 pairing token or file");
    return false;
  }
  vt_admin_profile prof = {.port = pair.port, .trust_size = pair.trust_size};
  snprintf(prof.address, sizeof(prof.address), "%s", pair.address);
  snprintf(prof.tls_name, sizeof(prof.tls_name), "%s", pair.tls_name);
  memcpy(prof.trust, pair.trust, pair.trust_size);
  if (RAND_bytes(prof.key, sizeof(prof.key)) != 1) {
    OPENSSL_cleanse(&pair, sizeof(pair));
    set_err(err, err_cap, "could not generate operator key");
    return false;
  }
  char *pending = stage_profile(profile_path, &prof);
  if (!pending) {
    OPENSSL_cleanse(&pair, sizeof(pair));
    OPENSSL_cleanse(&prof, sizeof(prof));
    set_err(err, err_cap,
            "could not prepare operator profile, pairing not attempted");
    return false;
  }
  uint8_t auth[VT_OPERATOR_AUTH_PAIR_SIZE];
  memcpy(auth, "VTOP", 4);
  memcpy(auth + 4, pair.credential, VT_OPERATOR_KEY_SIZE);
  memcpy(auth + 4 + VT_OPERATOR_KEY_SIZE, prof.key, VT_OPERATOR_KEY_SIZE);
  bool connected = false;
  bool got_reply =
      vt_admin_exec_qlinq_auth(&prof, auth, sizeof(auth), "status", timeout_ms,
                               reply, reply_cap, &connected, err, err_cap);
  OPENSSL_cleanse(auth, sizeof(auth));
  OPENSSL_cleanse(&pair, sizeof(pair));
  bool ok = false;
  if (!connected) {
    unlink(pending);
  } else if (!got_reply || !vt_admin_reply_ok(reply) ||
             rename(pending, profile_path) != 0) {
    if (recovery_out && recovery_cap) {
      snprintf(recovery_out, recovery_cap, "%s", pending);
    }
    if (err && err_cap) {
      snprintf(err, err_cap,
               "could not finalize pairing, recovery profile at %s", pending);
    }
  } else {
    ok = true;
  }
  free(pending);
  OPENSSL_cleanse(&prof, sizeof(prof));
  return ok;
}
