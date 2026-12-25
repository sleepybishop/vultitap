#define _POSIX_C_SOURCE 200809L
#include "host/app_runner.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static bool entered, released, delivered;
static uint64_t bound;
static int16_t received;

static int open_app(const vt_config *c, const vt_outputs *o, vt_app **a) {
  (void)c;
  (void)o;
  *a = (vt_app *)&entered;
  return 0;
}

static int describe(vt_app *a, vt_manifest *m) {
  (void)a;
  *m = (vt_manifest){.audio_rate = 32000, .microphone = true};
  return 0;
}

static int step(vt_app *a, uint64_t now, uint64_t *next) {
  (void)a;
  (void)now;
  pthread_mutex_lock(&lock);
  entered = true;
  pthread_cond_broadcast(&wake);
  while (!released)
    pthread_cond_wait(&wake, &lock);
  pthread_mutex_unlock(&lock);
  *next = UINT64_MAX;
  return 0;
}

static int reset(vt_app *a, uint32_t seat) {
  (void)a;
  (void)seat;
  return 0;
}

static int bind(vt_app *a, vt_media_endpoint e, uint64_t lease) {
  (void)a;
  assert(e == VT_MEDIA_MICROPHONE);
  bound = lease;
  return 0;
}

static bool media(vt_app *a, uint64_t lease, const vt_media_input *input) {
  (void)a;
  assert(lease == bound);
  pthread_mutex_lock(&lock);
  received = input->data.audio.samples[0];
  delivered = true;
  pthread_cond_broadcast(&wake);
  pthread_mutex_unlock(&lock);
  return true;
}

static void close_app(vt_app *a) { (void)a; }

int main(void) {
  alarm(10); /* bound failure if delivery ever becomes synchronous */
  const vt_app_ops_v1 ops = {.version = VT_APP_VERSION,
                             .open = open_app,
                             .describe = describe,
                             .step = step,
                             .reset_seat = reset,
                             .bind_media = bind,
                             .media = media,
                             .close = close_app};
  const vt_catalog_entry entry = {.ops = &ops};
  vt_manifest manifest;
  vt_app_runner *runner = vt_app_runner_open(&entry, 1, -1, NULL, &manifest);
  assert(runner);
  pthread_mutex_lock(&lock);
  while (!entered)
    pthread_cond_wait(&wake, &lock);
  pthread_mutex_unlock(&lock);
  assert(vt_app_runner_bind_media(runner, VT_MEDIA_MICROPHONE, 10));
  int16_t pcm[2] = {1234, -1234};
  vt_media_input input = {.endpoint = VT_MEDIA_MICROPHONE,
                          .data.audio = {.samples = pcm, .frame_count = 1}};
  size_t queued = 0;
  while (vt_app_runner_media(runner, 10, &input))
    assert(++queued < 1024);
  assert(queued > 0);
  pcm[0] = 999;
  /* a lease change discards old owned blocks; stale deliveries are rejected */
  assert(vt_app_runner_bind_media(runner, VT_MEDIA_MICROPHONE, 11));
  assert(!vt_app_runner_media(runner, 10, &input));
  pcm[0] = 4321;
  assert(vt_app_runner_media(runner, 11, &input));
  pcm[0] = 0;
  pthread_mutex_lock(&lock);
  released = true;
  pthread_cond_broadcast(&wake);
  while (!delivered)
    pthread_cond_wait(&wake, &lock);
  assert(received == 4321);
  pthread_mutex_unlock(&lock);
  vt_app_runner_close(runner);
  alarm(0);
  puts("Slow app microphone delivery is copied, bounded and asynchronous.");
  return 0;
}
