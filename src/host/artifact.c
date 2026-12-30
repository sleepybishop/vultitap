#define _POSIX_C_SOURCE 200809L
#include "host/artifact.h"
#include "host/vtap_store.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#ifdef VT_ARTIFACT_TEST_HOOKS
int vt_test_fsync(int fd);
int vt_test_statvfs(const char *path, struct statvfs *v);
#define artifact_fsync vt_test_fsync
#define artifact_statvfs vt_test_statvfs
#else
#define artifact_fsync fsync
#define artifact_statvfs statvfs
#endif

static bool fail(char *e, size_t n, const char *s) {
  if (e && n)
    snprintf(e, n, "%s", s);
  return false;
}

bool vt_artifact_identity(const char *s, uint64_t b) {
  if (!s || strlen(s) != 64 || !b || b > VT_ARTIFACT_MAX_BYTES)
    return false;
  for (int i = 0; i < 64; i++)
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
      return false;
  return true;
}

int vt_artifact_format_code(const char *fmt) {
  if (!fmt || !*fmt)
    return VT_ARTIFACT_FMT_RAW;
  if (!strcmp(fmt, "vtap-v1"))
    return VT_ARTIFACT_FMT_VTAP_V1;
  return -1;
}

bool vt_artifact_format_supported(int format) {
  if (format == VT_ARTIFACT_FMT_RAW)
    return true;
  if (format == VT_ARTIFACT_FMT_VTAP_V1)
    return vt_vtap_store_supported();
  return false;
}

bool vt_artifact_exec_path(const vt_artifact_store *s, const char *sha,
                           int format, char *p, size_t n) {
  if (format == VT_ARTIFACT_FMT_RAW)
    return vt_artifact_path(s, sha, true, p, n);
  if (format == VT_ARTIFACT_FMT_VTAP_V1) {
    if (!s || !s->root[0] || !vt_artifact_identity(sha, 1))
      return false;
    int k = snprintf(p, n, "%s/bundles/%s/bin/app", s->root, sha);
    return k >= 0 && (size_t)k < n;
  }
  return false;
}

bool vt_artifact_path(const vt_artifact_store *s, const char *sha,
                      bool installed, char *p, size_t n) {
  if (!s || !s->root[0] || !vt_artifact_identity(sha, 1))
    return false;
  int k = snprintf(p, n, "%s/%s/%s", s->root,
                   installed ? "installed" : "staged", sha);
  return k >= 0 && (size_t)k < n;
}

static bool directory(const char *p) {
  struct stat st;
  if (mkdir(p, 0700) && errno != EEXIST)
    return false;
  return lstat(p, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() &&
         !(st.st_mode & 0022);
}

static bool sync_dir(const char *dir) {
  int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0)
    return false;
  bool ok = artifact_fsync(fd) == 0;
  close(fd);
  return ok;
}

static bool sync_parent(const char *p) {
  char b[1024];
  snprintf(b, sizeof b, "%s", p);
  char *q = strrchr(b, '/');
  if (!q)
    return false;
  *q = 0;
  return sync_dir(b);
}

bool vt_artifact_remove_bundle_tree(int parent_fd, const char *name,
                                    uint64_t *reclaimed) {
  int fd =
      openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    return errno == ENOENT;
  (void)fchmod(fd, 0700);
  DIR *dir = fdopendir(fd);
  if (!dir) {
    close(fd);
    return false;
  }
  bool ok = true;
  struct dirent *de;
  while ((de = readdir(dir))) {
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
      continue;
    struct stat st;
    if (fstatat(dirfd(dir), de->d_name, &st, AT_SYMLINK_NOFOLLOW)) {
      if (errno != ENOENT)
        ok = false;
      continue;
    }
    if (S_ISDIR(st.st_mode)) {
      if (!vt_artifact_remove_bundle_tree(dirfd(dir), de->d_name, reclaimed))
        ok = false;
    } else if (unlinkat(dirfd(dir), de->d_name, 0) == 0) {
      if (reclaimed && S_ISREG(st.st_mode) && st.st_nlink <= 1)
        *reclaimed += (uint64_t)st.st_size;
    } else if (errno != ENOENT) {
      ok = false;
    }
  }
  closedir(dir);
  if (unlinkat(parent_fd, name, AT_REMOVEDIR) != 0 && errno != ENOENT)
    ok = false;
  return ok;
}

bool vt_artifact_init(vt_artifact_store *s, const char *d, char *e, size_t n) {
  int k = snprintf(s->root, sizeof s->root, "%s/artifacts", d);
  if (k < 0 || (size_t)k >= sizeof s->root || !directory(s->root))
    return fail(e, n, "cannot create artifact store");
  const char *names[] = {"staged", "installed", "partial", "archives",
                         "bundles"};
  char p[1024];
  for (int i = 0; i < 5; i++) {
    snprintf(p, sizeof p, "%s/%s", s->root, names[i]);
    if (!directory(p))
      return fail(e, n, "unsafe artifact directory");
  }
  /* make the directory hierarchy durable before accepting an upload */
  if (!sync_parent(p) || !sync_parent(s->root))
    return fail(e, n, "cannot sync artifact store");
  snprintf(p, sizeof p, "%s/partial", s->root);
  DIR *dir = opendir(p);
  if (dir) {
    struct dirent *de;
    while ((de = readdir(dir)))
      if (strncmp(de->d_name, "upload-", 7) == 0) {
        char f[1400];
        snprintf(f, sizeof f, "%s/%s", p, de->d_name);
        unlink(f);
      }
    closedir(dir);
  }
  snprintf(p, sizeof p, "%s/bundles", s->root);
  int bfd = open(p, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (bfd >= 0) {
    DIR *bdir = fdopendir(bfd);
    if (bdir) {
      struct dirent *de;
      while ((de = readdir(bdir)))
        if (strncmp(de->d_name, ".stage-", 7) == 0)
          (void)vt_artifact_remove_bundle_tree(dirfd(bdir), de->d_name, NULL);
      closedir(bdir);
    } else {
      close(bfd);
    }
  }
  return true;
}

/* a verified partial can be reused by commit, but only a synced file and
 * directory may be advertised; cache a bad digest only after a complete,
 * stable read; never cache I/O failures */
enum verification { UNKNOWN, BAD_DIGEST, VERIFIED, DURABLE };
typedef struct {
  char sha[65];
  struct stat st;
  enum verification result;
} verified_entry;
static verified_entry verified[128];
static unsigned verified_next;

/* store structs are copied into catalogs; coordinate by root and digest,
 * without holding a mutex across any filesystem or digest operation */
static vt_artifact_op *operations;
static pthread_mutex_t state_mutex = PTHREAD_MUTEX_INITIALIZER;

static bool busy(const vt_artifact_store *s, const char *sha) {
  for (vt_artifact_op *op = operations; op; op = op->next)
    if (!strcmp(op->sha, sha) && !strcmp(op->root, s->root))
      return true;
  return false;
}

static bool claim(vt_artifact_op *op, const vt_artifact_store *s,
                  const char *sha) {
  pthread_mutex_lock(&state_mutex);
  bool acquired = !busy(s, sha);
  if (acquired) {
    *op = (vt_artifact_op){s->root, sha, operations};
    operations = op;
  }
  pthread_mutex_unlock(&state_mutex);
  return acquired;
}

static void release(vt_artifact_op *op) {
  pthread_mutex_lock(&state_mutex);
  vt_artifact_op **slot = &operations;
  while (*slot != op)
    slot = &(*slot)->next;
  *slot = op->next;
  pthread_mutex_unlock(&state_mutex);
}

bool vt_artifact_op_busy(const vt_artifact_store *s, const char *sha) {
  pthread_mutex_lock(&state_mutex);
  bool res = busy(s, sha);
  pthread_mutex_unlock(&state_mutex);
  return res;
}

bool vt_artifact_op_claim(vt_artifact_op *op, const vt_artifact_store *s,
                          const char *sha) {
  return claim(op, s, sha);
}

void vt_artifact_op_release(vt_artifact_op *op) { release(op); }

bool vt_artifact_sync_parent_path(const char *p) { return sync_parent(p); }

int vt_artifact_fsync_fd(int fd) { return artifact_fsync(fd); }

bool vt_artifact_has_space(const vt_artifact_store *s, uint64_t bytes) {
  struct statvfs v;
  uint64_t reserve = UINT64_C(16) * 1024 * 1024;
  if (bytes > UINT64_MAX - reserve)
    return false;
  uint64_t need = bytes + reserve;
  return !artifact_statvfs(s->root, &v) && v.f_frsize &&
         (uint64_t)v.f_bavail >= (need + v.f_frsize - 1) / v.f_frsize;
}

#ifdef __APPLE__
#define st_mtim st_mtimespec
#define st_ctim st_ctimespec
#endif

bool vt_artifact_same_stat(const struct stat *a, const struct stat *b) {
  return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
         a->st_mode == b->st_mode && a->st_size == b->st_size &&
         a->st_uid == b->st_uid && a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
         a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
         a->st_ctim.tv_sec == b->st_ctim.tv_sec &&
         a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

static bool valid_metadata(const struct stat *st, uint64_t bytes,
                           bool executable) {
  return S_ISREG(st->st_mode) && st->st_uid == geteuid() &&
         (st->st_mode & S_IRUSR) && !(st->st_mode & 0222) &&
         (executable ? (st->st_mode & S_IXUSR) : !(st->st_mode & 0111)) &&
         (uint64_t)st->st_size == bytes;
}

static verified_entry *find_entry(const struct stat *st, const char *sha) {
  for (size_t i = 0; i < sizeof verified / sizeof *verified; i++)
    if (verified[i].st.st_dev == st->st_dev &&
        verified[i].st.st_ino == st->st_ino && !strcmp(verified[i].sha, sha))
      return &verified[i];
  return NULL;
}

static enum verification lookup(const struct stat *st, const char *sha) {
  pthread_mutex_lock(&state_mutex);
  verified_entry *v = find_entry(st, sha);
  enum verification result =
      v && vt_artifact_same_stat(&v->st, st) ? v->result : UNKNOWN;
  pthread_mutex_unlock(&state_mutex);
  return result;
}

static void remember(const struct stat *st, const char *sha,
                     enum verification result) {
  pthread_mutex_lock(&state_mutex);
  verified_entry *v = find_entry(st, sha);
  if (!v)
    v = &verified[verified_next++ % (sizeof verified / sizeof *verified)];
  memcpy(v->sha, sha, sizeof v->sha);
  v->st = *st;
  v->result = result;
  pthread_mutex_unlock(&state_mutex);
}

static void forget(const struct stat *st, const char *sha) {
  pthread_mutex_lock(&state_mutex);
  verified_entry *v = find_entry(st, sha);
  if (v)
    memset(v, 0, sizeof *v);
  pthread_mutex_unlock(&state_mutex);
}

/* only our own link/unlink/chmod operations may refresh a verified identity;
 * content metadata must remain unchanged across that operation */
static bool publish(int fd, const struct stat *before, const char *sha,
                    uint64_t bytes, bool executable) {
  struct stat after;
  if (fstat(fd, &after) || after.st_dev != before->st_dev ||
      after.st_ino != before->st_ino ||
      !valid_metadata(&after, bytes, executable) ||
      after.st_mtim.tv_sec != before->st_mtim.tv_sec ||
      after.st_mtim.tv_nsec != before->st_mtim.tv_nsec)
    return false;
  remember(&after, sha, DURABLE);
  return true;
}

static enum verification check_content(int fd, const struct stat *st,
                                       const char *sha, uint64_t bytes,
                                       const atomic_bool *cancelled) {
  enum verification known = lookup(st, sha);
  if (known != UNKNOWN)
    return known;
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  bool ok = ctx && EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1;
  unsigned char buf[65536], digest[32];
  uint64_t total = 0;
  while (ok) {
    if (cancelled && atomic_load(cancelled)) {
      ok = false;
      break;
    }
    ssize_t nr = read(fd, buf, sizeof buf);
    if (nr < 0 && errno == EINTR)
      continue;
    if (nr < 0) {
      ok = false;
      break;
    }
    if (!nr)
      break;
    total += (uint64_t)nr;
    if (total > bytes || EVP_DigestUpdate(ctx, buf, (size_t)nr) != 1)
      ok = false;
  }
  unsigned len = 0;
  if (ok)
    ok = total == bytes && EVP_DigestFinal_ex(ctx, digest, &len) == 1 &&
         len == 32;
  EVP_MD_CTX_free(ctx);
  struct stat end;
  if (!ok || fstat(fd, &end) || !vt_artifact_same_stat(st, &end))
    return UNKNOWN;
  char hex[65];
  for (int i = 0; i < 32; i++)
    snprintf(hex + i * 2, 3, "%02x", digest[i]);
  enum verification result = strcmp(hex, sha) ? BAD_DIGEST : VERIFIED;
  remember(&end, sha, result);
  return result;
}

static int verified_open(const char *path, const char *sha, uint64_t bytes,
                         bool executable, struct stat *st,
                         const atomic_bool *cancelled) {
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
    return -1;
  if (fstat(fd, st) || !valid_metadata(st, bytes, executable) ||
      check_content(fd, st, sha, bytes, cancelled) < VERIFIED) {
    close(fd);
    return -1;
  }
  return fd;
}

/* a previous process may have failed between link or chmod and sync;
 * a successful hash alone is insufficient to recover a durable HAVE */
static bool ensure_durable(int fd, const struct stat *st, const char *path,
                           const char *sha) {
  if (lookup(st, sha) == DURABLE)
    return true;
  struct stat end;
  if (artifact_fsync(fd) || !sync_parent(path) || fstat(fd, &end) ||
      !vt_artifact_same_stat(st, &end))
    return false;
  remember(&end, sha, DURABLE);
  return true;
}

bool vt_artifact_verify(const char *p, const char *sha, uint64_t bytes,
                        bool executable, const atomic_bool *cancelled) {
  if (!vt_artifact_identity(sha, bytes))
    return false;
  struct stat st;
  int fd = verified_open(p, sha, bytes, executable, &st, cancelled);
  if (fd < 0)
    return false;
  /* the synchronous startup path may be the first reader after reboot;
   * non-executable partials are published separately by commit */
  bool ok = !executable || ensure_durable(fd, &st, p, sha);
  close(fd);
  return ok;
}

typedef struct {
  char path[1024];
  struct stat st;
  bool executable;
} object;

/* a non-executable installed name means promotion was interrupted; prefer
 * that name over any staging link so the next deploy resumes promotion */
static int inspect(const vt_artifact_store *s, const char *sha, uint64_t bytes,
                   object *obj) {
  for (int installed = 1; installed >= 0; --installed) {
    if (!vt_artifact_path(s, sha, installed, obj->path, sizeof obj->path))
      return VT_ARTIFACT_MISSING;
    if (lstat(obj->path, &obj->st)) {
      if (errno != ENOENT)
        return VT_ARTIFACT_INVALID;
      continue;
    }
    obj->executable = installed && (obj->st.st_mode & S_IXUSR);
    if (!valid_metadata(&obj->st, bytes, obj->executable))
      return VT_ARTIFACT_INVALID;
    switch (lookup(&obj->st, sha)) {
    case BAD_DIGEST:
      return VT_ARTIFACT_INVALID;
    case DURABLE:
      return obj->executable ? VT_ARTIFACT_INSTALLED : VT_ARTIFACT_STAGED;
    default:
      return VT_ARTIFACT_CHECKING;
    }
  }
  return VT_ARTIFACT_MISSING;
}

int vt_artifact_inspect_raw(const vt_artifact_store *s, const char *sha,
                            uint64_t bytes) {
  if (!s || !vt_artifact_identity(sha, bytes))
    return VT_ARTIFACT_MISSING;
  object obj;
  return inspect(s, sha, bytes, &obj);
}

int vt_artifact_probe(const vt_artifact_store *s, const char *sha,
                      uint64_t bytes) {
  if (!s || !vt_artifact_identity(sha, bytes))
    return VT_ARTIFACT_MISSING;
  object obj;
  int state = inspect(s, sha, bytes, &obj);
  pthread_mutex_lock(&state_mutex);
  if (busy(s, sha))
    state = VT_ARTIFACT_CHECKING;
  pthread_mutex_unlock(&state_mutex);
  return state;
}

int vt_artifact_status(const vt_artifact_store *s, const char *sha,
                       uint64_t bytes, const atomic_bool *cancelled) {
  int state = vt_artifact_probe(s, sha, bytes);
  if (state != VT_ARTIFACT_CHECKING)
    return state;
  vt_artifact_op op;
  while (!claim(&op, s, sha)) {
    if (!cancelled || atomic_load(cancelled))
      return VT_ARTIFACT_CHECKING;
    /* only the upload worker waits; the transport owns its idle deadline */
    nanosleep(&(struct timespec){.tv_nsec = 20000000}, NULL);
    if (atomic_load(cancelled))
      return VT_ARTIFACT_CHECKING;
  }
  object obj;
  state = inspect(s, sha, bytes, &obj);
  if (state == VT_ARTIFACT_CHECKING) {
    struct stat before;
    int fd =
        verified_open(obj.path, sha, bytes, obj.executable, &before, cancelled);
    if (fd >= 0) {
      ensure_durable(fd, &before, obj.path, sha);
      close(fd);
    }
    state = inspect(s, sha, bytes, &obj);
  }
  release(&op);
  return state;
}

int vt_artifact_begin(const vt_artifact_store *s, const char *sha, uint64_t b,
                      char *p, size_t pc, char *e, size_t ec) {
  if (!vt_artifact_identity(sha, b)) {
    fail(e, ec, "invalid artifact identity");
    return -1;
  }
  if (!vt_artifact_has_space(s, b)) {
    fail(e, ec, "insufficient artifact storage");
    return -1;
  }
  int k = snprintf(p, pc, "%s/partial/upload-XXXXXX", s->root);
  if (k < 0 || (size_t)k >= pc) {
    fail(e, ec, "artifact path too long");
    return -1;
  }
  int fd = mkstemp(p);
  if (fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
    close(fd);
    unlink(p);
    fd = -1;
  }
  if (fd < 0)
    fail(e, ec, "cannot create artifact partial");
  return fd;
}

bool vt_artifact_commit(const vt_artifact_store *s, const char *tmp,
                        const char *sha, uint64_t b, char *e, size_t ec,
                        const atomic_bool *cancelled) {
  char p[1024];
  if (!vt_artifact_identity(sha, b) ||
      !vt_artifact_path(s, sha, false, p, sizeof p))
    return fail(e, ec, "invalid artifact identity");
  struct stat before;
  int sealed = verified_open(tmp, sha, b, false, &before, cancelled);
  if (sealed < 0)
    return fail(e, ec, "artifact verification failed");
  vt_artifact_op op;
  if (!claim(&op, s, sha)) {
    close(sealed);
    return fail(e, ec, "artifact operation in progress");
  }
  bool ok = false;
  object obj;
  int state = inspect(s, sha, b, &obj);
  if (cancelled && atomic_load(cancelled))
    goto done;
  if (state == VT_ARTIFACT_STAGED || state == VT_ARTIFACT_INSTALLED) {
    ok = !unlink(tmp);
    goto done;
  }
  if (state != VT_ARTIFACT_MISSING || link(tmp, p))
    goto done;
  ok = sync_parent(p) && !unlink(tmp) && sync_parent(tmp) &&
       !(cancelled && atomic_load(cancelled)) &&
       publish(sealed, &before, sha, b, false);
  if (!ok) {
    /* we created this name; if cleanup fails it stays unverified until
     * a worker checks and syncs it on the next request */
    if (!unlink(p))
      sync_parent(p);
  }
done:
  close(sealed);
  release(&op);
  return ok || fail(e, ec, "artifact publication failed or cancelled");
}

bool vt_artifact_install(const vt_artifact_store *s, const char *sha,
                         uint64_t b, char *out, size_t cap, char *e,
                         size_t ec) {
  char src[1024];
  if (!vt_artifact_identity(sha, b) ||
      !vt_artifact_path(s, sha, true, out, cap) ||
      !vt_artifact_path(s, sha, false, src, sizeof src))
    return fail(e, ec, "invalid artifact identity");
  vt_artifact_op op;
  if (!claim(&op, s, sha))
    return fail(e, ec, "artifact operation in progress");
  bool ok = false;
  int fd = -1;
  object obj;
  int state = inspect(s, sha, b, &obj);
  if (state == VT_ARTIFACT_INSTALLED) {
    ok = true;
    goto done;
  }
  if (state != VT_ARTIFACT_STAGED)
    goto done;
  /* the control thread only promotes a verified cache hit; re-open the
   * exact inode, keeping it pinned through the whole promotion */
  fd = open(obj.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  struct stat before, existing;
  if (fd < 0 || fstat(fd, &before) || !vt_artifact_same_stat(&obj.st, &before))
    goto done;
  if (!strcmp(obj.path, src) && link(src, out))
    goto done;
  if (lstat(out, &existing) || existing.st_dev != before.st_dev ||
      existing.st_ino != before.st_ino || !sync_parent(out))
    goto done;
  /* remove the staging name durably before adding execute permission;
   * retry its directory sync even if an earlier attempt removed the name */
  if (lstat(src, &existing) == 0) {
    if (existing.st_dev != before.st_dev || existing.st_ino != before.st_ino ||
        unlink(src))
      goto done;
  } else if (errno != ENOENT)
    goto done;
  if (!sync_parent(src) || fchmod(fd, 0500) || artifact_fsync(fd))
    goto done;
  ok = publish(fd, &before, sha, b, true);
done:
  if (fd >= 0)
    close(fd);
  release(&op);
  return ok || fail(e, ec,
                    state == VT_ARTIFACT_CHECKING
                        ? "artifact verification pending"
                        : "artifact installation failed or conflicts");
}

int vt_artifact_probe_fmt(const vt_artifact_store *s, const char *app_id,
                          int format, const char *sha, uint64_t bytes) {
  if (format == VT_ARTIFACT_FMT_RAW)
    return vt_artifact_probe(s, sha, bytes);
  if (format == VT_ARTIFACT_FMT_VTAP_V1)
    return vt_vtap_store_probe(s, app_id, sha, bytes);
  return VT_ARTIFACT_UNSUPPORTED;
}

int vt_artifact_status_fmt(const vt_artifact_store *s, const char *app_id,
                           int format, const char *sha, uint64_t bytes,
                           const atomic_bool *cancelled) {
  if (format == VT_ARTIFACT_FMT_RAW)
    return vt_artifact_status(s, sha, bytes, cancelled);
  if (format == VT_ARTIFACT_FMT_VTAP_V1)
    return vt_vtap_store_status(s, app_id, sha, bytes, cancelled);
  return VT_ARTIFACT_UNSUPPORTED;
}

bool vt_artifact_verify_fmt(const vt_artifact_store *s, const char *app_id,
                            int format, const char *sha, uint64_t bytes,
                            const atomic_bool *cancelled) {
  if (format == VT_ARTIFACT_FMT_RAW) {
    char p[1024];
    return vt_artifact_path(s, sha, true, p, sizeof p) &&
           vt_artifact_verify(p, sha, bytes, true, cancelled);
  }
  if (format == VT_ARTIFACT_FMT_VTAP_V1)
    return vt_vtap_store_status(s, app_id, sha, bytes, cancelled) ==
           VT_ARTIFACT_INSTALLED;
  return false;
}

bool vt_artifact_install_fmt(const vt_artifact_store *s, const char *app_id,
                             int format, const char *sha, uint64_t bytes,
                             char *out, size_t cap, char *err, size_t err_cap,
                             const atomic_bool *cancelled) {
  if (format == VT_ARTIFACT_FMT_RAW)
    return vt_artifact_install(s, sha, bytes, out, cap, err, err_cap);
  if (format == VT_ARTIFACT_FMT_VTAP_V1)
    return vt_vtap_store_install(s, app_id, sha, bytes, out, cap, err, err_cap,
                                 cancelled);
  return fail(err, err_cap, "unsupported artifact format");
}

bool vt_artifact_last_error(const vt_artifact_store *s, const char *app_id,
                            int format, const char *sha, uint64_t bytes,
                            char *err, size_t err_cap) {
  if (format == VT_ARTIFACT_FMT_VTAP_V1)
    return vt_vtap_store_last_error(s, app_id, sha, bytes, err, err_cap);
  return false;
}

static bool keep_contains(const char *const *keep_shas, size_t keep_count,
                          const char *sha) {
  for (size_t i = 0; i < keep_count; i++)
    if (keep_shas[i] && !strcmp(keep_shas[i], sha))
      return true;
  return false;
}

bool vt_artifact_gc(const vt_artifact_store *s, const char *const *keep_shas,
                    size_t keep_count, vt_artifact_gc_stats *out, char *e,
                    size_t ec) {
  vt_artifact_gc_stats stats = {0};
  if (out)
    *out = stats;
  if (!s || !s->root[0])
    return fail(e, ec, "artifact store unavailable");
  static const char *const file_dirs[3] = {"staged", "installed", "archives"};
  for (int d = 0; d < 3; d++) {
    char dir_path[1024];
    int n = snprintf(dir_path, sizeof dir_path, "%s/%s", s->root, file_dirs[d]);
    if (n < 0 || (size_t)n >= sizeof dir_path)
      return fail(e, ec, "artifact path too long");
    DIR *dir = opendir(dir_path);
    if (!dir) {
      if (d == 2 && errno == ENOENT)
        continue;
      return fail(e, ec, "cannot scan artifact store");
    }
    bool dirty = false;
    struct dirent *de;
    while ((de = readdir(dir))) {
      if (!vt_artifact_identity(de->d_name, 1))
        continue;
      char path[1024];
      int pn = snprintf(path, sizeof path, "%s/%s", dir_path, de->d_name);
      if (pn < 0 || (size_t)pn >= sizeof path) {
        stats.skipped++;
        continue;
      }
      struct stat st;
      if (lstat(path, &st)) {
        if (errno != ENOENT)
          stats.skipped++;
        continue;
      }
      if (!S_ISREG(st.st_mode)) {
        stats.skipped++;
        continue;
      }
      if (keep_contains(keep_shas, keep_count, de->d_name)) {
        stats.kept++;
        continue;
      }
      vt_artifact_op op;
      if (!claim(&op, s, de->d_name)) {
        stats.skipped++;
        continue;
      }
      if (lstat(path, &st)) {
        if (errno != ENOENT)
          stats.skipped++;
      } else if (!S_ISREG(st.st_mode)) {
        stats.skipped++;
      } else if (unlink(path) == 0) {
        forget(&st, de->d_name);
        if (d == 2)
          vt_vtap_store_forget(s, de->d_name);
        stats.removed++;
        /* only count reclaimed bytes when removing the final link */
        if (st.st_nlink <= 1)
          stats.reclaimed_bytes += (uint64_t)st.st_size;
        dirty = true;
      } else if (errno != ENOENT) {
        stats.skipped++;
      }
      release(&op);
    }
    closedir(dir);
    if (dirty && !sync_dir(dir_path)) {
      if (out)
        *out = stats;
      return fail(e, ec, "cannot sync artifact store");
    }
  }
  /* prune unreferenced extracted bundle directories */
  char bundles_dir[1024];
  int bn = snprintf(bundles_dir, sizeof bundles_dir, "%s/bundles", s->root);
  if (bn < 0 || (size_t)bn >= sizeof bundles_dir)
    return fail(e, ec, "artifact path too long");
  int bfd = open(bundles_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (bfd >= 0) {
    DIR *bdir = fdopendir(bfd);
    if (!bdir) {
      close(bfd);
      return fail(e, ec, "cannot scan bundle store");
    }
    bool dirty = false;
    struct dirent *de;
    while ((de = readdir(bdir))) {
      if (!vt_artifact_identity(de->d_name, 1))
        continue;
      struct stat st;
      if (fstatat(dirfd(bdir), de->d_name, &st, AT_SYMLINK_NOFOLLOW)) {
        if (errno != ENOENT)
          stats.skipped++;
        continue;
      }
      if (!S_ISDIR(st.st_mode)) {
        stats.skipped++;
        continue;
      }
      if (keep_contains(keep_shas, keep_count, de->d_name)) {
        stats.kept++;
        continue;
      }
      vt_artifact_op op;
      if (!claim(&op, s, de->d_name)) {
        stats.skipped++;
        continue;
      }
      uint64_t freed = 0;
      if (vt_artifact_remove_bundle_tree(dirfd(bdir), de->d_name, &freed)) {
        vt_vtap_store_forget(s, de->d_name);
        stats.removed++;
        stats.reclaimed_bytes += freed;
        dirty = true;
      } else {
        stats.skipped++;
      }
      release(&op);
    }
    closedir(bdir);
    if (dirty && !sync_dir(bundles_dir)) {
      if (out)
        *out = stats;
      return fail(e, ec, "cannot sync bundle store");
    }
  } else if (errno != ENOENT) {
    return fail(e, ec, "cannot scan bundle store");
  }
  if (out)
    *out = stats;
  return true;
}
