/* test admission and readback independently of the paired sender */
#define _POSIX_C_SOURCE 200809L
#include "host/artifact.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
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

static bool install(void) {
  return vt_artifact_install(&store, sha, 3, installed, sizeof installed, msg,
                             sizeof msg);
}

/* observe the store at the exact point that a new link is visible but
 * not yet durable; exercise a retryable failure at each sync boundary */
int vt_test_fsync(int fd) {
  ++sync_count;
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
