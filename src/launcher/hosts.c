#define _XOPEN_SOURCE 700

#include "launcher/hosts.h"
#include "admin/client.h"
#include "client/return_store.h"
#include "launcher/json_read.h"
#include "platform/base.h"
#include "platform/file.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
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

static char *trim_ws(char *s) {
  while (*s && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) {
    s++;
  }
  size_t len = strlen(s);
  while (len && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                 s[len - 1] == '\r' || s[len - 1] == '\n')) {
    s[--len] = '\0';
  }
  return s;
}

static bool mkdir_p(const char *path, mode_t mode) {
  (void)mode;
  return vt_file_mkdir_p(path);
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
  if (exclusive && !mkdir_p(store_dir, 0700)) {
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
          access(rpath, R_OK) != 0) {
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
      if (!h->last_app[0] && rec.app_id[0]) {
        (void)copy_str(h->last_app, sizeof(h->last_app), rec.app_id);
      }
      if (!h->last_profile[0] && rec.app_profile[0]) {
        (void)copy_str(h->last_profile, sizeof(h->last_profile),
                       rec.app_profile);
      }
    }
    vt_return_record_cleanse(&rec);
  }
  closedir(dir);
}

static bool hosts_load_unlocked(const char *store_dir, vt_host_store *store,
                                char *err, size_t err_cap) {
  if (!store) {
    set_err(err, err_cap, "missing host store");
    return false;
  }
  memset(store, 0, sizeof(*store));
  if (!vt_hosts_resolve_dir(store_dir, store->store_dir,
                            sizeof(store->store_dir))) {
    set_err(err, err_cap, "could not resolve launcher config directory");
    return false;
  }
  char path[600];
  int n = snprintf(path, sizeof(path), "%s/hosts.ini", store->store_dir);
  if (n <= 0 || (size_t)n >= sizeof(path)) {
    set_err(err, err_cap, "hosts.ini path too long");
    return false;
  }
  FILE *f = fopen(path, "r");
  if (!f) {
    if (errno == ENOENT) {
      reconcile_returns(store);
      return true;
    }
    if (err && err_cap) {
      snprintf(err, err_cap, "could not open %s: %s", path, strerror(errno));
    }
    return false;
  }
  vt_known_host *cur = NULL;
  char line[1024];
  while (fgets(line, sizeof(line), f)) {
    char *t = trim_ws(line);
    if (!*t || *t == '#' || *t == ';') {
      continue;
    }
    if (*t == '[') {
      char *close = strchr(t + 1, ']');
      if (!close || close[1] != '\0') {
        cur = NULL;
        continue;
      }
      *close = '\0';
      if (!strncmp(t + 1, "host.", 5) && t[6] &&
          store->count < VT_LAUNCHER_MAX_HOSTS) {
        cur = &store->entries[store->count++];
        memset(cur, 0, sizeof(*cur));
        (void)copy_str(cur->slug, sizeof(cur->slug), t + 6);
        (void)copy_str(cur->name, sizeof(cur->name), t + 6);
      } else {
        cur = NULL;
      }
      continue;
    }
    if (!cur) {
      continue;
    }
    char *eq = strchr(t, '=');
    if (!eq) {
      continue;
    }
    *eq = '\0';
    char *key = trim_ws(t);
    char *val = trim_ws(eq + 1);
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
  }
  fclose(f);
  reconcile_returns(store);
  return true;
}

bool vt_hosts_load(const char *store_dir, vt_host_store *store, char *err,
                   size_t err_cap) {
  char resolved[512];
  if (!store) {
    set_err(err, err_cap, "missing host store");
    return false;
  }
  if (!vt_hosts_resolve_dir(store_dir, resolved, sizeof(resolved))) {
    set_err(err, err_cap, "could not resolve launcher config directory");
    return false;
  }
  int lock_fd = lock_store(resolved, false, err, err_cap);
  if (lock_fd == -1) {
    return false;
  }
  bool ok = hosts_load_unlocked(resolved, store, err, err_cap);
  unlock_store(lock_fd);
  return ok;
}

bool vt_hosts_save(const vt_host_store *store, char *err, size_t err_cap) {
  if (!store || !store->store_dir[0]) {
    set_err(err, err_cap, "invalid host store");
    return false;
  }
  if (!mkdir_p(store->store_dir, 0700)) {
    set_err(err, err_cap, "could not create launcher config directory");
    return false;
  }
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

bool vt_hosts_pair(vt_host_store *store, const char *token_or_path,
                   const char *friendly_name, uint64_t timeout_ms,
                   vt_known_host *host_out, char *status_reply,
                   size_t status_cap, char *recovery_out, size_t recovery_cap,
                   char *err, size_t err_cap) {
  if (!store || !token_or_path || !*token_or_path) {
    set_err(err, err_cap, "invalid pairing arguments");
    return false;
  }
  vt_invite preview;
  bool decoded = strncmp(token_or_path, "VTA1-", 5) == 0
                     ? vt_operators_decode_pair(token_or_path, &preview)
                     : vt_operators_read_pair(token_or_path, &preview);
  if (!decoded) {
    set_err(err, err_cap, "invalid VTA1 pairing token or file");
    return false;
  }
  char addr[VT_INVITE_ADDRESS_SIZE];
  char tls[VT_INVITE_NAME_SIZE];
  uint16_t port = preview.port;
  (void)copy_str(addr, sizeof(addr), preview.address);
  (void)copy_str(tls, sizeof(tls), preview.tls_name);
  OPENSSL_cleanse(&preview, sizeof(preview));

  char profiles_dir[600];
  int dn = snprintf(profiles_dir, sizeof(profiles_dir), "%s/profiles",
                    store->store_dir);
  if (dn <= 0 || (size_t)dn >= sizeof(profiles_dir) ||
      !mkdir_p(store->store_dir, 0700) || !mkdir_p(profiles_dir, 0700)) {
    set_err(err, err_cap, "could not create launcher profiles directory");
    return false;
  }

  const char *label =
      friendly_name && *friendly_name ? friendly_name : (tls[0] ? tls : addr);
  char slug[VT_HOST_SLUG_MAX];
  vt_known_host *existing_by_name = friendly_name && *friendly_name
                                        ? vt_hosts_find(store, friendly_name)
                                        : NULL;
  if (existing_by_name) {
    (void)copy_str(slug, sizeof(slug), existing_by_name->slug);
  } else if (!choose_unique_slug(store, label, slug)) {
    set_err(err, err_cap, "could not choose unique host slug");
    return false;
  }

  char profile_file[128];
  char profile_path[700];
  snprintf(profile_file, sizeof(profile_file), "%s.profile", slug);
  int pn = snprintf(profile_path, sizeof(profile_path), "%s/%s", profiles_dir,
                    profile_file);
  if (pn <= 0 || (size_t)pn >= sizeof(profile_path)) {
    set_err(err, err_cap, "profile path too long");
    return false;
  }

  char local_reply[VT_ADMIN_REPLY_MAX];
  char *reply_buf =
      status_reply && status_cap >= 2 ? status_reply : local_reply;
  size_t reply_cap =
      status_reply && status_cap >= 2 ? status_cap : sizeof(local_reply);
  if (!vt_admin_pair(token_or_path, profile_path, timeout_ms, reply_buf,
                     reply_cap, recovery_out, recovery_cap, err, err_cap)) {
    return false;
  }

  char dev_id[VT_DEVICE_ID_SIZE] = {0};
  char role[16] = {0};
  (void)vt_json_get_string(reply_buf, "device_id", dev_id, sizeof(dev_id));
  (void)vt_json_get_string(reply_buf, "role", role, sizeof(role));
  if (!role[0]) {
    (void)copy_str(role, sizeof(role), "operator");
  }

  /* lock and reload so concurrent launcher sessions cannot clobber each other
   */
  char dir_copy[sizeof(store->store_dir)];
  (void)copy_str(dir_copy, sizeof(dir_copy), store->store_dir);
  int lock_fd = lock_store(dir_copy, true, err, err_cap);
  if (lock_fd < 0) {
    return false;
  }
  if (!hosts_load_unlocked(dir_copy, store, err, err_cap)) {
    unlock_store(lock_fd);
    return false;
  }

  /* group records by verified host identity when already known */
  vt_known_host *target = dev_id[0] ? vt_hosts_find(store, dev_id) : NULL;
  if (!target) {
    target = vt_hosts_find(store, slug);
  }
  if (!target) {
    if (store->count >= VT_LAUNCHER_MAX_HOSTS) {
      unlock_store(lock_fd);
      set_err(err, err_cap, "known host list is full");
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
      char old_path[700];
      if (vt_hosts_profile_path(store, target, old_path, sizeof(old_path))) {
        unlink(old_path);
      }
    }
  }
  if (dev_id[0]) {
    (void)copy_str(target->device_id, sizeof(target->device_id), dev_id);
  }
  (void)copy_str(target->address, sizeof(target->address), addr);
  (void)copy_str(target->tls_name, sizeof(target->tls_name), tls);
  target->port = port;
  target->has_profile = true;
  (void)copy_str(target->role, sizeof(target->role), role);
  (void)copy_str(target->profile_file, sizeof(target->profile_file),
                 profile_file);

  bool saved = vt_hosts_save(store, err, err_cap);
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

bool vt_hosts_prepare_return_path(vt_host_store *store, const char *label,
                                  char slug_out[VT_HOST_SLUG_MAX],
                                  char path_out[640], char *err,
                                  size_t err_cap) {
  if (!store || !label || !*label || !slug_out || !path_out) {
    set_err(err, err_cap, "invalid return path arguments");
    return false;
  }
  char returns_dir[600];
  int dn = snprintf(returns_dir, sizeof(returns_dir), "%s/returns",
                    store->store_dir);
  if (dn <= 0 || (size_t)dn >= sizeof(returns_dir) ||
      !mkdir_p(store->store_dir, 0700) || !mkdir_p(returns_dir, 0700)) {
    set_err(err, err_cap, "could not create launcher returns directory");
    return false;
  }
  vt_known_host *existing = vt_hosts_find(store, label);
  if (existing) {
    (void)copy_str(slug_out, VT_HOST_SLUG_MAX, existing->slug);
  } else {
    make_slug(label, slug_out);
  }
  int pn = snprintf(path_out, 640, "%s/%s.vtr", returns_dir, slug_out);
  if (pn <= 0 || (size_t)pn >= 640) {
    set_err(err, err_cap, "return record path too long");
    return false;
  }
  return true;
}

bool vt_hosts_record_return(vt_host_store *store, const char *slug,
                            const char *label, const char *address,
                            uint16_t port, const char *tls_name,
                            const char *last_app, const char *last_profile,
                            const char *return_file, char *err,
                            size_t err_cap) {
  if (!store || !slug || !*slug || !return_file || !*return_file) {
    set_err(err, err_cap, "invalid guest return metadata");
    return false;
  }
  char dir_copy[sizeof(store->store_dir)];
  (void)copy_str(dir_copy, sizeof(dir_copy), store->store_dir);
  int lock_fd = lock_store(dir_copy, true, err, err_cap);
  if (lock_fd < 0) {
    return false;
  }
  if (!hosts_load_unlocked(dir_copy, store, err, err_cap)) {
    unlock_store(lock_fd);
    return false;
  }
  vt_known_host *h = vt_hosts_find(store, slug);
  if (!h && label && *label) {
    h = vt_hosts_find(store, label);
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
    (void)copy_str(h->name, sizeof(h->name), label && *label ? label : slug);
  } else if (label && *label && !strcmp(h->name, h->slug)) {
    (void)copy_str(h->name, sizeof(h->name), label);
  }
  if (!h->address[0] && address && *address) {
    (void)copy_str(h->address, sizeof(h->address), address);
  }
  if (!h->port && port) {
    h->port = port;
  }
  if (!h->tls_name[0] && tls_name && *tls_name) {
    (void)copy_str(h->tls_name, sizeof(h->tls_name), tls_name);
  }
  h->has_return = true;
  (void)copy_str(h->return_file, sizeof(h->return_file), return_file);
  if (last_app) {
    (void)copy_str(h->last_app, sizeof(h->last_app), last_app);
  }
  if (last_profile) {
    (void)copy_str(h->last_profile, sizeof(h->last_profile), last_profile);
  }
  bool saved = vt_hosts_save(store, err, err_cap);
  unlock_store(lock_fd);
  return saved;
}

static void unlink_entry_file(const vt_host_store *store, bool present,
                              const char *subdir, const char *file) {
  char path[700];
  if (store_entry_path(store, present, subdir, file, path, sizeof(path))) {
    unlink(path);
  }
}

bool vt_hosts_forget_profile(vt_host_store *store, const char *query, char *err,
                             size_t err_cap) {
  if (!store || !query || !*query) {
    set_err(err, err_cap, "unknown host");
    return false;
  }
  char dir_copy[sizeof(store->store_dir)];
  (void)copy_str(dir_copy, sizeof(dir_copy), store->store_dir);
  int lock_fd = lock_store(dir_copy, true, err, err_cap);
  if (lock_fd < 0) {
    return false;
  }
  if (!hosts_load_unlocked(dir_copy, store, err, err_cap)) {
    unlock_store(lock_fd);
    return false;
  }
  vt_known_host *h = vt_hosts_find(store, query);
  if (!h) {
    unlock_store(lock_fd);
    set_err(err, err_cap, "unknown host");
    return false;
  }
  unlink_entry_file(store, h->has_profile, "profiles", h->profile_file);
  h->has_profile = false;
  h->profile_file[0] = '\0';
  h->role[0] = '\0';
  /* keep the host entry if a guest return or contact record still exists */
  compact_if_empty(store, h);
  bool saved = vt_hosts_save(store, err, err_cap);
  unlock_store(lock_fd);
  return saved;
}

bool vt_hosts_forget_return(vt_host_store *store, const char *query, char *err,
                            size_t err_cap) {
  if (!store || !query || !*query) {
    set_err(err, err_cap, "no saved guest return for host");
    return false;
  }
  char dir_copy[sizeof(store->store_dir)];
  (void)copy_str(dir_copy, sizeof(dir_copy), store->store_dir);
  int lock_fd = lock_store(dir_copy, true, err, err_cap);
  if (lock_fd < 0) {
    return false;
  }
  if (!hosts_load_unlocked(dir_copy, store, err, err_cap)) {
    unlock_store(lock_fd);
    return false;
  }
  vt_known_host *h = vt_hosts_find(store, query);
  if (!h || !h->has_return) {
    unlock_store(lock_fd);
    set_err(err, err_cap, "no saved guest return for host");
    return false;
  }
  unlink_entry_file(store, h->has_return, "returns", h->return_file);
  h->has_return = false;
  h->return_file[0] = '\0';
  h->last_app[0] = '\0';
  h->last_profile[0] = '\0';
  /* keep the host entry if a management profile or contact still exists */
  compact_if_empty(store, h);
  bool saved = vt_hosts_save(store, err, err_cap);
  unlock_store(lock_fd);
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
  char dir_copy[sizeof(store->store_dir)];
  (void)copy_str(dir_copy, sizeof(dir_copy), store->store_dir);
  int lock_fd = lock_store(dir_copy, true, err, err_cap);
  if (lock_fd < 0) {
    return false;
  }
  if (!hosts_load_unlocked(dir_copy, store, err, err_cap)) {
    unlock_store(lock_fd);
    return false;
  }
  char contacts_dir[600];
  int dn = snprintf(contacts_dir, sizeof(contacts_dir), "%s/contacts",
                    store->store_dir);
  if (dn <= 0 || (size_t)dn >= sizeof(contacts_dir) ||
      !mkdir_p(store->store_dir, 0700) || !mkdir_p(contacts_dir, 0700)) {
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
  bool saved = vt_hosts_save(store, err, err_cap);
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
  char dir_copy[sizeof(store->store_dir)];
  (void)copy_str(dir_copy, sizeof(dir_copy), store->store_dir);
  int lock_fd = lock_store(dir_copy, true, err, err_cap);
  if (lock_fd < 0) {
    return false;
  }
  if (!hosts_load_unlocked(dir_copy, store, err, err_cap)) {
    unlock_store(lock_fd);
    return false;
  }
  vt_known_host *h = vt_hosts_find(store, query);
  if (!h || !h->has_contact) {
    unlock_store(lock_fd);
    set_err(err, err_cap, "no saved host contact");
    return false;
  }
  unlink_entry_file(store, h->has_contact, "contacts", h->contact_file);
  h->has_contact = false;
  h->contact_file[0] = '\0';
  compact_if_empty(store, h);
  bool saved = vt_hosts_save(store, err, err_cap);
  unlock_store(lock_fd);
  return saved;
}
