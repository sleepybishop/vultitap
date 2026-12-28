#define _POSIX_C_SOURCE 200809L

#include "host/vtap_store.h"
#include "platform/base.h"
#include "vtap/vtap.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#define st_mtim st_mtimespec
#define st_ctim st_ctimespec
#endif

static bool fail(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "bundle operation failed");
  }
  return false;
}

static bool same_stat(const struct stat *a, const struct stat *b) {
  return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
         a->st_mode == b->st_mode && a->st_size == b->st_size &&
         a->st_uid == b->st_uid && a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
         a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
         a->st_ctim.tv_sec == b->st_ctim.tv_sec &&
         a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

enum bundle_cache_state {
  BUNDLE_UNKNOWN = 0,
  BUNDLE_BAD = 1,
  BUNDLE_VERIFIED = 2,
};

typedef struct {
  char path[VT_VTAP_PATH_MAX + 1];
  struct stat st;
} bundle_file_stat;

typedef struct {
  char root[512];
  char app_id[64];
  char sha[65];
  uint64_t bytes;
  struct stat archive_st;
  struct stat bundle_st;
  bool has_bundle_st;
  bundle_file_stat *files;
  size_t file_count;
  enum bundle_cache_state state;
  char error[160];
} bundle_cache_entry;

static bundle_cache_entry bundle_cache[64];
static unsigned bundle_cache_next;
static pthread_mutex_t bundle_cache_lock = PTHREAD_MUTEX_INITIALIZER;

static bool archive_path(const vt_artifact_store *s, const char *sha, char *p,
                         size_t n) {
  if (!s || !s->root[0] || !vt_artifact_identity(sha, 1)) {
    return false;
  }
  int k = snprintf(p, n, "%s/archives/%s", s->root, sha);
  return k >= 0 && (size_t)k < n;
}

static bool bundle_dir_path(const vt_artifact_store *s, const char *sha,
                            char *p, size_t n) {
  if (!s || !s->root[0] || !vt_artifact_identity(sha, 1)) {
    return false;
  }
  int k = snprintf(p, n, "%s/bundles/%s", s->root, sha);
  return k >= 0 && (size_t)k < n;
}

static bundle_cache_entry *find_cache_locked(const vt_artifact_store *s,
                                             const char *app_id,
                                             const char *sha, uint64_t bytes) {
  for (size_t i = 0; i < sizeof(bundle_cache) / sizeof(bundle_cache[0]); i++) {
    bundle_cache_entry *e = &bundle_cache[i];
    if (e->state != BUNDLE_UNKNOWN && e->bytes == bytes &&
        strcmp(e->sha, sha) == 0 && strcmp(e->app_id, app_id) == 0 &&
        strcmp(e->root, s->root) == 0) {
      return e;
    }
  }
  return NULL;
}

static void free_cache_entry(bundle_cache_entry *e) {
  free(e->files);
  memset(e, 0, sizeof(*e));
}

/* adding a nested file changes its containing directory even when neither
 * the bundle root nor any expected regular file changes */
static bool snapshot_walk_fd(int dir_fd, const char *prefix,
                             bundle_file_stat **files, size_t *count,
                             size_t *cap, const atomic_bool *cancelled) {
  int dup_fd = dup(dir_fd);
  if (dup_fd < 0)
    return false;
  (void)fcntl(dup_fd, F_SETFD, FD_CLOEXEC);
  DIR *dir = fdopendir(dup_fd);
  if (!dir) {
    close(dup_fd);
    return false;
  }
  bool ok = true;
  while (ok) {
    errno = 0;
    struct dirent *de = readdir(dir);
    if (!de) {
      ok = errno == 0;
      break;
    }
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
      continue;
    if ((cancelled && atomic_load(cancelled)) ||
        *count >= VT_VTAP_MAX_FILES * VT_VTAP_MAX_COMPONENTS) {
      ok = false;
      break;
    }
    bundle_file_stat item = {0};
    int n = snprintf(item.path, sizeof(item.path), "%s%s%s", prefix,
                     *prefix ? "/" : "", de->d_name);
    if (n < 0 || (size_t)n >= sizeof(item.path)) {
      ok = false;
      break;
    }
    if (fstatat(dirfd(dir), de->d_name, &item.st, AT_SYMLINK_NOFOLLOW) != 0) {
      ok = false;
      break;
    }
    if (*count == *cap) {
      size_t size = *cap ? *cap * 2 : 16;
      bundle_file_stat *next = realloc(*files, size * sizeof(**files));
      if (!next) {
        ok = false;
        break;
      }
      *files = next;
      *cap = size;
    }
    (*files)[(*count)++] = item;
    if (S_ISDIR(item.st.st_mode)) {
      int sub = openat(dirfd(dir), de->d_name,
                       O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (sub < 0) {
        ok = false;
        break;
      }
      struct stat sub_st;
      if (fstat(sub, &sub_st) != 0 || !same_stat(&item.st, &sub_st)) {
        ok = false;
      } else {
        ok = snapshot_walk_fd(sub, item.path, files, count, cap, cancelled);
      }
      close(sub);
    }
  }
  closedir(dir);
  return ok;
}

static bool snapshot_tree_stats(const char *bun_dir,
                                const atomic_bool *cancelled,
                                bundle_file_stat **out_files,
                                size_t *out_count) {
  size_t capacity = 0;
  *out_files = NULL;
  *out_count = 0;
  int fd = open(bun_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    return false;
  bool ok =
      snapshot_walk_fd(fd, "", out_files, out_count, &capacity, cancelled);
  close(fd);
  if (ok)
    return true;
  free(*out_files);
  *out_files = NULL;
  *out_count = 0;
  return false;
}

static bool entry_files_unchanged(const char *bun_dir,
                                  const bundle_file_stat *files, size_t count) {
  for (size_t i = 0; i < count; i++) {
    char full[1200];
    int n = snprintf(full, sizeof(full), "%s/%s", bun_dir, files[i].path);
    struct stat st;
    if (n <= 0 || (size_t)n >= sizeof(full) || lstat(full, &st) != 0 ||
        !same_stat(&files[i].st, &st)) {
      return false;
    }
  }
  return true;
}

static enum bundle_cache_state
cache_lookup(const vt_artifact_store *s, const char *app_id, const char *sha,
             uint64_t bytes, const char *bun_dir, const struct stat *arch_st,
             const struct stat *bun_st, char *err, size_t err_cap) {
  pthread_mutex_lock(&bundle_cache_lock);
  bundle_cache_entry *e = find_cache_locked(s, app_id, sha, bytes);
  enum bundle_cache_state res = BUNDLE_UNKNOWN;
  if (e && same_stat(&e->archive_st, arch_st) &&
      ((!bun_st && !e->has_bundle_st) ||
       (bun_st && e->has_bundle_st && same_stat(&e->bundle_st, bun_st) &&
        (!e->file_count ||
         (bun_dir &&
          entry_files_unchanged(bun_dir, e->files, e->file_count)))))) {
    res = e->state;
    if (err && err_cap && e->error[0]) {
      vt_str_copy(err, err_cap, e->error);
    }
  }
  pthread_mutex_unlock(&bundle_cache_lock);
  return res;
}

static void cache_store(const vt_artifact_store *s, const char *app_id,
                        const char *sha, uint64_t bytes,
                        const struct stat *arch_st, const struct stat *bun_st,
                        bundle_file_stat *files, size_t file_count,
                        enum bundle_cache_state state, const char *error) {
  pthread_mutex_lock(&bundle_cache_lock);
  bundle_cache_entry *e = find_cache_locked(s, app_id, sha, bytes);
  if (!e) {
    e = &bundle_cache[bundle_cache_next++ %
                      (sizeof(bundle_cache) / sizeof(bundle_cache[0]))];
  }
  free_cache_entry(e);
  *e = (bundle_cache_entry){
      .bytes = bytes,
      .archive_st = *arch_st,
      .has_bundle_st = bun_st != NULL,
      .files = files,
      .file_count = file_count,
      .state = state,
  };
  if (bun_st) {
    e->bundle_st = *bun_st;
  }
  vt_str_copy(e->root, sizeof(e->root), s->root);
  vt_str_copy(e->app_id, sizeof(e->app_id), app_id);
  vt_str_copy(e->sha, sizeof(e->sha), sha);
  if (error && *error) {
    vt_str_copy(e->error, sizeof(e->error), error);
  }
  pthread_mutex_unlock(&bundle_cache_lock);
}

void vt_vtap_store_forget(const vt_artifact_store *s, const char *sha) {
  if (!s || !sha) {
    return;
  }
  pthread_mutex_lock(&bundle_cache_lock);
  for (size_t i = 0; i < sizeof(bundle_cache) / sizeof(bundle_cache[0]); i++) {
    if (bundle_cache[i].state != BUNDLE_UNKNOWN &&
        strcmp(bundle_cache[i].sha, sha) == 0 &&
        strcmp(bundle_cache[i].root, s->root) == 0) {
      free_cache_entry(&bundle_cache[i]);
    }
  }
  pthread_mutex_unlock(&bundle_cache_lock);
}

static bool remove_tree_fd(int parent_fd, const char *name) {
  int fd =
      openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    return errno == ENOENT;
  }
  (void)fchmod(fd, 0700);
  DIR *dir = fdopendir(fd);
  if (!dir) {
    close(fd);
    return false;
  }
  bool ok = true;
  struct dirent *de;
  while ((de = readdir(dir)) != NULL) {
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
      continue;
    }
    struct stat st;
    if (fstatat(dirfd(dir), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
      if (errno != ENOENT) {
        ok = false;
      }
      continue;
    }
    if (S_ISDIR(st.st_mode)) {
      if (!remove_tree_fd(dirfd(dir), de->d_name)) {
        ok = false;
      }
    } else if (unlinkat(dirfd(dir), de->d_name, 0) != 0 && errno != ENOENT) {
      ok = false;
    }
  }
  closedir(dir);
  if (unlinkat(parent_fd, name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
    ok = false;
  }
  return ok;
}

static void remove_tree_path(const char *path) {
  const char *slash = strrchr(path, '/');
  if (!slash || slash == path) {
    return;
  }
  char parent[1024];
  size_t plen = (size_t)(slash - path);
  if (plen >= sizeof(parent)) {
    return;
  }
  memcpy(parent, path, plen);
  parent[plen] = '\0';
  int pfd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (pfd < 0) {
    return;
  }
  (void)remove_tree_fd(pfd, slash + 1);
  close(pfd);
}

static bool seal_tree_fd(int dir_fd) {
  int dup_fd = dup(dir_fd);
  if (dup_fd < 0) {
    return false;
  }
  (void)fcntl(dup_fd, F_SETFD, FD_CLOEXEC);
  DIR *dir = fdopendir(dup_fd);
  if (!dir) {
    close(dup_fd);
    return false;
  }
  bool ok = true;
  struct dirent *de;
  while (ok && (de = readdir(dir)) != NULL) {
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
      continue;
    }
    struct stat st;
    if (fstatat(dirfd(dir), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
      ok = false;
      break;
    }
    if (S_ISDIR(st.st_mode)) {
      int sub = openat(dirfd(dir), de->d_name,
                       O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (sub < 0) {
        ok = false;
        break;
      }
      ok = seal_tree_fd(sub);
      close(sub);
    }
  }
  closedir(dir);
  return ok && fchmod(dir_fd, 0500) == 0 && vt_artifact_fsync_fd(dir_fd) == 0;
}

typedef struct {
  const vt_artifact_store *store;
  int root_fd;
  int cur_fd;
  unsigned cur_mode;
  const atomic_bool *cancelled;
} extract_ctx;

static bool extract_begin(void *opaque, const char *rel, uint64_t size,
                          unsigned mode, char *err, size_t err_cap) {
  extract_ctx *x = opaque;
  if (x->cancelled && atomic_load(x->cancelled)) {
    return fail(err, err_cap, "bundle installation cancelled");
  }
  if (!vt_artifact_has_space(x->store, size)) {
    return fail(err, err_cap, "insufficient artifact storage");
  }
  int dir_fd = dup(x->root_fd);
  if (dir_fd < 0) {
    return fail(err, err_cap, "could not open bundle staging directory");
  }
  (void)fcntl(dir_fd, F_SETFD, FD_CLOEXEC);

  const char *p = rel;
  while (true) {
    const char *slash = strchr(p, '/');
    if (!slash) {
      int fd =
          openat(dir_fd, p,
                 O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
      close(dir_fd);
      if (fd < 0) {
        return fail(err, err_cap, "could not create extracted bundle file");
      }
      x->cur_fd = fd;
      x->cur_mode = (mode == 0555u) ? 0500u : 0400u;
      return true;
    }
    char comp[VT_VTAP_PATH_MAX + 1];
    size_t clen = (size_t)(slash - p);
    memcpy(comp, p, clen);
    comp[clen] = '\0';
    if (mkdirat(dir_fd, comp, 0700) != 0 && errno != EEXIST) {
      close(dir_fd);
      return fail(err, err_cap, "could not create bundle subdirectory");
    }
    int next =
        openat(dir_fd, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(dir_fd);
    if (next < 0) {
      return fail(err, err_cap, "could not open bundle subdirectory");
    }
    dir_fd = next;
    p = slash + 1;
  }
}

static bool extract_write(void *opaque, const uint8_t *data, size_t len,
                          char *err, size_t err_cap) {
  extract_ctx *x = opaque;
  size_t off = 0;
  while (off < len) {
    if (x->cancelled && atomic_load(x->cancelled)) {
      return fail(err, err_cap, "bundle installation cancelled");
    }
    ssize_t nw = write(x->cur_fd, data + off, len - off);
    if (nw < 0) {
      if (errno == EINTR) {
        continue;
      }
      return fail(err, err_cap, "failed to write extracted bundle file");
    }
    off += (size_t)nw;
  }
  return true;
}

static bool extract_end(void *opaque, const char *rel, const char sha256[65],
                        char *err, size_t err_cap) {
  (void)rel;
  (void)sha256;
  extract_ctx *x = opaque;
  int fd = x->cur_fd;
  x->cur_fd = -1;
  bool ok =
      fchmod(fd, (mode_t)x->cur_mode) == 0 && vt_artifact_fsync_fd(fd) == 0;
  if (close(fd) != 0) {
    ok = false;
  }
  return ok || fail(err, err_cap, "failed to finalize extracted bundle file");
}

static const vt_vtap_entry *find_inv_entry(const vt_vtap_inventory *inv,
                                           const char *path) {
  for (size_t i = 0; i < inv->count; i++) {
    if (strcmp(inv->entries[i].path, path) == 0) {
      return &inv->entries[i];
    }
  }
  return NULL;
}

static bool hash_file_fd(int fd, uint64_t expected_size, char hex_out[65],
                         const atomic_bool *cancelled) {
  EVP_MD_CTX *md = EVP_MD_CTX_new();
  bool ok = md && EVP_DigestInit_ex(md, EVP_sha256(), NULL) == 1;
  uint8_t buf[65536];
  uint64_t total = 0;
  while (ok) {
    if (cancelled && atomic_load(cancelled)) {
      ok = false;
      break;
    }
    ssize_t nr = read(fd, buf, sizeof(buf));
    if (nr < 0) {
      if (errno == EINTR) {
        continue;
      }
      ok = false;
      break;
    }
    if (nr == 0) {
      break;
    }
    total += (uint64_t)nr;
    if (total > expected_size || EVP_DigestUpdate(md, buf, (size_t)nr) != 1) {
      ok = false;
    }
  }
  uint8_t digest[32];
  unsigned dlen = 0;
  if (ok) {
    ok = total == expected_size && EVP_DigestFinal_ex(md, digest, &dlen) == 1 &&
         dlen == 32;
  }
  EVP_MD_CTX_free(md);
  if (!ok) {
    return false;
  }
  static const char table[] = "0123456789abcdef";
  for (size_t i = 0; i < 32; i++) {
    hex_out[i * 2] = table[digest[i] >> 4];
    hex_out[i * 2 + 1] = table[digest[i] & 0x0f];
  }
  hex_out[64] = '\0';
  return true;
}

static bool verify_tree_walk(int dir_fd, const char *prefix,
                             const vt_vtap_inventory *inv, size_t *matched,
                             const atomic_bool *cancelled, char *err,
                             size_t err_cap) {
  int dup_fd = dup(dir_fd);
  if (dup_fd < 0) {
    return fail(err, err_cap, "could not inspect installed bundle directory");
  }
  (void)fcntl(dup_fd, F_SETFD, FD_CLOEXEC);
  DIR *dir = fdopendir(dup_fd);
  if (!dir) {
    close(dup_fd);
    return fail(err, err_cap, "could not read installed bundle directory");
  }
  bool ok = true;
  struct dirent *de;
  while (ok && (de = readdir(dir)) != NULL) {
    if (cancelled && atomic_load(cancelled)) {
      ok = fail(err, err_cap, "bundle verification cancelled");
      break;
    }
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
      continue;
    }
    char rel[VT_VTAP_PATH_MAX + 1];
    int n = prefix[0] ? snprintf(rel, sizeof(rel), "%s/%s", prefix, de->d_name)
                      : snprintf(rel, sizeof(rel), "%s", de->d_name);
    if (n <= 0 || (size_t)n >= sizeof(rel)) {
      ok = fail(err, err_cap, "unexpected path in installed bundle");
      break;
    }
    struct stat st;
    if (fstatat(dirfd(dir), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
      ok = fail(err, err_cap, "could not stat installed bundle entry");
      break;
    }
    if (st.st_uid != geteuid() || (st.st_mode & 0222)) {
      ok = fail(err, err_cap, "installed bundle entry has unsafe permissions");
      break;
    }
    if (S_ISDIR(st.st_mode)) {
      int sub = openat(dirfd(dir), de->d_name,
                       O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (sub < 0) {
        ok = fail(err, err_cap, "could not open installed bundle subdirectory");
        break;
      }
      struct stat sub_st;
      if (fstat(sub, &sub_st) != 0 || !same_stat(&st, &sub_st)) {
        ok = fail(err, err_cap, "installed bundle directory changed");
      } else {
        ok = verify_tree_walk(sub, rel, inv, matched, cancelled, err, err_cap);
      }
      close(sub);
    } else if (S_ISREG(st.st_mode)) {
      const vt_vtap_entry *expected = find_inv_entry(inv, rel);
      if (!expected) {
        ok = fail(err, err_cap, "unexpected file in installed bundle");
        break;
      }
      bool want_exec = expected->mode == 0555u;
      if ((uint64_t)st.st_size != expected->size || !(st.st_mode & S_IRUSR) ||
          (want_exec ? !(st.st_mode & S_IXUSR) : (st.st_mode & 0111) != 0)) {
        ok = fail(err, err_cap, "installed bundle file metadata mismatch");
        break;
      }
      int fd = openat(dirfd(dir), de->d_name,
                      O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
      if (fd < 0) {
        ok = fail(err, err_cap, "could not open installed bundle file");
        break;
      }
      struct stat f1, f2;
      char got_sha[65];
      if (fstat(fd, &f1) != 0 || !same_stat(&st, &f1) ||
          !hash_file_fd(fd, expected->size, got_sha, cancelled) ||
          fstat(fd, &f2) != 0 || !same_stat(&f1, &f2) ||
          strcmp(got_sha, expected->sha256) != 0) {
        ok = fail(err, err_cap, "installed bundle file digest mismatch");
      } else {
        (*matched)++;
      }
      close(fd);
    } else {
      ok = fail(err, err_cap, "unexpected non-regular entry in bundle");
      break;
    }
  }
  closedir(dir);
  return ok;
}

static bool valid_archive_meta(const struct stat *st, uint64_t bytes) {
  return S_ISREG(st->st_mode) && st->st_uid == geteuid() &&
         (st->st_mode & S_IRUSR) && !(st->st_mode & 0222) &&
         !(st->st_mode & 0111) && (uint64_t)st->st_size == bytes;
}

static bool valid_bundle_dir_meta(const struct stat *st) {
  return S_ISDIR(st->st_mode) && st->st_uid == geteuid() &&
         (st->st_mode & S_IRUSR) && (st->st_mode & S_IXUSR) &&
         !(st->st_mode & 0222);
}

static int inspect_bundle(const vt_artifact_store *s, const char *app_id,
                          const char *sha, uint64_t bytes, char *err,
                          size_t err_cap) {
  char arch[1024], bun[1024], staged[1024];
  if (!archive_path(s, sha, arch, sizeof(arch)) ||
      !bundle_dir_path(s, sha, bun, sizeof(bun)) ||
      !vt_artifact_path(s, sha, false, staged, sizeof(staged))) {
    return VT_ARTIFACT_MISSING;
  }
  struct stat arch_st, bun_st, staged_st;
  bool have_arch = lstat(arch, &arch_st) == 0;
  int arch_err = have_arch ? 0 : errno;
  bool have_bun = lstat(bun, &bun_st) == 0;
  int bun_err = have_bun ? 0 : errno;

  if ((!have_arch && arch_err != ENOENT) || (!have_bun && bun_err != ENOENT)) {
    return VT_ARTIFACT_INVALID;
  }
  if (have_arch && have_bun) {
    if (!valid_archive_meta(&arch_st, bytes) ||
        !valid_bundle_dir_meta(&bun_st)) {
      return VT_ARTIFACT_INVALID;
    }
    enum bundle_cache_state c = cache_lookup(s, app_id, sha, bytes, bun,
                                             &arch_st, &bun_st, err, err_cap);
    if (c == BUNDLE_VERIFIED) {
      return VT_ARTIFACT_INSTALLED;
    }
    if (c == BUNDLE_BAD) {
      return VT_ARTIFACT_INVALID;
    }
    return VT_ARTIFACT_CHECKING;
  }
  if (have_bun && !have_arch) {
    /* bundle tree without its verified archive cannot be trusted */
    return VT_ARTIFACT_INVALID;
  }
  if (have_arch && !have_bun) {
    if (!valid_archive_meta(&arch_st, bytes)) {
      return VT_ARTIFACT_INVALID;
    }
    enum bundle_cache_state c =
        cache_lookup(s, app_id, sha, bytes, NULL, &arch_st, NULL, err, err_cap);
    if (c == BUNDLE_BAD) {
      return VT_ARTIFACT_INVALID;
    }
    return c == BUNDLE_VERIFIED ? VT_ARTIFACT_STAGED : VT_ARTIFACT_CHECKING;
  }
  /* neither archive nor bundle exists yet; check staged upload */
  if (lstat(staged, &staged_st) == 0) {
    if (!valid_archive_meta(&staged_st, bytes)) {
      return VT_ARTIFACT_INVALID;
    }
    enum bundle_cache_state c = cache_lookup(s, app_id, sha, bytes, NULL,
                                             &staged_st, NULL, err, err_cap);
    if (c == BUNDLE_BAD) {
      return VT_ARTIFACT_INVALID;
    }
  }
  int raw = vt_artifact_inspect_raw(s, sha, bytes);
  return raw == VT_ARTIFACT_INSTALLED ? VT_ARTIFACT_STAGED : raw;
}

bool vt_vtap_store_supported(void) { return true; }

int vt_vtap_store_probe(const vt_artifact_store *s, const char *app_id,
                        const char *sha, uint64_t bytes) {
  if (!s || !app_id || !*app_id || !vt_artifact_identity(sha, bytes)) {
    return VT_ARTIFACT_MISSING;
  }
  if (vt_artifact_op_busy(s, sha)) {
    return VT_ARTIFACT_CHECKING;
  }
  return inspect_bundle(s, app_id, sha, bytes, NULL, 0);
}

bool vt_vtap_store_last_error(const vt_artifact_store *s, const char *app_id,
                              const char *sha, uint64_t bytes, char *err,
                              size_t err_cap) {
  if (!s || !app_id || !*app_id || !vt_artifact_identity(sha, bytes)) {
    return false;
  }
  char local[160] = {0};
  int state = inspect_bundle(s, app_id, sha, bytes, local, sizeof(local));
  if (state == VT_ARTIFACT_INVALID && local[0]) {
    if (err && err_cap) {
      vt_str_copy(err, err_cap, local);
    }
    return true;
  }
  return false;
}

static bool verify_installed_locked(const vt_artifact_store *s,
                                    const char *app_id, const char *sha,
                                    uint64_t bytes,
                                    const atomic_bool *cancelled, char *err,
                                    size_t err_cap) {
  char arch[1024], bun[1024];
  if (!archive_path(s, sha, arch, sizeof(arch)) ||
      !bundle_dir_path(s, sha, bun, sizeof(bun))) {
    return fail(err, err_cap, "invalid bundle identity");
  }
  struct stat arch_st, bun_st, arch_after, bun_after;
  if (lstat(arch, &arch_st) != 0 || lstat(bun, &bun_st) != 0 ||
      !valid_archive_meta(&arch_st, bytes) || !valid_bundle_dir_meta(&bun_st)) {
    return fail(err, err_cap, "installed bundle metadata invalid");
  }

  /* capture the complete tree before reading any content; a later snapshot
   * could otherwise bless a mutation that happened after its file was checked
   */
  bundle_file_stat *file_stats = NULL;
  size_t file_count = 0;
  if (!snapshot_tree_stats(bun, cancelled, &file_stats, &file_count))
    return fail(err, err_cap, "could not snapshot bundle tree; retry");

  vt_vtap_inventory inv = {0};
  bool ok = vt_vtap_read_file(arch, NULL, &inv, cancelled, err, err_cap);
  if (ok &&
      (inv.archive_bytes != bytes || strcmp(inv.archive_sha256, sha) != 0)) {
    ok = fail(err, err_cap, "retained bundle archive digest mismatch");
  }
  if (ok && strcmp(inv.manifest.id, app_id) != 0) {
    ok = fail(err, err_cap, "bundle manifest id does not match approved app");
  }
  if (ok && !vt_vtap_target_host_supports(&inv.manifest.target, err, err_cap)) {
    ok = false;
  }

  if (ok) {
    int bun_fd = open(bun, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (bun_fd < 0) {
      ok = fail(err, err_cap, "could not open installed bundle directory");
    } else {
      size_t matched = 0;
      struct stat fd_st;
      if (fstat(bun_fd, &fd_st) != 0 || !same_stat(&bun_st, &fd_st)) {
        ok = fail(err, err_cap, "installed bundle changed during check");
      } else if (verify_tree_walk(bun_fd, "", &inv, &matched, cancelled, err,
                                  err_cap)) {
        if (matched != inv.count) {
          ok = fail(err, err_cap, "installed bundle is missing files");
        }
      } else {
        ok = false;
      }
      close(bun_fd);
    }
  }
#ifdef VT_ARTIFACT_TEST_HOOKS
  extern bool vt_test_bundle_after_verify(void);
  if (ok && !vt_test_bundle_after_verify())
    ok = fail(err, err_cap, "bundle verification I/O failed; retry");
#endif
  vt_vtap_inventory_free(&inv);

  if (cancelled && atomic_load(cancelled)) {
    free(file_stats);
    return fail(err, err_cap, "bundle verification cancelled");
  }
  if (lstat(arch, &arch_after) != 0 || lstat(bun, &bun_after) != 0 ||
      !same_stat(&arch_st, &arch_after) || !same_stat(&bun_st, &bun_after)) {
    free(file_stats);
    return fail(err, err_cap, "bundle changed during verification");
  }
  if (ok) {
    /* ensure archive and bundle directory are durable after reboot */
    int afd = open(arch, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (afd < 0) {
      free(file_stats);
      return fail(err, err_cap, "could not sync retained archive");
    }
    bool synced = vt_artifact_fsync_fd(afd) == 0 &&
                  vt_artifact_sync_parent_path(arch) &&
                  vt_artifact_sync_parent_path(bun);
    close(afd);
    if (!synced) {
      free(file_stats);
      return fail(err, err_cap, "failed to sync bundle store");
    }
    if (!entry_files_unchanged(bun, file_stats, file_count) ||
        lstat(bun, &bun_after) != 0 || !same_stat(&bun_st, &bun_after)) {
      free(file_stats);
      return fail(err, err_cap, "bundle changed during verification; retry");
    }
    cache_store(s, app_id, sha, bytes, &arch_after, &bun_after, file_stats,
                file_count, BUNDLE_VERIFIED, "");
    return true;
  }
  /* reader and filesystem walkers return booleans for both bad content and
   * transient I/O; preserve the outcome for this request without caching a
   * content verdict that could prevent recovery on healthy storage */
  free(file_stats);
  return false;
}

int vt_vtap_store_status(const vt_artifact_store *s, const char *app_id,
                         const char *sha, uint64_t bytes,
                         const atomic_bool *cancelled) {
  int state = vt_vtap_store_probe(s, app_id, sha, bytes);
  if (state != VT_ARTIFACT_CHECKING) {
    return state;
  }
  vt_artifact_op op;
  while (!vt_artifact_op_claim(&op, s, sha)) {
    if (!cancelled || atomic_load(cancelled)) {
      return VT_ARTIFACT_CHECKING;
    }
    nanosleep(&(struct timespec){.tv_nsec = 20000000}, NULL);
    if (atomic_load(cancelled)) {
      return VT_ARTIFACT_CHECKING;
    }
  }
  state = inspect_bundle(s, app_id, sha, bytes, NULL, 0);
  if (state == VT_ARTIFACT_CHECKING) {
    char arch[1024], bun[1024];
    struct stat arch_st, bun_st;
    bool have_both = archive_path(s, sha, arch, sizeof(arch)) &&
                     bundle_dir_path(s, sha, bun, sizeof(bun)) &&
                     lstat(arch, &arch_st) == 0 && lstat(bun, &bun_st) == 0;
    if (have_both) {
      char err[160] = {0};
      bool verified = verify_installed_locked(s, app_id, sha, bytes, cancelled,
                                              err, sizeof(err));
      state = verified ? VT_ARTIFACT_INSTALLED : VT_ARTIFACT_INVALID;
    } else if (archive_path(s, sha, arch, sizeof(arch)) &&
               lstat(arch, &arch_st) == 0) {
      int fd = open(arch, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
      char digest[65];
      struct stat after;
      bool read_ok = fd >= 0 && hash_file_fd(fd, bytes, digest, cancelled);
      if (fd >= 0)
        close(fd);
      if (read_ok && lstat(arch, &after) == 0 && same_stat(&arch_st, &after)) {
        bool valid = !strcmp(digest, sha);
        cache_store(s, app_id, sha, bytes, &after, NULL, NULL, 0,
                    valid ? BUNDLE_VERIFIED : BUNDLE_BAD,
                    valid ? ""
                          : "retained archive digest mismatch; remove "
                            "archives/<sha> and upload again");
        state = valid ? VT_ARTIFACT_STAGED : VT_ARTIFACT_INVALID;
      }
    } else {
      vt_artifact_op_release(&op);
      int raw = vt_artifact_status(s, sha, bytes, cancelled);
      return raw == VT_ARTIFACT_INSTALLED ? VT_ARTIFACT_STAGED : raw;
    }
  }
  vt_artifact_op_release(&op);
  return state;
}

/* publish raw archive bytes only after the complete copy is sealed and
 * verified; an interrupted copy must never occupy the retained archive name */
static bool retain_raw_archive(const vt_artifact_store *s, const char *raw,
                               const struct stat *expected, const char *arch,
                               const char *sha, uint64_t bytes,
                               const atomic_bool *cancelled, char *err,
                               size_t err_cap) {
  char partial[1024] = {0};
  int input = open(raw, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  int output = -1;
  struct stat before, after;
  bool ok =
      input >= 0 && fstat(input, &before) == 0 && same_stat(expected, &before);
  if (ok) {
    output = vt_artifact_begin(s, sha, bytes, partial, sizeof(partial), err,
                               err_cap);
    ok = output >= 0;
  }
  uint8_t buffer[65536];
  uint64_t total = 0;
  while (ok && total < bytes) {
    if (cancelled && atomic_load(cancelled)) {
      ok = false;
      break;
    }
    size_t want = bytes - total < sizeof(buffer) ? (size_t)(bytes - total)
                                                 : sizeof(buffer);
    ssize_t nr = read(input, buffer, want);
    if (nr < 0 && errno == EINTR)
      continue;
    if (nr <= 0) {
      ok = false;
      break;
    }
    size_t off = 0;
    while (off < (size_t)nr) {
      if (cancelled && atomic_load(cancelled)) {
        ok = false;
        break;
      }
      ssize_t nw = write(output, buffer + off, (size_t)nr - off);
      if (nw < 0 && errno == EINTR)
        continue;
      if (nw <= 0) {
        ok = false;
        break;
      }
      off += (size_t)nw;
    }
    total += (uint64_t)nr;
  }
  if (ok) {
    ok = fstat(input, &after) == 0 && same_stat(&before, &after) &&
         lstat(raw, &after) == 0 && same_stat(&before, &after) &&
         fchmod(output, 0400) == 0 && vt_artifact_fsync_fd(output) == 0;
  }
  if (input >= 0 && close(input) != 0)
    ok = false;
  if (output >= 0 && close(output) != 0)
    ok = false;
  if (ok)
    ok = vt_artifact_verify(partial, sha, bytes, false, cancelled);
  if (ok && cancelled && atomic_load(cancelled))
    ok = false;
  if (ok && link(partial, arch) != 0) {
    /* a complete archive from an interrupted publication is reusable; never
     * replace an existing retained name or accept unverified bytes there */
    ok = errno == EEXIST && lstat(arch, &after) == 0 &&
         valid_archive_meta(&after, bytes) &&
         vt_artifact_verify(arch, sha, bytes, false, cancelled);
  }
  if (ok)
    ok = vt_artifact_sync_parent_path(arch);
  if (output >= 0)
    unlink(partial);
  if (!ok)
    return fail(err, err_cap,
                cancelled && atomic_load(cancelled)
                    ? "bundle installation cancelled"
                    : "could not retain raw bundle archive; retry");
  return true;
}

bool vt_vtap_store_install(const vt_artifact_store *s, const char *app_id,
                           const char *sha, uint64_t bytes, char *out,
                           size_t cap, char *err, size_t err_cap,
                           const atomic_bool *cancelled) {
  char arch[1024], bun[1024], staged[1024], raw[1024];
  if (!s || !app_id || !*app_id || !vt_artifact_identity(sha, bytes) ||
      !archive_path(s, sha, arch, sizeof(arch)) ||
      !bundle_dir_path(s, sha, bun, sizeof(bun)) ||
      !vt_artifact_path(s, sha, false, staged, sizeof(staged)) ||
      !vt_artifact_exec_path(s, sha, VT_ARTIFACT_FMT_VTAP_V1, out, cap)) {
    return fail(err, err_cap, "invalid bundle identity");
  }

  vt_artifact_op op;
  if (!vt_artifact_op_claim(&op, s, sha)) {
    return fail(err, err_cap, "artifact operation in progress");
  }

  bool ok = false;
  char stage_dir[1024] = {0};
  int stage_fd = -1;
  int state = inspect_bundle(s, app_id, sha, bytes, err, err_cap);
  if (state == VT_ARTIFACT_INSTALLED) {
    ok = true;
    goto done;
  }
  if (state == VT_ARTIFACT_CHECKING) {
    struct stat arch_st, bun_st;
    if (lstat(arch, &arch_st) == 0 && lstat(bun, &bun_st) == 0) {
      ok = verify_installed_locked(s, app_id, sha, bytes, cancelled, err,
                                   err_cap);
      goto done;
    }
    /* verify retained and uploaded archives before acknowledging possession */
    vt_artifact_op_release(&op);
    int st_after = vt_vtap_store_status(s, app_id, sha, bytes, cancelled);
    if (st_after == VT_ARTIFACT_INSTALLED) {
      return true;
    }
    if (st_after != VT_ARTIFACT_STAGED) {
      return fail(err, err_cap,
                  st_after == VT_ARTIFACT_CHECKING
                      ? "artifact verification pending; retry"
                      : "bundle verification failed; owner repair required");
    }
    if (!vt_artifact_op_claim(&op, s, sha))
      return fail(err, err_cap, "artifact operation in progress");
    state = inspect_bundle(s, app_id, sha, bytes, err, err_cap);
    if (state == VT_ARTIFACT_INSTALLED) {
      ok = true;
      goto done;
    }
  }
  if (state != VT_ARTIFACT_STAGED) {
    if (!err || !*err) {
      fail(err, err_cap, "bundle is not staged for installation");
    }
    goto done;
  }

  /* locate verified archive source (either retained archive or staged upload)
   */
  struct stat src_st;
  bool from_staged = false;
  const char *src_path = NULL;
  if (lstat(arch, &src_st) == 0 && valid_archive_meta(&src_st, bytes)) {
    src_path = arch;
  } else if (lstat(staged, &src_st) == 0 &&
             valid_archive_meta(&src_st, bytes)) {
    src_path = staged;
    from_staged = true;
  } else if (vt_artifact_path(s, sha, true, raw, sizeof(raw)) &&
             lstat(raw, &src_st) == 0 && S_ISREG(src_st.st_mode) &&
             (uint64_t)src_st.st_size == bytes) {
    src_path = raw;
  } else {
    fail(err, err_cap, "staged bundle archive unavailable");
    goto done;
  }

  if (!vt_artifact_has_space(s, bytes)) {
    fail(err, err_cap, "insufficient artifact storage");
    goto done;
  }

  int sn = snprintf(stage_dir, sizeof(stage_dir), "%s/bundles/.stage-XXXXXX",
                    s->root);
  if (sn < 0 || (size_t)sn >= sizeof(stage_dir) || !mkdtemp(stage_dir)) {
    stage_dir[0] = '\0';
    fail(err, err_cap, "could not create bundle staging directory");
    goto done;
  }
  stage_fd = open(stage_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (stage_fd < 0) {
    fail(err, err_cap, "could not open bundle staging directory");
    goto done;
  }

  extract_ctx x = {
      .store = s,
      .root_fd = stage_fd,
      .cur_fd = -1,
      .cancelled = cancelled,
  };
  vt_vtap_sink sink = {
      .begin_file = extract_begin,
      .write_data = extract_write,
      .end_file = extract_end,
      .ctx = &x,
  };
  vt_vtap_inventory inv = {0};
  bool content_error = false;
  if (!vt_vtap_read_file(src_path, &sink, &inv, cancelled, err, err_cap)) {
    if (x.cur_fd >= 0) {
      close(x.cur_fd);
      x.cur_fd = -1;
    }
    /* reader failures include source I/O and sink failures; they are
     * retryable and must not become a durable content verdict */
    content_error = false;
    goto after_extract;
  }
  if (inv.archive_bytes != bytes || strcmp(inv.archive_sha256, sha) != 0) {
    fail(err, err_cap, "bundle archive digest mismatch");
    content_error = true;
    vt_vtap_inventory_free(&inv);
    goto after_extract;
  }
  if (strcmp(inv.manifest.id, app_id) != 0) {
    fail(err, err_cap, "bundle manifest id does not match approved app");
    content_error = true;
    vt_vtap_inventory_free(&inv);
    goto after_extract;
  }
  if (!vt_vtap_target_host_supports(&inv.manifest.target, err, err_cap)) {
    content_error = true;
    goto after_extract;
  }

  if (!seal_tree_fd(stage_fd)) {
    fail(err, err_cap, "could not seal extracted bundle tree");
    goto after_extract;
  }
  close(stage_fd);
  stage_fd = -1;

  /* retain archive bytes under archives/<sha> before publishing bundle tree */
  if (src_path == raw && !retain_raw_archive(s, raw, &src_st, arch, sha, bytes,
                                             cancelled, err, err_cap)) {
    goto after_extract;
  }
  if (from_staged) {
    if (link(staged, arch) != 0 && errno != EEXIST) {
      fail(err, err_cap, "could not retain bundle archive");
      goto after_extract;
    }
    struct stat arch_st;
    if (lstat(arch, &arch_st) != 0 || arch_st.st_dev != src_st.st_dev ||
        arch_st.st_ino != src_st.st_ino ||
        !vt_artifact_sync_parent_path(arch)) {
      fail(err, err_cap, "could not sync retained bundle archive");
      goto after_extract;
    }
    if (unlink(staged) != 0 && errno != ENOENT) {
      fail(err, err_cap, "could not remove staged bundle link");
      goto after_extract;
    }
    if (!vt_artifact_sync_parent_path(staged)) {
      fail(err, err_cap, "could not sync staged directory");
      goto after_extract;
    }
  }

  if (rename(stage_dir, bun) != 0) {
    fail(err, err_cap, "could not publish extracted bundle tree");
    goto after_extract;
  }
  stage_dir[0] = '\0';
  if (!vt_artifact_sync_parent_path(bun)) {
    fail(err, err_cap, "could not sync bundles directory");
    goto after_extract;
  }

  struct stat arch_final, bun_final;
  bundle_file_stat *file_stats = NULL;
  size_t file_count = 0;
  if (lstat(arch, &arch_final) != 0 || lstat(bun, &bun_final) != 0 ||
      !valid_archive_meta(&arch_final, bytes) ||
      !valid_bundle_dir_meta(&bun_final) ||
      !snapshot_tree_stats(bun, cancelled, &file_stats, &file_count)) {
    free(file_stats);
    fail(err, err_cap, "published bundle metadata mismatch");
    goto after_extract;
  }
  cache_store(s, app_id, sha, bytes, &arch_final, &bun_final, file_stats,
              file_count, BUNDLE_VERIFIED, "");
  ok = true;

after_extract:
  vt_vtap_inventory_free(&inv);
  if (stage_fd >= 0) {
    close(stage_fd);
  }
  if (!ok && stage_dir[0]) {
    remove_tree_path(stage_dir);
  }
  if (!ok && content_error) {
    struct stat cur_st;
    if (lstat(src_path, &cur_st) == 0 && same_stat(&src_st, &cur_st)) {
      cache_store(s, app_id, sha, bytes, &cur_st, NULL, NULL, 0, BUNDLE_BAD,
                  err && *err ? err : "invalid bundle");
    }
  }

done:
  vt_artifact_op_release(&op);
  return ok;
}
