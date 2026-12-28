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
};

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
    if (job.install) {
      char out[VT_CATALOG_PATH_MAX];
      char err[160] = {0};
      (void)vt_artifact_install_fmt(&c->store, job.app_id, job.format, job.sha,
                                    job.bytes, out, sizeof(out), err,
                                    sizeof(err), &c->stop);
    } else {
      vt_artifact_status_fmt(&c->store, job.app_id, job.format, job.sha,
                             job.bytes, &c->stop);
    }
    pthread_mutex_lock(&c->lock);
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
    if (job->bytes == bytes && job->format == format &&
        !strcmp(job->sha, sha) && !strcmp(job->app_id, app_id ? app_id : "")) {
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

int vt_artifact_check_fmt(vt_artifact_checker *c, const char *app_id,
                          int format, const char *sha, uint64_t bytes) {
  int state = vt_artifact_probe_fmt(&c->store, app_id, format, sha, bytes);
  if (state != VT_ARTIFACT_CHECKING)
    return state;
  (void)enqueue_job(c, app_id, format, sha, bytes, false);
  return state;
}

int vt_artifact_check(vt_artifact_checker *c, const char *sha, uint64_t bytes) {
  return vt_artifact_check_fmt(c, "", VT_ARTIFACT_FMT_RAW, sha, bytes);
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
