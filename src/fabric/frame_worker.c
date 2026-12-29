#include "fabric/frame_worker.h"

#include <pthread.h>
#include <stdlib.h>

struct vt_frame_worker {
  pthread_t thread;
  pthread_mutex_t lock;
  pthread_cond_t wake;
  vt_frame_transform transform;
  void (*free_input)(void *);
  void (*free_output)(void *);
  void *context;
  void *pending_input, *working_input;
  void *completed_output, *working_output, *borrowed_output;
  bool pending, working, completed, ok, stopping;
  vt_frame_worker_stats stats;
};

static void swap(void **a, void **b) {
  void *old = *a;
  *a = *b;
  *b = old;
}

static void *work(void *opaque) {
  vt_frame_worker *worker = opaque;
  pthread_mutex_lock(&worker->lock);
  while (!worker->stopping) {
    if (!worker->pending) {
      pthread_cond_wait(&worker->wake, &worker->lock);
      continue;
    }
    swap(&worker->pending_input, &worker->working_input);
    worker->pending = false;
    worker->working = true;
    pthread_mutex_unlock(&worker->lock);

    bool ok = worker->transform(worker->context, worker->working_input,
                                worker->working_output);

    pthread_mutex_lock(&worker->lock);
    if (worker->completed) {
      worker->stats.output_replaced++;
    }
    swap(&worker->working_output, &worker->completed_output);
    worker->working = false;
    worker->completed = true;
    worker->ok = ok;
  }
  pthread_mutex_unlock(&worker->lock);
  return NULL;
}

static void free_slots(vt_frame_worker *worker) {
  if (worker->free_input) {
    if (worker->pending_input) {
      worker->free_input(worker->pending_input);
    }
    if (worker->working_input) {
      worker->free_input(worker->working_input);
    }
  }
  if (worker->free_output) {
    if (worker->completed_output) {
      worker->free_output(worker->completed_output);
    }
    if (worker->working_output) {
      worker->free_output(worker->working_output);
    }
    if (worker->borrowed_output) {
      worker->free_output(worker->borrowed_output);
    }
  }
  free(worker->pending_input);
  free(worker->working_input);
  free(worker->completed_output);
  free(worker->working_output);
  free(worker->borrowed_output);
  free(worker);
}

vt_frame_worker *vt_frame_worker_open_ex(size_t input_size, size_t output_size,
                                         vt_frame_transform transform,
                                         void (*free_input)(void *),
                                         void (*free_output)(void *),
                                         void *context) {
  vt_frame_worker *worker = calloc(1, sizeof(*worker));
  if (!worker) {
    return NULL;
  }
  worker->pending_input = calloc(1, input_size);
  worker->working_input = calloc(1, input_size);
  worker->completed_output = calloc(1, output_size);
  worker->working_output = calloc(1, output_size);
  worker->borrowed_output = calloc(1, output_size);
  worker->transform = transform;
  worker->free_input = free_input;
  worker->free_output = free_output;
  worker->context = context;
  if (!worker->pending_input || !worker->working_input ||
      !worker->completed_output || !worker->working_output ||
      !worker->borrowed_output ||
      pthread_mutex_init(&worker->lock, NULL) != 0) {
    free_slots(worker);
    return NULL;
  }
  if (pthread_cond_init(&worker->wake, NULL) != 0) {
    pthread_mutex_destroy(&worker->lock);
    free_slots(worker);
    return NULL;
  }
  if (pthread_create(&worker->thread, NULL, work, worker) != 0) {
    pthread_cond_destroy(&worker->wake);
    pthread_mutex_destroy(&worker->lock);
    free_slots(worker);
    return NULL;
  }
  return worker;
}

vt_frame_worker *vt_frame_worker_open(size_t input_size, size_t output_size,
                                      vt_frame_transform transform,
                                      void *context) {
  return vt_frame_worker_open_ex(input_size, output_size, transform, NULL, NULL,
                                 context);
}

void vt_frame_worker_close(vt_frame_worker *worker) {
  if (worker) {
    pthread_mutex_lock(&worker->lock);
    worker->stopping = true;
    pthread_cond_signal(&worker->wake);
    pthread_mutex_unlock(&worker->lock);
    pthread_join(worker->thread, NULL);
    pthread_cond_destroy(&worker->wake);
    pthread_mutex_destroy(&worker->lock);
    free_slots(worker);
  }
}

void *vt_frame_worker_input(vt_frame_worker *worker) {
  pthread_mutex_lock(&worker->lock);
  return worker->pending_input;
}

void vt_frame_worker_submit(vt_frame_worker *worker) {
  if (worker->pending) {
    worker->stats.input_replaced++;
  }
  worker->pending = true;
  pthread_cond_signal(&worker->wake);
  pthread_mutex_unlock(&worker->lock);
}

void vt_frame_worker_cancel(vt_frame_worker *worker) {
  pthread_mutex_unlock(&worker->lock);
}

const void *vt_frame_worker_take(vt_frame_worker *worker, bool *ok) {
  const void *result = NULL;
  pthread_mutex_lock(&worker->lock);
  if (worker->completed) {
    swap(&worker->completed_output, &worker->borrowed_output);
    worker->completed = false;
    result = worker->borrowed_output;
    *ok = worker->ok;
  }
  pthread_mutex_unlock(&worker->lock);
  return result;
}

bool vt_frame_worker_busy(vt_frame_worker *worker) {
  pthread_mutex_lock(&worker->lock);
  bool busy = worker->pending || worker->working || worker->completed;
  pthread_mutex_unlock(&worker->lock);
  return busy;
}

bool vt_frame_worker_input_pending(vt_frame_worker *worker) {
  pthread_mutex_lock(&worker->lock);
  bool pending = worker->pending;
  pthread_mutex_unlock(&worker->lock);
  return pending;
}

bool vt_frame_worker_output_pending(vt_frame_worker *worker) {
  pthread_mutex_lock(&worker->lock);
  bool pending = worker->completed;
  pthread_mutex_unlock(&worker->lock);
  return pending;
}

vt_frame_worker_stats vt_frame_worker_get_stats(vt_frame_worker *worker) {
  pthread_mutex_lock(&worker->lock);
  vt_frame_worker_stats stats = worker->stats;
  pthread_mutex_unlock(&worker->lock);
  return stats;
}
