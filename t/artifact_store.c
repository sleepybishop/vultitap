/* test admission and readback independently of the paired sender */
#define _POSIX_C_SOURCE 200809L
#include "host/artifact.h"
#include "host/artifact_check.h"
#include "host/vtap_store.h"
#ifdef VT_TEST_VTAP
#include "platform/file.h"
#include "vtap/vtap.h"
#endif

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

/* the test build routes statvfs here so no filesystem needs to be filled */
static uint64_t available;
int vt_test_statvfs(const char *path, struct statvfs *v) {
  (void)path;
  memset(v, 0, sizeof *v);
  v->f_frsize = 4096;
  v->f_bavail = available / v->f_frsize;
  return 0;
}

static vt_artifact_store store;
static const char sha[] =
    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
static const char sha2[] =
    "88d4266fd4e6338d13b845fcf289579d209c897823b9217da3e161936f031589";
static char msg[128], tmp[1024], staged[1024], installed[1024];
static int fail_after;
static bool probe_during_sync;
static bool gc_during_sync;
static unsigned sync_count;
static bool fail_raw_copy_sync;
static atomic_bool *cancel_raw_copy_sync;

static bool fail_verify_once;
static bool mutate_after_verify;
static char mutation_path[1024];

/* force failures and a mutation at the boundary between content validation
 * and cache publication, without requiring unreliable filesystem timing */
bool vt_test_bundle_after_verify(void) {
  if (fail_verify_once) {
    fail_verify_once = false;
    return false;
  }
  if (mutate_after_verify) {
    mutate_after_verify = false;
    assert(!chmod(mutation_path, 0700));
    int fd = open(mutation_path, O_WRONLY | O_APPEND);
    assert(fd >= 0 && write(fd, "X", 1) == 1);
    assert(!fchmod(fd, 0500) && !close(fd));
  }
  return true;
}

static bool install(void) {
  return vt_artifact_install(&store, sha, 3, installed, sizeof installed, msg,
                             sizeof msg);
}

/* observe the store at the exact point that a new link is visible but
 * not yet durable; exercise a retryable failure at each sync boundary */
int vt_test_fsync(int fd) {
  ++sync_count;
#if defined(__linux__)
  if (fail_raw_copy_sync || cancel_raw_copy_sync) {
    char name[64], target[1200];
    snprintf(name, sizeof name, "/proc/self/fd/%d", fd);
    ssize_t len = readlink(name, target, sizeof target - 1);
    if (len >= 0) {
      target[len] = 0;
      if (strstr(target, "/partial/upload-")) {
        if (cancel_raw_copy_sync) {
          atomic_store(cancel_raw_copy_sync, true);
          cancel_raw_copy_sync = NULL;
        } else {
          fail_raw_copy_sync = false;
          errno = EIO;
          return -1;
        }
      }
    }
  }
#endif
  if (gc_during_sync) {
    gc_during_sync = false;
    vt_artifact_gc_stats st = {0};
    assert(vt_artifact_gc(&store, NULL, 0, &st, msg, sizeof msg));
    assert(st.removed == 0 && st.skipped == 1);
  }
  if (probe_during_sync) {
    probe_during_sync = false;
    assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_CHECKING);
    assert(vt_artifact_status(&store, sha, 3, NULL) == VT_ARTIFACT_CHECKING);
    assert(!install());
  }
  if (fail_after > 0 && --fail_after == 0) {
    errno = EIO;
    return -1;
  }
  return fsync(fd);
}

static void seal_for(const char *digest, const char *payload) {
  size_t len = strlen(payload);
  int fd =
      vt_artifact_begin(&store, digest, len, tmp, sizeof tmp, msg, sizeof msg);
  assert(fd >= 0);
  assert(write(fd, payload, len) == (ssize_t)len);
  assert(!fchmod(fd, 0400) && !fsync(fd) && !close(fd));
}

static void seal(const char *payload) { seal_for(sha, payload); }

static void test_publish(void) {
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_MISSING);
  for (int i = 0; i < 5; ++i) {
    seal(i ? "abc" : "bad");
    atomic_bool cancelled = i == 1;
    fail_after = (i == 2 || i == 3) ? i - 1 : 0;
    probe_during_sync = i >= 2;
    bool ok =
        vt_artifact_commit(&store, tmp, sha, 3, msg, sizeof msg, &cancelled);
    assert(!probe_during_sync && !fail_after);
    assert(ok == (i == 4));
    if (!ok) {
      assert(vt_artifact_status(&store, sha, 3, NULL) == VT_ARTIFACT_MISSING);
      assert(!unlink(tmp) || errno == ENOENT);
    }
  }
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_STAGED);
  assert(vt_artifact_status(&store, sha, 3, NULL) == VT_ARTIFACT_STAGED);
}

static void test_cold_cache(void) {
  /* a stable digest failure stays cached only for that exact inode */
  seal("bad");
  assert(!rename(tmp, staged));
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_CHECKING);
  assert(vt_artifact_status(&store, sha, 3, NULL) == VT_ARTIFACT_INVALID);
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_INVALID);
  vt_artifact_checker *raw_checker = vt_artifact_checker_open(&store);
  assert(raw_checker);
  assert(vt_artifact_check_fmt(raw_checker, "raw", VT_ARTIFACT_FMT_RAW, sha,
                               3) == VT_ARTIFACT_INVALID);
  vt_artifact_checker_close(raw_checker);
  seal("abc");
  assert(!rename(tmp, staged));
  unsigned count = sync_count;
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_CHECKING);
  assert(!install() && sync_count == count);
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_CHECKING);
  fail_after = 2;
  assert(vt_artifact_status(&store, sha, 3, NULL) == VT_ARTIFACT_CHECKING);
  assert(!fail_after && !install());
  assert(vt_artifact_status(&store, sha, 3, NULL) == VT_ARTIFACT_STAGED);
  count = sync_count;
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_STAGED);
  assert(vt_artifact_status(&store, sha, 3, NULL) == VT_ARTIFACT_STAGED);
  assert(sync_count == count);
}

static void test_promotion(void) {
  struct stat sealed, promoted;
  assert(!stat(staged, &sealed) && !(sealed.st_mode & 0111));
  /* fail after linking, after unlinking, and after chmod, in that order */
  for (int step = 1; step <= 3; ++step) {
    fail_after = step;
    probe_during_sync = true;
    assert(!install());
    assert(!probe_during_sync && !fail_after);
    assert(!stat(installed, &promoted) && promoted.st_ino == sealed.st_ino);
    assert((access(staged, F_OK) == 0) == (step == 1));
    if (step < 3) {
      assert(!(promoted.st_mode & 0111));
      assert(vt_artifact_status(&store, sha, 3, NULL) == VT_ARTIFACT_STAGED);
    }
  }
  assert(promoted.st_mode & 0100);
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_CHECKING);
  assert(!install());
  fail_after = 1;
  assert(vt_artifact_status(&store, sha, 3, NULL) == VT_ARTIFACT_CHECKING);
  assert(!fail_after && !install());
  assert(vt_artifact_status(&store, sha, 3, NULL) == VT_ARTIFACT_INSTALLED);
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_INSTALLED);
  assert(install());
  /* the default app may be started before the first background scan */
  seal("abc");
  assert(!chmod(tmp, 0500) && !rename(tmp, installed));
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_CHECKING);
  atomic_bool cancelled = true;
  assert(!vt_artifact_verify(installed, sha, 3, true, &cancelled));
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_CHECKING);
  fail_after = 2;
  assert(!vt_artifact_verify(installed, sha, 3, true, NULL) && !fail_after);
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_CHECKING);
  assert(vt_artifact_verify(installed, sha, 3, true, NULL));
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_INSTALLED);
  assert(!unlink(installed));
}

static void test_gc(void) {
  char staged2[1024], installed2[1024], partial_keep[1024], junk[1024];
  assert(vt_artifact_path(&store, sha2, false, staged2, sizeof staged2));
  assert(vt_artifact_path(&store, sha2, true, installed2, sizeof installed2));
  /* concurrent commit holds claim; GC must skip it instead of unlinking */
  seal("abc");
  gc_during_sync = true;
  assert(vt_artifact_commit(&store, tmp, sha, 3, msg, sizeof msg, NULL));
  assert(!gc_during_sync);
  assert(install());

  /* leave a partial upload and a non-digest file; GC must ignore both */
  seal_for(sha2, "abcd");
  snprintf(partial_keep, sizeof partial_keep, "%s", tmp);
  snprintf(junk, sizeof junk, "%s/staged/not-a-digest", store.root);
  FILE *jf = fopen(junk, "w");
  assert(jf && fputs("keep", jf) >= 0 && !fclose(jf));

  /* commit sha2 as staged and keep sha installed */
  seal_for(sha2, "abcd");
  assert(vt_artifact_commit(&store, tmp, sha2, 4, msg, sizeof msg, NULL));
  const char *keep_both[] = {sha, sha2};
  vt_artifact_gc_stats st = {0};
  assert(vt_artifact_gc(&store, keep_both, 2, &st, msg, sizeof msg));
  assert(st.removed == 0 && st.kept == 2 && st.skipped == 0 &&
         st.reclaimed_bytes == 0);

  /* drop sha2 from keep set while preserving sha and partial/junk */
  const char *keep_one[] = {sha};
  assert(vt_artifact_gc(&store, keep_one, 1, &st, msg, sizeof msg));
  assert(st.removed == 1 && st.kept == 1 && st.skipped == 0 &&
         st.reclaimed_bytes == 4);
  assert(vt_artifact_probe(&store, sha2, 4) == VT_ARTIFACT_MISSING);
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_INSTALLED);
  assert(access(partial_keep, F_OK) == 0 && access(junk, F_OK) == 0);

  /* interrupted promotion hardlink in both dirs counts reclaimed bytes once */
  assert(!link(installed, staged));
  assert(vt_artifact_gc(&store, NULL, 0, &st, msg, sizeof msg));
  assert(st.removed == 2 && st.kept == 0 && st.skipped == 0 &&
         st.reclaimed_bytes == 3);
  assert(vt_artifact_probe(&store, sha, 3) == VT_ARTIFACT_MISSING);

  /* surface directory sync failures */
  seal("abc");
  assert(vt_artifact_commit(&store, tmp, sha, 3, msg, sizeof msg, NULL));
  fail_after = 1;
  assert(!vt_artifact_gc(&store, NULL, 0, &st, msg, sizeof msg));
  assert(!fail_after && st.removed == 1 && st.reclaimed_bytes == 3);

  assert(!unlink(partial_keep) && !unlink(junk));
}

static const char *publish_from[3], *publish_to[3];
static bool publish_during_observation;
void vt_test_artifact_check_observed(void) {
  if (!publish_during_observation)
    return;
  publish_during_observation = false;
  for (unsigned i = 0; i < 3; ++i)
    assert(!rename(publish_from[i], publish_to[i]));
}

static void wait_checker(vt_artifact_checker *checker) {
  extern bool vt_test_artifact_checker_idle(vt_artifact_checker *);
  for (unsigned i = 0; i < 500; i++) {
    if (vt_test_artifact_checker_idle(checker))
      return;
    nanosleep(&(struct timespec){.tv_nsec = 10000000}, NULL);
  }
  assert(vt_test_artifact_checker_idle(checker));
}

static void test_retained_archive(void) {
  if (!vt_artifact_format_supported(VT_ARTIFACT_FMT_VTAP_V1))
    return;
  char archive[1024];
  snprintf(archive, sizeof archive, "%s/archives/%s", store.root, sha);
  int fd = open(archive, O_WRONLY | O_CREAT | O_EXCL, 0600);
  assert(fd >= 0);
  assert(write(fd, "abc", 3) == 3);
  assert(!fchmod(fd, 0400) && !close(fd));
  assert(vt_artifact_probe_fmt(&store, "test", VT_ARTIFACT_FMT_VTAP_V1, sha,
                               3) == VT_ARTIFACT_CHECKING);
  assert(vt_artifact_status_fmt(&store, "test", VT_ARTIFACT_FMT_VTAP_V1, sha, 3,
                                NULL) == VT_ARTIFACT_STAGED);
  assert(!chmod(archive, 0600));
  fd = open(archive, O_WRONLY | O_TRUNC);
  assert(fd >= 0 && write(fd, "bad", 3) == 3);
  assert(!fchmod(fd, 0400) && !close(fd));
  assert(vt_artifact_probe_fmt(&store, "test", VT_ARTIFACT_FMT_VTAP_V1, sha,
                               3) == VT_ARTIFACT_CHECKING);
  assert(vt_artifact_status_fmt(&store, "test", VT_ARTIFACT_FMT_VTAP_V1, sha, 3,
                                NULL) == VT_ARTIFACT_INVALID);
  assert(vt_artifact_last_error(&store, "test", VT_ARTIFACT_FMT_VTAP_V1, sha, 3,
                                msg, sizeof msg));
  assert(strstr(msg, "upload again"));
  /* the asynchronous control path must preserve the repair instruction */
  vt_vtap_store_forget(&store, sha);
  vt_artifact_checker *checker = vt_artifact_checker_open(&store);
  assert(checker);
  assert(vt_artifact_check_fmt(checker, "test", VT_ARTIFACT_FMT_VTAP_V1, sha,
                               3) == VT_ARTIFACT_CHECKING);
  wait_checker(checker);
  assert(vt_artifact_checker_error(checker, "test", VT_ARTIFACT_FMT_VTAP_V1,
                                   sha, 3, msg, sizeof msg));
  assert(strstr(msg, "upload again"));
  /* removing the bad archive invalidates any stale worker error */
  vt_vtap_store_forget(&store, sha);
  assert(vt_artifact_check_fmt(checker, "test", VT_ARTIFACT_FMT_VTAP_V1, sha,
                               3) == VT_ARTIFACT_CHECKING);
  wait_checker(checker);
  assert(!unlink(archive));
  assert(!vt_artifact_checker_error(checker, "test", VT_ARTIFACT_FMT_VTAP_V1,
                                    sha, 3, msg, sizeof msg));
  vt_artifact_checker_close(checker);
}

#ifdef VT_TEST_VTAP
static void test_extraction_retry(void) {
#if defined(__linux__) && defined(__GLIBC__) &&                                \
    (defined(__x86_64__) || defined(__aarch64__))
#ifdef __x86_64__
  const char *arch = "x86_64";
#else
  const char *arch = "aarch64";
#endif
  available = 64 * 1024 * 1024;
  char root[] = "/tmp/vt-extract-XXXXXX";
  assert(mkdtemp(root));
  char source[1024], manifest[1024], executable[1024], packed[1024];
  snprintf(source, sizeof source, "%s/src", root);
  snprintf(manifest, sizeof manifest, "%s/src/manifest.ini", root);
  snprintf(executable, sizeof executable, "%s/src/bin/app", root);
  snprintf(packed, sizeof packed, "%s/test.vtap", root);
  char text[512];
  int n = snprintf(text, sizeof text,
                   "[bundle]\nformat=1\nid=retry\nipc=2\n[target]\nos="
                   "linux\narch=%s\nabi=glibc\nabi_min=2.17\n",
                   arch);
  assert(vt_file_ensure_parent_dirs(manifest));
  assert(vt_file_write(manifest, text, (size_t)n));
  size_t length;
  uint8_t *data = vt_file_read("/proc/self/exe", 32 * 1024 * 1024, &length);
  assert(data && vt_file_ensure_parent_dirs(executable));
  assert(vt_file_write(executable, data, length));
  free(data);
  vt_vtap_inventory inv = {0};
  assert(vt_vtap_pack_dir(source, packed, &inv, msg, sizeof msg));
  data = vt_file_read(packed, 32 * 1024 * 1024, &length);
  assert(data);
  int fd = vt_artifact_begin(&store, inv.archive_sha256, inv.archive_bytes, tmp,
                             sizeof tmp, msg, sizeof msg);
  assert(fd >= 0 && write(fd, data, length) == (ssize_t)length);
  free(data);
  assert(!fchmod(fd, 0400) && !close(fd));
  assert(vt_artifact_commit(&store, tmp, inv.archive_sha256, inv.archive_bytes,
                            msg, sizeof msg, NULL));
  /* exercise conversion of an installed raw archive, including interruption
   * while syncing its private copy. No incomplete retained name may appear. */
  assert(vt_artifact_install_fmt(
      &store, "retry", VT_ARTIFACT_FMT_RAW, inv.archive_sha256,
      inv.archive_bytes, installed, sizeof installed, msg, sizeof msg, NULL));
  fail_after = 1;
  assert(!vt_artifact_install_fmt(
      &store, "retry", VT_ARTIFACT_FMT_VTAP_V1, inv.archive_sha256,
      inv.archive_bytes, installed, sizeof installed, msg, sizeof msg, NULL));
  assert(!fail_after);
  fail_raw_copy_sync = true;
  assert(!vt_artifact_install_fmt(
      &store, "retry", VT_ARTIFACT_FMT_VTAP_V1, inv.archive_sha256,
      inv.archive_bytes, installed, sizeof installed, msg, sizeof msg, NULL));
  assert(!fail_raw_copy_sync);
  char retained[1024];
  snprintf(retained, sizeof retained, "%s/archives/%s", store.root,
           inv.archive_sha256);
  struct stat missing;
  assert(lstat(retained, &missing) < 0 && errno == ENOENT);
  atomic_bool cancelled = false;
  cancel_raw_copy_sync = &cancelled;
  assert(!vt_artifact_install_fmt(&store, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                  inv.archive_sha256, inv.archive_bytes,
                                  installed, sizeof installed, msg, sizeof msg,
                                  &cancelled));
  assert(atomic_load(&cancelled) && !cancel_raw_copy_sync);
  assert(lstat(retained, &missing) < 0 && errno == ENOENT);
  vt_artifact_checker *low_disk = vt_artifact_checker_open(&store);
  assert(low_disk);
  available = 0;
  assert(vt_artifact_check_install(low_disk, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                   inv.archive_sha256,
                                   inv.archive_bytes) == VT_ARTIFACT_CHECKING);
  wait_checker(low_disk);
  assert(vt_artifact_checker_error(low_disk, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                   inv.archive_sha256, inv.archive_bytes, msg,
                                   sizeof msg));
  assert(strstr(msg, "insufficient"));
  assert(!vt_artifact_checker_error(low_disk, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                    inv.archive_sha256, inv.archive_bytes, msg,
                                    sizeof msg));
  available = 64 * 1024 * 1024;
  assert(vt_artifact_check_install(low_disk, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                   inv.archive_sha256,
                                   inv.archive_bytes) == VT_ARTIFACT_CHECKING);
  wait_checker(low_disk);
  assert(vt_artifact_probe_fmt(&store, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                               inv.archive_sha256,
                               inv.archive_bytes) == VT_ARTIFACT_INSTALLED);
  vt_artifact_checker_close(low_disk);
  assert(vt_artifact_install_fmt(
      &store, "retry", VT_ARTIFACT_FMT_VTAP_V1, inv.archive_sha256,
      inv.archive_bytes, installed, sizeof installed, msg, sizeof msg, NULL));
  /* a failed cold check must not poison the same unchanged tree */
  vt_vtap_store_forget(&store, inv.archive_sha256);
  fail_verify_once = true;
  assert(vt_vtap_store_status(&store, "retry", inv.archive_sha256,
                              inv.archive_bytes, NULL) == VT_ARTIFACT_INVALID);
  assert(!fail_verify_once);
  assert(vt_vtap_store_probe(&store, "retry", inv.archive_sha256,
                             inv.archive_bytes) == VT_ARTIFACT_CHECKING);
  assert(vt_vtap_store_status(&store, "retry", inv.archive_sha256,
                              inv.archive_bytes,
                              NULL) == VT_ARTIFACT_INSTALLED);

  /* worker failures reach finite INVALID status and a successful retry
   * clears the old, still-unconsumed detail. */
  vt_artifact_checker *checker = vt_artifact_checker_open(&store);
  assert(checker);
  vt_vtap_store_forget(&store, inv.archive_sha256);
  fail_verify_once = true;
  assert(vt_artifact_check_fmt(checker, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                               inv.archive_sha256,
                               inv.archive_bytes) == VT_ARTIFACT_CHECKING);
  wait_checker(checker);
  assert(!fail_verify_once);
  assert(vt_artifact_check_fmt(checker, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                               inv.archive_sha256,
                               inv.archive_bytes) == VT_ARTIFACT_INVALID);
  assert(vt_artifact_check_fmt(checker, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                               inv.archive_sha256,
                               inv.archive_bytes) == VT_ARTIFACT_CHECKING);
  wait_checker(checker);
  assert(vt_artifact_check_fmt(checker, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                               inv.archive_sha256,
                               inv.archive_bytes) == VT_ARTIFACT_INSTALLED);
  /* Every selection gets a worker observation newer than its own boundary;
   * preflight peeks and the session resolver consumes the same result. */
  assert(vt_artifact_check_select(checker, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                  inv.archive_sha256, inv.archive_bytes,
                                  false) == VT_ARTIFACT_CHECKING);
  wait_checker(checker);
  assert(vt_artifact_check_select(checker, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                  inv.archive_sha256, inv.archive_bytes,
                                  false) == VT_ARTIFACT_INSTALLED);
  assert(vt_artifact_check_select(checker, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                  inv.archive_sha256, inv.archive_bytes,
                                  true) == VT_ARTIFACT_INSTALLED);
  assert(vt_artifact_check_select(checker, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                  inv.archive_sha256, inv.archive_bytes,
                                  true) == VT_ARTIFACT_CHECKING);
  wait_checker(checker);
  /* Independent deploy polls must not reset one another's boundary. */
  uint64_t deploy_a = 0, deploy_b = 0;
  assert(vt_artifact_check_fresh(checker, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                 inv.archive_sha256, inv.archive_bytes,
                                 &deploy_a) == VT_ARTIFACT_CHECKING);
  assert(vt_artifact_check_fresh(checker, "other", VT_ARTIFACT_FMT_VTAP_V1,
                                 inv.archive_sha256, inv.archive_bytes,
                                 &deploy_b) == VT_ARTIFACT_CHECKING);
  wait_checker(checker);
  assert(vt_artifact_check_fresh(checker, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                 inv.archive_sha256, inv.archive_bytes,
                                 &deploy_a) != VT_ARTIFACT_CHECKING);
  assert(vt_artifact_check_fresh(checker, "other", VT_ARTIFACT_FMT_VTAP_V1,
                                 inv.archive_sha256, inv.archive_bytes,
                                 &deploy_b) != VT_ARTIFACT_CHECKING);
  extern void vt_test_artifact_checker_expire(vt_artifact_checker *);
  vt_test_artifact_checker_expire(checker);
  assert(vt_artifact_check_fresh(checker, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                 inv.archive_sha256, inv.archive_bytes,
                                 &deploy_a) == VT_ARTIFACT_CHECKING);
  assert(vt_artifact_check_select(checker, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                  inv.archive_sha256, inv.archive_bytes,
                                  true) == VT_ARTIFACT_CHECKING);
  wait_checker(checker);
  int listed_state = VT_ARTIFACT_MISSING;
  assert(vt_artifact_list_bundle(checker, "retry", inv.archive_sha256,
                                 inv.archive_bytes, &listed_state));
  wait_checker(checker);
  assert(vt_artifact_list_bundle(checker, "retry", inv.archive_sha256,
                                 inv.archive_bytes, &listed_state));
  assert(listed_state == VT_ARTIFACT_INSTALLED);
  /* An abandoned caller's missing observation cannot survive publication. */
  char archive_name[1024], bundle_name[1024], saved_archive[1050],
      saved_bundle[1050];
  char staged_name[1024], saved_staged[1050];
  assert(vt_artifact_path(&store, inv.archive_sha256, true, staged_name,
                          sizeof staged_name));
  snprintf(saved_staged, sizeof saved_staged, "%s.saved", staged_name);
  snprintf(archive_name, sizeof archive_name, "%s/archives/%s", store.root,
           inv.archive_sha256);
  snprintf(bundle_name, sizeof bundle_name, "%s/bundles/%s", store.root,
           inv.archive_sha256);
  snprintf(saved_archive, sizeof saved_archive, "%s.saved", archive_name);
  snprintf(saved_bundle, sizeof saved_bundle, "%s.saved", bundle_name);
  wait_checker(checker);
  assert(!rename(archive_name, saved_archive));
  assert(!rename(bundle_name, saved_bundle));
  assert(!rename(staged_name, saved_staged));
  assert(!vt_artifact_list_bundle(checker, "retry", inv.archive_sha256,
                                  inv.archive_bytes, &listed_state));
  wait_checker(checker);
  assert(vt_artifact_list_bundle(checker, "retry", inv.archive_sha256,
                                 inv.archive_bytes, &listed_state));
  assert(listed_state == VT_ARTIFACT_MISSING);
  wait_checker(checker);
  assert(!rename(saved_archive, archive_name));
  assert(!rename(saved_bundle, bundle_name));
  assert(!rename(saved_staged, staged_name));
  assert(!vt_artifact_list_bundle(checker, "retry", inv.archive_sha256,
                                  inv.archive_bytes, &listed_state));
  assert(listed_state == VT_ARTIFACT_CHECKING);
  wait_checker(checker);
  assert(vt_artifact_list_bundle(checker, "retry", inv.archive_sha256,
                                 inv.archive_bytes, &listed_state));
  assert(listed_state == VT_ARTIFACT_INSTALLED);
  wait_checker(checker);
  assert(!rename(archive_name, saved_archive));
  assert(!rename(bundle_name, saved_bundle));
  assert(!rename(staged_name, saved_staged));
  publish_from[0] = saved_archive;
  publish_from[1] = saved_bundle;
  publish_from[2] = saved_staged;
  publish_to[0] = archive_name;
  publish_to[1] = bundle_name;
  publish_to[2] = staged_name;
  publish_during_observation = true;
  assert(!vt_artifact_list_bundle(checker, "retry", inv.archive_sha256,
                                  inv.archive_bytes, &listed_state));
  wait_checker(checker);
  assert(!publish_during_observation);
  /* The publication happened after MISSING was read: it must not be returned
   * as a stable observation bearing the newly published archive's metadata. */
  assert(!vt_artifact_list_bundle(checker, "retry", inv.archive_sha256,
                                  inv.archive_bytes, &listed_state));
  assert(listed_state == VT_ARTIFACT_CHECKING);
  wait_checker(checker);
  assert(vt_artifact_list_bundle(checker, "retry", inv.archive_sha256,
                                 inv.archive_bytes, &listed_state));
  assert(listed_state == VT_ARTIFACT_INSTALLED);
  assert(!vt_artifact_checker_error(checker, "retry", VT_ARTIFACT_FMT_VTAP_V1,
                                    inv.archive_sha256, inv.archive_bytes, msg,
                                    sizeof msg));
  vt_artifact_checker_close(checker);

  /* a nested file changed after its digest check cannot enter a positive
   * cache under the changed file's metadata. Repair must work immediately. */
  vt_vtap_store_forget(&store, inv.archive_sha256);
  snprintf(mutation_path, sizeof mutation_path, "%s", installed);
  struct stat original;
  assert(!stat(installed, &original));
  mutate_after_verify = true;
  assert(vt_vtap_store_status(&store, "retry", inv.archive_sha256,
                              inv.archive_bytes, NULL) == VT_ARTIFACT_INVALID);
  assert(!mutate_after_verify);
  assert(vt_vtap_store_probe(&store, "retry", inv.archive_sha256,
                             inv.archive_bytes) == VT_ARTIFACT_CHECKING);
  assert(!chmod(installed, 0700));
  fd = open(installed, O_WRONLY);
  assert(fd >= 0 && !ftruncate(fd, original.st_size));
  assert(!fchmod(fd, 0500) && !close(fd));
  assert(vt_vtap_store_status(&store, "retry", inv.archive_sha256,
                              inv.archive_bytes,
                              NULL) == VT_ARTIFACT_INSTALLED);
  vt_artifact_gc_stats stats;
  assert(vt_artifact_gc(&store, NULL, 0, &stats, msg, sizeof msg));
  vt_vtap_inventory_free(&inv);
  assert(!unlink(executable) && !unlink(manifest) && !unlink(packed));
  snprintf(executable, sizeof executable, "%s/src/bin", root);
  assert(!rmdir(executable) && !rmdir(source) && !rmdir(root));
#endif
}
#endif

int main(void) {
  char root[] = "/tmp/vt-artifact-XXXXXX";
  assert(mkdtemp(root));
  assert(vt_artifact_init(&store, root, msg, sizeof msg));
  assert(vt_artifact_path(&store, sha, false, staged, sizeof staged));
  assert(!vt_artifact_identity(sha, 0));
  assert(!vt_artifact_identity(sha, VT_ARTIFACT_MAX_BYTES + 1));
  available = 16 * 1024 * 1024;
  assert(vt_artifact_begin(&store, sha, 3, tmp, sizeof tmp, msg, sizeof msg) <
         0);
  assert(!tmp[0] && strstr(msg, "insufficient"));
  available += 4096;
  test_publish();
  test_cold_cache();
  test_promotion();
  test_gc();
  test_retained_archive();
#ifdef VT_TEST_VTAP
  test_extraction_retry();
#endif
  const char *dirs[] = {"partial", "staged", "installed", "archives",
                        "bundles"};
  for (size_t i = 0; i < 5; ++i) {
    snprintf(tmp, sizeof tmp, "%s/%s", store.root, dirs[i]);
    assert(!rmdir(tmp));
  }
  assert(!rmdir(store.root) && !rmdir(root));
  puts("Artifact reserve, verification, cancellation, publication, sync "
       "recovery and GC passed.");
  return 0;
}
