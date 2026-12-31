#define _POSIX_C_SOURCE 200809L

#include "host/provision.h"
#include "ipc/wire.h"
#include "platform/base.h"
#include "platform/file.h"
#include "platform/ini.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/x509v3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint64_t pair_default_ttl_ns = UINT64_C(900000000000);

const qlinq_stream_config_t vt_net_admin_request_stream = {
    .name = "admin/request",
    .content_type = QLINQ_CONTENT_DATA,
    .delivery = QLINQ_DELIVERY_RELIABLE,
};
const qlinq_stream_config_t vt_net_admin_response_stream = {
    .name = "admin/response",
    .content_type = QLINQ_CONTENT_DATA,
    .delivery = QLINQ_DELIVERY_RELIABLE,
};

static bool valid_tls_name(const char *s) {
  if (!s || !*s) {
    return false;
  }
  unsigned char ip[16];
  if (inet_pton(AF_INET, s, ip) == 1 || inet_pton(AF_INET6, s, ip) == 1) {
    return true;
  }
  size_t len = strlen(s);
  if (len >= VT_INVITE_NAME_SIZE) {
    return false;
  }
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)s[i];
    if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
        !(c >= '0' && c <= '9') && c != '-' && c != '_' && c != '.') {
      return false;
    }
  }
  return true;
}

static bool valid_ip_text(const char *s) {
  unsigned char ip[16];
  return s && *s &&
         (inet_pton(AF_INET, s, ip) == 1 || inet_pton(AF_INET6, s, ip) == 1);
}

static void set_err(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "error");
  }
}

int vt_provision_lock_dir(const char *state_dir, char *err, size_t err_cap) {
  if (!state_dir || !vt_file_mkdir_p(state_dir)) {
    set_err(err, err_cap, "could not create state directory");
    return -1;
  }
  /* lock the directory itself so aliases contend and no lock file can go stale;
   * never pass the lock to certificate generation, helpers or observers */
  int fd = open(state_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    set_err(err, err_cap, "could not open state directory");
    return -1;
  }
  if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
    set_err(err, err_cap,
            errno == EWOULDBLOCK ? "state directory already in use"
                                 : "could not lock state directory");
    close(fd);
    return -1;
  }
  return fd;
}

static void hex_encode(const uint8_t *in, size_t n, char *out) {
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    out[i * 2] = hex[in[i] >> 4];
    out[i * 2 + 1] = hex[in[i] & 0x0f];
  }
  out[n * 2] = '\0';
}

static int hex_val(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return 10 + (c - 'a');
  }
  if (c >= 'A' && c <= 'F') {
    return 10 + (c - 'A');
  }
  return -1;
}

static bool hex_decode(const char *hex, uint8_t *out, size_t n) {
  if (!hex || strlen(hex) != n * 2) {
    return false;
  }
  for (size_t i = 0; i < n; i++) {
    int hi = hex_val(hex[i * 2]);
    int lo = hex_val(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) {
      return false;
    }
    out[i] = (uint8_t)((hi << 4) | lo);
  }
  return true;
}

static bool all_zero(const uint8_t *buf, size_t n) {
  uint8_t acc = 0;
  for (size_t i = 0; i < n; i++) {
    acc |= buf[i];
  }
  return acc == 0;
}

static bool sanitize_name(const char *src, char dst[VT_INVITE_NICK_SIZE]) {
  dst[0] = '\0';
  if (!src) {
    snprintf(dst, VT_INVITE_NICK_SIZE, "operator");
    return true;
  }
  size_t out = 0;
  for (const unsigned char *p = (const unsigned char *)src;
       *p && out + 1 < VT_INVITE_NICK_SIZE; p++) {
    if (*p >= 32 && *p <= 126 && *p != '\t' && *p != ':' && *p != '=') {
      dst[out++] = (char)*p;
    }
  }
  while (out && dst[out - 1] == ' ') {
    out--;
  }
  dst[out] = '\0';
  if (!out) {
    snprintf(dst, VT_INVITE_NICK_SIZE, "operator");
  }
  return true;
}

static bool add_x509_ext(X509 *cert, int nid, const char *val) {
  X509V3_CTX ctx;
  X509V3_set_ctx_nodb(&ctx);
  X509V3_set_ctx(&ctx, cert, cert, NULL, NULL, 0);
  X509_EXTENSION *ext = X509V3_EXT_conf_nid(NULL, &ctx, nid, val);
  if (!ext) {
    return false;
  }
  bool ok = X509_add_ext(cert, ext, -1) == 1;
  X509_EXTENSION_free(ext);
  return ok;
}

static bool write_bio_file(const char *path, BIO *bio, mode_t mode) {
  char *data = NULL;
  long len = BIO_get_mem_data(bio, &data);
  if (!data || len <= 0) {
    return false;
  }
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
  if (fd < 0) {
    return false;
  }
  size_t off = 0;
  size_t total = (size_t)len;
  bool ok = true;
  while (off < total) {
    ssize_t w = write(fd, data + off, total - off);
    if (w < 0 && errno == EINTR) {
      continue;
    }
    if (w <= 0) {
      ok = false;
      break;
    }
    off += (size_t)w;
  }
  if (ok && fsync(fd) != 0) {
    ok = false;
  }
  if (close(fd) != 0) {
    ok = false;
  }
  return ok;
}

static bool generate_self_signed_cert(const char *cert_path,
                                      const char *key_path,
                                      const char *bind_addr,
                                      const char *tls_name) {
  char san[512];
  const char *ip = (bind_addr && *bind_addr) ? bind_addr : "127.0.0.1";
  unsigned char parsed_ip[16];
  bool tls_ip = tls_name && (inet_pton(AF_INET, tls_name, parsed_ip) == 1 ||
                             inet_pton(AF_INET6, tls_name, parsed_ip) == 1);
  if (tls_name && *tls_name && !tls_ip) {
    snprintf(san, sizeof(san), "DNS:%.250s,IP:%.64s,IP:127.0.0.1", tls_name,
             ip);
  } else if (tls_ip) {
    snprintf(san, sizeof(san), "IP:%.64s,IP:%.64s,IP:127.0.0.1", ip, tls_name);
  } else {
    snprintf(san, sizeof(san), "IP:%.64s,IP:127.0.0.1", ip);
  }
  /* stage generated files inside a 0700 directory instead of changing umask */
  char tmp_dir[512];
  const char *slash = strrchr(key_path, '/');
  int dn;
  if (!slash) {
    dn = snprintf(tmp_dir, sizeof(tmp_dir), ".vt-cert-XXXXXX");
  } else if (slash == key_path) {
    dn = snprintf(tmp_dir, sizeof(tmp_dir), "/.vt-cert-XXXXXX");
  } else {
    dn = snprintf(tmp_dir, sizeof(tmp_dir), "%.*s/.vt-cert-XXXXXX",
                  (int)(slash - key_path), key_path);
  }
  if (dn < 0 || (size_t)dn >= sizeof(tmp_dir) || !mkdtemp(tmp_dir)) {
    return false;
  }
  char tmp_key[544], tmp_cert[576], cert_dir[544];
  int kn = snprintf(tmp_key, sizeof(tmp_key), "%s/device.key", tmp_dir);
  int cn = snprintf(cert_dir, sizeof(cert_dir), "%s.tmp.XXXXXX", cert_path);
  if (kn < 0 || (size_t)kn >= sizeof(tmp_key) || cn < 0 ||
      (size_t)cn >= sizeof(cert_dir)) {
    rmdir(tmp_dir);
    return false;
  }

  if (!mkdtemp(cert_dir)) {
    rmdir(tmp_dir);
    return false;
  }
  snprintf(tmp_cert, sizeof(tmp_cert), "%s/device.crt", cert_dir);

  bool ok = false;
  EVP_PKEY_CTX *kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
  EVP_PKEY *pkey = NULL;
  X509 *cert = NULL;
  BIO *key_bio = NULL;
  BIO *cert_bio = NULL;
  uint64_t serial = 0;

  if (!kctx || EVP_PKEY_keygen_init(kctx) <= 0 ||
      EVP_PKEY_CTX_set_rsa_keygen_bits(kctx, 2048) <= 0 ||
      EVP_PKEY_keygen(kctx, &pkey) <= 0) {
    goto done;
  }
  cert = X509_new();
  if (!cert || X509_set_version(cert, 2) != 1) {
    goto done;
  }
  if (RAND_bytes((unsigned char *)&serial, sizeof(serial)) != 1) {
    goto done;
  }
  serial &= UINT64_C(0x7fffffffffffffff);
  if (!serial) {
    serial = 1;
  }
  if (ASN1_INTEGER_set_uint64(X509_get_serialNumber(cert), serial) != 1 ||
      !X509_gmtime_adj(X509_getm_notBefore(cert), -300) ||
      !X509_gmtime_adj(X509_getm_notAfter(cert), 365L * 86400L) ||
      X509_set_pubkey(cert, pkey) != 1) {
    goto done;
  }
  X509_NAME *name = X509_NAME_new();
  bool name_ok =
      name &&
      X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                 (const unsigned char *)"vultitap-device", -1,
                                 -1, 0) == 1 &&
      X509_set_subject_name(cert, name) == 1 &&
      X509_set_issuer_name(cert, name) == 1;
  X509_NAME_free(name);
  if (!name_ok) {
    goto done;
  }
  if (!add_x509_ext(cert, NID_basic_constraints, "critical,CA:TRUE") ||
      !add_x509_ext(cert, NID_subject_key_identifier, "hash") ||
      !add_x509_ext(cert, NID_authority_key_identifier,
                    "keyid:always,issuer") ||
      !add_x509_ext(cert, NID_subject_alt_name, san) ||
      X509_sign(cert, pkey, EVP_sha256()) <= 0) {
    goto done;
  }
  key_bio = BIO_new(BIO_s_mem());
  cert_bio = BIO_new(BIO_s_mem());
  if (!key_bio || !cert_bio ||
      PEM_write_bio_PrivateKey(key_bio, pkey, NULL, NULL, 0, NULL, NULL) != 1 ||
      PEM_write_bio_X509(cert_bio, cert) != 1) {
    goto done;
  }
  if (write_bio_file(tmp_key, key_bio, 0600) &&
      write_bio_file(tmp_cert, cert_bio, 0644) &&
      link(tmp_key, key_path) == 0) {
    if (link(tmp_cert, cert_path) == 0) {
      ok = true;
    }
    if (!ok) {
      unlink(key_path);
    }
  }

done:
  if (key_bio) {
    char *kdata = NULL;
    long klen = BIO_get_mem_data(key_bio, &kdata);
    if (kdata && klen > 0) {
      OPENSSL_cleanse(kdata, (size_t)klen);
    }
    BIO_free(key_bio);
  }
  BIO_free(cert_bio);
  X509_free(cert);
  EVP_PKEY_free(pkey);
  EVP_PKEY_CTX_free(kctx);
  unlink(tmp_key);
  unlink(tmp_cert);
  rmdir(cert_dir);
  rmdir(tmp_dir);
  return ok;
}

typedef struct {
  vt_host_profile *profile;
  char *err;
  size_t err_cap;
} profile_ini_ctx;

static bool profile_ini_cb(void *opaque, unsigned line_no, vt_ini_event ev,
                           const char *sec, const char *k, const char *v) {
  (void)line_no;
  (void)sec;
  if (ev != VT_INI_KV) {
    return true;
  }
  profile_ini_ctx *c = opaque;
  vt_host_profile *profile = c->profile;
  if (!strcmp(k, "device_id")) {
    snprintf(profile->device_id, sizeof(profile->device_id), "%s", v);
  } else if (!strcmp(k, "bind_address")) {
    snprintf(profile->bind_address, sizeof(profile->bind_address), "%s", v);
  } else if (!strcmp(k, "advertise_address")) {
    snprintf(profile->advertise_address, sizeof(profile->advertise_address),
             "%s", v);
  } else if (!strcmp(k, "tls_name")) {
    snprintf(profile->tls_name, sizeof(profile->tls_name), "%s", v);
  } else if (!strcmp(k, "port")) {
    if (!isdigit((unsigned char)v[0])) {
      set_err(c->err, c->err_cap, "invalid port in host profile");
      return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long port = strtoul(v, &end, 10);
    if (errno != 0 || !end || *end || port > UINT16_MAX) {
      set_err(c->err, c->err_cap, "invalid port in host profile");
      return false;
    }
    profile->port = (uint16_t)port;
  } else if (!strcmp(k, "cert_path")) {
    snprintf(profile->cert_path, sizeof(profile->cert_path), "%s", v);
  } else if (!strcmp(k, "key_path")) {
    snprintf(profile->key_path, sizeof(profile->key_path), "%s", v);
  } else if (!strcmp(k, "trust_path")) {
    snprintf(profile->trust_path, sizeof(profile->trust_path), "%s", v);
  } else if (!strcmp(k, "catalog_path")) {
    snprintf(profile->catalog_path, sizeof(profile->catalog_path), "%s", v);
  } else if (!strcmp(k, "control_socket")) {
    snprintf(profile->control_socket, sizeof(profile->control_socket), "%s", v);
  } else if (!strcmp(k, "storage_root")) {
    snprintf(profile->storage_root, sizeof(profile->storage_root), "%s", v);
  } else if (!strcmp(k, "default_app")) {
    snprintf(profile->default_app, sizeof(profile->default_app), "%s", v);
  } else if (!strcmp(k, "display_enabled")) {
    profile->display_enabled = !strcmp(v, "1") || !strcmp(v, "true");
  } else if (!strcmp(k, "waiting_bin")) {
    snprintf(profile->waiting_bin, sizeof(profile->waiting_bin), "%s", v);
  } else if (!strcmp(k, "display_driver")) {
    snprintf(profile->display_driver, sizeof(profile->display_driver), "%s", v);
  }
  return true;
}

bool vt_provision_load_profile(const char *path, vt_host_profile *profile,
                               char *err, size_t err_cap) {
  if (!path || !profile) {
    set_err(err, err_cap, "invalid profile arguments");
    return false;
  }
  size_t len = 0;
  void *raw = vt_file_read(path, 65536, &len);
  if (!raw) {
    set_err(err, err_cap, "could not read host profile");
    return false;
  }
  char *text = malloc(len + 1);
  if (!text) {
    free(raw);
    return false;
  }
  memcpy(text, raw, len);
  text[len] = '\0';
  free(raw);

  profile_ini_ctx ctx = {.profile = profile, .err = err, .err_cap = err_cap};
  bool ok = vt_ini_parse(text, profile_ini_cb, &ctx);
  free(text);
  return ok;
}

static bool is_default_subpath(const char *state_dir, const char *path,
                               const char *suffix) {
  if (!path || !*path) {
    return true;
  }
  if (!state_dir || !*state_dir) {
    return false;
  }
  char def[600];
  int n = snprintf(def, sizeof(def), "%s/%s", state_dir, suffix);
  return n > 0 && (size_t)n < sizeof(def) && strcmp(path, def) == 0;
}

vt_write_result vt_provision_save_profile(const char *path,
                                          const vt_host_profile *p, char *err,
                                          size_t err_cap) {
  if (!path || !p) {
    set_err(err, err_cap, "invalid profile save arguments");
    return VT_WRITE_FAILED;
  }
  const char *cert =
      is_default_subpath(p->state_dir, p->cert_path, "device.crt")
          ? ""
          : p->cert_path;
  const char *key = is_default_subpath(p->state_dir, p->key_path, "device.key")
                        ? ""
                        : p->key_path;
  const char *trust = !strcmp(p->trust_path, p->cert_path) ? "" : p->trust_path;
  const char *cat =
      is_default_subpath(p->state_dir, p->catalog_path, "catalog.ini")
          ? ""
          : p->catalog_path;
  const char *ctl =
      is_default_subpath(p->state_dir, p->control_socket, "control.sock")
          ? ""
          : p->control_socket;
  const char *store = is_default_subpath(p->state_dir, p->storage_root, "saves")
                          ? ""
                          : p->storage_root;
  char buf[8192];
  int n = snprintf(buf, sizeof(buf),
                   "device_id = %s\n"
                   "bind_address = %s\n"
                   "advertise_address = %s\n"
                   "tls_name = %s\n"
                   "port = %u\n"
                   "cert_path = %s\n"
                   "key_path = %s\n"
                   "trust_path = %s\n"
                   "catalog_path = %s\n"
                   "control_socket = %s\n"
                   "storage_root = %s\n"
                   "default_app = %s\n"
                   "display_enabled = %d\n"
                   "waiting_bin = %s\n"
                   "display_driver = %s\n",
                   p->device_id, p->bind_address, p->advertise_address,
                   p->tls_name, (unsigned)p->port, cert, key, trust, cat, ctl,
                   store, p->default_app, p->display_enabled ? 1 : 0,
                   p->waiting_bin, p->display_driver);
  vt_write_result result = VT_WRITE_FAILED;
  if (n >= 0 && (size_t)n < sizeof(buf))
    result = vt_file_replace(path, buf, (size_t)n, NULL, true, NULL);
  if (result == VT_WRITE_FAILED)
    set_err(err, err_cap, "could not write host profile");
  else if (result == VT_WRITE_UNCONFIRMED)
    set_err(err, err_cap, "host profile published; directory sync failed");
  return result;
}

bool vt_provision_init_dir(const char *state_dir, vt_host_profile *profile,
                           char *err, size_t err_cap) {
  if (!state_dir || !*state_dir || !profile) {
    set_err(err, err_cap, "missing state directory");
    return false;
  }
  if (profile->bind_address[0] && !valid_ip_text(profile->bind_address)) {
    set_err(err, err_cap, "invalid bind address");
    return false;
  }
  if (profile->advertise_address[0] &&
      !valid_ip_text(profile->advertise_address)) {
    set_err(err, err_cap, "invalid advertise address");
    return false;
  }
  if (profile->tls_name[0] && !valid_tls_name(profile->tls_name)) {
    set_err(err, err_cap, "invalid TLS server name");
    return false;
  }
  if (!vt_file_mkdir_p(state_dir)) {
    set_err(err, err_cap, "could not create state directory");
    return false;
  }
  snprintf(profile->state_dir, sizeof(profile->state_dir), "%s", state_dir);
  char conf_path[600];
  snprintf(conf_path, sizeof(conf_path), "%s/host.conf", state_dir);

  if (!profile->device_id[0]) {
    uint8_t raw[16];
    if (RAND_bytes(raw, sizeof(raw)) != 1) {
      set_err(err, err_cap, "could not generate device identity");
      return false;
    }
    hex_encode(raw, sizeof(raw), profile->device_id);
  }
  if (!profile->bind_address[0]) {
    snprintf(profile->bind_address, sizeof(profile->bind_address), "127.0.0.1");
  }
  if (!profile->storage_root[0]) {
    snprintf(profile->storage_root, sizeof(profile->storage_root), "%s/saves",
             state_dir);
  }
  (void)vt_file_mkdir_p(profile->storage_root);
  if (!profile->catalog_path[0]) {
    snprintf(profile->catalog_path, sizeof(profile->catalog_path),
             "%s/catalog.ini", state_dir);
  }
  if (!profile->control_socket[0]) {
    snprintf(profile->control_socket, sizeof(profile->control_socket),
             "%s/control.sock", state_dir);
  }
  if (!profile->cert_path[0]) {
    snprintf(profile->cert_path, sizeof(profile->cert_path), "%s/device.crt",
             state_dir);
  }
  if (!profile->key_path[0]) {
    snprintf(profile->key_path, sizeof(profile->key_path), "%s/device.key",
             state_dir);
  }
  if (!profile->trust_path[0]) {
    snprintf(profile->trust_path, sizeof(profile->trust_path), "%s",
             profile->cert_path);
  }
  const char *name = profile->tls_name[0] ? profile->tls_name
                                          : (profile->advertise_address[0]
                                                 ? profile->advertise_address
                                                 : profile->bind_address);
  struct stat cert_st, key_st;
  bool cert_missing =
      lstat(profile->cert_path, &cert_st) != 0 && errno == ENOENT;
  bool key_missing = lstat(profile->key_path, &key_st) != 0 && errno == ENOENT;
  if (cert_missing != key_missing) {
    set_err(err, err_cap,
            "incomplete TLS identity; restore certificate and key");
    return false;
  }
  if (cert_missing && key_missing) {
    if (!generate_self_signed_cert(profile->cert_path, profile->key_path,
                                   profile->bind_address, name)) {
      set_err(err, err_cap, "could not generate device TLS certificate");
      return false;
    }
  }
  size_t cert_len = 0;
  void *cert_raw = vt_file_read(profile->cert_path, 65536, &cert_len);
  BIO *cert_bio = cert_raw ? BIO_new_mem_buf(cert_raw, (int)cert_len) : NULL;
  X509 *cert = cert_bio ? PEM_read_bio_X509(cert_bio, NULL, NULL, NULL) : NULL;
  BIO_free(cert_bio);
  free(cert_raw);
  unsigned char address[16];
  bool ip_name = inet_pton(AF_INET, name, address) == 1 ||
                 inet_pton(AF_INET6, name, address) == 1;
  int matches = cert ? (ip_name ? X509_check_ip_asc(cert, name, 0)
                                : X509_check_host(cert, name, 0, 0, NULL))
                     : 0;
  X509_free(cert);
  if (matches != 1) {
    set_err(err, err_cap,
            "device certificate does not match configured TLS name");
    return false;
  }
  return vt_provision_save_profile(conf_path, profile, err, err_cap) ==
         VT_WRITE_OK;
}

static bool save_operators(vt_operators *ops) {
  if (!ops || !ops->store_path[0]) {
    return true;
  }
  char buf[8192];
  size_t pos = 0;
  int n = snprintf(buf, sizeof(buf), "next_id=%u\n", ops->next_operator);
  if (n < 0 || (size_t)n >= sizeof(buf)) {
    return false;
  }
  pos = (size_t)n;
  for (size_t i = 0; i < VT_OPERATOR_CAPACITY; i++) {
    const vt_operator_entry *e = &ops->entries[i];
    if (!e->active || !e->id) {
      continue;
    }
    char hex[VT_OPERATOR_KEY_SIZE * 2 + 1];
    hex_encode(e->key, VT_OPERATOR_KEY_SIZE, hex);
    n = snprintf(buf + pos, sizeof(buf) - pos, "op=%u:%s:%s%s\n", e->id, hex,
                 e->name, e->owner ? ":owner" : "");
    OPENSSL_cleanse(hex, sizeof(hex));
    if (n < 0 || pos + (size_t)n >= sizeof(buf)) {
      OPENSSL_cleanse(buf, sizeof(buf));
      return false;
    }
    pos += (size_t)n;
  }
  vt_write_result result =
      vt_file_replace(ops->store_path, buf, pos, NULL, true, NULL);
  OPENSSL_cleanse(buf, sizeof(buf));
  if (result == VT_WRITE_FAILED)
    return false;
  /* Keep the live registry in step with the file after a successful rename.
   * A pairing's status request confirms durability before its client commits.
   */
  ops->sync_pending = result == VT_WRITE_UNCONFIRMED;
  return true;
}

static bool load_operators(vt_operators *ops) {
  struct stat st;
  if (lstat(ops->store_path, &st) != 0) {
    return errno == ENOENT;
  }
  size_t len = 0;
  void *raw = vt_file_read(ops->store_path, 65536, &len);
  if (!raw) {
    return false;
  }
  char *text = malloc(len + 1);
  if (!text) {
    free(raw);
    return false;
  }
  memcpy(text, raw, len);
  text[len] = '\0';
  OPENSSL_cleanse(raw, len);
  free(raw);

  bool valid = len > 0 && !memchr(text, 0, len);
  bool have_next = false;
  size_t idx = 0;
  char *p = text;
  while (*p) {
    char *nl = strchr(p, '\n');
    if (nl) {
      *nl = '\0';
    }
    char *line = vt_trim_ws(p);
    p = nl ? nl + 1 : p + strlen(p);
    if (!strncmp(line, "next_id=", 8)) {
      char *end = NULL;
      unsigned long v = strtoul(line + 8, &end, 10);
      if (!have_next && end != line + 8 && !*end && v <= UINT32_MAX) {
        have_next = true;
        ops->next_operator = (uint32_t)v;
      } else {
        valid = false;
      }
    } else if (!strncmp(line, "op=", 3) && idx < VT_OPERATOR_CAPACITY) {
      char *first = strchr(line + 3, ':');
      char *second = first ? strchr(first + 1, ':') : NULL;
      if (!first || !second) {
        OPENSSL_cleanse(text, len);
        free(text);
        return false;
      }
      *first = '\0';
      *second = '\0';
      char *third = strchr(second + 1, ':');
      bool is_owner = false;
      if (third) {
        *third = '\0';
        is_owner = strcmp(third + 1, "owner") == 0;
        if (!is_owner)
          valid = false;
      }
      char *id_end = NULL;
      unsigned long id = strtoul(line + 3, &id_end, 10);
      uint8_t key[VT_OPERATOR_KEY_SIZE];
      if (id_end == line + 3 || *id_end || !id || id > UINT32_MAX ||
          !hex_decode(first + 1, key, sizeof(key)) ||
          all_zero(key, sizeof(key))) {
        OPENSSL_cleanse(text, len);
        free(text);
        return false;
      }
      for (size_t j = 0; j < idx; j++) {
        if (ops->entries[j].id == id)
          valid = false;
      }
      vt_operator_entry *e = &ops->entries[idx++];
      *e = (vt_operator_entry){
          .id = (uint32_t)id, .active = true, .owner = is_owner};
      memcpy(e->key, key, sizeof(key));
      sanitize_name(second + 1, e->name);
      if (e->id > ops->next_operator) {
        ops->next_operator = e->id;
      }
    } else if (*line) {
      valid = false;
    }
  }
  OPENSSL_cleanse(text, len);
  free(text);
  return valid && have_next;
}

bool vt_operators_init(vt_operators *ops, const char *store_path,
                       const char *address, uint16_t port, const char *tls_name,
                       const char *trust_file) {
  if (!ops) {
    return false;
  }
  memset(ops, 0, sizeof(*ops));
  if (store_path && *store_path) {
    snprintf(ops->store_path, sizeof(ops->store_path), "%s", store_path);
    if (!load_operators(ops)) {
      OPENSSL_cleanse(ops, sizeof(*ops));
      return false;
    }
  }
  if (address && *address && port && trust_file && *trust_file) {
    vt_invites tmp;
    if (!vt_invites_init(&tmp, address, port,
                         tls_name && *tls_name ? tls_name : address,
                         trust_file)) {
      return false;
    }
    ops->profile = tmp.profile;
    vt_invites_clear(&tmp);
  }
  return true;
}

static bool encode_prefixed_token(const vt_invite *inv, const char prefix[5],
                                  char text[VT_INVITE_TEXT_SIZE]) {
  if (!vt_invite_encode(inv, text)) {
    return false;
  }
  size_t len = strlen(text);
  if (len + 2 > VT_INVITE_TEXT_SIZE) {
    OPENSSL_cleanse(text, VT_INVITE_TEXT_SIZE);
    return false;
  }
  memmove(text + 5, text + 4, len - 4 + 1);
  memcpy(text, prefix, 5);
  return true;
}

static bool decode_prefixed_token(const char *text, const char prefix[5],
                                  vt_invite *out) {
  if (!text || !out || strncmp(text, prefix, 5) != 0) {
    return false;
  }
  char buf[VT_INVITE_TEXT_SIZE];
  size_t len = strnlen(text, sizeof(buf));
  if (len <= 5 || len >= sizeof(buf)) {
    return false;
  }
  memcpy(buf, "VT1-", 4);
  memcpy(buf + 4, text + 5, len - 5 + 1);
  bool ok = vt_invite_decode(buf, out);
  OPENSSL_cleanse(buf, sizeof(buf));
  if (ok && (out->app_id[0] || out->app_profile[0] || out->seat_hint ||
             all_zero(out->credential, sizeof(out->credential)))) {
    OPENSSL_cleanse(out, sizeof(*out));
    return false;
  }
  return ok;
}

static bool read_prefixed_token(const char *path, const char prefix[5],
                                vt_invite *out) {
  if (!path || !out) {
    return false;
  }
  size_t len = 0;
  void *raw = vt_file_read(path, VT_INVITE_TEXT_SIZE + 2, &len);
  if (!raw) {
    return false;
  }
  char buf[VT_INVITE_TEXT_SIZE + 3];
  if (len >= sizeof(buf)) {
    OPENSSL_cleanse(raw, len);
    free(raw);
    return false;
  }
  memcpy(buf, raw, len);
  buf[len] = '\0';
  OPENSSL_cleanse(raw, len);
  free(raw);
  char *trimmed = vt_trim_ws(buf);
  bool ok = decode_prefixed_token(trimmed, prefix, out);
  OPENSSL_cleanse(buf, sizeof(buf));
  return ok;
}

bool vt_operators_create_pair_role(vt_operators *ops, const char *name,
                                   bool owner, uint64_t lifetime_ns,
                                   uint64_t now_ns,
                                   char text[VT_INVITE_TEXT_SIZE],
                                   uint32_t *pair_id) {
  if (!ops || !ops->profile.port || !text) {
    return false;
  }
  vt_pair_entry *slot = NULL;
  for (size_t i = 0; i < VT_PAIR_CAPACITY; i++) {
    if (ops->pending[i].expires_ns <= now_ns) {
      slot = &ops->pending[i];
      break;
    }
  }
  if (!slot || ops->next_pair == UINT32_MAX) {
    return false;
  }
  vt_invite inv = ops->profile;
  if (RAND_bytes(inv.credential, sizeof(inv.credential)) != 1 ||
      all_zero(inv.credential, sizeof(inv.credential)) ||
      !encode_prefixed_token(&inv, "VTA1-", text)) {
    OPENSSL_cleanse(&inv, sizeof(inv));
    return false;
  }
  *slot = (vt_pair_entry){
      .id = ++ops->next_pair,
      .expires_ns = now_ns + (lifetime_ns ? lifetime_ns : pair_default_ttl_ns),
      .owner = owner,
  };
  sanitize_name(name, slot->name);
  memcpy(slot->token, inv.credential, sizeof(slot->token));
  OPENSSL_cleanse(&inv, sizeof(inv));
  if (pair_id) {
    *pair_id = slot->id;
  }
  return true;
}

bool vt_operators_is_owner(const vt_operators *ops, uint32_t operator_id) {
  if (!ops || !operator_id) {
    return false;
  }
  for (size_t i = 0; i < VT_OPERATOR_CAPACITY; i++) {
    const vt_operator_entry *e = &ops->entries[i];
    if (e->active && e->id == operator_id) {
      return e->owner;
    }
  }
  return false;
}

bool vt_operators_decode_pair(const char *text, vt_invite *out) {
  return decode_prefixed_token(text, "VTA1-", out);
}

bool vt_operators_read_pair(const char *path, vt_invite *out) {
  return read_prefixed_token(path, "VTA1-", out);
}

bool vt_operators_is_auth(const uint8_t *credential, size_t size) {
  if (!credential) {
    return false;
  }
  return (size == VT_OPERATOR_AUTH_PAIR_SIZE &&
          memcmp(credential, "VTOP", 4) == 0) ||
         (size == VT_OPERATOR_AUTH_KEY_SIZE &&
          memcmp(credential, "VTAD", 4) == 0);
}

bool vt_operators_admit(vt_operators *ops, uint32_t peer_id,
                        const uint8_t *credential, size_t size,
                        uint64_t now_ns) {
  if (!ops || !peer_id || !credential) {
    return false;
  }
  if (size == VT_OPERATOR_AUTH_KEY_SIZE && memcmp(credential, "VTAD", 4) == 0) {
    const uint8_t *key = credential + 4;
    if (all_zero(key, VT_OPERATOR_KEY_SIZE)) {
      return false;
    }
    for (size_t i = 0; i < VT_OPERATOR_CAPACITY; i++) {
      vt_operator_entry *e = &ops->entries[i];
      if (e->active && CRYPTO_memcmp(e->key, key, VT_OPERATOR_KEY_SIZE) == 0) {
        if (e->peer_count >= VT_OPERATOR_MAX_PEERS) {
          uint32_t oldest = e->peers[0];
          memmove(&e->peers[0], &e->peers[1],
                  (VT_OPERATOR_MAX_PEERS - 1) * sizeof(*e->peers));
          e->peers[VT_OPERATOR_MAX_PEERS - 1] = peer_id;
          if (ops->evicted_count < VT_OPERATOR_CAPACITY) {
            ops->evicted_peers[ops->evicted_count++] = oldest;
          }
        } else {
          e->peers[e->peer_count++] = peer_id;
        }
        return true;
      }
    }
    return false;
  }
  if (size == VT_OPERATOR_AUTH_PAIR_SIZE &&
      memcmp(credential, "VTOP", 4) == 0) {
    const uint8_t *token = credential + 4;
    const uint8_t *key = credential + 4 + VT_OPERATOR_KEY_SIZE;
    if (all_zero(key, VT_OPERATOR_KEY_SIZE) ||
        CRYPTO_memcmp(token, key, VT_OPERATOR_KEY_SIZE) == 0) {
      return false;
    }
    vt_pair_entry *match = NULL;
    for (size_t i = 0; i < VT_PAIR_CAPACITY; i++) {
      if (ops->pending[i].expires_ns > now_ns &&
          CRYPTO_memcmp(ops->pending[i].token, token, VT_OPERATOR_KEY_SIZE) ==
              0) {
        match = &ops->pending[i];
        break;
      }
    }
    if (!match) {
      return false;
    }
    vt_operator_entry *slot = NULL;
    for (size_t i = 0; i < VT_OPERATOR_CAPACITY; i++) {
      if (!ops->entries[i].active) {
        slot = &ops->entries[i];
        break;
      }
    }
    if (!slot || ops->next_operator == UINT32_MAX) {
      return false;
    }
    *slot = (vt_operator_entry){
        .id = ++ops->next_operator,
        .peers = {peer_id},
        .peer_count = 1,
        .active = true,
        .owner = match->owner,
    };
    vt_str_copy(slot->name, sizeof(slot->name), match->name);
    memcpy(slot->key, key, VT_OPERATOR_KEY_SIZE);
    if (!save_operators(ops)) {
      OPENSSL_cleanse(slot, sizeof(*slot));
      ops->next_operator--;
      return false;
    }
    OPENSSL_cleanse(match, sizeof(*match));
    return true;
  }
  return false;
}

const vt_operator_entry *vt_operators_find_peer(const vt_operators *ops,
                                                uint32_t peer_id) {
  if (!ops || !peer_id) {
    return NULL;
  }
  for (size_t i = 0; i < VT_OPERATOR_CAPACITY; i++) {
    const vt_operator_entry *e = &ops->entries[i];
    if (!e->active) {
      continue;
    }
    for (size_t j = 0; j < e->peer_count; j++) {
      if (e->peers[j] == peer_id) {
        return e;
      }
    }
  }
  return NULL;
}

void vt_operators_detach(vt_operators *ops, uint32_t peer_id) {
  if (!ops || !peer_id) {
    return;
  }
  for (size_t i = 0; i < ops->evicted_count; i++) {
    if (ops->evicted_peers[i] == peer_id) {
      memmove(&ops->evicted_peers[i], &ops->evicted_peers[i + 1],
              (ops->evicted_count - i - 1) * sizeof(*ops->evicted_peers));
      ops->evicted_count--;
      break;
    }
  }
  for (size_t i = 0; i < VT_OPERATOR_CAPACITY; i++) {
    vt_operator_entry *e = &ops->entries[i];
    for (size_t j = 0; j < e->peer_count; j++) {
      if (e->peers[j] == peer_id) {
        memmove(&e->peers[j], &e->peers[j + 1],
                (e->peer_count - j - 1) * sizeof(*e->peers));
        e->peer_count--;
        e->peers[e->peer_count] = 0;
        return;
      }
    }
  }
}

uint32_t vt_operators_take_evicted(vt_operators *ops) {
  if (!ops || !ops->evicted_count) {
    return 0;
  }
  uint32_t peer_id = ops->evicted_peers[0];
  memmove(&ops->evicted_peers[0], &ops->evicted_peers[1],
          (ops->evicted_count - 1) * sizeof(*ops->evicted_peers));
  ops->evicted_count--;
  return peer_id;
}

bool vt_operators_revoke(vt_operators *ops, uint32_t operator_id,
                         uint32_t live_peers[VT_OPERATOR_MAX_PEERS],
                         size_t *live_count) {
  if (live_count) {
    *live_count = 0;
  }
  if (!ops || !operator_id) {
    return false;
  }
  for (size_t i = 0; i < VT_OPERATOR_CAPACITY; i++) {
    if (ops->entries[i].active && ops->entries[i].id == operator_id) {
      vt_operator_entry saved = ops->entries[i];
      OPENSSL_cleanse(&ops->entries[i], sizeof(ops->entries[i]));
      if (!save_operators(ops)) {
        ops->entries[i] = saved;
        OPENSSL_cleanse(&saved, sizeof(saved));
        return false;
      }
      if (live_peers && live_count) {
        memcpy(live_peers, saved.peers, saved.peer_count * sizeof(*live_peers));
        *live_count = saved.peer_count;
      }
      OPENSSL_cleanse(&saved, sizeof(saved));
      return true;
    }
  }
  return false;
}

void vt_operators_clear(vt_operators *ops) {
  if (ops) {
    OPENSSL_cleanse(ops, sizeof(*ops));
  }
}

bool vt_admin_profile_save(const char *path, const vt_admin_profile *p) {
  if (!path || !p || !p->port || !p->trust_size ||
      p->trust_size > sizeof(p->trust)) {
    return false;
  }
  vt_invite inv = {.port = p->port, .trust_size = p->trust_size};
  snprintf(inv.address, sizeof(inv.address), "%s", p->address);
  snprintf(inv.tls_name, sizeof(inv.tls_name), "%s", p->tls_name);
  memcpy(inv.credential, p->key, sizeof(inv.credential));
  memcpy(inv.trust, p->trust, p->trust_size);
  char token[VT_INVITE_TEXT_SIZE + 2];
  bool ok = encode_prefixed_token(&inv, "VTP1-", token);
  OPENSSL_cleanse(&inv, sizeof(inv));
  if (!ok) {
    return false;
  }
  size_t len = strlen(token);
  token[len++] = '\n';
  ok = vt_file_write(path, token, len);
  OPENSSL_cleanse(token, sizeof(token));
  if (ok) {
    (void)chmod(path, 0600);
  }
  return ok;
}

bool vt_admin_profile_load(const char *path, vt_admin_profile *p) {
  if (!path || !p) {
    return false;
  }
  memset(p, 0, sizeof(*p));
  vt_invite inv;
  if (!read_prefixed_token(path, "VTP1-", &inv)) {
    return false;
  }
  p->port = inv.port;
  p->trust_size = inv.trust_size;
  snprintf(p->address, sizeof(p->address), "%s", inv.address);
  snprintf(p->tls_name, sizeof(p->tls_name), "%s", inv.tls_name);
  memcpy(p->key, inv.credential, sizeof(p->key));
  memcpy(p->trust, inv.trust, inv.trust_size);
  OPENSSL_cleanse(&inv, sizeof(inv));
  return true;
}
