#define _POSIX_C_SOURCE 200809L
#include "host/app_runner.h"
#include "ipc/wire.h"
#include "platform/platform.h"
#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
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

typedef struct {
  int fds[2];
  vt_outputs outputs;
  uint64_t frame_index;
  uint64_t last_seq;
} fd_app;

static fd_app fd_inst;

static int fd_open(const vt_config *c, const vt_outputs *o, vt_app **a) {
  (void)c;
  fd_inst = (fd_app){.fds = {-1, -1}, .outputs = *o};
  assert(pipe(fd_inst.fds) == 0);
  int fl = fcntl(fd_inst.fds[0], F_GETFL, 0);
  assert(fl >= 0 && fcntl(fd_inst.fds[0], F_SETFL, fl | O_NONBLOCK) == 0);
  *a = (vt_app *)&fd_inst;
  return 0;
}

static int fd_describe(vt_app *a, vt_manifest *m) {
  (void)a;
  *m = (vt_manifest){
      .width = 4,
      .height = 4,
      .ticks_per_second = 60,
      .endpoint_count = 1,
      .endpoints = {{1, 1, VT_DEVICE_GAMEPAD}},
  };
  return 0;
}

static bool fd_input(vt_app *a, const vt_input *in) {
  fd_app *app = (fd_app *)a;
  app->last_seq = in->sequence;
  return true;
}

static int fd_step(vt_app *a, uint64_t now, uint64_t *next) {
  fd_app *app = (fd_app *)a;
  uint8_t byte;
  while (read(app->fds[0], &byte, 1) == 1) {
    uint16_t pixels[16] = {0};
    vt_video frame = {
        .pixels = pixels,
        .width = 4,
        .height = 4,
        .pitch_bytes = 8,
        .index = ++app->frame_index,
        .pts_ns = now,
        .echo_count = app->last_seq ? 1 : 0,
        .echoes = {{1, app->last_seq}},
    };
    app->outputs.video(app->outputs.context, app->outputs.generation, &frame);
  }
  /* long watchdog proves wakeup comes from wait_fd rather than timer */
  *next = now + 5000000000ULL;
  return 0;
}

static int fd_wait_fd(vt_app *a) { return ((fd_app *)a)->fds[0]; }

static void fd_close(vt_app *a) {
  fd_app *app = (fd_app *)a;
  if (app->fds[0] >= 0) {
    close(app->fds[0]);
  }
  if (app->fds[1] >= 0) {
    close(app->fds[1]);
  }
}

static void check_wait_fd_wakeup(void) {
  const vt_app_ops_v1 ops = {.version = VT_APP_VERSION,
                             .open = fd_open,
                             .describe = fd_describe,
                             .input = fd_input,
                             .step = fd_step,
                             .reset_seat = reset,
                             .close = fd_close,
                             .wait_fd = fd_wait_fd};
  const vt_catalog_entry entry = {.ops = &ops};
  vt_wake host_wake = {-1, -1};
  assert(vt_wake_open(&host_wake));
  vt_manifest manifest;
  vt_app_runner *runner =
      vt_app_runner_open(&entry, 1, host_wake.write_fd, NULL, &manifest);
  assert(runner);
  /* let the initial step settle into poll() */
  poll(NULL, 0, 10);
  vt_input in = {.seat = 1,
                 .endpoint = 1,
                 .device = VT_DEVICE_GAMEPAD,
                 .sequence = 7,
                 .state.pad_buttons = 1};
  assert(vt_app_runner_inputs(runner, &in, 1));
  poll(NULL, 0, 10);
  /* trigger wait_fd via pipe write and expect immediate wakeup (<200ms) */
  uint64_t t0 = vt_ipc_now();
  uint8_t b = 1;
  assert(write(fd_inst.fds[1], &b, 1) == 1);
  struct pollfd pfd = {host_wake.read_fd, POLLIN, 0};
  assert(poll(&pfd, 1, 200) == 1);
  vt_wake_drain(host_wake.read_fd);
  const vt_video *frame = vt_app_runner_take_video(runner);
  uint64_t elapsed_ms = (vt_ipc_now() - t0) / 1000000ULL;
  assert(frame && frame->index == 1 && frame->echo_count == 1 &&
         frame->echoes[0].sequence == 7);
  assert(elapsed_ms < 200);
  /* closing while blocked in poll() must wake immediately */
  t0 = vt_ipc_now();
  vt_app_runner_close(runner);
  assert((vt_ipc_now() - t0) / 1000000ULL < 200);
  vt_wake_close(&host_wake);
}

static bool message(vt_app *a, const uint8_t *req, size_t len, uint8_t *reply,
                    size_t *reply_len) {
  (void)a;
  assert(*reply_len >= len);
  memcpy(reply, req, len);
  *reply_len = len;
  return false; /* Error payloads still belong to the caller. */
}
static unsigned deferred_stage;
static bool declared_input(vt_app *a, const char *name, uint64_t binding,
                           uint64_t sequence, const uint8_t *bytes,
                           size_t size) {
  (void)a;
  assert(!strcmp(name, "buttons") && binding == 1 && sequence == 1);
  assert(size == 2 && bytes[0] == 10 && bytes[1] == 20);
  assert(deferred_stage++ == 0);
  return true;
}
static void declared_reset(vt_app *a, const char *name, uint64_t binding) {
  (void)a;
  assert(!strcmp(name, "buttons") && binding == 1);
  assert(deferred_stage++ == 1);
}
static bool deferred_config(vt_app *a, const char *text) {
  (void)a;
  if (strcmp(text, "keyframe=1\n"))
    return false;
  pthread_mutex_lock(&lock);
  assert(deferred_stage++ == 2);
  pthread_cond_broadcast(&wake);
  pthread_mutex_unlock(&lock);
  return true;
}
static int failed_step(vt_app *a, uint64_t now, uint64_t *next) {
  (void)a;
  (void)now;
  (void)next;
  return -1;
}
static void check_failed_message(void) {
  const vt_app_ops_v1 ops = {.version = VT_APP_VERSION,
                             .open = open_app,
                             .describe = describe,
                             .step = failed_step,
                             .close = close_app,
                             .message = message};
  const vt_catalog_entry entry = {.ops = &ops};
  vt_manifest manifest;
  vt_app_runner *r = vt_app_runner_open(&entry, 1, -1, NULL, &manifest);
  assert(r);
  while (!vt_app_runner_failed(r))
    poll(NULL, 0, 1);
  uint8_t reply[64];
  size_t n = sizeof(reply);
  assert(!vt_app_runner_message(r, NULL, 0, reply, &n));
  assert(n == 0);
  vt_app_runner_close(r);
}

static bool mm_entered, mm_released, mm_reset_seen, mm_media_seen, mm_closing;
static uint64_t mm_media_lease;
static unsigned mm_camera_count;

static int mm_open(const vt_config *c, const vt_outputs *o, vt_app **a) {
  (void)c;
  (void)o;
  *a = (vt_app *)&mm_entered;
  return 0;
}

static int mm_describe(vt_app *a, vt_manifest *m) {
  (void)a;
  *m = (vt_manifest){
      .width = 16,
      .height = 16,
      .audio_rate = 48000,
      .camera = true,
      .microphone = true,
      .multi_media = true,
      .endpoint_count = 1,
      .endpoints = {{1, 1, VT_DEVICE_GAMEPAD}},
  };
  return 0;
}

static int mm_step(vt_app *a, uint64_t now, uint64_t *next) {
  (void)a;
  (void)now;
  pthread_mutex_lock(&lock);
  mm_entered = true;
  pthread_cond_broadcast(&wake);
  while (!mm_released) {
    pthread_cond_wait(&wake, &lock);
  }
  pthread_mutex_unlock(&lock);
  *next = UINT64_MAX;
  return 0;
}

static int mm_reset(vt_app *a, uint32_t seat) {
  (void)a;
  assert(seat == 1);
  pthread_mutex_lock(&lock);
  /* seat reset must run before any new-lease media queued after it */
  if (!mm_closing) {
    assert(!mm_media_seen);
  }
  mm_reset_seen = true;
  pthread_mutex_unlock(&lock);
  return 0;
}

static bool mm_media(vt_app *a, uint64_t lease, const vt_media_input *input) {
  (void)a;
  pthread_mutex_lock(&lock);
  assert(mm_reset_seen);
  if (input->endpoint == VT_MEDIA_CAMERA) {
    const uint64_t expected[] = {1, 2, 4, 5};
    assert(mm_camera_count < sizeof(expected) / sizeof(*expected));
    assert(input->data.video.index == expected[mm_camera_count++]);
    pthread_cond_broadcast(&wake);
    pthread_mutex_unlock(&lock);
    return input->data.video.index != 2;
  }
  mm_media_lease = lease;
  mm_media_seen = true;
  pthread_cond_broadcast(&wake);
  pthread_mutex_unlock(&lock);
  return true;
}

static void check_multi_media_reset_order(void) {
  const vt_app_ops_v1 ops = {.version = VT_APP_VERSION,
                             .open = mm_open,
                             .describe = mm_describe,
                             .step = mm_step,
                             .reset_seat = mm_reset,
                             .media = mm_media,
                             .close = close_app};
  const vt_catalog_entry entry = {.ops = &ops};
  vt_manifest manifest;
  vt_app_runner *r = vt_app_runner_open(&entry, 1, -1, NULL, &manifest);
  assert(r);
  pthread_mutex_lock(&lock);
  while (!mm_entered) {
    pthread_cond_wait(&wake, &lock);
  }
  pthread_mutex_unlock(&lock);
  /* queue seat reset, then claim new lease and queue mic audio while busy */
  vt_app_runner_set_seat_lease(r, 1, 10);
  vt_app_runner_set_seat_lease(r, 1, 0);
  assert(vt_app_runner_reset(r, 1));
  vt_app_runner_set_seat_lease(r, 1, 11);
  int16_t pcm[2] = {77, -77};
  vt_media_input input = {.endpoint = VT_MEDIA_MICROPHONE,
                          .seat = 1,
                          .data.audio = {.samples = pcm, .frame_count = 1}};
  assert(vt_app_runner_media(r, 11, &input));
  /* queue the whole chain before the app rejects frame 2. delta 3 depends
   * on that frame and must be skipped, then keyframe 4 restarts playback */
  uint8_t bytes[] = {0, 0, 1, 0x65};
  vt_media_input camera = {.endpoint = VT_MEDIA_CAMERA,
                           .seat = 1,
                           .data.video = {.width = 16,
                                          .height = 16,
                                          .format = VT_PIXFMT_H264,
                                          .encoded = bytes,
                                          .encoded_size = sizeof(bytes)}};
  for (unsigned i = 1; i <= 5; i++) {
    camera.data.video.index = i;
    camera.data.video.keyframe = i == 1 || i == 4;
    assert(vt_app_runner_media(r, 11, &camera));
  }
  pthread_mutex_lock(&lock);
  mm_released = true;
  pthread_cond_broadcast(&wake);
  while (!mm_media_seen || mm_camera_count < 4) {
    pthread_cond_wait(&wake, &lock);
  }
  assert(mm_reset_seen && mm_media_lease == 11);
  mm_closing = true;
  pthread_mutex_unlock(&lock);
  vt_app_runner_close(r);
}

static bool ov_entered, ov_released, ov_closing;
static bool ov_key_held;
static unsigned ov_reset_calls;
static unsigned ov_reconfig_calls;

static int ov_open(const vt_config *c, const vt_outputs *o, vt_app **app) {
  (void)c;
  (void)o;
  *app = (vt_app *)&ov_entered;
  return 0;
}

static int ov_describe(vt_app *a, vt_manifest *m) {
  (void)a;
  *m = (vt_manifest){
      .width = 16,
      .height = 16,
      .ticks_per_second = 60,
      .multi_media = true,
      .reconfigure = true,
      .endpoint_count = 1,
      .endpoints = {{.seat = 1, .endpoint = 1, .device = VT_DEVICE_KEYBOARD}},
  };
  return 0;
}

static bool ov_input(vt_app *a, const vt_input *in) {
  (void)a;
  if (in->device == VT_DEVICE_KEYBOARD && in->state.key.code == 4) {
    pthread_mutex_lock(&lock);
    ov_key_held = in->state.key.pressed;
    pthread_cond_broadcast(&wake);
    pthread_mutex_unlock(&lock);
  }
  return true;
}

static int ov_reset(vt_app *a, uint32_t seat) {
  (void)a;
  (void)seat;
  pthread_mutex_lock(&lock);
  if (!ov_closing) {
    ov_reset_calls++;
  }
  ov_key_held = false;
  pthread_mutex_unlock(&lock);
  return 0;
}

static bool ov_reconfigure(vt_app *a, const char *text) {
  (void)a;
  pthread_mutex_lock(&lock);
  ov_reconfig_calls++;
  bool ok = text && strcmp(text, "ok=1") == 0;
  pthread_cond_broadcast(&wake);
  pthread_mutex_unlock(&lock);
  return ok;
}

static int ov_step(vt_app *a, uint64_t now, uint64_t *next) {
  (void)a;
  (void)now;
  pthread_mutex_lock(&lock);
  if (!ov_entered) {
    ov_entered = true;
    pthread_cond_broadcast(&wake);
  }
  while (!ov_released) {
    pthread_cond_wait(&wake, &lock);
  }
  pthread_mutex_unlock(&lock);
  *next = UINT64_MAX;
  return 0;
}

static void check_multi_media_overflow_and_async_reconfigure(void) {
  ov_entered = ov_released = ov_closing = ov_key_held = false;
  ov_reset_calls = ov_reconfig_calls = 0;
  const vt_app_ops_v1 ops = {.version = VT_APP_VERSION,
                             .open = ov_open,
                             .describe = ov_describe,
                             .input = ov_input,
                             .reset_seat = ov_reset,
                             .reconfigure = ov_reconfigure,
                             .step = ov_step,
                             .close = close_app};
  const vt_catalog_entry entry = {.ops = &ops};
  vt_manifest manifest;
  vt_app_runner *r = vt_app_runner_open(&entry, 1, -1, NULL, &manifest);
  assert(r);
  pthread_mutex_lock(&lock);
  while (!ov_entered) {
    pthread_cond_wait(&wake, &lock);
  }
  pthread_mutex_unlock(&lock);

  /* fill all 512 normal slots while holding key 4 down */
  vt_input down = {.seat = 1,
                   .endpoint = 1,
                   .device = VT_DEVICE_KEYBOARD,
                   .sequence = 1,
                   .state.key = {.code = 4, .pressed = true}};
  assert(vt_app_runner_inputs(r, &down, 1));
  for (uint64_t seq = 2; seq <= 512; seq++) {
    vt_input press = {.seat = 1,
                      .endpoint = 1,
                      .device = VT_DEVICE_KEYBOARD,
                      .sequence = seq,
                      .state.key = {.code = 5, .pressed = true}};
    assert(vt_app_runner_inputs(r, &press, 1));
  }
  /* key-up for key 4 must still be admitted via release reserve */
  vt_input up = {.seat = 1,
                 .endpoint = 1,
                 .device = VT_DEVICE_KEYBOARD,
                 .sequence = 513,
                 .state.key = {.code = 4, .pressed = false}};
  assert(vt_app_runner_inputs(r, &up, 1));

  /* let worker drain and confirm key 4 ended released without reset_seat */
  pthread_mutex_lock(&lock);
  ov_released = true;
  pthread_cond_broadcast(&wake);
  pthread_mutex_unlock(&lock);
  /* queue async reconfigure while checking runner completion */
  bool reconfig_ok = false;
  assert(vt_app_runner_reconfigure_start(r, "ok=1"));
  while (!vt_app_runner_reconfigure_take(r, &reconfig_ok)) {
    poll(NULL, 0, 1);
  }
  assert(reconfig_ok && ov_reconfig_calls == 1);
  assert(!ov_key_held && ov_reset_calls == 0);

  /* now hold key 4 down, apply it, then pause worker inside ov_step and
   * overflow normal slots to trigger control-only reset without reset_seat */
  assert(vt_app_runner_inputs(r, &down, 1));
  pthread_mutex_lock(&lock);
  while (!ov_key_held) {
    pthread_cond_wait(&wake, &lock);
  }
  ov_entered = false;
  ov_released = false;
  pthread_mutex_unlock(&lock);
  assert(vt_app_runner_reconfigure_start(r, "bad=0"));
  pthread_mutex_lock(&lock);
  while (!ov_entered) {
    pthread_cond_wait(&wake, &lock);
  }
  pthread_mutex_unlock(&lock);
  /* worker is now blocked inside ov_step with key 4 held */
  for (uint64_t seq = 600; seq < 600 + 512; seq++) {
    vt_input press = {.seat = 1,
                      .endpoint = 1,
                      .device = VT_DEVICE_KEYBOARD,
                      .sequence = seq,
                      .state.key = {.code = 5, .pressed = true}};
    assert(vt_app_runner_inputs(r, &press, 1));
  }
  /* 513th normal press overflows and triggers multi_media control_reset */
  vt_input overflow_press = {.seat = 1,
                             .endpoint = 1,
                             .device = VT_DEVICE_KEYBOARD,
                             .sequence = 1200,
                             .state.key = {.code = 5, .pressed = true}};
  assert(!vt_app_runner_inputs(r, &overflow_press, 1));
  pthread_mutex_lock(&lock);
  ov_released = true;
  pthread_cond_broadcast(&wake);
  while (ov_key_held) {
    pthread_cond_wait(&wake, &lock);
  }
  assert(!ov_key_held && ov_reset_calls == 0);
  ov_closing = true;
  pthread_mutex_unlock(&lock);
  while (!vt_app_runner_reconfigure_take(r, &reconfig_ok)) {
    poll(NULL, 0, 1);
  }
  assert(!reconfig_ok);
  vt_app_runner_close(r);
}

int main(void) {
  alarm(10); /* bound failure if delivery ever becomes synchronous */
  const vt_app_ops_v1 ops = {.version = VT_APP_VERSION,
                             .open = open_app,
                             .describe = describe,
                             .step = step,
                             .reset_seat = reset,
                             .bind_media = bind,
                             .media = media,
                             .close = close_app,
                             .message = message,
                             .input_data = declared_input,
                             .input_reset = declared_reset,
                             .reconfigure = deferred_config};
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
  uint8_t req[] = {10, 20}, reply[64];
  size_t reply_len = sizeof(reply);
  bool message_ok = true;
  assert(vt_app_runner_message_start(runner, req, sizeof(req)));
  /* A pending control call must never make transport input or a keyframe
   * callback wait on the worker. The test's alarm catches that deadlock. */
  vt_binding_grant bgrant = {.generation = 1, .binding = 1, .lease = 1};
  assert(vt_app_runner_input_data(runner, 1, &bgrant, "buttons", 1, req,
                                  sizeof(req), 100));
  assert(vt_app_runner_input_reset(runner, "buttons", 1));
  assert(vt_app_runner_reconfigure_defer(runner, "keyframe=1\n"));
  req[0] = 99;
  assert(!vt_app_runner_message_take(runner, reply, &reply_len, &message_ok));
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
  while (!vt_app_runner_message_take(runner, reply, &reply_len, &message_ok))
    poll(NULL, 0, 1);
  assert(!message_ok && reply_len == 2 && reply[0] == 10 && reply[1] == 20);
  pthread_mutex_lock(&lock);
  while (deferred_stage < 3)
    pthread_cond_wait(&wake, &lock);
  pthread_mutex_unlock(&lock);
  assert(!vt_app_runner_reconfigure(runner, "bitrate_kbps=123\n"));
  vt_app_runner_close(runner);
  check_failed_message();
  check_wait_fd_wakeup();
  check_multi_media_reset_order();
  check_multi_media_overflow_and_async_reconfigure();
  alarm(0);
  puts("Slow app microphone delivery and wait_fd wakeup work as expected.");
  return 0;
}
