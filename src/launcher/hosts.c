#define _XOPEN_SOURCE 700

#include "launcher/hosts.h"
#include "admin/client.h"
#include "client/return_store.h"
#include "ipc/record.h"
#include "platform/base.h"
#include "platform/file.h"
#include "platform/ini.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void set_err(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "host store error");
  }
}

static bool copy_str(char *dst, size_t cap, const char *src) {
  return vt_str_copy(dst, cap, src);
}

static void compact_if_empty(vt_host_store *store, vt_known_host *h) {
  if (!h->has_profile && !h->has_return && !h->has_contact) {
    size_t idx = (size_t)(h - store->entries);
    if (idx + 1 < store->count) {
      memmove(&store->entries[idx], &store->entries[idx + 1],
              (store->count - idx - 1) * sizeof(*h));
    }
    store->count--;
  }
}

static void make_slug(const char *src, char out[VT_HOST_SLUG_MAX]) {
  size_t pos = 0;
  bool last_dash = true;
  for (const char *p = src ? src : ""; *p && pos + 1 < VT_HOST_SLUG_MAX; p++) {
    unsigned char c = (unsigned char)*p;
    if (isalnum(c)) {
      out[pos++] = (char)tolower(c);
      last_dash = false;
    } else if (!last_dash && (c == '-' || c == '_' || c == ' ' || c == '.')) {
      out[pos++] = '-';
      last_dash = true;
    }
  }
  while (pos > 0 && out[pos - 1] == '-') {
    pos--;
  }
  out[pos] = '\0';
  if (!out[0]) {
    (void)copy_str(out, VT_HOST_SLUG_MAX, "host");
  }
}

bool vt_hosts_resolve_dir(const char *override_dir, char *out, size_t cap) {
  if (override_dir && *override_dir) {
    return copy_str(out, cap, override_dir);
  }
  const char *env = getenv("VULTITAP_LAUNCHER_DIR");
  if (env && *env) {
    return copy_str(out, cap, env);
  }
#if defined(__APPLE__)
  const char *home = getenv("HOME");
  if (!home || !*home) {
    return false;
  }
  int n = snprintf(out, cap, "%s/Library/Application Support/Vultitap", home);
  return n > 0 && (size_t)n < cap;
#else
  const char *xdg = getenv("XDG_CONFIG_HOME");
  if (xdg && *xdg) {
    int n = snprintf(out, cap, "%s/vultitap", xdg);
    return n > 0 && (size_t)n < cap;
  }
  const char *home = getenv("HOME");
  if (!home || !*home) {
    return false;
  }
  int n = snprintf(out, cap, "%s/.config/vultitap", home);
  return n > 0 && (size_t)n < cap;
#endif
}

static int lock_store(const char *store_dir, bool exclusive, char *err,
                      size_t err_cap) {
  if (!store_dir || !*store_dir) {
    set_err(err, err_cap, "invalid host store directory");
    return -1;
  }
  if (exclusive && !vt_file_mkdir_p(store_dir)) {
    set_err(err, err_cap, "could not create launcher config directory");
    return -1;
  }
  char lock_path[640];
  int n = snprintf(lock_path, sizeof(lock_path), "%s/.hosts.lock", store_dir);
  if (n <= 0 || (size_t)n >= sizeof(lock_path)) {
    set_err(err, err_cap, "hosts lock path too long");
    return -1;
  }
  int fd = exclusive ? open(lock_path, O_CREAT | O_RDWR, 0600)
                     : open(lock_path, O_RDONLY);
  if (fd < 0) {
    if (!exclusive && errno == ENOENT) {
      return -2; /* no lock file yet; safe to read unlocked */
    }
    set_err(err, err_cap, "could not open hosts lock file");
    return -1;
  }
  struct flock fl = {
      .l_type = exclusive ? F_WRLCK : F_RDLCK,
      .l_whence = SEEK_SET,
      .l_start = 0,
      .l_len = 0,
  };
  while (fcntl(fd, F_SETLKW, &fl) != 0) {
    if (errno == EINTR) {
      continue;
    }
    close(fd);
    set_err(err, err_cap, "could not lock hosts store");
    return -1;
  }
  return fd;
}

static void unlock_store(int lock_fd) {
  if (lock_fd >= 0) {
    close(lock_fd);
  }
}

static void reconcile_returns(vt_host_store *store) {
  /* drop stale return flags whose .vtr file is missing on disk */
  for (size_t i = 0; i < store->count;) {
    vt_known_host *h = &store->entries[i];
    if (h->has_return) {
      char rpath[700];
      if (!vt_hosts_return_path(store, h, rpath, sizeof(rpath)) ||
          (access(rpath, F_OK) != 0 && errno == ENOENT)) {
        h->has_return = false;
        h->return_file[0] = '\0';
        h->last_app[0] = '\0';
        h->last_profile[0] = '\0';
        size_t before = store->count;
        compact_if_empty(store, h);
        if (store->count < before) {
          continue;
        }
      }
    }
    i++;
  }
  /* discover valid .vtr records written directly by detached clients */
  char returns_dir[600];
  int dn = snprintf(returns_dir, sizeof(returns_dir), "%s/returns",
                    store->store_dir);
  if (dn <= 0 || (size_t)dn >= sizeof(returns_dir)) {
    return;
  }
  DIR *dir = opendir(returns_dir);
  if (!dir) {
    return;
  }
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    const char *name = ent->d_name;
    size_t len = strlen(name);
    if (len <= 4 || strcmp(name + len - 4, ".vtr") != 0 || strchr(name, '/') ||
        strstr(name, "..") || len - 4 >= VT_HOST_SLUG_MAX) {
      continue;
    }
    char slug[VT_HOST_SLUG_MAX];
    memcpy(slug, name, len - 4);
    slug[len - 4] = '\0';
    char full_path[700];
    int pn = snprintf(full_path, sizeof(full_path), "%s/%s", returns_dir, name);
    if (pn <= 0 || (size_t)pn >= sizeof(full_path)) {
      continue;
    }
    vt_return_record rec;
    if (!vt_return_record_load(full_path, &rec)) {
      continue;
    }
    vt_known_host *h = NULL;
    for (size_t i = 0; i < store->count; i++) {
      if ((store->entries[i].has_return &&
           !strcmp(store->entries[i].return_file, name)) ||
          !strcmp(store->entries[i].slug, slug)) {
        h = &store->entries[i];
        break;
      }
    }
    if (!h && store->count < VT_LAUNCHER_MAX_HOSTS) {
      h = &store->entries[store->count++];
      memset(h, 0, sizeof(*h));
      (void)copy_str(h->slug, sizeof(h->slug), slug);
      (void)copy_str(h->name, sizeof(h->name), slug);
    }
    if (h) {
      if (!h->address[0]) {
        (void)copy_str(h->address, sizeof(h->address), rec.address);
      }
      if (!h->port) {
        h->port = rec.port;
      }
      if (!h->tls_name[0]) {
        (void)copy_str(h->tls_name, sizeof(h->tls_name), rec.tls_name);
      }
      h->has_return = true;
      (void)copy_str(h->return_file, sizeof(h->return_file), name);
      (void)copy_str(h->last_app, sizeof(h->last_app), rec.app_id);
      (void)copy_str(h->last_profile, sizeof(h->last_profile), rec.app_profile);
    }
    vt_return_record_cleanse(&rec);
  }
  closedir(dir);
}

typedef struct {
  vt_host_store *store;
  vt_known_host *cur;
} hosts_ini_ctx;

static bool hosts_ini_cb(void *opaque, unsigned line_no, vt_ini_event ev,
                         const char *sec, const char *key, const char *val) {
  (void)line_no;
  (void)sec;
  hosts_ini_ctx *c = opaque;
  if (ev == VT_INI_BAD_SECTION) {
    c->cur = NULL;
    return true;
  }
  if (ev == VT_INI_SECTION) {
    if (!strncmp(key, "host.", 5) && key[5] &&
        c->store->count < VT_LAUNCHER_MAX_HOSTS) {
      c->cur = &c->store->entries[c->store->count++];
      memset(c->cur, 0, sizeof(*c->cur));
      (void)copy_str(c->cur->slug, sizeof(c->cur->slug), key + 5);
      (void)copy_str(c->cur->name, sizeof(c->cur->name), key + 5);
    } else {
      c->cur = NULL;
    }
    return true;
  }
  if (ev != VT_INI_KV || !c->cur) {
    return true;
  }
  vt_known_host *cur = c->cur;
  if (!strcmp(key, "name")) {
    (void)copy_str(cur->name, sizeof(cur->name), val);
  } else if (!strcmp(key, "device_id")) {
    (void)copy_str(cur->device_id, sizeof(cur->device_id), val);
  } else if (!strcmp(key, "address")) {
    (void)copy_str(cur->address, sizeof(cur->address), val);
  } else if (!strcmp(key, "tls_name")) {
    (void)copy_str(cur->tls_name, sizeof(cur->tls_name), val);
  } else if (!strcmp(key, "port")) {
    unsigned long p = strtoul(val, NULL, 10);
    if (p > 0 && p <= 65535) {
      cur->port = (uint16_t)p;
    }
  } else if (!strcmp(key, "role")) {
    (void)copy_str(cur->role, sizeof(cur->role), val);
  } else if (!strcmp(key, "profile_file")) {
    if (copy_str(cur->profile_file, sizeof(cur->profile_file), val) &&
        cur->profile_file[0]) {
      cur->has_profile = true;
    }
  } else if (!strcmp(key, "return_file")) {
    if (copy_str(cur->return_file, sizeof(cur->return_file), val) &&
        cur->return_file[0]) {
      cur->has_return = true;
    }
  } else if (!strcmp(key, "last_app")) {
    (void)copy_str(cur->last_app, sizeof(cur->last_app), val);
  } else if (!strcmp(key, "last_profile")) {
    (void)copy_str(cur->last_profile, sizeof(cur->last_profile), val);
  } else if (!strcmp(key, "contact_file")) {
    if (copy_str(cur->contact_file, sizeof(cur->contact_file), val) &&
        cur->contact_file[0]) {
      cur->has_contact = true;
    }
  }
  return true;
}

static bool hosts_load_unlocked(vt_host_store *store, char *err,
                                size_t err_cap) {
  store->count = 0;
  char path[600];
  int n = snprintf(path, sizeof(path), "%s/hosts.ini", store->store_dir);
  if (n <= 0 || (size_t)n >= sizeof(path)) {
    set_err(err, err_cap, "hosts.ini path too long");
    return false;
  }
  hosts_ini_ctx ctx = {.store = store};
  int err_no = 0;
  if (!vt_ini_parse_file(path, 256 * 1024, hosts_ini_cb, &ctx, &err_no)) {
    if (err_no == ENOENT) {
      reconcile_returns(store);
      return true;
    }
    if (err && err_cap) {
      snprintf(err, err_cap, "could not open %s: %s", path, strerror(err_no));
    }
    return false;
  }
  reconcile_returns(store);
  return true;
}

bool vt_hosts_load(const char *store_dir, vt_host_store *store, char *err,
                   size_t err_cap) {
  if (!store) {
    set_err(err, err_cap, "missing host store");
    return false;
  }
  if (!vt_hosts_resolve_dir(store_dir, store->store_dir,
                            sizeof(store->store_dir))) {
    set_err(err, err_cap, "could not resolve launcher config directory");
    return false;
  }
  int lock_fd = lock_store(store->store_dir, false, err, err_cap);
  if (lock_fd == -1) {
    return false;
  }
  bool ok = hosts_load_unlocked(store, err, err_cap);
  unlock_store(lock_fd);
  return ok;
}

/* Reload under the write lock so updates preserve concurrent launcher edits. */
static int lock_and_reload(vt_host_store *store, char *err, size_t err_cap) {
  int fd = lock_store(store->store_dir, true, err, err_cap);
  if (fd >= 0 && !hosts_load_unlocked(store, err, err_cap)) {
    unlock_store(fd);
    return -1;
  }
  return fd;
}

static bool hosts_save_locked(const vt_host_store *store, char *err,
                              size_t err_cap) {
  char path[600];
  char tmp_path[640];
  int n = snprintf(path, sizeof(path), "%s/hosts.ini", store->store_dir);
  int tn = snprintf(tmp_path, sizeof(tmp_path), "%s/hosts.ini.XXXXXX",
                    store->store_dir);
  if (n <= 0 || (size_t)n >= sizeof(path) || tn <= 0 ||
      (size_t)tn >= sizeof(tmp_path)) {
    set_err(err, err_cap, "hosts.ini path too long");
    return false;
  }
  int fd = mkstemp(tmp_path);
  if (fd < 0) {
    set_err(err, err_cap, "could not create temporary hosts.ini");
    return false;
  }
  (void)fchmod(fd, 0600);
  FILE *f = fdopen(fd, "w");
  if (!f) {
    close(fd);
    unlink(tmp_path);
    set_err(err, err_cap, "could not write hosts.ini");
    return false;
  }
  bool ok = true;
  for (size_t i = 0; i < store->count && ok; i++) {
    const vt_known_host *h = &store->entries[i];
    if (!h->slug[0]) {
      continue;
    }
    char safe_name[VT_HOST_NAME_MAX];
    const char *src_name = h->name[0] ? h->name : h->slug;
    size_t ni = 0;
    for (size_t k = 0; src_name[k] && ni + 1 < sizeof(safe_name); k++) {
      unsigned char ch = (unsigned char)src_name[k];
      safe_name[ni++] = (ch < 32 || ch == 127) ? ' ' : (char)ch;
    }
    safe_name[ni] = '\0';
    if (fprintf(f, "[host.%s]\nname = %s\n", h->slug,
                safe_name[0] ? safe_name : h->slug) < 0) {
      ok = false;
    }
    if (ok && h->device_id[0] &&
        fprintf(f, "device_id = %s\n", h->device_id) < 0) {
      ok = false;
    }
    if (ok && h->address[0] && fprintf(f, "address = %s\n", h->address) < 0) {
      ok = false;
    }
    if (ok && h->port && fprintf(f, "port = %u\n", (unsigned)h->port) < 0) {
      ok = false;
    }
    if (ok && h->tls_name[0] &&
        fprintf(f, "tls_name = %s\n", h->tls_name) < 0) {
      ok = false;
    }
    if (ok && h->has_profile && h->profile_file[0]) {
      if (h->role[0] && fprintf(f, "role = %s\n", h->role) < 0) {
        ok = false;
      }
      if (ok && fprintf(f, "profile_file = %s\n", h->profile_file) < 0) {
        ok = false;
      }
    }
    if (ok && h->has_return && h->return_file[0]) {
      if (fprintf(f, "return_file = %s\n", h->return_file) < 0) {
        ok = false;
      }
      if (ok && h->last_app[0] &&
          fprintf(f, "last_app = %s\n", h->last_app) < 0) {
        ok = false;
      }
      if (ok && h->last_profile[0] &&
          fprintf(f, "last_profile = %s\n", h->last_profile) < 0) {
        ok = false;
      }
    }
    if (ok && h->has_contact && h->contact_file[0]) {
      if (fprintf(f, "contact_file = %s\n", h->contact_file) < 0) {
        ok = false;
      }
    }
    if (ok && fputc('\n', f) == EOF) {
      ok = false;
    }
  }
  if (ok && fflush(f) != 0) {
    ok = false;
  }
  if (ok && fsync(fileno(f)) != 0) {
    ok = false;
  }
  if (fclose(f) != 0) {
    ok = false;
  }
  if (!ok || rename(tmp_path, path) != 0) {
    unlink(tmp_path);
    set_err(err, err_cap, "could not save hosts.ini");
    return false;
  }
  if (!vt_file_sync_parent(path)) {
    set_err(err, err_cap, "hosts.ini published; directory sync failed");
    return false;
  }
  return true;
}

vt_known_host *vt_hosts_find(vt_host_store *store, const char *query) {
  if (!store || !query || !*query) {
    return NULL;
  }
  for (size_t i = 0; i < store->count; i++) {
    vt_known_host *h = &store->entries[i];
    if (!strcmp(h->slug, query) || !strcmp(h->name, query) ||
        (h->device_id[0] && !strcmp(h->device_id, query))) {
      return h;
    }
  }
  return NULL;
}

const vt_known_host *vt_hosts_find_const(const vt_host_store *store,
                                         const char *query) {
  return vt_hosts_find((vt_host_store *)store, query);
}

static bool store_entry_path(const vt_host_store *store, bool present,
                             const char *subdir, const char *file, char *out,
                             size_t cap) {
  if (!store || !present || !file || !file[0] || !out || !cap) {
    return false;
  }
  if (strchr(file, '/') || strstr(file, "..")) {
    return false;
  }
  int n = snprintf(out, cap, "%s/%s/%s", store->store_dir, subdir, file);
  return n > 0 && (size_t)n < cap;
}

bool vt_hosts_profile_path(const vt_host_store *store,
                           const vt_known_host *host, char *out, size_t cap) {
  return host && store_entry_path(store, host->has_profile, "profiles",
                                  host->profile_file, out, cap);
}

bool vt_hosts_load_profile(const vt_host_store *store,
                           const vt_known_host *host, vt_admin_profile *profile,
                           char *err, size_t err_cap) {
  char path[640];
  if (!vt_hosts_profile_path(store, host, path, sizeof(path))) {
    set_err(err, err_cap, "host has no saved management profile");
    return false;
  }
  if (!vt_admin_profile_load(path, profile)) {
    set_err(err, err_cap, "could not load saved operator profile");
    return false;
  }
  return true;
}

static bool choose_unique_slug(const vt_host_store *store, const char *base,
                               char out[VT_HOST_SLUG_MAX]) {
  make_slug(base, out);
  if (!vt_hosts_find_const(store, out)) {
    return true;
  }
  char candidate[VT_HOST_SLUG_MAX];
  for (unsigned idx = 2; idx < 100; idx++) {
    int n = snprintf(candidate, sizeof(candidate), "%.55s-%u", out, idx);
    if (n > 0 && (size_t)n < sizeof(candidate) &&
        !vt_hosts_find_const(store, candidate)) {
      return copy_str(out, VT_HOST_SLUG_MAX, candidate);
    }
  }
  return false;
}

/* A CA/name pair identifies an authorization scope, not one server leaf.
 * A named certificate in saved trust supplies only a candidate SPKI; the
 * pinned TLS connection below proves that the new endpoint owns that key. */
static bool saved_leaf_pin(const uint8_t *trust, size_t size, const char *name,
                           uint8_t digest[32]) {
  BIO *bio = size ? BIO_new_mem_buf(trust, (int)size) : NULL;
  X509 *cert;
  unsigned matches = 0;
  bool valid = true;
  unsigned char address[16];
  bool ip = inet_pton(AF_INET, name, address) == 1 ||
            inet_pton(AF_INET6, name, address) == 1;
  while (bio && (cert = PEM_read_bio_X509(bio, NULL, NULL, NULL))) {
    bool named =
        (ip ? X509_check_ip_asc(cert, name, 0)
            : X509_check_host(cert, name, 0,
                              X509_CHECK_FLAG_NEVER_CHECK_SUBJECT, NULL)) == 1;
    if (named) {
      unsigned int digest_size = 0;
      unsigned char *der = NULL;
      int der_len = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(cert), &der);
      ++matches;
      valid = valid && der_len > 0 && der &&
              EVP_Digest(der, (size_t)der_len, digest, &digest_size,
                         EVP_sha256(), NULL) == 1 &&
              digest_size == 32;
      OPENSSL_free(der);
    }
    X509_free(cert);
  }
  BIO_free(bio);
  ERR_clear_error();
  return valid && matches == 1;
}

static bool saved_identity_pin(const vt_host_store *store,
                               const vt_known_host *entry, const char *tls_name,
                               uint8_t pin[32]) {
  bool have_pin = false, valid = true;
  if (entry->has_profile) {
    vt_admin_profile saved = {0};
    valid = vt_hosts_load_profile(store, entry, &saved, NULL, 0) &&
            !strcmp(saved.tls_name, tls_name) &&
            saved_leaf_pin(saved.trust, saved.trust_size, saved.tls_name, pin);
    have_pin = valid;
    OPENSSL_cleanse(&saved, sizeof(saved));
  }
  if (valid && entry->has_contact) {
    vt_host_contact contact;
    uint8_t contact_pin[32];
    valid = vt_hosts_load_contact(store, entry, &contact, NULL, 0) &&
            !strcmp(contact.tls_name, tls_name) &&
            saved_leaf_pin(contact.trust, contact.trust_size, contact.tls_name,
                           contact_pin) &&
            (!have_pin ||
             CRYPTO_memcmp(contact_pin, pin, sizeof(contact_pin)) == 0);
    if (valid) {
      memcpy(pin, contact_pin, sizeof(contact_pin));
      have_pin = true;
    }
  }
  return valid && have_pin;
}

static bool
saved_identity_matches(vt_host_store *store, const vt_known_host *entry,
                       const vt_admin_profile *profile, const char *staged_path,
                       uint64_t deadline_ns, int *lock_fd, bool *changed) {
  /* A public contact has no existing credential/profile to redirect. Exact
   * endpoint promotion honors the saved CA/name authorization as written. */
  if (!entry->has_profile && !entry->device_id[0] && entry->has_contact) {
    vt_host_contact contact;
    if (vt_hosts_load_contact(store, entry, &contact, NULL, 0) &&
        !strcmp(contact.address, profile->address) &&
        !strcmp(contact.tls_name, profile->tls_name) &&
        contact.port == profile->port &&
        contact.trust_size == profile->trust_size &&
        !memcmp(contact.trust, profile->trust, profile->trust_size))
      return true;
  }
  uint8_t saved_pin[32], current_pin[32];
  if (!saved_identity_pin(store, entry, profile->tls_name, saved_pin))
    return false;
  vt_known_host snapshot[VT_LAUNCHER_MAX_HOSTS];
  size_t count = store->count;
  memcpy(snapshot, store->entries, count * sizeof(*snapshot));
  vt_known_host saved = *entry;
  unlock_store(*lock_fd);
  vt_admin_profile probe = {0};
  bool loaded = vt_admin_profile_load(staged_path, &probe);
  memcpy(probe.peer_spki_sha256, saved_pin, sizeof(saved_pin));
  probe.has_peer_pin = true;
  uint64_t now_ns = vt_ipc_now();
  uint64_t remaining_ms =
      now_ns < deadline_ns ? (deadline_ns - now_ns) / UINT64_C(1000000) : 0;
  vt_admin_reply reply = {0};
  char diagnostic[160];
  /* Only the NEW credential is offered to the new endpoint. */
  bool match = loaded && remaining_ms &&
               vt_admin_exec_profile(&probe, "status", remaining_ms, &reply,
                                     diagnostic, sizeof(diagnostic)) &&
               vt_admin_reply_ok(&reply);
  OPENSSL_cleanse(&probe, sizeof(probe));
  *lock_fd = lock_and_reload(store, NULL, 0);
  /* Reject index drift and trust-file replacement, even under unchanged paths.
   * A stable snapshot also keeps the caller's array pointers valid. */
  *changed =
      *lock_fd < 0 || store->count != count ||
      memcmp(snapshot, store->entries, count * sizeof(*snapshot)) ||
      !saved_identity_pin(store, &saved, profile->tls_name, current_pin) ||
      CRYPTO_memcmp(saved_pin, current_pin, sizeof(saved_pin));
  return !*changed && match;
}

bool vt_hosts_pair(vt_host_store *store, const char *token_or_path,
                   const char *friendly_name, uint64_t timeout_ms,
                   vt_known_host *host_out, vt_admin_reply *status_reply,
                   char *recovery_out, size_t recovery_cap, char *err,
                   size_t err_cap) {
  if (!store || !token_or_path || !*token_or_path) {
    set_err(err, err_cap, "invalid pairing arguments");
    return false;
  }
  uint64_t deadline_ns =
      vt_ipc_now() + (timeout_ms ? timeout_ms : VT_ADMIN_DEFAULT_TIMEOUT_MS) *
                         UINT64_C(1000000);
  char profiles_dir[600];
  int dn = snprintf(profiles_dir, sizeof(profiles_dir), "%s/profiles",
                    store->store_dir);
  if (dn <= 0 || (size_t)dn >= sizeof(profiles_dir) ||
      !vt_file_mkdir_p(profiles_dir)) {
    set_err(err, err_cap, "could not create launcher profiles directory");
    return false;
  }

  char slug[VT_HOST_SLUG_MAX];
  char profile_file[128];
  char profile_path[700];
  snprintf(profile_path, sizeof(profile_path), "%s/pair-XXXXXX", profiles_dir);
  int stage_fd = mkstemp(profile_path);
  if (stage_fd < 0) {
    set_err(err, err_cap, "could not stage paired profile");
    return false;
  }
  close(stage_fd);
  snprintf(profile_file, sizeof(profile_file), "%s",
           strrchr(profile_path, '/') + 1);

  vt_admin_reply local_reply = {0};
  vt_admin_reply *reply_buf = status_reply ? status_reply : &local_reply;
  if (!vt_admin_pair(token_or_path, profile_path, timeout_ms, reply_buf,
                     recovery_out, recovery_cap, err, err_cap)) {
    /* Remove only the empty reservation. A published credential remains
     * usable if its final directory sync could not be confirmed. */
    struct stat st;
    if (lstat(profile_path, &st) == 0 && !st.st_size)
      unlink(profile_path);
    return false;
  }

  char dev_id[VT_DEVICE_ID_SIZE] = {0};
  char role[16] = {0};
  (void)vt_admin_reply_get_str(reply_buf, "device_id", dev_id, sizeof(dev_id));
  (void)vt_admin_reply_get_str(reply_buf, "role", role, sizeof(role));
  if (!role[0]) {
    (void)copy_str(role, sizeof(role), "operator");
  }

  /* Use the profile from the authenticated connection. A .vtp file may
   * change between reads. */
  vt_admin_profile paired = {0};
  bool loaded = vt_admin_profile_load(profile_path, &paired);
  OPENSSL_cleanse(paired.key, sizeof(paired.key));
  if (!loaded) {
    set_err(err, err_cap, "could not read newly paired profile");
    if (recovery_out && recovery_cap)
      copy_str(recovery_out, recovery_cap, profile_path);
    return false;
  }
  const char *label =
      friendly_name && *friendly_name
          ? friendly_name
          : (paired.tls_name[0] ? paired.tls_name : paired.address);
  int lock_fd = lock_and_reload(store, err, err_cap);
  if (lock_fd < 0) {
    if (recovery_out && recovery_cap)
      copy_str(recovery_out, recovery_cap, profile_path);
    return false;
  }
  char old_path[700] = {0};

  /* group records by verified host identity when already known */
  vt_known_host *target = NULL;
  for (size_t i = 0; dev_id[0] && i < store->count; i++) {
    if (!strcmp(store->entries[i].device_id, dev_id)) {
      target = &store->entries[i];
      break;
    }
  }

  vt_known_host *named = vt_hosts_find(store, label);
  const char *conflict = NULL;
  bool identity_changed = false;
  if (target &&
      !saved_identity_matches(store, target, &paired, profile_path, deadline_ns,
                              &lock_fd, &identity_changed)) {
    conflict = "device ID already belongs to a different saved TLS identity or "
               "ambiguous CA trust; forget the saved host before explicit key "
               "rotation";
  } else if (!target && named && !named->has_profile && !named->device_id[0] &&
             saved_identity_matches(store, named, &paired, profile_path,
                                    deadline_ns, &lock_fd, &identity_changed)) {
    target = named;
  } else if (named && named != target && friendly_name && *friendly_name) {
    conflict = "host name already belongs to another device";
  }
  if (identity_changed)
    conflict = "saved host identity changed during verification; retry pairing";
  if (conflict) {
    unlock_store(lock_fd);
    set_err(err, err_cap, conflict);
    if (recovery_out && recovery_cap)
      copy_str(recovery_out, recovery_cap, profile_path);
    return false;
  }
  if (!target) {
    if (store->count >= VT_LAUNCHER_MAX_HOSTS) {
      unlock_store(lock_fd);
      if (recovery_out && recovery_cap)
        copy_str(recovery_out, recovery_cap, profile_path);
      set_err(err, err_cap, "known host list is full");
      return false;
    }
    if (!choose_unique_slug(store, label, slug)) {
      unlock_store(lock_fd);
      if (recovery_out && recovery_cap)
        copy_str(recovery_out, recovery_cap, profile_path);
      set_err(err, err_cap, "could not choose unique host slug");
      return false;
    }
    target = &store->entries[store->count++];
    memset(target, 0, sizeof(*target));
    (void)copy_str(target->slug, sizeof(target->slug), slug);
    (void)copy_str(target->name, sizeof(target->name), label);
  } else {
    if (friendly_name && *friendly_name) {
      (void)copy_str(target->name, sizeof(target->name), friendly_name);
    }
    if (target->has_profile && target->profile_file[0] &&
        strcmp(target->profile_file, profile_file) != 0) {
      (void)vt_hosts_profile_path(store, target, old_path, sizeof(old_path));
    }
  }
  if (dev_id[0]) {
    (void)copy_str(target->device_id, sizeof(target->device_id), dev_id);
  }
  (void)copy_str(target->address, sizeof(target->address), paired.address);
  (void)copy_str(target->tls_name, sizeof(target->tls_name), paired.tls_name);
  target->port = paired.port;
  target->has_profile = true;
  (void)copy_str(target->role, sizeof(target->role), role);
  (void)copy_str(target->profile_file, sizeof(target->profile_file),
                 profile_file);

  bool saved = hosts_save_locked(store, err, err_cap);
  if (!saved && recovery_out && recovery_cap)
    copy_str(recovery_out, recovery_cap, profile_path);
  if (saved && old_path[0]) {
    unlink(old_path);
  }
  if (saved && host_out) {
    *host_out = *target;
  }
  unlock_store(lock_fd);
  return saved;
}

bool vt_hosts_return_path(const vt_host_store *store, const vt_known_host *host,
                          char *out, size_t cap) {
  return host && store_entry_path(store, host->has_return, "returns",
                                  host->return_file, out, cap);
}

bool vt_hosts_prepare_return_path(
    vt_host_store *store, const char *label, char slug_out[VT_HOST_SLUG_MAX],
    char path_out[640], uint8_t placeholder_out[VT_RETURN_PLACEHOLDER_SIZE],
    bool *placeholder_created, char *err, size_t err_cap) {
  if (placeholder_created) {
    *placeholder_created = false;
  }
  if (!store || !label || !*label || !slug_out || !path_out) {
    set_err(err, err_cap, "invalid return path arguments");
    return false;
  }
  /* label may alias store->entries before lock_and_reload refreshes it */
  char label_copy[VT_HOST_NAME_MAX];
  (void)copy_str(label_copy, sizeof(label_copy), label);
  char returns_dir[600];
  int dn = snprintf(returns_dir, sizeof(returns_dir), "%s/returns",
                    store->store_dir);
  if (dn <= 0 || (size_t)dn >= sizeof(returns_dir) ||
      !vt_file_mkdir_p(returns_dir)) {
    set_err(err, err_cap, "could not create launcher returns directory");
    return false;
  }
  int lock_fd = lock_and_reload(store, err, err_cap);
  if (lock_fd < 0) {
    return false;
  }
  vt_known_host *existing = vt_hosts_find(store, label_copy);
  if (existing) {
    (void)copy_str(slug_out, VT_HOST_SLUG_MAX, existing->slug);
    int pn = snprintf(path_out, 640, "%s/%s.vtr", returns_dir, slug_out);
    unlock_store(lock_fd);
    if (pn <= 0 || (size_t)pn >= 640) {
      set_err(err, err_cap, "return record path too long");
      return false;
    }
    return true;
  }
  if (store->count >= VT_LAUNCHER_MAX_HOSTS) {
    unlock_store(lock_fd);
    set_err(err, err_cap, "known host list is full");
    return false;
  }
  char base[VT_HOST_SLUG_MAX];
  make_slug(label_copy, base);
  bool reserved = false;
  uint8_t token[VT_RETURN_PLACEHOLDER_SIZE] = {0};
  for (unsigned idx = 1; idx < 100; idx++) {
    char candidate[VT_HOST_SLUG_MAX];
    if (idx == 1) {
      (void)copy_str(candidate, sizeof(candidate), base);
    } else {
      int cn = snprintf(candidate, sizeof(candidate), "%.55s-%u", base, idx);
      if (cn <= 0 || (size_t)cn >= sizeof(candidate)) {
        break;
      }
    }
    if (vt_hosts_find_const(store, candidate)) {
      continue;
    }
    int pn = snprintf(path_out, 640, "%s/%s.vtr", returns_dir, candidate);
    if (pn <= 0 || (size_t)pn >= 640) {
      unlock_store(lock_fd);
      set_err(err, err_cap, "return record path too long");
      return false;
    }
    /* reserve the filename with an owned placeholder token */
    if (vt_return_record_create_placeholder(path_out, token)) {
      (void)copy_str(slug_out, VT_HOST_SLUG_MAX, candidate);
      reserved = true;
      break;
    }
    if (errno != EEXIST) {
      break;
    }
  }
  unlock_store(lock_fd);
  if (!reserved) {
    set_err(err, err_cap, "could not choose unique host slug");
    return false;
  }
  if (placeholder_out) {
    memcpy(placeholder_out, token, sizeof(token));
  }
  if (placeholder_created) {
    *placeholder_created = true;
  }
  return true;
}

bool vt_hosts_record_return(vt_host_store *store, const char *slug,
                            const char *label, char *err, size_t err_cap) {
  if (!store || !slug || !*slug || !label || !*label) {
    set_err(err, err_cap, "invalid guest return metadata");
    return false;
  }
  /* A join via a saved contact may borrow the label from store->entries. */
  char name[VT_HOST_NAME_MAX];
  (void)copy_str(name, sizeof(name), label);
  int lock_fd = lock_and_reload(store, err, err_cap);
  if (lock_fd < 0) {
    return false;
  }
  /* Reconciliation already loaded the child's record, if it still exists. */
  vt_known_host *h = vt_hosts_find(store, slug);
  if (!h || !h->has_return) {
    unlock_store(lock_fd);
    set_err(err, err_cap, "no saved guest return for host");
    return false;
  }
  if (!strcmp(h->name, h->slug) && strcmp(name, h->device_id)) {
    (void)copy_str(h->name, sizeof(h->name), name);
  }
  bool saved = hosts_save_locked(store, err, err_cap);
  unlock_store(lock_fd);
  return saved;
}

static bool unlink_entry_file(const vt_host_store *store, const char *subdir,
                              const char *file, char *err, size_t err_cap) {
  char path[700];
  if (!store_entry_path(store, true, subdir, file, path, sizeof(path))) {
    set_err(err, err_cap, "invalid host entry path");
    return false;
  }
  if (unlink(path) != 0 && errno != ENOENT) {
    if (err && err_cap) {
      snprintf(err, err_cap, "could not remove %s: %s", file, strerror(errno));
    }
    return false;
  }
  return true;
}

bool vt_hosts_forget_profile(vt_host_store *store, const char *query, char *err,
                             size_t err_cap) {
  if (!store || !query || !*query) {
    set_err(err, err_cap, "unknown host");
    return false;
  }
  int lock_fd = lock_and_reload(store, err, err_cap);
  if (lock_fd < 0) {
    return false;
  }
  vt_known_host *h = vt_hosts_find(store, query);
  if (!h) {
    unlock_store(lock_fd);
    set_err(err, err_cap, "unknown host");
    return false;
  }
  if (h->has_profile &&
      !unlink_entry_file(store, "profiles", h->profile_file, err, err_cap)) {
    unlock_store(lock_fd);
    return false;
  }
  h->has_profile = false;
  h->profile_file[0] = '\0';
  h->role[0] = '\0';
  /* keep the host entry if a guest return or contact record still exists */
  compact_if_empty(store, h);
  bool saved = hosts_save_locked(store, err, err_cap);
  unlock_store(lock_fd);
  return saved;
}

bool vt_hosts_forget_return(vt_host_store *store, const char *query, char *err,
                            size_t err_cap) {
  return vt_hosts_forget_return_if_match(store, query, NULL, NULL, err,
                                         err_cap);
}

bool vt_hosts_forget_return_if_match(vt_host_store *store, const char *query,
                                     const vt_return_record *expected,
                                     bool *removed_out, char *err,
                                     size_t err_cap) {
  if (removed_out) {
    *removed_out = false;
  }
  if (!store || !query || !*query) {
    set_err(err, err_cap, "no saved guest return for host");
    return false;
  }
  int lock_fd = lock_and_reload(store, err, err_cap);
  if (lock_fd < 0) {
    return false;
  }
  vt_known_host *h = vt_hosts_find(store, query);
  if (!h || !h->has_return) {
    unlock_store(lock_fd);
    if (expected) {
      return true;
    }
    set_err(err, err_cap, "no saved guest return for host");
    return false;
  }
  char path[700];
  if (!vt_hosts_return_path(store, h, path, sizeof(path))) {
    set_err(err, err_cap, "could not remove saved guest return");
    unlock_store(lock_fd);
    return false;
  }
  bool removed = true;
  if (expected) {
    if (!vt_return_record_remove_if_match(path, expected, &removed)) {
      set_err(err, err_cap, "could not remove saved guest return");
      unlock_store(lock_fd);
      return false;
    }
    if (!removed) {
      /* a newer record superseded this membership; keep launcher metadata */
      unlock_store(lock_fd);
      return true;
    }
  } else if (!vt_return_record_remove(path)) {
    set_err(err, err_cap, "could not remove saved guest return");
    unlock_store(lock_fd);
    return false;
  }
  h->has_return = false;
  h->return_file[0] = '\0';
  h->last_app[0] = '\0';
  h->last_profile[0] = '\0';
  /* keep the host entry if a management profile or contact still exists */
  compact_if_empty(store, h);
  bool saved = hosts_save_locked(store, err, err_cap);
  unlock_store(lock_fd);
  if (saved && removed_out) {
    *removed_out = removed;
  }
  return saved;
}

bool vt_hosts_contact_path(const vt_host_store *store,
                           const vt_known_host *host, char *out, size_t cap) {
  return host && store_entry_path(store, host->has_contact, "contacts",
                                  host->contact_file, out, cap);
}

bool vt_hosts_save_contact(vt_host_store *store, const char *token_or_path,
                           const char *friendly_name, vt_known_host *host_out,
                           char *err, size_t err_cap) {
  if (!store || !token_or_path || !*token_or_path) {
    set_err(err, err_cap, "invalid contact arguments");
    return false;
  }
  vt_host_contact c;
  bool ok = strncmp(token_or_path, "VTC1-", 5) == 0
                ? vt_contact_decode(token_or_path, &c)
                : vt_contact_read(token_or_path, &c);
  if (!ok) {
    set_err(err, err_cap, "invalid VTC1 host contact token or file");
    return false;
  }
  char canonical[VT_INVITE_TEXT_SIZE];
  if (!vt_contact_encode(&c, canonical)) {
    set_err(err, err_cap, "could not encode host contact");
    return false;
  }
  int lock_fd = lock_and_reload(store, err, err_cap);
  if (lock_fd < 0) {
    return false;
  }
  char contacts_dir[600];
  int dn = snprintf(contacts_dir, sizeof(contacts_dir), "%s/contacts",
                    store->store_dir);
  if (dn <= 0 || (size_t)dn >= sizeof(contacts_dir) ||
      !vt_file_mkdir_p(contacts_dir)) {
    unlock_store(lock_fd);
    set_err(err, err_cap, "could not create launcher contacts directory");
    return false;
  }
  const char *label = friendly_name && *friendly_name
                          ? friendly_name
                          : (c.tls_name[0] ? c.tls_name : c.address);
  vt_known_host *h = vt_hosts_find(store, label);
  char slug[VT_HOST_SLUG_MAX];
  if (h) {
    (void)copy_str(slug, sizeof(slug), h->slug);
  } else if (!choose_unique_slug(store, label, slug)) {
    unlock_store(lock_fd);
    set_err(err, err_cap, "could not choose unique host slug");
    return false;
  }
  char cfile[128];
  char cpath[700];
  snprintf(cfile, sizeof(cfile), "%s.vtc", slug);
  int pn = snprintf(cpath, sizeof(cpath), "%s/%s", contacts_dir, cfile);
  if (pn <= 0 || (size_t)pn >= sizeof(cpath) ||
      !vt_contact_write_file(cpath, canonical)) {
    unlock_store(lock_fd);
    set_err(err, err_cap, "could not save contact file");
    return false;
  }
  if (!h) {
    if (store->count >= VT_LAUNCHER_MAX_HOSTS) {
      unlock_store(lock_fd);
      set_err(err, err_cap, "known host list is full");
      return false;
    }
    h = &store->entries[store->count++];
    memset(h, 0, sizeof(*h));
    (void)copy_str(h->slug, sizeof(h->slug), slug);
    (void)copy_str(h->name, sizeof(h->name), label);
  }
  if (!h->address[0]) {
    (void)copy_str(h->address, sizeof(h->address), c.address);
  }
  if (!h->port) {
    h->port = c.port;
  }
  if (!h->tls_name[0]) {
    (void)copy_str(h->tls_name, sizeof(h->tls_name), c.tls_name);
  }
  h->has_contact = true;
  (void)copy_str(h->contact_file, sizeof(h->contact_file), cfile);
  bool saved = hosts_save_locked(store, err, err_cap);
  if (saved && host_out) {
    *host_out = *h;
  }
  unlock_store(lock_fd);
  return saved;
}

bool vt_hosts_load_contact(const vt_host_store *store,
                           const vt_known_host *host, vt_host_contact *contact,
                           char *err, size_t err_cap) {
  char path[700];
  if (!vt_hosts_contact_path(store, host, path, sizeof(path))) {
    set_err(err, err_cap, "host has no saved contact");
    return false;
  }
  if (!vt_contact_read(path, contact)) {
    set_err(err, err_cap, "could not read saved host contact");
    return false;
  }
  return true;
}

bool vt_hosts_forget_contact(vt_host_store *store, const char *query, char *err,
                             size_t err_cap) {
  if (!store || !query || !*query) {
    set_err(err, err_cap, "no saved host contact");
    return false;
  }
  int lock_fd = lock_and_reload(store, err, err_cap);
  if (lock_fd < 0) {
    return false;
  }
  vt_known_host *h = vt_hosts_find(store, query);
  if (!h || !h->has_contact) {
    unlock_store(lock_fd);
    set_err(err, err_cap, "no saved host contact");
    return false;
  }
  if (!unlink_entry_file(store, "contacts", h->contact_file, err, err_cap)) {
    unlock_store(lock_fd);
    return false;
  }
  h->has_contact = false;
  h->contact_file[0] = '\0';
  compact_if_empty(store, h);
  bool saved = hosts_save_locked(store, err, err_cap);
  unlock_store(lock_fd);
  return saved;
}
