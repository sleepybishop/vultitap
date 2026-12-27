#define _POSIX_C_SOURCE 200809L
#include "host/artifact_check.h"
#include "host/catalog_store.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* one device, one reader; jobs copy only object identities so a reload or
 * rollback can free the original catalog while a hash is running */
enum { QUEUE_SIZE = 2 * VT_CATALOG_MAX_APPS };
typedef struct {
  char sha[65];
  uint64_t bytes;
} check_job;

struct vt_artifact_checker {
  vt_artifact_store store;
  pthread_t thread;
  pthread_cond_t ready;
  pthread_mutex_t lock;
  bool stop;
  unsigned head, count;
  check_job queue[QUEUE_SIZE];
};

static void *check_files(void *arg) {
  vt_artifact_checker *c = arg;
  pthread_mutex_lock(&c->lock);
  for (;;) {
    while (!c->stop && !c->count)
      pthread_cond_wait(&c->ready, &c->lock);
    if (c->stop)
      break;
    check_job job = c->queue[c->head];
    pthread_mutex_unlock(&c->lock);
    vt_artifact_status(&c->store, job.sha, job.bytes, NULL);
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
  c->stop = true;
  pthread_cond_signal(&c->ready);
  pthread_mutex_unlock(&c->lock);
  pthread_join(c->thread, NULL);
  pthread_cond_destroy(&c->ready);
  pthread_mutex_destroy(&c->lock);
  free(c);
}

int vt_artifact_check(vt_artifact_checker *c, const char *sha, uint64_t bytes) {
  int state = vt_artifact_probe(&c->store, sha, bytes);
  if (state != VT_ARTIFACT_CHECKING)
    return state;
  pthread_mutex_lock(&c->lock);
  for (unsigned i = 0; i < c->count; ++i) {
    const check_job *job = &c->queue[(c->head + i) % QUEUE_SIZE];
    if (job->bytes == bytes && !strcmp(job->sha, sha))
      goto done;
  }
  /* under catalog churn a later poll can enqueue the object once a slot frees
   */
  if (c->count < QUEUE_SIZE) {
    check_job *job = &c->queue[(c->head + c->count++) % QUEUE_SIZE];
    memcpy(job->sha, sha, sizeof job->sha);
    job->bytes = bytes;
    pthread_cond_signal(&c->ready);
  }
done:
  pthread_mutex_unlock(&c->lock);
  return state;
}
