#define _POSIX_C_SOURCE 200809L

#include "host/app_runner.h"
#include "ipc/record.h"
#include "media/picture.h"
#include "platform/platform.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
  INPUT_SLOTS = 512,
  INPUT_RELEASE_RESERVE = 256,
  INPUT_TOTAL_SLOTS = INPUT_SLOTS + INPUT_RELEASE_RESERVE,
  AUDIO_SLOTS = 4,
  MIC_SLOTS = 8,
  NOTICE_SLOTS = 8,
  ENCODED_VIDEO_INIT_SLOTS = 16,
  ENCODED_VIDEO_MAX_SLOTS = 256,
  ENCODED_VIDEO_MAX_BYTES = 16 * VT_VIDEO_ENCODED_MAX
};

typedef struct {
  vt_audio block;
  int16_t samples[VT_AUDIO_FRAMES * 2];
} sound;

typedef struct app_call {
  struct app_call *next;
  bool owned;
  uint64_t lease;
  vt_media_endpoint endpoint;
  const vt_media_input *input;
  const char *reconfig_text;
  vt_reconfig_resolve reconfig_resolve;
  void *reconfig_ctx;
  uint64_t reconfig_binding;
  const uint8_t *msg_req;
  size_t msg_req_len;
  uint8_t *msg_reply;
  size_t *msg_reply_len;
  bool is_message;
  bool dispatched;
  const char *input_name;
  uint64_t input_owner;
  vt_binding_grant input_grant;
  uint64_t input_binding;
  uint64_t input_sequence;
  uint64_t input_now_ns;
  const uint8_t *input_bytes;
  size_t input_size;
  bool is_input_data;
  bool is_input_reset;
  bool is_camera_h264;
  uint32_t cam_seat;
  uint32_t cam_width;
  uint32_t cam_height;
  uint64_t cam_index, cam_pts_ns;
  bool cam_keyframe;
  bool ok;
} app_call;

typedef struct {
  void *data;
  size_t length;
  uint64_t restored_ns;
  bool load, ok;
} app_checkpoint;

typedef struct {
  vt_notice_level level;
  char message[VT_NOTICE_MAX + 1];
} app_notice;

struct vt_app_runner {
  const vt_catalog_entry *entry;
  vt_manifest_validator validate;
  vt_app *app;
  vt_manifest manifest;
  pthread_t thread;
  pthread_mutex_t lock;
  vt_cond *wake;
  vt_wake thread_wake;
  int fd;
  uint64_t generation;
  bool opened, initialized, stopping, failed;
  vt_picture video[2];
  unsigned write_picture;
  bool video_ready;
  vt_picture *encoded_video;
  vt_picture encoded_borrowed;
  size_t encoded_cap, encoded_head, encoded_count, encoded_bytes;
  size_t encoded_cur_slices;
  bool encoded_drop_until_key, encoded_overflow, encoded_input_more;
  uint64_t encoded_input_index, encoded_input_pts;
  sound audio[AUDIO_SLOTS], borrowed_audio;
  size_t audio_head, audio_count;
  vt_input inputs[INPUT_TOTAL_SLOTS];
  size_t input_count;
  uint32_t resets[VT_MAX_ENDPOINTS];
  size_t reset_count;
  uint32_t control_resets[VT_MAX_ENDPOINTS];
  size_t control_reset_count;
  uint8_t seat_held_keys[VT_MAX_ENDPOINTS][32];
  uint64_t seat_leases[VT_MAX_ENDPOINTS];
  uint64_t camera_ready_lease[VT_MAX_ENDPOINTS]; /* app thread only */
  struct {
    uint64_t lease;
    vt_media_input input;
    int16_t samples[VT_AUDIO_FRAMES * 2];
  } media_queue[MIC_SLOTS];
  size_t media_head, media_count;
  uint64_t mic_lease;
  bool mic_bind_pending;
  app_notice notices[NOTICE_SLOTS];
  size_t notice_head, notice_count;
  struct {
    uint64_t generation;
    uint64_t owner;
    vt_binding_grant grant;
    uint64_t updated_ns;
  } input_acks[VT_CATALOG_INPUTS];
  size_t input_ack_count;
  app_call *control;
  app_call *deferred_head, *deferred_tail;
  size_t deferred_count;
  app_call message_call;
  uint8_t message_request[VT_APP_MSG_MAX], message_reply[VT_APP_MSG_MAX];
  size_t message_length;
  bool message_pending, message_done;
  app_call reconfig_call;
  char *reconfig_async_text;
  bool reconfig_pending, reconfig_done;
  app_checkpoint *checkpoint;
  vt_app_thread_stats stats;
};

static void notify(const vt_app_runner *runner) { vt_wake_signal(runner->fd); }

static void wake_app(vt_app_runner *runner) {
  vt_cond_broadcast(runner->wake);
  if (runner->thread_wake.write_fd >= 0) {
    vt_wake_signal(runner->thread_wake.write_fd);
  }
}

static void trim_runner_encoded(vt_app_runner *runner) {
  if (runner->encoded_count || !runner->encoded_video) {
    return;
  }
  runner->encoded_head = 0;
  /* release idle slot buffers beyond slot 0 so peak bursts do not linger */
  for (size_t i = 1; i < runner->encoded_cap; i++) {
    free(runner->encoded_video[i].bytes);
    runner->encoded_video[i] = (vt_picture){0};
  }
  if (runner->encoded_cap > ENCODED_VIDEO_INIT_SLOTS) {
    vt_picture *shrunk = realloc(runner->encoded_video,
                                 ENCODED_VIDEO_INIT_SLOTS * sizeof(*shrunk));
    if (shrunk) {
      runner->encoded_video = shrunk;
      runner->encoded_cap = ENCODED_VIDEO_INIT_SLOTS;
    }
  }
}

static void reset_runner_encoded(vt_app_runner *runner, bool drop_until_key) {
  runner->encoded_head = 0;
  runner->encoded_count = 0;
  runner->encoded_bytes = 0;
  runner->encoded_cur_slices = 0;
  runner->encoded_input_more = false;
  runner->encoded_drop_until_key = drop_until_key;
  runner->encoded_overflow = false;
  trim_runner_encoded(runner);
}

static void rollback_runner_encoded(vt_app_runner *runner) {
  while (runner->encoded_cur_slices > 0 && runner->encoded_count > 0) {
    size_t idx = (runner->encoded_head + runner->encoded_count - 1) %
                 runner->encoded_cap;
    size_t sz = runner->encoded_video[idx].frame.encoded_size;
    runner->encoded_bytes =
        runner->encoded_bytes >= sz ? runner->encoded_bytes - sz : 0;
    runner->encoded_count--;
    runner->encoded_cur_slices--;
    runner->stats.video_replaced++;
  }
  runner->encoded_cur_slices = 0;
}

static bool grow_runner_encoded(vt_app_runner *runner) {
  if (runner->encoded_count < runner->encoded_cap) {
    return true;
  }
  if (runner->encoded_cap >= ENCODED_VIDEO_MAX_SLOTS) {
    return false;
  }
  size_t next_cap =
      runner->encoded_cap ? runner->encoded_cap * 2 : ENCODED_VIDEO_INIT_SLOTS;
  if (next_cap > ENCODED_VIDEO_MAX_SLOTS) {
    next_cap = ENCODED_VIDEO_MAX_SLOTS;
  }
  vt_picture *grown = calloc(next_cap, sizeof(*grown));
  if (!grown) {
    return false;
  }
  for (size_t i = 0; i < runner->encoded_count; i++) {
    grown[i] =
        runner->encoded_video[(runner->encoded_head + i) % runner->encoded_cap];
  }
  size_t dst = runner->encoded_count;
  for (size_t i = runner->encoded_count; i < runner->encoded_cap; i++) {
    grown[dst++] =
        runner->encoded_video[(runner->encoded_head + i) % runner->encoded_cap];
  }
  free(runner->encoded_video);
  runner->encoded_video = grown;
  runner->encoded_cap = next_cap;
  runner->encoded_head = 0;
  return true;
}

static void output_video(void *context, uint64_t generation,
                         const vt_video *frame) {
  vt_app_runner *runner = context;
  if (generation != runner->generation || !frame || !runner->manifest.width ||
      !runner->manifest.height) {
    return;
  }
  uint64_t captured = vt_ipc_now();
  bool encoded =
      frame->format == VT_PIXFMT_H264 || frame->format == VT_PIXFMT_HEVC;
  pthread_mutex_lock(&runner->lock);
  if (encoded) {
    bool first = !runner->encoded_input_more ||
                 runner->encoded_input_index != frame->index ||
                 runner->encoded_input_pts != frame->pts_ns;
    runner->encoded_input_more = frame->slice_more;
    runner->encoded_input_index = frame->index;
    runner->encoded_input_pts = frame->pts_ns;
    if (first) {
      runner->encoded_cur_slices = 0;
    }
    if (runner->encoded_drop_until_key && !(frame->keyframe && first)) {
      runner->stats.video_replaced++;
      pthread_mutex_unlock(&runner->lock);
      return;
    }
    bool over_bytes =
        frame->encoded_size > ENCODED_VIDEO_MAX_BYTES ||
        runner->encoded_bytes > ENCODED_VIDEO_MAX_BYTES - frame->encoded_size;
    bool need_reset =
        over_bytes || runner->encoded_count >= ENCODED_VIDEO_MAX_SLOTS;
    if (need_reset) {
      if (first && frame->keyframe &&
          frame->encoded_size <= ENCODED_VIDEO_MAX_BYTES) {
        /* a keyframe at the head of a full ring supersedes the old chain */
        runner->stats.video_replaced += runner->encoded_count;
        runner->encoded_head = 0;
        runner->encoded_count = 0;
        runner->encoded_bytes = 0;
        runner->encoded_cur_slices = 0;
      } else {
        bool first_overflow = !runner->encoded_drop_until_key;
        rollback_runner_encoded(runner);
        trim_runner_encoded(runner);
        runner->encoded_drop_until_key = true;
        if (first_overflow) {
          runner->encoded_overflow = true;
        }
        runner->stats.video_replaced++;
        pthread_mutex_unlock(&runner->lock);
        if (first_overflow) {
          notify(runner);
        }
        return;
      }
    }
    if (!grow_runner_encoded(runner)) {
      bool first_overflow = !runner->encoded_drop_until_key;
      rollback_runner_encoded(runner);
      trim_runner_encoded(runner);
      runner->encoded_drop_until_key = true;
      if (first_overflow) {
        runner->encoded_overflow = true;
      }
      runner->stats.video_replaced++;
      pthread_mutex_unlock(&runner->lock);
      if (first_overflow) {
        notify(runner);
      }
      return;
    }
    size_t tail =
        (runner->encoded_head + runner->encoded_count) % runner->encoded_cap;
    if (!vt_picture_copy(&runner->encoded_video[tail], frame)) {
      bool first_overflow = !runner->encoded_drop_until_key;
      rollback_runner_encoded(runner);
      trim_runner_encoded(runner);
      runner->encoded_drop_until_key = true;
      if (first_overflow) {
        runner->encoded_overflow = true;
      }
      pthread_mutex_unlock(&runner->lock);
      if (first_overflow) {
        notify(runner);
      }
      return;
    }
    runner->encoded_video[tail].frame.captured_ns = captured;
    runner->encoded_drop_until_key = false;
    runner->encoded_overflow = false;
    runner->encoded_count++;
    runner->encoded_bytes += frame->encoded_size;
    runner->encoded_cur_slices =
        frame->slice_more ? runner->encoded_cur_slices + 1 : 0;
  } else {
    vt_picture *slot = &runner->video[runner->write_picture];
    if (!vt_picture_copy(slot, frame)) {
      pthread_mutex_unlock(&runner->lock);
      return;
    }
    slot->frame.captured_ns = captured;
    if (runner->video_ready) {
      runner->stats.video_replaced++;
    }
    runner->video_ready = true;
  }
  pthread_mutex_unlock(&runner->lock);
  notify(runner);
}

static void output_audio(void *context, uint64_t generation,
                         const vt_audio *block) {
  vt_app_runner *runner = context;
  if (generation != runner->generation || !runner->manifest.audio_rate ||
      !block || !block->samples || !block->frame_count ||
      block->frame_count > VT_AUDIO_FRAMES) {
    return;
  }
  pthread_mutex_lock(&runner->lock);
  if (runner->audio_count == AUDIO_SLOTS) {
    runner->audio_head = (runner->audio_head + 1) % AUDIO_SLOTS;
    runner->audio_count--;
    runner->stats.audio_dropped++;
  }
  sound *slot =
      &runner
           ->audio[(runner->audio_head + runner->audio_count++) % AUDIO_SLOTS];
  memcpy(slot->samples, block->samples,
         block->frame_count * 2 * sizeof(*block->samples));
  slot->block = *block;
  slot->block.samples = slot->samples;
  pthread_mutex_unlock(&runner->lock);
  notify(runner);
}

static void output_notice(void *context, uint64_t generation,
                          vt_notice_level level, const char *message) {
  vt_app_runner *runner = context;
  if (generation != runner->generation || !message || !*message) {
    return;
  }
  pthread_mutex_lock(&runner->lock);
  if (runner->notice_count == NOTICE_SLOTS) {
    runner->notice_head = (runner->notice_head + 1) % NOTICE_SLOTS;
    runner->notice_count--;
  }
  app_notice *slot =
      &runner->notices[(runner->notice_head + runner->notice_count++) %
                       NOTICE_SLOTS];
  slot->level = level;
  snprintf(slot->message, sizeof(slot->message), "%s", message);
  pthread_mutex_unlock(&runner->lock);
  notify(runner);
}

static void remove_seat_inputs(vt_app_runner *runner, uint32_t seat) {
  size_t kept = 0;
  for (size_t i = 0; i < runner->input_count; i++) {
    if (runner->inputs[i].seat != seat) {
      runner->inputs[kept++] = runner->inputs[i];
    }
  }
  runner->input_count = kept;
}

static bool only_seat(const vt_app_runner *runner, uint32_t seat) {
  for (size_t i = 0; i < runner->manifest.endpoint_count; i++) {
    if (runner->manifest.endpoints[i].seat != seat) {
      return false;
    }
  }
  return true;
}

static size_t seat_slot(const vt_app_runner *runner, uint32_t seat) {
  for (size_t i = 0;
       i < runner->manifest.endpoint_count && i < VT_MAX_ENDPOINTS; i++) {
    if (runner->manifest.endpoints[i].seat == seat) {
      return i;
    }
  }
  return VT_MAX_ENDPOINTS;
}

static uint64_t seat_lease_locked(const vt_app_runner *runner, uint32_t seat) {
  size_t slot = seat_slot(runner, seat);
  return slot < VT_MAX_ENDPOINTS ? runner->seat_leases[slot] : 0;
}

/* drop queued multi-media camera and mic items for seat not matching keep */
static void purge_seat_media_locked(vt_app_runner *runner, uint32_t seat,
                                    uint64_t keep_lease) {
  app_call *prev = NULL;
  app_call *cur = runner->deferred_head;
  while (cur) {
    app_call *next = cur->next;
    if (cur->is_camera_h264 && cur->cam_seat == seat &&
        (!keep_lease || cur->lease != keep_lease)) {
      if (prev) {
        prev->next = next;
      } else {
        runner->deferred_head = next;
      }
      if (runner->deferred_tail == cur) {
        runner->deferred_tail = prev;
      }
      if (runner->deferred_count) {
        runner->deferred_count--;
      }
      if (cur->owned) {
        free(cur);
      }
    } else {
      prev = cur;
    }
    cur = next;
  }
  if (runner->manifest.multi_media && runner->media_count) {
    size_t keep = 0;
    for (size_t i = 0; i < runner->media_count; i++) {
      size_t src = (runner->media_head + i) % MIC_SLOTS;
      bool drop = runner->media_queue[src].input.seat == seat &&
                  (!keep_lease || runner->media_queue[src].lease != keep_lease);
      if (!drop) {
        size_t dst = (runner->media_head + keep) % MIC_SLOTS;
        if (dst != src) {
          runner->media_queue[dst] = runner->media_queue[src];
          runner->media_queue[dst].input.data.audio.samples =
              runner->media_queue[dst].samples;
        }
        keep++;
      }
    }
    runner->media_count = keep;
  }
}

static void add_control_reset(vt_app_runner *runner, uint32_t seat) {
  remove_seat_inputs(runner, seat);
  for (size_t i = 0; i < runner->control_reset_count; i++) {
    if (runner->control_resets[i] == seat) {
      return;
    }
  }
  if (runner->control_reset_count < VT_MAX_ENDPOINTS) {
    runner->control_resets[runner->control_reset_count++] = seat;
  }
}

static bool is_release_input(const vt_input *in) {
  switch (in->device) {
  case VT_DEVICE_KEYBOARD:
    return !in->state.key.pressed;
  case VT_DEVICE_POINTER:
    return in->state.pointer.buttons == 0 && in->state.pointer.dx == 0 &&
           in->state.pointer.dy == 0 && in->state.pointer.wheel_x == 0 &&
           in->state.pointer.wheel_y == 0;
  case VT_DEVICE_TOUCH:
    return !in->state.touch.pressed;
  case VT_DEVICE_PEN:
    return (in->state.pen.flags & VT_PEN_DOWN) == 0 &&
           in->state.pen.pressure == 0;
  case VT_DEVICE_GAMEPAD:
    return in->state.pad_buttons == 0 && in->state.pad_axes.left_x == 0 &&
           in->state.pad_axes.left_y == 0 && in->state.pad_axes.right_x == 0 &&
           in->state.pad_axes.right_y == 0 &&
           in->state.pad_axes.left_trigger == 0 &&
           in->state.pad_axes.right_trigger == 0;
  }
  return false;
}

static void add_reset(vt_app_runner *runner, uint32_t seat) {
  remove_seat_inputs(runner, seat);
  purge_seat_media_locked(runner, seat, 0);
  if (only_seat(runner, seat)) {
    runner->media_head = runner->media_count = 0;
  }
  for (size_t i = 0; i < runner->reset_count; i++) {
    if (runner->resets[i] == seat) {
      return;
    }
  }
  if (runner->reset_count < VT_MAX_ENDPOINTS) {
    runner->resets[runner->reset_count++] = seat;
  }
}

static void close_app(vt_app_runner *runner) {
  if (runner->app) {
    if (runner->opened) {
      for (size_t i = 0;
           i < runner->manifest.endpoint_count && i < VT_MAX_ENDPOINTS; i++) {
        uint32_t seat = runner->manifest.endpoints[i].seat;
        size_t j = 0;
        while (j < i && runner->manifest.endpoints[j].seat != seat) {
          j++;
        }
        if (j == i) {
          runner->entry->ops->reset_seat(runner->app, seat);
        }
      }
    }
    runner->entry->ops->close(runner->app);
  }
}

static bool run_control(vt_app_runner *runner, app_call *call) {
  const vt_app_ops_v1 *ops = runner->entry->ops;
  if (call->is_input_data) {
    return ops->input_data &&
           ops->input_data(runner->app, call->input_name, call->input_binding,
                           call->input_sequence, call->input_bytes,
                           call->input_size);
  }
  if (call->is_input_reset) {
    if (ops->input_reset) {
      ops->input_reset(runner->app, call->input_name, call->input_binding);
    }
    return true;
  }
  if (call->is_camera_h264) {
    /* admission to the deferred queue can succeed before the app or IPC
     * adapter rejects a reference frame. wait for the next keyframe then */
    size_t slot =
        runner->manifest.multi_media ? seat_slot(runner, call->cam_seat) : 0;
    if (slot >= VT_MAX_ENDPOINTS ||
        (!call->cam_keyframe &&
         runner->camera_ready_lease[slot] != call->lease)) {
      return false;
    }
    vt_media_input media = {
        .endpoint = VT_MEDIA_CAMERA,
        .seat = call->cam_seat,
        .data.video =
            {
                .index = call->cam_index,
                .width = call->cam_width,
                .height = call->cam_height,
                .pts_ns = call->cam_pts_ns,
                .format = VT_PIXFMT_H264,
                .encoded = call->input_bytes,
                .encoded_size = call->input_size,
                .keyframe = call->cam_keyframe,
            },
    };
    bool accepted = ops->media && ops->media(runner->app, call->lease, &media);
    runner->camera_ready_lease[slot] = accepted ? call->lease : 0;
    return accepted;
  }
  if (call->is_message) {
    call->dispatched = true;
    if (!ops->message) {
      if (call->msg_reply_len) {
        *call->msg_reply_len = 0;
      }
      return false;
    }
    return ops->message(runner->app, call->msg_req, call->msg_req_len,
                        call->msg_reply, call->msg_reply_len);
  }
  if (call->reconfig_resolve) {
    char resolved[96];
    if (!call->reconfig_resolve(call->reconfig_ctx, runner->generation,
                                call->reconfig_binding, resolved,
                                sizeof(resolved))) {
      return false;
    }
    return ops->reconfigure && ops->reconfigure(runner->app, resolved);
  }
  if (call->reconfig_text) {
    return ops->reconfigure &&
           ops->reconfigure(runner->app, call->reconfig_text);
  }
  return call->input
             ? ops->media(runner->app, call->lease, call->input)
             : ops->bind_media(runner->app, call->endpoint, call->lease) == 0;
}

static bool flush_resets_locked(vt_app_runner *runner, bool *did_reset) {
  const vt_app_ops_v1 *ops = runner->entry->ops;
  bool ok = true;
  while (ok && runner->reset_count) {
    size_t reset_count = runner->reset_count;
    uint32_t resets[VT_MAX_ENDPOINTS];
    memcpy(resets, runner->resets, reset_count * sizeof(*resets));
    runner->reset_count = 0;
    for (size_t i = 0; i < reset_count; i++) {
      size_t slot = seat_slot(runner, resets[i]);
      if (slot < VT_MAX_ENDPOINTS) {
        memset(runner->seat_held_keys[slot], 0,
               sizeof(runner->seat_held_keys[slot]));
      }
    }
    *did_reset = true;
    pthread_mutex_unlock(&runner->lock);
    for (size_t i = 0; ok && i < reset_count; i++) {
      ok = ops->reset_seat(runner->app, resets[i]) == 0;
    }
    pthread_mutex_lock(&runner->lock);
  }
  return ok;
}

static bool flush_control_resets_locked(vt_app_runner *runner,
                                        bool *did_reset) {
  const vt_app_ops_v1 *ops = runner->entry->ops;
  bool ok = true;
  while (ok && runner->control_reset_count) {
    size_t count = runner->control_reset_count;
    uint32_t seats[VT_MAX_ENDPOINTS];
    uint8_t held[VT_MAX_ENDPOINTS][32];
    memcpy(seats, runner->control_resets, count * sizeof(*seats));
    runner->control_reset_count = 0;
    for (size_t i = 0; i < count; i++) {
      size_t slot = seat_slot(runner, seats[i]);
      if (slot < VT_MAX_ENDPOINTS) {
        memcpy(held[i], runner->seat_held_keys[slot], sizeof(held[i]));
        memset(runner->seat_held_keys[slot], 0, sizeof(held[i]));
      } else {
        memset(held[i], 0, sizeof(held[i]));
      }
    }
    *did_reset = true;
    pthread_mutex_unlock(&runner->lock);
    for (size_t s = 0; ok && s < count; s++) {
      for (size_t i = 0; ok && i < runner->manifest.endpoint_count; i++) {
        const vt_endpoint *ep = &runner->manifest.endpoints[i];
        if (ep->seat != seats[s]) {
          continue;
        }
        if (ep->device == VT_DEVICE_KEYBOARD) {
          for (size_t code = 0; ok && code < 256u; code++) {
            if (held[s][code / 8u] & (1u << (code % 8u))) {
              vt_input up = {
                  .seat = ep->seat,
                  .endpoint = ep->endpoint,
                  .device = VT_DEVICE_KEYBOARD,
                  .state.key = {.code = (uint8_t)code, .pressed = false},
              };
              ok = ops->input(runner->app, &up);
            }
          }
        } else {
          vt_input neutral = {
              .seat = ep->seat,
              .endpoint = ep->endpoint,
              .device = ep->device,
          };
          ok = ops->input(runner->app, &neutral);
        }
      }
    }
    pthread_mutex_lock(&runner->lock);
  }
  return ok;
}

static void *run_app(void *opaque) {
  vt_thread_set_interactive();
  vt_app_runner *runner = opaque;
  const vt_app_ops_v1 *ops = runner->entry->ops;
  vt_outputs outputs = {runner, output_video, output_audio, runner->generation,
                        output_notice};
  if (ops->open(&runner->entry->config, &outputs, &runner->app) != 0) {
    runner->app = NULL;
  }
  bool ok =
      runner->app && ops->describe(runner->app, &runner->manifest) == 0 &&
      (!runner->validate || runner->validate(runner->entry, &runner->manifest));
  pthread_mutex_lock(&runner->lock);
  runner->opened = ok;
  runner->initialized = true;
  vt_cond_broadcast(runner->wake);
  uint64_t deadline = 0;
  bool fd_ready = false;
  while (ok && !runner->stopping) {
    uint64_t now = vt_ipc_now();
    int app_fd = ops->wait_fd ? ops->wait_fd(runner->app) : -1;
    if (!fd_ready && !runner->reset_count && !runner->control_reset_count &&
        !runner->input_count && !runner->control && !runner->deferred_head &&
        !runner->checkpoint && !runner->media_count &&
        !runner->mic_bind_pending && now < deadline) {
      if (app_fd >= 0 && runner->thread_wake.read_fd >= 0) {
        vt_wake_drain(runner->thread_wake.read_fd);
        pthread_mutex_unlock(&runner->lock);
        int timeout_ms = -1;
        if (deadline != UINT64_MAX) {
          uint64_t rem_ns = deadline - now;
          uint64_t rem_ms = (rem_ns + 999999ULL) / 1000000ULL;
          timeout_ms = rem_ms > (uint64_t)INT_MAX ? INT_MAX : (int)rem_ms;
        }
        struct pollfd pfds[2] = {
            {runner->thread_wake.read_fd, POLLIN, 0},
            {app_fd, POLLIN, 0},
        };
        int ready = poll(pfds, 2, timeout_ms);
        pthread_mutex_lock(&runner->lock);
        if (ready > 0 &&
            (pfds[1].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
          fd_ready = true;
        }
      } else if (deadline == UINT64_MAX) {
        vt_cond_wait(runner->wake, &runner->lock);
      } else {
        vt_cond_timedwait_monotonic(runner->wake, &runner->lock, deadline, now);
      }
      continue;
    }
    bool woke_fd = fd_ready;
    fd_ready = false;
    bool reset_sent = false;
    ok = flush_resets_locked(runner, &reset_sent);
    if (ok && runner->mic_bind_pending) {
      uint64_t lease = runner->mic_lease;
      runner->mic_bind_pending = false;
      pthread_mutex_unlock(&runner->lock);
      ok = ops->bind_media(runner->app, VT_MEDIA_MICROPHONE, lease) == 0;
      pthread_mutex_lock(&runner->lock);
    }
    bool media_sent = false;
    size_t queued_count = runner->media_count;
    while (ok && queued_count-- && runner->media_count &&
           !runner->mic_bind_pending && !runner->reset_count) {
      size_t index = runner->media_head;
      uint64_t mlease = runner->media_queue[index].lease;
      vt_media_input input = runner->media_queue[index].input;
      int16_t samples[VT_AUDIO_FRAMES * 2];
      memcpy(samples, runner->media_queue[index].samples,
             input.data.audio.frame_count * 2 * sizeof(int16_t));
      input.data.audio.samples = samples;
      bool stale = runner->manifest.multi_media &&
                   (!mlease || mlease != seat_lease_locked(runner, input.seat));
      app_call queued = {.lease = mlease, .input = &input};
      runner->media_head = (index + 1) % MIC_SLOTS;
      runner->media_count--;
      if (stale) {
        continue;
      }
      media_sent = true;
      pthread_mutex_unlock(&runner->lock);
      run_control(runner, &queued);
      pthread_mutex_lock(&runner->lock);
    }
    if (ok && runner->reset_count) {
      ok = flush_resets_locked(runner, &reset_sent);
    }
    if (ok && runner->control_reset_count) {
      ok = flush_control_resets_locked(runner, &reset_sent);
    }
    size_t input_count = runner->input_count;
    vt_input inputs[INPUT_TOTAL_SLOTS];
    memcpy(inputs, runner->inputs, input_count * sizeof(*inputs));
    runner->input_count = 0;
    app_call *call = runner->control;
    if (runner->deferred_head) {
      call = runner->deferred_head;
      runner->deferred_head = call->next;
      if (!runner->deferred_head)
        runner->deferred_tail = NULL;
      runner->deferred_count--;
    }
    app_checkpoint *checkpoint = runner->checkpoint;
    pthread_mutex_unlock(&runner->lock);

    for (size_t i = 0; ok && i < input_count; i++) {
      ok = ops->input(runner->app, &inputs[i]);
      if (ok && inputs[i].device == VT_DEVICE_KEYBOARD) {
        size_t slot = seat_slot(runner, inputs[i].seat);
        if (slot < VT_MAX_ENDPOINTS) {
          uint8_t code = inputs[i].state.key.code;
          if (inputs[i].state.key.pressed) {
            runner->seat_held_keys[slot][code / 8u] |=
                (uint8_t)(1u << (code % 8u));
          } else {
            runner->seat_held_keys[slot][code / 8u] &=
                (uint8_t)~(1u << (code % 8u));
          }
        }
      }
    }
    bool call_stale = false;
    if (call && call->is_camera_h264) {
      pthread_mutex_lock(&runner->lock);
      call_stale =
          runner->manifest.multi_media
              ? (!call->lease ||
                 call->lease != seat_lease_locked(runner, call->cam_seat))
              : !call->lease;
      pthread_mutex_unlock(&runner->lock);
    }
    bool control_ok = ok && call && !call_stale && run_control(runner, call);
    if (call && (call->reconfig_text || call->reconfig_resolve) &&
        runner->entry->config.streams) {
      notify(runner);
    }
    if (checkpoint) {
      if (ok && checkpoint->load) {
        checkpoint->ok =
            ops->restore(runner->app, checkpoint->data, checkpoint->length);
      } else if (ok) {
        checkpoint->data = ops->snapshot(runner->app, &checkpoint->length);
        checkpoint->ok = checkpoint->data != NULL;
      }
      pthread_mutex_lock(&runner->lock);
      if (checkpoint->ok && checkpoint->load) {
        checkpoint->restored_ns = vt_ipc_now();
        runner->video_ready = false;
        reset_runner_encoded(runner, true);
        runner->audio_head = runner->audio_count = 0;
      }
      runner->checkpoint = NULL;
      vt_cond_broadcast(runner->wake);
      pthread_mutex_unlock(&runner->lock);
    }
    now = vt_ipc_now();
    bool step = ok && (woke_fd || now >= deadline ||
                       ((app_fd >= 0 || deadline == UINT64_MAX) &&
                        (input_count || reset_sent || call || media_sent)));
    uint64_t step_ns = 0, late = 0;
    if (step) {
      late = deadline && now >= deadline ? now - deadline : 0;
      ok = ops->step(runner->app, now, &deadline) == 0;
      if (runner->entry->config.streams) {
        notify(runner);
      }
      step_ns = vt_ipc_now() - now;
    }

    pthread_mutex_lock(&runner->lock);
    if (call) {
      call->ok = control_ok;
      if (call->is_input_data && control_ok && call->input_owner &&
          call->input_grant.lease) {
        size_t slot = runner->input_ack_count;
        for (size_t i = 0; i < runner->input_ack_count; i++) {
          if (runner->input_acks[i].owner == call->input_owner &&
              runner->input_acks[i].grant.binding ==
                  call->input_grant.binding &&
              runner->input_acks[i].grant.lease == call->input_grant.lease) {
            slot = i;
            break;
          }
        }
        if (slot < VT_CATALOG_INPUTS) {
          if (slot == runner->input_ack_count) {
            runner->input_ack_count++;
            runner->input_acks[slot].updated_ns = call->input_now_ns;
          } else if (call->input_now_ns > runner->input_acks[slot].updated_ns) {
            runner->input_acks[slot].updated_ns = call->input_now_ns;
          }
          runner->input_acks[slot].generation = runner->generation;
          runner->input_acks[slot].owner = call->input_owner;
          runner->input_acks[slot].grant = call->input_grant;
          notify(runner);
        }
      }
      if (call == &runner->message_call) {
        runner->message_done = true;
        notify(runner);
      }
      if (call == &runner->reconfig_call) {
        runner->reconfig_done = true;
        notify(runner);
      }
      if (runner->control == call)
        runner->control = NULL;
      if (call->owned)
        free(call);
      vt_cond_broadcast(runner->wake);
    }
    if (step) {
      runner->stats.steps++;
      runner->stats.step_ns += step_ns;
      if (late > runner->stats.late_ns_max) {
        runner->stats.late_ns_max = late;
      }
    }
  }
  runner->failed = !ok;
  runner->control = NULL;
  runner->checkpoint = NULL;
  vt_cond_broadcast(runner->wake);
  pthread_mutex_unlock(&runner->lock);
  notify(runner);
  close_app(runner);
  return NULL;
}

vt_app_runner *vt_app_runner_open_ex(const vt_catalog_entry *entry,
                                     uint64_t generation, int wake_fd,
                                     vt_manifest_validator validate,
                                     vt_manifest *manifest, char *err,
                                     size_t err_cap) {
  if (err && err_cap) {
    err[0] = '\0';
  }
  vt_app_runner *runner = calloc(1, sizeof(*runner));
  if (!runner) {
    return NULL;
  }
  runner->entry = entry;
  runner->validate = validate;
  runner->generation = generation;
  runner->fd = wake_fd;
  runner->thread_wake.read_fd = runner->thread_wake.write_fd = -1;
  if (pthread_mutex_init(&runner->lock, NULL) != 0) {
    free(runner);
    return NULL;
  }
  runner->wake = vt_cond_create();
  if (!runner->wake) {
    pthread_mutex_destroy(&runner->lock);
    free(runner);
    return NULL;
  }
  if (entry->ops->wait_fd && !vt_wake_open(&runner->thread_wake)) {
    vt_cond_destroy(runner->wake);
    pthread_mutex_destroy(&runner->lock);
    free(runner);
    return NULL;
  }
  if (pthread_create(&runner->thread, NULL, run_app, runner) != 0) {
    vt_wake_close(&runner->thread_wake);
    vt_cond_destroy(runner->wake);
    pthread_mutex_destroy(&runner->lock);
    free(runner);
    return NULL;
  }
  pthread_mutex_lock(&runner->lock);
  while (!runner->initialized) {
    vt_cond_wait(runner->wake, &runner->lock);
  }
  bool opened = runner->opened;
  *manifest = runner->manifest;
  pthread_mutex_unlock(&runner->lock);
  if (!opened) {
    if (err && err_cap) {
      vt_notice_level level;
      char message[VT_NOTICE_MAX + 1];
      while (
          vt_app_runner_take_notice(runner, &level, message, sizeof(message))) {
        if (level == VT_NOTICE_ERROR && message[0]) {
          snprintf(err, err_cap, "%s", message);
        }
      }
    }
    vt_app_runner_close(runner);
    return NULL;
  }
  return runner;
}

vt_app_runner *vt_app_runner_open(const vt_catalog_entry *entry,
                                  uint64_t generation, int wake_fd,
                                  vt_manifest_validator validate,
                                  vt_manifest *manifest) {
  return vt_app_runner_open_ex(entry, generation, wake_fd, validate, manifest,
                               NULL, 0);
}

void vt_app_runner_close(vt_app_runner *runner) {
  vt_app_runner_close_notices(runner, NULL, NULL);
}

void vt_app_runner_close_notices(vt_app_runner *runner,
                                 void (*receive)(void *, vt_notice_level,
                                                 const char *),
                                 void *context) {
  if (!runner) {
    return;
  }
  pthread_mutex_lock(&runner->lock);
  runner->stopping = true;
  wake_app(runner);
  pthread_mutex_unlock(&runner->lock);
  pthread_join(runner->thread, NULL);
  if (receive) {
    vt_notice_level level;
    char message[VT_NOTICE_MAX + 1];
    while (vt_app_runner_take_notice(runner, &level, message, sizeof(message)))
      receive(context, level, message);
  }
  vt_wake_close(&runner->thread_wake);
  vt_cond_destroy(runner->wake);
  pthread_mutex_destroy(&runner->lock);
  free(runner->video[0].bytes);
  free(runner->video[1].bytes);
  for (size_t i = 0; i < runner->encoded_cap; i++) {
    free(runner->encoded_video[i].bytes);
  }
  free(runner->encoded_video);
  free(runner->encoded_borrowed.bytes);
  free(runner->reconfig_async_text);
  while (runner->deferred_head) {
    app_call *next = runner->deferred_head->next;
    free(runner->deferred_head);
    runner->deferred_head = next;
  }
  free(runner);
}

bool vt_app_runner_failed(vt_app_runner *runner) {
  pthread_mutex_lock(&runner->lock);
  bool failed = runner->failed;
  pthread_mutex_unlock(&runner->lock);
  return failed;
}

bool vt_app_runner_inputs(vt_app_runner *runner, const vt_input *inputs,
                          size_t count) {
  bool release_only = count > 0;
  for (size_t i = 0; i < count && release_only; i++) {
    release_only = is_release_input(&inputs[i]);
  }
  size_t limit = release_only ? INPUT_TOTAL_SLOTS : INPUT_SLOTS;
  pthread_mutex_lock(&runner->lock);
  bool accepted = !runner->failed && runner->input_count < limit &&
                  count <= limit - runner->input_count;
  if (accepted) {
    memcpy(runner->inputs + runner->input_count, inputs,
           count * sizeof(*inputs));
    runner->input_count += count;
  } else if (!runner->failed) {
    runner->stats.input_dropped += count;
    if (!runner->manifest.multi_media) {
      add_reset(runner, inputs[0].seat);
    } else {
      add_control_reset(runner, inputs[0].seat);
    }
  }
  wake_app(runner);
  pthread_mutex_unlock(&runner->lock);
  return accepted;
}

bool vt_app_runner_reset(vt_app_runner *runner, uint32_t seat) {
  pthread_mutex_lock(&runner->lock);
  bool up = !runner->failed;
  if (up) {
    add_reset(runner, seat);
    wake_app(runner);
  }
  pthread_mutex_unlock(&runner->lock);
  return up;
}

void vt_app_runner_set_seat_lease(vt_app_runner *runner, uint32_t seat,
                                  uint64_t lease) {
  if (!runner || !seat) {
    return;
  }
  pthread_mutex_lock(&runner->lock);
  size_t slot = seat_slot(runner, seat);
  if (slot < VT_MAX_ENDPOINTS) {
    runner->seat_leases[slot] = lease;
  }
  purge_seat_media_locked(runner, seat, lease);
  pthread_mutex_unlock(&runner->lock);
}

static bool call_app(vt_app_runner *runner, app_call *call) {
  pthread_mutex_lock(&runner->lock);
  while (runner->control && !runner->failed && !runner->stopping) {
    vt_cond_wait(runner->wake, &runner->lock);
  }
  if (!runner->failed && !runner->stopping) {
    runner->control = call;
    wake_app(runner);
    while (runner->control == call && !runner->failed && !runner->stopping) {
      vt_cond_wait(runner->wake, &runner->lock);
    }
    if (runner->control == call) {
      runner->control = NULL;
    }
  }
  pthread_mutex_unlock(&runner->lock);
  return call->ok;
}

/* Own all arguments until the worker finishes; transport callbacks never wait
 * for the app's control slot. Keep admission bounded for a stalled helper. */
static bool defer_app(vt_app_runner *r, app_call call) {
  const char *text = call.input_name ? call.input_name : call.reconfig_text;
  size_t n = text ? strlen(text) + 1 : 0;
  app_call *queued = malloc(sizeof(*queued) + n + call.input_size);
  if (!queued)
    return false;
  *queued = call;
  queued->owned = true;
  queued->next = NULL;
  char *copy = (char *)(queued + 1);
  if (text) {
    memcpy(copy, text, n);
    if (call.input_name)
      queued->input_name = copy;
    else
      queued->reconfig_text = copy;
  }
  if (call.input_size) {
    memcpy(copy + n, call.input_bytes, call.input_size);
    queued->input_bytes = (const uint8_t *)copy + n;
  }
  pthread_mutex_lock(&r->lock);
  /* Reserve room for lease-revocation resets after data admission fills up. */
  size_t limit = call.is_input_reset ? INPUT_SLOTS * 2 : INPUT_SLOTS;
  bool lease_ok =
      !call.is_camera_h264 ||
      (r->manifest.multi_media
           ? (call.lease && call.lease == seat_lease_locked(r, call.cam_seat))
           : call.lease != 0);
  bool ok = !r->failed && !r->stopping && lease_ok && r->deferred_count < limit;
  if (ok) {
    if (r->deferred_tail)
      r->deferred_tail->next = queued;
    else
      r->deferred_head = queued;
    r->deferred_tail = queued;
    r->deferred_count++;
    wake_app(r);
  }
  pthread_mutex_unlock(&r->lock);
  if (!ok)
    free(queued);
  return ok;
}

bool vt_app_runner_reconfigure(vt_app_runner *runner, const char *config_text) {
  if (!runner || !config_text) {
    return false;
  }
  app_call call = {.reconfig_text = config_text};
  return call_app(runner, &call);
}

bool vt_app_runner_reconfigure_start(vt_app_runner *r,
                                     const char *config_text) {
  if (!r || !config_text) {
    return false;
  }
  size_t len = strlen(config_text);
  char *copy = malloc(len + 1);
  if (!copy) {
    return false;
  }
  memcpy(copy, config_text, len + 1);
  pthread_mutex_lock(&r->lock);
  bool ready = !r->failed && !r->stopping && !r->control &&
               !r->message_pending && !r->reconfig_pending;
  if (ready) {
    free(r->reconfig_async_text);
    r->reconfig_async_text = copy;
    r->reconfig_call = (app_call){.reconfig_text = r->reconfig_async_text};
    r->reconfig_pending = true;
    r->reconfig_done = false;
    r->control = &r->reconfig_call;
    wake_app(r);
  }
  pthread_mutex_unlock(&r->lock);
  if (!ready) {
    free(copy);
  }
  return ready;
}

bool vt_app_runner_reconfigure_take(vt_app_runner *r, bool *ok) {
  if (!r || !ok) {
    return false;
  }
  pthread_mutex_lock(&r->lock);
  bool done = r->reconfig_pending && (r->reconfig_done || r->failed);
  if (done) {
    *ok = r->reconfig_call.ok && !r->failed;
    r->reconfig_pending = r->reconfig_done = false;
    free(r->reconfig_async_text);
    r->reconfig_async_text = NULL;
  }
  pthread_mutex_unlock(&r->lock);
  return done;
}

bool vt_app_runner_reconfigure_defer(vt_app_runner *runner, const char *text) {
  if (!runner || !text)
    return false;
  return defer_app(runner, (app_call){.reconfig_text = text});
}

bool vt_app_runner_reconfigure_defer_resolved(vt_app_runner *runner,
                                              uint64_t binding,
                                              vt_reconfig_resolve resolve,
                                              void *context) {
  if (!runner || !binding || !resolve)
    return false;
  return defer_app(runner, (app_call){.reconfig_resolve = resolve,
                                      .reconfig_ctx = context,
                                      .reconfig_binding = binding});
}

bool vt_app_runner_message(vt_app_runner *runner, const uint8_t *request,
                           size_t request_len, uint8_t *reply,
                           size_t *reply_len) {
  if (!runner || request_len > VT_APP_MSG_MAX || (request_len && !request) ||
      (reply_len && *reply_len && !reply)) {
    if (reply_len) {
      *reply_len = 0;
    }
    return false;
  }
  app_call call = {
      .msg_req = request,
      .msg_req_len = request_len,
      .msg_reply = reply,
      .msg_reply_len = reply_len,
      .is_message = true,
  };
  bool ok = call_app(runner, &call);
  if (reply_len && (!call.dispatched || *reply_len > VT_APP_MSG_MAX)) {
    *reply_len = 0;
  }
  return ok;
}

bool vt_app_runner_message_start(vt_app_runner *r, const uint8_t *req,
                                 size_t len) {
  if (!r || len > VT_APP_MSG_MAX || (len && !req))
    return false;
  pthread_mutex_lock(&r->lock);
  bool ready = !r->failed && !r->stopping && !r->control &&
               !r->message_pending && !r->reconfig_pending;
  if (ready) {
    if (len)
      memcpy(r->message_request, req, len);
    memset(r->message_reply, 0, sizeof(r->message_reply));
    r->message_length = sizeof(r->message_reply);
    r->message_call = (app_call){.is_message = true,
                                 .msg_req = r->message_request,
                                 .msg_req_len = len,
                                 .msg_reply = r->message_reply,
                                 .msg_reply_len = &r->message_length};
    r->message_pending = true;
    r->message_done = false;
    r->control = &r->message_call;
    wake_app(r);
  }
  pthread_mutex_unlock(&r->lock);
  return ready;
}
bool vt_app_runner_message_take(vt_app_runner *r, uint8_t *reply, size_t *len,
                                bool *ok) {
  if (!r || !len || !ok || (*len && !reply))
    return false;
  pthread_mutex_lock(&r->lock);
  bool done = r->message_pending && (r->message_done || r->failed);
  if (done) {
    size_t n = r->message_call.dispatched ? r->message_length : 0;
    if (n > *len || n > VT_APP_MSG_MAX)
      n = 0;
    if (n)
      memcpy(reply, r->message_reply, n);
    *len = n;
    *ok = r->message_call.ok;
    r->message_pending = r->message_done = false;
  }
  pthread_mutex_unlock(&r->lock);
  return done;
}

bool vt_app_runner_input_data(vt_app_runner *runner, uint64_t owner,
                              const vt_binding_grant *grant, const char *name,
                              uint64_t sequence, const uint8_t *data,
                              size_t size, uint64_t now_ns) {
  if (!runner || !owner || !grant || !grant->binding || !grant->lease ||
      !name || !*name || !sequence || size > VT_INPUT_DATA_MAX ||
      (size && !data)) {
    return false;
  }
  app_call call = {
      .input_name = name,
      .input_owner = owner,
      .input_grant = *grant,
      .input_binding = grant->binding,
      .input_sequence = sequence,
      .input_now_ns = now_ns,
      .input_bytes = data,
      .input_size = size,
      .is_input_data = true,
  };
  return defer_app(runner, call);
}

bool vt_app_runner_take_input_ack(vt_app_runner *runner, uint64_t *generation,
                                  uint64_t *owner, vt_binding_grant *grant,
                                  uint64_t *updated_ns) {
  if (!runner || !generation || !owner || !grant || !updated_ns) {
    return false;
  }
  pthread_mutex_lock(&runner->lock);
  if (!runner->input_ack_count) {
    pthread_mutex_unlock(&runner->lock);
    return false;
  }
  *generation = runner->input_acks[0].generation;
  *owner = runner->input_acks[0].owner;
  *grant = runner->input_acks[0].grant;
  *updated_ns = runner->input_acks[0].updated_ns;
  runner->input_ack_count--;
  if (runner->input_ack_count) {
    memmove(&runner->input_acks[0], &runner->input_acks[1],
            runner->input_ack_count * sizeof(runner->input_acks[0]));
  }
  pthread_mutex_unlock(&runner->lock);
  return true;
}

bool vt_app_runner_input_reset(vt_app_runner *runner, const char *name,
                               uint64_t binding) {
  if (!runner || !name || !*name || !binding) {
    return false;
  }
  app_call call = {
      .input_name = name,
      .input_binding = binding,
      .is_input_reset = true,
  };
  return defer_app(runner, call);
}

bool vt_app_runner_take_notice(vt_app_runner *runner, vt_notice_level *level,
                               char *message, size_t capacity) {
  if (!runner || !level || !message || capacity < 2) {
    return false;
  }
  pthread_mutex_lock(&runner->lock);
  if (!runner->notice_count) {
    pthread_mutex_unlock(&runner->lock);
    return false;
  }
  app_notice *slot = &runner->notices[runner->notice_head];
  *level = slot->level;
  snprintf(message, capacity, "%s", slot->message);
  runner->notice_head = (runner->notice_head + 1) % NOTICE_SLOTS;
  runner->notice_count--;
  pthread_mutex_unlock(&runner->lock);
  return true;
}

bool vt_app_runner_bind_media(vt_app_runner *runner, vt_media_endpoint endpoint,
                              uint64_t lease) {
  if (endpoint != VT_MEDIA_MICROPHONE) {
    return call_app(runner, &(app_call){.endpoint = endpoint, .lease = lease});
  }
  pthread_mutex_lock(&runner->lock);
  runner->media_head = runner->media_count = 0;
  runner->mic_lease = lease;
  runner->mic_bind_pending = true;
  bool ok = !runner->failed && !runner->stopping;
  wake_app(runner);
  pthread_mutex_unlock(&runner->lock);
  return ok;
}

bool vt_app_runner_media(vt_app_runner *runner, uint64_t lease,
                         const vt_media_input *input) {
  if (input && input->endpoint == VT_MEDIA_CAMERA &&
      input->data.video.format == VT_PIXFMT_H264) {
    const vt_video *v = &input->data.video;
    if (!lease || !v->encoded || !v->encoded_size ||
        v->encoded_size > VT_VIDEO_ENCODED_MAX || !v->width || !v->height ||
        v->width > VT_VIDEO_MAX_WIDTH || v->height > VT_VIDEO_MAX_HEIGHT ||
        v->width > VT_VIDEO_MAX_PIXELS / v->height) {
      return false;
    }
    return defer_app(runner, (app_call){
                                 .lease = lease,
                                 .input_bytes = v->encoded,
                                 .input_size = v->encoded_size,
                                 .is_camera_h264 = true,
                                 .cam_seat = input->seat,
                                 .cam_index = v->index,
                                 .cam_width = v->width,
                                 .cam_height = v->height,
                                 .cam_pts_ns = v->pts_ns,
                                 .cam_keyframe = v->keyframe,
                             });
  }
  if (input && input->endpoint != VT_MEDIA_MICROPHONE) {
    return call_app(runner, &(app_call){.lease = lease, .input = input});
  }
  if (!input || !input->data.audio.samples || !input->data.audio.frame_count ||
      input->data.audio.frame_count > VT_AUDIO_FRAMES) {
    return false;
  }
  pthread_mutex_lock(&runner->lock);
  bool lease_ok =
      lease && (runner->manifest.multi_media
                    ? lease == seat_lease_locked(runner, input->seat)
                    : lease == runner->mic_lease);
  bool ok = !runner->failed && !runner->stopping && lease_ok &&
            runner->media_count < MIC_SLOTS;
  if (ok) {
    size_t i = (runner->media_head + runner->media_count++) % MIC_SLOTS;
    runner->media_queue[i].lease = lease;
    runner->media_queue[i].input = *input;
    memcpy(runner->media_queue[i].samples, input->data.audio.samples,
           input->data.audio.frame_count * 2 * sizeof(int16_t));
    runner->media_queue[i].input.data.audio.samples =
        runner->media_queue[i].samples;
    wake_app(runner);
  }
  pthread_mutex_unlock(&runner->lock);
  return ok;
}

bool vt_app_runner_checkpoint(vt_app_runner *runner, void **data,
                              size_t *length, bool load,
                              uint64_t *restored_ns) {
  app_checkpoint checkpoint = {.data = *data, .length = *length, .load = load};
  pthread_mutex_lock(&runner->lock);
  while (runner->checkpoint && !runner->failed && !runner->stopping) {
    vt_cond_wait(runner->wake, &runner->lock);
  }
  if (!runner->failed && !runner->stopping) {
    runner->checkpoint = &checkpoint;
    wake_app(runner);
    while (runner->checkpoint == &checkpoint && !runner->failed &&
           !runner->stopping) {
      vt_cond_wait(runner->wake, &runner->lock);
    }
    if (runner->checkpoint == &checkpoint) {
      runner->checkpoint = NULL;
    }
  }
  pthread_mutex_unlock(&runner->lock);
  *data = checkpoint.data;
  *length = checkpoint.length;
  if (restored_ns) {
    *restored_ns = checkpoint.restored_ns;
  }
  return checkpoint.ok;
}

const vt_video *vt_app_runner_take_video(vt_app_runner *runner) {
  const vt_video *frame = NULL;
  pthread_mutex_lock(&runner->lock);
  if (runner->encoded_count) {
    vt_picture tmp = runner->encoded_borrowed;
    runner->encoded_borrowed = runner->encoded_video[runner->encoded_head];
    runner->encoded_video[runner->encoded_head] = tmp;
    size_t sz = runner->encoded_borrowed.frame.encoded_size;
    runner->encoded_bytes =
        runner->encoded_bytes >= sz ? runner->encoded_bytes - sz : 0;
    runner->encoded_head = (runner->encoded_head + 1) % runner->encoded_cap;
    runner->encoded_count--;
    if (runner->encoded_cur_slices > runner->encoded_count) {
      runner->encoded_cur_slices = runner->encoded_count;
    }
    trim_runner_encoded(runner);
    frame = &runner->encoded_borrowed.frame;
  } else if (runner->video_ready) {
    frame = &runner->video[runner->write_picture].frame;
    runner->write_picture ^= 1;
    runner->video_ready = false;
  }
  pthread_mutex_unlock(&runner->lock);
  return frame;
}

bool vt_app_runner_take_encoded_overflow(vt_app_runner *runner) {
  if (!runner) {
    return false;
  }
  pthread_mutex_lock(&runner->lock);
  bool overflow = runner->encoded_overflow;
  runner->encoded_overflow = false;
  pthread_mutex_unlock(&runner->lock);
  return overflow;
}

const vt_audio *vt_app_runner_take_audio(vt_app_runner *runner) {
  const vt_audio *block = NULL;
  pthread_mutex_lock(&runner->lock);
  if (runner->audio_count) {
    runner->borrowed_audio = runner->audio[runner->audio_head];
    runner->borrowed_audio.block.samples = runner->borrowed_audio.samples;
    block = &runner->borrowed_audio.block;
    runner->audio_head = (runner->audio_head + 1) % AUDIO_SLOTS;
    runner->audio_count--;
  }
  pthread_mutex_unlock(&runner->lock);
  return block;
}

bool vt_app_runner_audio_pending(vt_app_runner *runner) {
  pthread_mutex_lock(&runner->lock);
  bool pending = runner->audio_count != 0;
  pthread_mutex_unlock(&runner->lock);
  return pending;
}

vt_app_thread_stats vt_app_runner_get_stats(vt_app_runner *runner) {
  pthread_mutex_lock(&runner->lock);
  vt_app_thread_stats stats = runner->stats;
  pthread_mutex_unlock(&runner->lock);
  return stats;
}
