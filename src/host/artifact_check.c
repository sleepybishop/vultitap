#define _POSIX_C_SOURCE 200809L
#include "host/artifact_check.h"
#include "host/catalog_store.h"
#include "platform/base.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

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
} check_job;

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
    pthread_mutex_lock(&c->lock);
    if (!job.install && job.format == VT_ARTIFACT_FMT_VTAP_V1) {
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
      c->observed[slot].job = job;
      c->observed[slot].state = state;
      c->observed[slot].sequence = ++c->sequence;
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
                        const char *sha, uint64_t bytes, bool install) {
  pthread_mutex_lock(&c->lock);
  for (unsigned i = 0; i < c->count; ++i) {
    check_job *job = &c->queue[(c->head + i) % QUEUE_SIZE];
    if (same_object(job, app_id, format, sha, bytes)) {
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
    *job = (check_job){.bytes = bytes, .format = format, .install = install};
    vt_str_copy(job->app_id, sizeof(job->app_id), app_id ? app_id : "");
    vt_str_copy(job->sha, sizeof(job->sha), sha);
    pthread_cond_signal(&c->ready);
    queued = true;
  }
  pthread_mutex_unlock(&c->lock);
  return queued;
}

bool vt_artifact_list_bundle(vt_artifact_checker *c, const char *app_id,
                             const char *sha, uint64_t bytes, uint64_t *since,
                             int *state) {
  pthread_mutex_lock(&c->lock);
  if (!*since)
    *since = c->sequence + 1;
  for (unsigned i = 0; i < QUEUE_SIZE; ++i) {
    if (c->observed[i].sequence >= *since &&
        same_object(&c->observed[i].job, app_id, VT_ARTIFACT_FMT_VTAP_V1, sha,
                    bytes)) {
      *state = c->observed[i].state;
      pthread_mutex_unlock(&c->lock);
      return true;
    }
  }
  pthread_mutex_unlock(&c->lock);
  (void)enqueue_job(c, app_id, VT_ARTIFACT_FMT_VTAP_V1, sha, bytes, false);
  return false;
}

bool vt_artifact_checker_error(vt_artifact_checker *c, const char *app_id,
                               int format, const char *sha, uint64_t bytes,
                               char *err, size_t cap) {
  int probe = vt_artifact_probe_fmt(&c->store, app_id, format, sha, bytes);
  bool still_failed =
      probe == VT_ARTIFACT_CHECKING || probe == VT_ARTIFACT_INVALID;
  bool found = false;
  pthread_mutex_lock(&c->lock);
  for (unsigned i = 0; i < QUEUE_SIZE; ++i) {
    check_job *j = &c->failed[i];
    if (c->errors[i][0] && j->bytes == bytes && j->format == format &&
        !strcmp(j->sha, sha) && !strcmp(j->app_id, app_id ? app_id : "")) {
      /* extraction can fail while its verified archive remains staged */
      if (still_failed || (j->install && probe == VT_ARTIFACT_STAGED)) {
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
  int state = vt_artifact_probe_fmt(&c->store, app_id, format, sha, bytes);
  if (state != VT_ARTIFACT_CHECKING)
    return state;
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
  (void)enqueue_job(c, app_id, format, sha, bytes, false);
  return state;
}

int vt_artifact_check_install(vt_artifact_checker *c, const char *app_id,
                              int format, const char *sha, uint64_t bytes) {
  int state = vt_artifact_probe_fmt(&c->store, app_id, format, sha, bytes);
  if (state == VT_ARTIFACT_STAGED || state == VT_ARTIFACT_CHECKING) {
    if (enqueue_job(c, app_id, format, sha, bytes, true))
      return VT_ARTIFACT_CHECKING;
  }
  return state;
}

#ifdef VT_ARTIFACT_TEST_HOOKS
bool vt_test_artifact_checker_idle(vt_artifact_checker *c) {
  pthread_mutex_lock(&c->lock);
  bool idle = c->count == 0;
  pthread_mutex_unlock(&c->lock);
  return idle;
}
#endif
