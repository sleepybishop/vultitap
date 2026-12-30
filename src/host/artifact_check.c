#define _POSIX_C_SOURCE 200809L
#include "host/artifact_check.h"
#include "host/catalog_store.h"
#include "platform/base.h"

#include "host/vtap_store.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

/* one device, one worker; jobs copy only object identities so a reload or
 * rollback can free the original catalog while verification or extraction
 * is running */
enum { QUEUE_SIZE = 2 * VT_CATALOG_MAX_APPS };
typedef struct {
  char app_id[VT_CATALOG_ID_MAX];
  char sha[65];
  uint64_t bytes;
  int format;
  bool install;
  uint64_t sequence;
} check_job;

typedef struct {
  struct stat archive, bundle, staged, raw;
  bool has_archive, has_bundle, has_staged, has_raw;
} object_stamp;

static object_stamp stamp(const vt_artifact_store *store,
                          const check_job *job) {
  object_stamp st = {0};
  char p[1024];
  snprintf(p, sizeof(p), "%s/archives/%s", store->root, job->sha);
  st.has_archive = !lstat(p, &st.archive);
  snprintf(p, sizeof(p), "%s/bundles/%s", store->root, job->sha);
  st.has_bundle = !lstat(p, &st.bundle);
  if (vt_artifact_path(store, job->sha, false, p, sizeof(p)))
    st.has_staged = !lstat(p, &st.staged);
  if (vt_artifact_path(store, job->sha, true, p, sizeof(p)))
    st.has_raw = !lstat(p, &st.raw);
  return st;
}

static bool same_stamp(const object_stamp *a, const object_stamp *b) {
  return a->has_archive == b->has_archive && a->has_bundle == b->has_bundle &&
         a->has_staged == b->has_staged && a->has_raw == b->has_raw &&
         (!a->has_raw || vt_artifact_same_stat(&a->raw, &b->raw)) &&
         (!a->has_staged || vt_artifact_same_stat(&a->staged, &b->staged)) &&
         (!a->has_archive || vt_artifact_same_stat(&a->archive, &b->archive)) &&
         (!a->has_bundle || vt_artifact_same_stat(&a->bundle, &b->bundle));
}

/* A completed polling handoff expires after the active admin retry window. */
#define HANDOFF_NS UINT64_C(1000000000)
static uint64_t monotonic_ns(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

struct vt_artifact_checker {
  vt_artifact_store store;
  pthread_t thread;
  pthread_cond_t ready;
  pthread_mutex_t lock;
  atomic_bool stop;
  unsigned head, count;
  check_job queue[QUEUE_SIZE];
  check_job failed[QUEUE_SIZE];
  char errors[QUEUE_SIZE][160];
  bool failed_reported[QUEUE_SIZE];
  unsigned failed_next;
  struct {
    check_job job;
    uint64_t sequence;
    int state;
    object_stamp stamp;
    uint64_t select_since;
    uint64_t completed_at;
  } observed[QUEUE_SIZE];
  uint64_t sequence;
};

static bool same_object(const check_job *j, const char *app_id, int format,
                        const char *sha, uint64_t bytes) {
  return j->bytes == bytes && j->format == format && !strcmp(j->sha, sha) &&
         !strcmp(j->app_id, app_id ? app_id : "");
}

static void *check_files(void *arg) {
  vt_artifact_checker *c = arg;
  pthread_mutex_lock(&c->lock);
  for (;;) {
    while (!atomic_load(&c->stop) && !c->count)
      pthread_cond_wait(&c->ready, &c->lock);
    if (atomic_load(&c->stop))
      break;
    check_job job = c->queue[c->head];
    pthread_mutex_unlock(&c->lock);
    object_stamp before = stamp(&c->store, &job);
    char err[160] = {0};
    bool ok = true;
    int state = VT_ARTIFACT_CHECKING;
    if (job.install) {
      char out[VT_CATALOG_PATH_MAX];
      ok = vt_artifact_install_fmt(&c->store, job.app_id, job.format, job.sha,
                                   job.bytes, out, sizeof(out), err,
                                   sizeof(err), &c->stop);
    } else {
      state = vt_artifact_status_fmt(&c->store, job.app_id, job.format, job.sha,
                                     job.bytes, &c->stop);
      ok = state != VT_ARTIFACT_CHECKING && state != VT_ARTIFACT_INVALID;
      if (!ok && !vt_artifact_last_error(&c->store, job.app_id, job.format,
                                         job.sha, job.bytes, err, sizeof(err)))
        vt_str_copy(err, sizeof(err), "artifact check failed, retry");
    }
#ifdef VT_ARTIFACT_TEST_HOOKS
    extern void vt_test_artifact_check_observed(void);
    vt_test_artifact_check_observed();
#endif
    object_stamp completed_stamp = stamp(&c->store, &job);
    if (!job.install && !same_stamp(&before, &completed_stamp)) {
      /* Never pair newly published metadata with an older observation. */
      state = VT_ARTIFACT_CHECKING;
      ok = true;
    }
    if (job.install && ok)
      state = VT_ARTIFACT_INSTALLED;
    pthread_mutex_lock(&c->lock);
    {
      unsigned slot = 0;
      for (unsigned i = 0; i < QUEUE_SIZE; ++i) {
        if (same_object(&c->observed[i].job, job.app_id, job.format, job.sha,
                        job.bytes)) {
          slot = i;
          break;
        }
        if (c->observed[i].sequence < c->observed[slot].sequence)
          slot = i;
      }
      if (!same_object(&c->observed[slot].job, job.app_id, job.format, job.sha,
                       job.bytes))
        c->observed[slot].select_since = 0;
      c->observed[slot].job = job;
      c->observed[slot].state = state;
      c->observed[slot].stamp = completed_stamp;
      c->observed[slot].sequence = job.sequence;
      c->observed[slot].completed_at = monotonic_ns();
    }
    /* a completed retry supersedes every previous outcome for this identity */
    for (unsigned i = 0; i < QUEUE_SIZE; ++i) {
      check_job *old = &c->failed[i];
      if (old->bytes == job.bytes && old->format == job.format &&
          !strcmp(old->sha, job.sha) && !strcmp(old->app_id, job.app_id))
        c->errors[i][0] = 0;
    }
    if (!ok && !atomic_load(&c->stop)) {
      unsigned i = c->failed_next++ % QUEUE_SIZE;
      c->failed[i] = job;
      c->failed_reported[i] = false;
      vt_str_copy(c->errors[i], sizeof(c->errors[i]),
                  err[0] ? err : "artifact operation failed; retry");
    }
    c->head = (c->head + 1) % QUEUE_SIZE;
    --c->count;
  }
  pthread_mutex_unlock(&c->lock);
  return NULL;
}

vt_artifact_checker *vt_artifact_checker_open(const vt_artifact_store *store) {
  vt_artifact_checker *c = calloc(1, sizeof *c);
  if (!c)
    return NULL;
  c->store = *store;
  atomic_init(&c->stop, false);
  if (pthread_mutex_init(&c->lock, NULL))
    goto failed;
  if (pthread_cond_init(&c->ready, NULL))
    goto mutex;
  if (!pthread_create(&c->thread, NULL, check_files, c))
    return c;
  pthread_cond_destroy(&c->ready);
mutex:
  pthread_mutex_destroy(&c->lock);
failed:
  free(c);
  return NULL;
}

void vt_artifact_checker_close(vt_artifact_checker *c) {
  if (!c)
    return;
  pthread_mutex_lock(&c->lock);
  atomic_store(&c->stop, true);
  pthread_cond_signal(&c->ready);
  pthread_mutex_unlock(&c->lock);
  pthread_join(c->thread, NULL);
  pthread_cond_destroy(&c->ready);
  pthread_mutex_destroy(&c->lock);
  free(c);
}

static bool enqueue_job(vt_artifact_checker *c, const char *app_id, int format,
                        const char *sha, uint64_t bytes, bool install,
                        uint64_t minimum) {
  pthread_mutex_lock(&c->lock);
  for (unsigned i = 0; i < c->count; ++i) {
    check_job *job = &c->queue[(c->head + i) % QUEUE_SIZE];
    if (job->sequence >= minimum &&
        same_object(job, app_id, format, sha, bytes)) {
      /* A running check cannot be upgraded: queue installation after it. */
      if (install && i == 0 && !job->install)
        continue;
      /* upgrade a queued check to install if it has not started yet */
      if (install && i > 0)
        job->install = true;
      pthread_mutex_unlock(&c->lock);
      return true;
    }
  }
  bool queued = false;
  if (c->count < QUEUE_SIZE) {
    check_job *job = &c->queue[(c->head + c->count++) % QUEUE_SIZE];
    *job = (check_job){.bytes = bytes,
                       .format = format,
                       .install = install,
                       .sequence = ++c->sequence};
    vt_str_copy(job->app_id, sizeof(job->app_id), app_id ? app_id : "");
    vt_str_copy(job->sha, sizeof(job->sha), sha);
    pthread_cond_signal(&c->ready);
    queued = true;
  }
  pthread_mutex_unlock(&c->lock);
  return queued;
}

int vt_artifact_check_select(vt_artifact_checker *c, const char *app_id,
                             int format, const char *sha, uint64_t bytes,
                             bool consume) {
  pthread_mutex_lock(&c->lock);
  unsigned slot = QUEUE_SIZE;
  for (unsigned i = 0; i < QUEUE_SIZE; ++i)
    if (same_object(&c->observed[i].job, app_id, format, sha, bytes)) {
      slot = i;
      break;
    }
  if (slot == QUEUE_SIZE) {
    for (unsigned i = 0; i < QUEUE_SIZE; ++i)
      if (!c->observed[i].sequence && !c->observed[i].select_since) {
        slot = i;
        c->observed[i].job = (check_job){.bytes = bytes, .format = format};
        vt_str_copy(c->observed[i].job.app_id,
                    sizeof(c->observed[i].job.app_id), app_id);
        vt_str_copy(c->observed[i].job.sha, sizeof(c->observed[i].job.sha),
                    sha);
        break;
      }
  }
  if (slot == QUEUE_SIZE) {
    slot = 0;
    for (unsigned i = 1; i < QUEUE_SIZE; ++i)
      if (c->observed[i].sequence < c->observed[slot].sequence)
        slot = i;
    c->observed[slot].sequence = 0;
    c->observed[slot].select_since = 0;
    c->observed[slot].job = (check_job){.bytes = bytes, .format = format};
    vt_str_copy(c->observed[slot].job.app_id,
                sizeof(c->observed[slot].job.app_id), app_id);
    vt_str_copy(c->observed[slot].job.sha, sizeof(c->observed[slot].job.sha),
                sha);
  }
  if (!c->observed[slot].select_since)
    c->observed[slot].select_since = c->sequence + 1;
  uint64_t since = c->observed[slot].select_since;
  if (c->observed[slot].sequence >= since &&
      monotonic_ns() - c->observed[slot].completed_at > HANDOFF_NS) {
    since = c->observed[slot].select_since = c->sequence + 1;
  }
  if (c->observed[slot].sequence >= since) {
    int state = c->observed[slot].state;
    if (consume || state != VT_ARTIFACT_INSTALLED)
      c->observed[slot].select_since = 0;
    pthread_mutex_unlock(&c->lock);
    return state;
  }
  pthread_mutex_unlock(&c->lock);
  (void)enqueue_job(c, app_id, format, sha, bytes, false, since);
  return VT_ARTIFACT_CHECKING;
}

int vt_artifact_check_fresh(vt_artifact_checker *c, const char *app_id,
                            int format, const char *sha, uint64_t bytes,
                            uint64_t *since) {
  pthread_mutex_lock(&c->lock);
  if (!*since)
    *since = c->sequence + 1;
  for (unsigned i = 0; i < QUEUE_SIZE; ++i)
    if (c->observed[i].sequence >= *since &&
        same_object(&c->observed[i].job, app_id, format, sha, bytes)) {
      if (monotonic_ns() - c->observed[i].completed_at > HANDOFF_NS) {
        *since = c->sequence + 1;
        break;
      }
      int state = c->observed[i].state;
      if (state != VT_ARTIFACT_CHECKING) {
        pthread_mutex_unlock(&c->lock);
        return state;
      }
      break;
    }
  pthread_mutex_unlock(&c->lock);
  (void)enqueue_job(c, app_id, format, sha, bytes, false, *since);
  return VT_ARTIFACT_CHECKING;
}

bool vt_artifact_list_bundle(vt_artifact_checker *c, const char *app_id,
                             const char *sha, uint64_t bytes, int *state) {
  *state = VT_ARTIFACT_CHECKING;
  check_job job = {.bytes = bytes, .format = VT_ARTIFACT_FMT_VTAP_V1};
  vt_str_copy(job.sha, sizeof(job.sha), sha);
  object_stamp current = stamp(&c->store, &job);
  pthread_mutex_lock(&c->lock);
  for (unsigned i = 0; i < QUEUE_SIZE; ++i)
    if (c->observed[i].sequence &&
        same_object(&c->observed[i].job, app_id, job.format, sha, bytes) &&
        same_stamp(&current, &c->observed[i].stamp)) {
      *state = c->observed[i].state;
      break;
    }
  pthread_mutex_unlock(&c->lock);
  /* Each entry is independently pending. Refresh on the worker for subsequent
   * listings; never retain a request cursor from a disconnected caller. */
  (void)enqueue_job(c, app_id, VT_ARTIFACT_FMT_VTAP_V1, sha, bytes, false, 0);
  return *state != VT_ARTIFACT_CHECKING;
}

bool vt_artifact_checker_error(vt_artifact_checker *c, const char *app_id,
                               int format, const char *sha, uint64_t bytes,
                               char *err, size_t cap) {
  check_job identity = {.bytes = bytes, .format = format};
  vt_str_copy(identity.sha, sizeof(identity.sha), sha);
  object_stamp current = stamp(&c->store, &identity);
  bool found = false;
  pthread_mutex_lock(&c->lock);
  for (unsigned i = 0; i < QUEUE_SIZE; ++i) {
    check_job *j = &c->failed[i];
    if (c->errors[i][0] && j->bytes == bytes && j->format == format &&
        !strcmp(j->sha, sha) && !strcmp(j->app_id, app_id ? app_id : "")) {
      bool current_error = true;
      if (format == VT_ARTIFACT_FMT_VTAP_V1)
        for (unsigned k = 0; k < QUEUE_SIZE; ++k)
          if (c->observed[k].sequence &&
              same_object(&c->observed[k].job, app_id, format, sha, bytes)) {
            current_error = same_stamp(&current, &c->observed[k].stamp);
            break;
          }
      if (current_error) {
        vt_str_copy(err, cap, c->errors[i]);
        found = true;
      }
      c->errors[i][0] = 0;
      break;
    }
  }
  pthread_mutex_unlock(&c->lock);
  return found;
}

int vt_artifact_check_fmt(vt_artifact_checker *c, const char *app_id,
                          int format, const char *sha, uint64_t bytes) {
  int state = VT_ARTIFACT_CHECKING;
  if (format != VT_ARTIFACT_FMT_VTAP_V1)
    state = vt_artifact_probe_fmt(&c->store, app_id, format, sha, bytes);
  else {
    pthread_mutex_lock(&c->lock);
    for (unsigned i = 0; i < QUEUE_SIZE; ++i)
      if (c->observed[i].sequence &&
          same_object(&c->observed[i].job, app_id, format, sha, bytes)) {
        state = c->observed[i].state;
        break;
      }
    pthread_mutex_unlock(&c->lock);
  }
  if (state != VT_ARTIFACT_CHECKING &&
      (format != VT_ARTIFACT_FMT_VTAP_V1 || state != VT_ARTIFACT_INVALID))
    return state;
  state = VT_ARTIFACT_CHECKING;
  /* surface a completed failure once, while keeping its detail available
   * for select/deploy; later probes can retry, including after an upload */
  pthread_mutex_lock(&c->lock);
  bool failed = false;
  for (unsigned i = 0; i < QUEUE_SIZE; ++i) {
    check_job *j = &c->failed[i];
    if (c->errors[i][0] && !c->failed_reported[i] && j->bytes == bytes &&
        j->format == format && !strcmp(j->sha, sha) &&
        !strcmp(j->app_id, app_id ? app_id : "")) {
      c->failed_reported[i] = true;
      failed = true;
      break;
    }
  }
  pthread_mutex_unlock(&c->lock);
  if (failed)
    return VT_ARTIFACT_INVALID;
  (void)enqueue_job(c, app_id, format, sha, bytes, false, 0);
  return state;
}

int vt_artifact_check_install(vt_artifact_checker *c, const char *app_id,
                              int format, const char *sha, uint64_t bytes) {
  int state = vt_artifact_check_fmt(c, app_id, format, sha, bytes);
  if (state == VT_ARTIFACT_STAGED || state == VT_ARTIFACT_CHECKING) {
    if (enqueue_job(c, app_id, format, sha, bytes, true, 0))
      return VT_ARTIFACT_CHECKING;
  }
  return state;
}

#ifdef VT_ARTIFACT_TEST_HOOKS
void vt_test_artifact_checker_expire(vt_artifact_checker *c) {
  pthread_mutex_lock(&c->lock);
  for (unsigned i = 0; i < QUEUE_SIZE; ++i)
    c->observed[i].completed_at = 0;
  pthread_mutex_unlock(&c->lock);
}

bool vt_test_artifact_checker_idle(vt_artifact_checker *c) {
  pthread_mutex_lock(&c->lock);
  bool idle = c->count == 0;
  pthread_mutex_unlock(&c->lock);
  return idle;
}
#endif
