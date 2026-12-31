#define _POSIX_C_SOURCE 200809L

#include "host/session.h"
#include "apps/checkpoint.h"
#include "fabric/stream_source.h"
#include "host/app_runner.h"
#include "ipc/adapter.h"
#include "ipc/record.h"
#include "media/picture.h"
#include "platform/platform.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  SESSION_NOTICE_SLOTS = 8,
  SESSION_AUDIO_SLOTS = 4,
  SESSION_ENCODED_INIT_SLOTS = 16,
  SESSION_ENCODED_MAX_SLOTS = 256,
  SESSION_ENCODED_MAX_BYTES = 16 * VT_VIDEO_ENCODED_MAX,
};

typedef struct {
  vt_notice_level level;
  char message[VT_NOTICE_MAX + 1];
} session_notice;

typedef struct {
  pthread_t thread;
  atomic_bool done;
  const vt_catalog_entry *entry;
  const struct vt_app_def *definition;
  void *entry_owner;
  void (*entry_release)(void *);
  void *previous_owner;
  void (*previous_release)(void *);
  uint64_t generation;
  int wake_fd;
  vt_app_runner *previous, *next;
  vt_manifest manifest;
  char previous_id[64];
  char open_error[128];
  session_notice close_notices[SESSION_NOTICE_SLOTS];
  size_t close_notice_count;
} app_switch;

struct vt_session {
  app_switch transition;
  vt_selection_status selection;
  char completed_id[64];
  char open_error[128];
  const char *closing_id;
  uint64_t closing_generation;
  const char *opening_id;
  uint64_t opening_generation;
  vt_catalog_resolver catalog_resolve;
  const vt_catalog_entry *catalog;
  size_t catalog_count;
  void *catalog_owner;
  void (*catalog_retain)(void *);
  void (*catalog_release)(void *);

  const vt_catalog_entry *entry;
  const struct vt_app_def *definition;
  void *entry_owner;
  void (*entry_release)(void *);

  vt_app *app;
  vt_app_runner *runner;
  int app_wake_fd;
  pthread_t checkpoint_thread;
  char *checkpoint_path;
  uint64_t checkpoint_floor_ns;
  bool checkpoint_load, checkpoint_ok, app_failed;
  atomic_bool checkpoint_done;
  vt_router router;
  uint64_t revision;

  session_notice notices[SESSION_NOTICE_SLOTS];
  size_t notice_head, notice_count;

  bool video_pending;
  size_t audio_head, audio_count;
  vt_picture video;
  vt_picture *encoded;
  vt_picture encoded_borrowed;
  size_t encoded_cap, encoded_head, encoded_count, encoded_bytes;
  size_t encoded_cur_slices;
  bool encoded_drop_until_key, encoded_overflow, encoded_input_more;
  uint64_t encoded_input_index, encoded_input_pts;
  struct {
    vt_audio block;
    int16_t samples[VT_AUDIO_FRAMES * 2];
  } audio[SESSION_AUDIO_SLOTS], borrowed_audio;
};

static bool valid_dimensions(uint32_t width, uint32_t height) {
  if (width == 0 && height == 0) {
    return true;
  }
  return width != 0 && height != 0 && width <= VT_VIDEO_MAX_WIDTH &&
         height <= VT_VIDEO_MAX_HEIGHT && width <= VT_VIDEO_MAX_PIXELS / height;
}

static bool valid_manifest(const vt_manifest *manifest) {
  if (!valid_dimensions(manifest->width, manifest->height) ||
      (manifest->camera && !manifest->width) ||
      (manifest->microphone && !manifest->audio_rate) ||
      manifest->endpoint_count > VT_MAX_ENDPOINTS) {
    return false;
  }
  for (size_t index = 0; index < manifest->endpoint_count; index++) {
    const vt_endpoint *endpoint = &manifest->endpoints[index];
    if (endpoint->seat == 0 || endpoint->endpoint == 0 ||
        endpoint->device < VT_DEVICE_GAMEPAD ||
        endpoint->device > VT_DEVICE_PEN) {
      return false;
    }
    for (size_t prior = 0; prior < index; prior++) {
      if (manifest->endpoints[prior].endpoint == endpoint->endpoint) {
        return false;
      }
    }
  }
  return true;
}

static void trim_encoded_queue(vt_session *session) {
  if (session->encoded_count || !session->encoded) {
    return;
  }
  session->encoded_head = 0;
  for (size_t i = 1; i < session->encoded_cap; i++) {
    free(session->encoded[i].bytes);
    session->encoded[i] = (vt_picture){0};
  }
  if (session->encoded_cap > SESSION_ENCODED_INIT_SLOTS) {
    vt_picture *shrunk =
        realloc(session->encoded, SESSION_ENCODED_INIT_SLOTS * sizeof(*shrunk));
    if (shrunk) {
      session->encoded = shrunk;
      session->encoded_cap = SESSION_ENCODED_INIT_SLOTS;
    }
  }
}

static void reset_encoded_queue(vt_session *session) {
  session->encoded_head = 0;
  session->encoded_count = 0;
  session->encoded_bytes = 0;
  session->encoded_cur_slices = 0;
  session->encoded_drop_until_key = false;
  session->encoded_overflow = false;
  session->encoded_input_more = false;
  trim_encoded_queue(session);
}

static void rollback_partial_encoded(vt_session *session) {
  while (session->encoded_cur_slices > 0 && session->encoded_count > 0) {
    size_t idx = (session->encoded_head + session->encoded_count - 1) %
                 session->encoded_cap;
    size_t sz = session->encoded[idx].frame.encoded_size;
    session->encoded_bytes =
        session->encoded_bytes >= sz ? session->encoded_bytes - sz : 0;
    session->encoded_count--;
    session->encoded_cur_slices--;
  }
  session->encoded_cur_slices = 0;
}

static bool grow_encoded_queue(vt_session *session) {
  if (session->encoded_count < session->encoded_cap) {
    return true;
  }
  if (session->encoded_cap >= SESSION_ENCODED_MAX_SLOTS) {
    return false;
  }
  size_t next_cap = session->encoded_cap ? session->encoded_cap * 2
                                         : SESSION_ENCODED_INIT_SLOTS;
  if (next_cap > SESSION_ENCODED_MAX_SLOTS) {
    next_cap = SESSION_ENCODED_MAX_SLOTS;
  }
  vt_picture *grown = calloc(next_cap, sizeof(*grown));
  if (!grown) {
    return false;
  }
  for (size_t i = 0; i < session->encoded_count; i++) {
    grown[i] =
        session->encoded[(session->encoded_head + i) % session->encoded_cap];
  }
  /* move any unused preallocated buffers so they are not leaked */
  size_t dst = session->encoded_count;
  for (size_t i = session->encoded_count; i < session->encoded_cap; i++) {
    grown[dst++] =
        session->encoded[(session->encoded_head + i) % session->encoded_cap];
  }
  free(session->encoded);
  session->encoded = grown;
  session->encoded_cap = next_cap;
  session->encoded_head = 0;
  return true;
}

static void queue_video(void *context, uint64_t generation,
                        const vt_video *frame) {
  vt_session *session = context;
  const vt_manifest *manifest = &session->router.manifest;
  if (!session->entry || generation != session->router.generation || !frame ||
      !manifest->width || !manifest->height) {
    return;
  }
  if (frame->format == VT_PIXFMT_H264 || frame->format == VT_PIXFMT_HEVC) {
    bool first = !session->encoded_input_more ||
                 session->encoded_input_index != frame->index ||
                 session->encoded_input_pts != frame->pts_ns;
    session->encoded_input_more = frame->slice_more;
    session->encoded_input_index = frame->index;
    session->encoded_input_pts = frame->pts_ns;
    if (first) {
      session->encoded_cur_slices = 0;
    }
    if (session->encoded_drop_until_key && !(first && frame->keyframe)) {
      return;
    }
    bool over_bytes = frame->encoded_size > SESSION_ENCODED_MAX_BYTES ||
                      session->encoded_bytes >
                          SESSION_ENCODED_MAX_BYTES - frame->encoded_size;
    bool need_reset =
        over_bytes || (session->encoded_count >= SESSION_ENCODED_MAX_SLOTS);
    if (need_reset) {
      if (first && frame->keyframe &&
          frame->encoded_size <= SESSION_ENCODED_MAX_BYTES) {
        /* a fresh keyframe replaces the old chain when the ring is full */
        session->encoded_head = 0;
        session->encoded_count = 0;
        session->encoded_bytes = 0;
        session->encoded_cur_slices = 0;
      } else {
        if (!session->encoded_drop_until_key) {
          session->encoded_overflow = true;
        }
        rollback_partial_encoded(session);
        trim_encoded_queue(session);
        session->encoded_drop_until_key = true;
        return;
      }
    }
    if (!grow_encoded_queue(session)) {
      if (!session->encoded_drop_until_key) {
        session->encoded_overflow = true;
      }
      rollback_partial_encoded(session);
      trim_encoded_queue(session);
      session->encoded_drop_until_key = true;
      return;
    }
    size_t tail =
        (session->encoded_head + session->encoded_count) % session->encoded_cap;
    if (!vt_picture_copy(&session->encoded[tail], frame)) {
      if (!session->encoded_drop_until_key) {
        session->encoded_overflow = true;
      }
      rollback_partial_encoded(session);
      trim_encoded_queue(session);
      session->encoded_drop_until_key = true;
      return;
    }
    session->encoded[tail].frame.captured_ns = vt_ipc_now();
    session->encoded_count++;
    session->encoded_bytes += frame->encoded_size;
    session->encoded_cur_slices =
        frame->slice_more ? session->encoded_cur_slices + 1 : 0;
    session->encoded_drop_until_key = false;
    session->encoded_overflow = false;
    return;
  }
  if (vt_picture_copy(&session->video, frame)) {
    session->video.frame.captured_ns = vt_ipc_now();
    session->video_pending = true;
  }
}

static void queue_audio(void *context, uint64_t generation,
                        const vt_audio *block) {
  vt_session *session = context;
  if (!session->entry || generation != session->router.generation ||
      !session->router.manifest.audio_rate || !block || !block->samples ||
      block->frame_count == 0 || block->frame_count > VT_AUDIO_FRAMES) {
    return;
  }
  if (session->audio_count == SESSION_AUDIO_SLOTS) {
    session->audio_head = (session->audio_head + 1) % SESSION_AUDIO_SLOTS;
    session->audio_count--;
  }
  size_t idx =
      (session->audio_head + session->audio_count++) % SESSION_AUDIO_SLOTS;
  memcpy(session->audio[idx].samples, block->samples,
         block->frame_count * 2 * sizeof(*block->samples));
  session->audio[idx].block = *block;
  session->audio[idx].block.samples = session->audio[idx].samples;
}

static void append_notice(vt_session *session, const char *app_id,
                          vt_notice_level level, const char *message) {
  if (session->notice_count == SESSION_NOTICE_SLOTS) {
    session->notice_head = (session->notice_head + 1) % SESSION_NOTICE_SLOTS;
    session->notice_count--;
  }
  session_notice *slot =
      &session->notices[(session->notice_head + session->notice_count++) %
                        SESSION_NOTICE_SLOTS];
  slot->level = level;
  snprintf(slot->message, sizeof(slot->message), "[%s] %s", app_id, message);
}

static void queue_notice(void *context, uint64_t generation,
                         vt_notice_level level, const char *message) {
  vt_session *session = context;
  if (!message || !*message)
    return;
  if (session->opening_id && generation == session->opening_generation) {
    if (level == VT_NOTICE_ERROR) {
      snprintf(session->open_error, sizeof(session->open_error), "%s", message);
    } else {
      append_notice(session, session->opening_id, level, message);
    }
    return;
  }
  const char *id =
      session->closing_id && generation == session->closing_generation
          ? session->closing_id
          : (session->entry && generation == session->router.generation
                 ? session->entry->id
                 : NULL);
  if (id)
    append_notice(session, id, level, message);
}

static void close_notice(void *context, vt_notice_level level,
                         const char *message) {
  vt_session *session = context;
  append_notice(session, session->closing_id, level, message);
}

static void switch_notice(void *context, vt_notice_level level,
                          const char *message) {
  app_switch *job = context;
  if (job->close_notice_count == SESSION_NOTICE_SLOTS) {
    memmove(job->close_notices, job->close_notices + 1,
            (SESSION_NOTICE_SLOTS - 1) * sizeof(session_notice));
    job->close_notice_count--;
  }
  session_notice *slot = &job->close_notices[job->close_notice_count++];
  slot->level = level;
  snprintf(slot->message, sizeof(slot->message), "%s", message);
}

static void release_ref(void **owner, void (**release)(void *)) {
  if (*owner && *release) {
    (*release)(*owner);
  }
  *owner = NULL;
  *release = NULL;
}

static void clear_app(vt_session *session, uint64_t generation) {
  session->runner = NULL;
  session->entry = NULL;
  session->definition = NULL;
  session->app = NULL;
  session->router = (vt_router){.generation = generation};
  session->revision++;
  session->app_failed = false;
  session->video_pending = false;
  reset_encoded_queue(session);
  session->audio_head = session->audio_count = 0;
}

static void retire_app(vt_session *session, uint64_t generation) {
  const vt_app_ops_v1 *ops = session->entry ? session->entry->ops : NULL;
  vt_app *app = session->app;
  const vt_manifest manifest = session->router.manifest;
  void *owner = session->entry_owner;
  void (*owner_release)(void *) = session->entry_release;
  session->entry_owner = NULL;
  session->entry_release = NULL;

  vt_app_runner *runner = session->runner;
  session->closing_id = session->entry ? session->entry->id : "app";
  session->closing_generation = session->router.generation;
  clear_app(session, generation);
  if (runner) {
    vt_app_runner_close_notices(runner, close_notice, session);
    session->closing_id = NULL;
    if (owner && owner_release) {
      owner_release(owner);
    }
    return;
  }
  if (ops) {
    for (size_t index = 0; index < manifest.endpoint_count; index++) {
      uint32_t seat = manifest.endpoints[index].seat;
      size_t prior = 0;
      while (prior < index && manifest.endpoints[prior].seat != seat) {
        prior++;
      }
      if (prior == index) {
        ops->reset_seat(app, seat);
      }
    }
    ops->close(app);
  }
  session->closing_id = NULL;
  if (owner && owner_release) {
    owner_release(owner);
  }
}

static void fail_app(vt_session *session) {
  uint64_t generation = session->router.generation;
  session->app_failed = true;
  if (!session->checkpoint_path) {
    retire_app(session, generation + (generation < UINT64_MAX));
  }
}

vt_session *vt_session_create(const vt_catalog_entry *catalog, size_t count) {
  vt_session *session = calloc(1, sizeof(*session));
  if (session) {
    session->catalog = catalog;
    session->catalog_count = count;
    session->app_wake_fd = -1;
    atomic_init(&session->transition.done, false);
    atomic_init(&session->checkpoint_done, false);
  }
  return session;
}

void vt_session_set_catalog(vt_session *session,
                            const vt_catalog_entry *catalog, size_t count,
                            void *catalog_owner, void (*retain)(void *),
                            void (*release)(void *)) {
  if (!session) {
    return;
  }
  if (catalog_owner && retain) {
    retain(catalog_owner);
  }
  release_ref(&session->catalog_owner, &session->catalog_release);
  session->catalog = catalog;
  session->catalog_count = count;
  session->catalog_resolve = NULL;
  session->catalog_owner = catalog_owner;
  session->catalog_retain = retain;
  session->catalog_release = release;
}

void vt_session_set_catalog_resolver(vt_session *s,
                                     vt_catalog_resolver resolve) {
  if (s)
    s->catalog_resolve = resolve;
}

void vt_session_destroy(vt_session *session) {
  if (!session) {
    return;
  }
  if (session->checkpoint_path) {
    pthread_join(session->checkpoint_thread, NULL);
    free(session->checkpoint_path);
  }
  if (session->transition.entry) {
    pthread_join(session->transition.thread, NULL);
    vt_app_runner_close(session->transition.next);
    release_ref(&session->transition.entry_owner,
                &session->transition.entry_release);
    release_ref(&session->transition.previous_owner,
                &session->transition.previous_release);
  }
  retire_app(session, session->router.generation);
  release_ref(&session->catalog_owner, &session->catalog_release);
  free(session->video.bytes);
  free(session->encoded_borrowed.bytes);
  for (size_t i = 0; i < session->encoded_cap; i++) {
    free(session->encoded[i].bytes);
  }
  free(session->encoded);
  free(session);
}

void vt_session_use_app_thread(vt_session *session, int wake_fd) {
  session->app_wake_fd = wake_fd;
}

vt_app_thread_stats vt_session_app_stats(const vt_session *session) {
  return session->runner ? vt_app_runner_get_stats(session->runner)
                         : (vt_app_thread_stats){0};
}

bool vt_session_audio_pending(const vt_session *session) {
  return session->runner ? vt_app_runner_audio_pending(session->runner)
                         : session->audio_count != 0;
}

vt_session_view vt_session_status(const vt_session *session) {
  const vt_router *router = &session->router;
  vt_session_view view = {.generation = router->generation,
                          .revision = session->revision,
                          .switching = session->transition.entry != NULL};
  if (session->entry) {
    view.app_id = session->entry->id;
    view.definition = session->definition;
    view.streams = session->entry->config.streams;
    view.manifest = &router->manifest;
    for (size_t i = 0; i < router->manifest.endpoint_count; i++) {
      uint32_t seat = router->manifest.endpoints[i].seat;
      size_t first = 0;
      while (router->manifest.endpoints[first].seat != seat) {
        first++;
      }
      view.leases[i] = router->seats[first].lease;
    }
  }
  return view;
}

const vt_catalog_entry *vt_session_catalog(const vt_session *session,
                                           size_t *count) {
  *count = session->catalog_count;
  return session->catalog;
}

static void populate_manifest_defaults(const vt_catalog_entry *entry,
                                       vt_manifest *manifest) {
  if (entry->ops != &vt_uds_ops) {
    if (entry->ops->snapshot && entry->ops->restore) {
      manifest->checkpoints = true;
    }
    if (entry->ops->reconfigure) {
      manifest->reconfigure = true;
    }
  }
  if (!manifest->profile[0] && entry->config.profile &&
      entry->config.profile[0]) {
    snprintf(manifest->profile, sizeof(manifest->profile), "%s",
             entry->config.profile);
  }
  if (!manifest->profile[0] && manifest->width && manifest->height) {
    snprintf(manifest->profile, sizeof(manifest->profile), "av-v1");
  }
}

static bool valid_entry_manifest(const vt_catalog_entry *entry,
                                 const vt_manifest *manifest) {
  const vt_app_ops_v1 *ops = entry->ops;
  return valid_manifest(manifest) &&
         ((!manifest->camera && !manifest->microphone) ||
          (ops->bind_media && ops->media));
}

static void *run_switch(void *context) {
  app_switch *job = context;
  /* core callbacks and shared output source must have a single owner */
  vt_app_runner_close_notices(job->previous, switch_notice, job);
  job->previous = NULL;
  release_ref(&job->previous_owner, &job->previous_release);
  job->open_error[0] = '\0';
  job->next = vt_app_runner_open_ex(job->entry, job->generation, job->wake_fd,
                                    valid_entry_manifest, &job->manifest,
                                    job->open_error, sizeof(job->open_error));
  if (job->next) {
    populate_manifest_defaults(job->entry, &job->manifest);
  }
  atomic_store_explicit(&job->done, true, memory_order_release);
  vt_wake_signal(job->wake_fd);
  return NULL;
}

static vt_select_result select_app(vt_session *session, const char *id,
                                   bool async) {
  if (!id) {
    return VT_SELECT_UNKNOWN;
  }
  const vt_catalog_entry *entry = NULL;
  for (size_t index = 0; index < session->catalog_count; index++) {
    if (session->catalog[index].id &&
        strcmp(id, session->catalog[index].id) == 0) {
      entry = &session->catalog[index];
      break;
    }
  }
  if (!entry) {
    return VT_SELECT_UNKNOWN;
  }

  if (session->checkpoint_path || session->transition.entry) {
    return VT_SELECT_BUSY;
  }
  const vt_app_ops_v1 *ops = entry->ops;
  if (!ops || ops->version != VT_APP_VERSION || !ops->open || !ops->describe ||
      !ops->input || !ops->reset_seat || !ops->step || !ops->close ||
      !valid_dimensions(entry->config.width, entry->config.height) ||
      session->router.generation == UINT64_MAX) {
    return VT_SELECT_INVALID;
  }
  /* a previously installed helper may be offline; keep the current generation
   * and its seats intact until the selected executable is available again */
  if (ops == &vt_uds_ops && entry->config.helper_path &&
      !vt_catalog_executable_available(entry->config.helper_path)) {
    return VT_SELECT_INVALID;
  }

  const struct vt_app_def *definition = NULL;
  if (session->catalog_resolve) {
    vt_select_result result = session->catalog_resolve(
        session->catalog_owner, entry->id, async, &definition);
    if (result != VT_SELECT_OK)
      return result;
  }

  void *new_owner = session->catalog_owner;
  void (*new_release)(void *) = session->catalog_release;
  if (new_owner && session->catalog_retain) {
    session->catalog_retain(new_owner);
  }

  uint64_t generation = session->router.generation + 1;
  if (async && session->app_wake_fd >= 0) {
    app_switch *job = &session->transition;
    job->entry = entry;
    job->definition = definition;
    job->entry_owner = new_owner;
    job->entry_release = new_release;
    job->previous = session->runner;
    snprintf(job->previous_id, sizeof(job->previous_id), "%s",
             session->entry ? session->entry->id : "app");
    job->close_notice_count = 0;
    job->previous_owner = session->entry_owner;
    job->previous_release = session->entry_release;
    session->entry_owner = NULL;
    session->entry_release = NULL;
    job->generation = generation;
    job->wake_fd = session->app_wake_fd;
    job->manifest = (vt_manifest){0};
    atomic_store_explicit(&job->done, false, memory_order_relaxed);
    if (pthread_create(&job->thread, NULL, run_switch, job) != 0) {
      session->entry_owner = job->previous_owner;
      session->entry_release = job->previous_release;
      job->previous_owner = NULL;
      job->previous_release = NULL;
      release_ref(&job->entry_owner, &job->entry_release);
      job->entry = NULL;
      return VT_SELECT_FAILED;
    }
    clear_app(session, generation);
    return VT_SELECT_PENDING;
  }
  retire_app(session, generation);

  vt_manifest manifest = {0};
  session->open_error[0] = '\0';
  if (session->app_wake_fd >= 0) {
    session->runner = vt_app_runner_open_ex(
        entry, generation, session->app_wake_fd, valid_entry_manifest,
        &manifest, session->open_error, sizeof(session->open_error));
    if (!session->runner) {
      release_ref(&new_owner, &new_release);
      return VT_SELECT_FAILED;
    }
  } else {
    const vt_outputs outputs = {session, queue_video, queue_audio, generation,
                                queue_notice};
    session->opening_id = entry->id;
    session->opening_generation = generation;
    bool open_ok =
        ops->open(&entry->config, &outputs, &session->app) == 0 && session->app;
    if (!open_ok) {
      session->app = NULL;
    } else if (ops->describe(session->app, &manifest) != 0 ||
               !valid_entry_manifest(entry, &manifest)) {
      ops->close(session->app);
      session->app = NULL;
      open_ok = false;
    }
    session->opening_id = NULL;
    session->opening_generation = 0;
    if (!open_ok) {
      release_ref(&new_owner, &new_release);
      return VT_SELECT_FAILED;
    }
  }

  populate_manifest_defaults(entry, &manifest);
  session->router.manifest = manifest;
  session->entry = entry;
  session->definition = definition;
  session->entry_owner = new_owner;
  session->entry_release = new_release;
  return VT_SELECT_OK;
}

static void selection_result(vt_session *session, vt_select_result result) {
  static const struct {
    const char *result, *error;
  } status[] = {
      [VT_SELECT_OK] = {"ok", ""},
      [VT_SELECT_UNKNOWN] = {"unknown", "unknown app"},
      [VT_SELECT_INVALID] =
          {"invalid", "invalid app definition or unavailable executable"},
      [VT_SELECT_FAILED] = {"failed", "app startup failed"},
      [VT_SELECT_BUSY] = {"busy", "app switch or checkpoint in progress"},
      [VT_SELECT_PENDING] = {"pending", ""},
      [VT_SELECT_VERIFYING] = {"verifying",
                               "artifact verification in progress"},
  };
  session->selection.result = status[result].result;
  if (result == VT_SELECT_FAILED && session->open_error[0]) {
    snprintf(session->selection.error, sizeof(session->selection.error),
             "app startup failed: %s", session->open_error);
  } else {
    vt_str_copy(session->selection.error, sizeof(session->selection.error),
                status[result].error);
  }
}

/* a rejected request has no generation; keep paths and malformed IDs out of
 * status, which is also readable by paired operators */
static void selection_begin(vt_session *session, const char *id) {
  session->selection = (vt_selection_status){0};
  if (id && !strpbrk(id, "/\\") &&
      strlen(id) < sizeof(session->selection.app_id))
    vt_str_copy(session->selection.app_id, sizeof(session->selection.app_id),
                id);
}

void vt_session_selection_rejected(vt_session *session, const char *id,
                                   vt_select_result result, const char *error) {
  if (session->transition.entry)
    return;
  selection_begin(session, id);
  selection_result(session, result);
  if (error) {
    /* copy into session storage so callers may pass temporary buffers */
    snprintf(session->selection.error, sizeof(session->selection.error), "%s",
             error);
  }
}

vt_selection_status vt_session_selection_status(const vt_session *session) {
  vt_selection_status status = session->selection;
  if (!status.result) {
    status.result = "none";
    status.error[0] = '\0';
  }
  return status;
}

static vt_select_result select_recorded(vt_session *session, const char *id,
                                        bool async) {
  /* a rejected concurrent request must not overwrite the pending job */
  if (session->transition.entry)
    return select_app(session, id, async);
  selection_begin(session, id);
  uint64_t generation = session->router.generation;
  vt_select_result result = select_app(session, id, async);
  if (session->router.generation != generation)
    session->selection.generation = session->router.generation;
  selection_result(session, result);
  return result;
}

vt_select_result vt_session_select(vt_session *session, const char *id) {
  return select_recorded(session, id, false);
}

vt_select_result vt_session_select_begin(vt_session *session, const char *id) {
  return select_recorded(session, id, true);
}

bool vt_session_select_take(vt_session *session, const char **id,
                            vt_select_result *result) {
  app_switch *job = &session->transition;
  if (!job->entry || !atomic_load_explicit(&job->done, memory_order_acquire)) {
    return false;
  }
  pthread_join(job->thread, NULL);
  snprintf(session->completed_id, sizeof(session->completed_id), "%s",
           job->entry->id);
  *id = session->completed_id;
  for (size_t i = 0; i < job->close_notice_count; i++)
    append_notice(session, job->previous_id, job->close_notices[i].level,
                  job->close_notices[i].message);
  job->close_notice_count = 0;
  if (job->next) {
    session->runner = job->next;
    session->entry = job->entry;
    session->definition = job->definition;
    session->entry_owner = job->entry_owner;
    session->entry_release = job->entry_release;
    job->entry_owner = NULL;
    job->entry_release = NULL;
    session->router.manifest = job->manifest;
    session->revision++;
    session->open_error[0] = '\0';
  } else {
    snprintf(session->open_error, sizeof(session->open_error), "%s",
             job->open_error);
    release_ref(&job->entry_owner, &job->entry_release);
  }
  *result = job->next ? VT_SELECT_OK : VT_SELECT_FAILED;
  selection_result(session, *result);
  job->entry = NULL;
  return true;
}

bool vt_session_unload(vt_session *session) {
  if (!session || session->checkpoint_path || session->transition.entry) {
    return false;
  }
  session->selection = (vt_selection_status){0};
  if (!session->entry) {
    return true;
  }
  uint64_t generation =
      session->router.generation + (session->router.generation < UINT64_MAX);
  retire_app(session, generation);
  return true;
}

bool vt_session_reconfigure(vt_session *session, const char *config_text) {
  if (!session || !config_text || !session->entry || session->checkpoint_path ||
      session->transition.entry) {
    return false;
  }
  if (!session->router.manifest.reconfigure ||
      !session->entry->ops->reconfigure) {
    return false;
  }
  if (session->runner) {
    return vt_app_runner_reconfigure(session->runner, config_text);
  }
  return session->entry->ops->reconfigure(session->app, config_text);
}

bool vt_session_reconfigure_available(const vt_session *s) {
  return s && s->entry && s->runner && s->router.manifest.reconfigure &&
         s->entry->ops->reconfigure && !vt_app_runner_failed(s->runner);
}

bool vt_session_reconfigure_start(vt_session *s, const char *text) {
  return s && text && s->runner && !s->checkpoint_path &&
         !s->transition.entry && s->router.manifest.reconfigure &&
         s->entry->ops->reconfigure &&
         vt_app_runner_reconfigure_start(s->runner, text);
}

bool vt_session_reconfigure_take(vt_session *s, bool *ok) {
  return s && s->runner && vt_app_runner_reconfigure_take(s->runner, ok);
}

static bool resolve_keyframe_binding(void *context, uint64_t generation,
                                     uint64_t binding, char *buf, size_t cap) {
  vt_stream_source *streams = context;
  size_t slot = 0;
  if (!vt_stream_source_resolve_binding(streams, generation, binding, &slot)) {
    return false;
  }
  int n = snprintf(buf, cap, "keyframe=1\nkeyframe_slot=%zu\n", slot);
  return n > 0 && (size_t)n < cap;
}

bool vt_session_reconfigure_defer(vt_session *session, const char *text) {
  if (!session || !text || !session->entry || session->checkpoint_path ||
      session->transition.entry || !session->router.manifest.reconfigure ||
      !session->entry->ops->reconfigure)
    return false;
  if (session->runner) {
    return vt_app_runner_reconfigure_defer(session->runner, text);
  }
  /* a synchronous rejection is final for this request; do not retry forever */
  (void)session->entry->ops->reconfigure(session->app, text);
  return true;
}

bool vt_session_reconfigure_keyframe_defer(vt_session *session,
                                           uint64_t binding,
                                           size_t fallback_slot) {
  if (!session || !binding || !session->entry || session->checkpoint_path ||
      session->transition.entry || !session->router.manifest.reconfigure ||
      !session->entry->ops->reconfigure) {
    return false;
  }
  vt_stream_source *streams = session->entry->config.streams;
  if (session->runner) {
    if (streams) {
      return vt_app_runner_reconfigure_defer_resolved(
          session->runner, binding, resolve_keyframe_binding, streams);
    }
    char cfg[96];
    snprintf(cfg, sizeof(cfg), "keyframe=1\nkeyframe_slot=%zu\n",
             fallback_slot);
    return vt_app_runner_reconfigure_defer(session->runner, cfg);
  }
  char cfg[96];
  if (streams) {
    if (!resolve_keyframe_binding(streams, session->router.generation, binding,
                                  cfg, sizeof(cfg))) {
      return true;
    }
  } else {
    snprintf(cfg, sizeof(cfg), "keyframe=1\nkeyframe_slot=%zu\n",
             fallback_slot);
  }
  (void)session->entry->ops->reconfigure(session->app, cfg);
  return true;
}

bool vt_session_message(vt_session *session, const uint8_t *request,
                        size_t request_len, uint8_t *reply, size_t *reply_len) {
  size_t cap = reply_len ? *reply_len : 0;
  if (!session || !session->entry || session->checkpoint_path ||
      session->transition.entry || request_len > VT_APP_MSG_MAX ||
      (request_len && !request) || (cap && !reply)) {
    if (reply_len) {
      *reply_len = 0;
    }
    return false;
  }
  if (!session->router.manifest.app_messages || !session->entry->ops->message) {
    if (reply_len) {
      *reply_len = 0;
    }
    return false;
  }
  if (session->runner) {
    return vt_app_runner_message(session->runner, request, request_len, reply,
                                 reply_len);
  }
  return session->entry->ops->message(session->app, request, request_len, reply,
                                      reply_len);
}

bool vt_session_message_available(const vt_session *s) {
  return s && s->entry && s->runner && s->router.manifest.app_messages &&
         !vt_app_runner_failed(s->runner);
}
bool vt_session_message_threaded(const vt_session *s) { return s && s->runner; }
bool vt_session_message_start(vt_session *s, const uint8_t *req, size_t len) {
  return s && s->runner && !s->checkpoint_path && !s->transition.entry &&
         s->router.manifest.app_messages &&
         vt_app_runner_message_start(s->runner, req, len);
}
bool vt_session_message_take(vt_session *s, uint8_t *reply, size_t *len,
                             bool *ok) {
  return s && s->runner &&
         vt_app_runner_message_take(s->runner, reply, len, ok);
}

bool vt_session_take_notice(vt_session *session, vt_notice_level *level,
                            char *message, size_t capacity) {
  if (!session || !level || !message || capacity < 2) {
    return false;
  }
  if (!session->notice_count) {
    char raw[VT_NOTICE_MAX + 1];
    if (!session->runner ||
        !vt_app_runner_take_notice(session->runner, level, raw, sizeof(raw)))
      return false;
    snprintf(message, capacity, "[%s] %s", session->entry->id, raw);
    return true;
  }
  session_notice *slot = &session->notices[session->notice_head];
  *level = slot->level;
  snprintf(message, capacity, "%s", slot->message);
  session->notice_head = (session->notice_head + 1) % SESSION_NOTICE_SLOTS;
  session->notice_count--;
  return true;
}

static bool checkpoint(vt_session *session, const char *path, bool load) {
  size_t length = 0;
  void *data = load ? vt_state_read(path, VT_STATE_MAX_BYTES, &length) : NULL;
  if (load && !data) {
    return false;
  }
  const vt_app_ops_v1 *ops = session->entry->ops;
  bool ok;
  if (session->runner) {
    ok = vt_app_runner_checkpoint(session->runner, &data, &length, load,
                                  &session->checkpoint_floor_ns);
  } else if (load) {
    ok = ops->restore(session->app, data, length);
    if (ok) {
      session->checkpoint_floor_ns = vt_ipc_now();
    }
  } else {
    data = ops->snapshot(session->app, &length);
    ok = data != NULL;
  }
  if (ok && !load) {
    ok = vt_state_write(path, data, length);
  }
  free(data);
  return ok;
}

static void *run_checkpoint(void *opaque) {
  vt_session *session = opaque;
  session->checkpoint_ok =
      checkpoint(session, session->checkpoint_path, session->checkpoint_load);
  atomic_store_explicit(&session->checkpoint_done, true, memory_order_release);
  vt_wake_signal(session->app_wake_fd);
  return NULL;
}

static vt_checkpoint_result checkpoint_result(vt_session *session, bool load,
                                              bool ok) {
  if (ok && load) {
    session->video_pending = false;
    reset_encoded_queue(session);
    session->audio_head = session->audio_count = 0;
  }
  return ok ? VT_CHECKPOINT_OK : VT_CHECKPOINT_FAILED;
}

vt_checkpoint_result vt_session_checkpoint(vt_session *session,
                                           const char *path, bool load) {
  if (session->checkpoint_path) {
    return VT_CHECKPOINT_FAILED;
  }
  if (!session->entry) {
    return VT_CHECKPOINT_UNAVAILABLE;
  }
  const vt_app_ops_v1 *ops = session->entry->ops;
  if (!session->router.manifest.checkpoints ||
      (load ? !ops->restore : !ops->snapshot)) {
    return VT_CHECKPOINT_UNAVAILABLE;
  }
  if (!path || !*path) {
    return VT_CHECKPOINT_FAILED;
  }
  if (!session->runner) {
    return checkpoint_result(session, load, checkpoint(session, path, load));
  }
  session->checkpoint_path = strdup(path);
  if (!session->checkpoint_path) {
    return VT_CHECKPOINT_FAILED;
  }
  session->checkpoint_load = load;
  atomic_store_explicit(&session->checkpoint_done, false, memory_order_relaxed);
  if (pthread_create(&session->checkpoint_thread, NULL, run_checkpoint,
                     session) != 0) {
    free(session->checkpoint_path);
    session->checkpoint_path = NULL;
    return VT_CHECKPOINT_FAILED;
  }
  return VT_CHECKPOINT_PENDING;
}

bool vt_session_checkpoint_take(vt_session *session,
                                vt_checkpoint_result *result) {
  if (!session->checkpoint_path ||
      !atomic_load_explicit(&session->checkpoint_done, memory_order_acquire)) {
    return false;
  }
  pthread_join(session->checkpoint_thread, NULL);
  free(session->checkpoint_path);
  session->checkpoint_path = NULL;
  *result = checkpoint_result(session, session->checkpoint_load,
                              session->checkpoint_ok);
  return true;
}

uint64_t vt_session_checkpoint_floor(const vt_session *session) {
  return session->checkpoint_floor_ns;
}

int vt_session_wait_fd(const vt_session *session) {
  return session->app && session->entry->ops->wait_fd
             ? session->entry->ops->wait_fd(session->app)
             : -1;
}

static void drain_input_acks(vt_session *session) {
  if (!session || !session->runner) {
    return;
  }
  uint64_t gen = 0, owner = 0, updated_ns = 0;
  vt_binding_grant grant = {0};
  while (vt_app_runner_take_input_ack(session->runner, &gen, &owner, &grant,
                                      &updated_ns)) {
    if (gen == session->router.generation) {
      vt_router_ack_input_data(&session->router, owner, &grant, updated_ns);
    }
  }
}

int vt_session_step(vt_session *session, uint64_t now_ns,
                    uint64_t *next_wake_ns) {
  *next_wake_ns = UINT64_MAX;
  if (!session->entry) {
    return 0;
  }
  drain_input_acks(session);
  bool ok = session->runner ? !vt_app_runner_failed(session->runner)
                            : session->entry->ops->step(session->app, now_ns,
                                                        next_wake_ns) == 0;
  if (session->app_failed) {
    if (!session->checkpoint_path) {
      fail_app(session);
      *next_wake_ns = UINT64_MAX;
      return -1;
    }
    return 0;
  }
  if (ok || session->checkpoint_path) {
    return 0;
  }
  fail_app(session);
  *next_wake_ns = UINT64_MAX;
  return -1;
}

bool vt_session_claim(vt_session *session, uint64_t owner, uint32_t seat,
                      vt_grant *grant) {
  if (!vt_router_claim(&session->router, owner, seat, grant)) {
    return false;
  }
  if (session->runner) {
    vt_app_runner_set_seat_lease(session->runner, grant->seat, grant->lease);
  }
  session->revision++;
  return true;
}

static bool reset_input(vt_session *session, const vt_grant *grant) {
  bool ok = session->runner ? vt_app_runner_reset(session->runner, grant->seat)
                            : session->entry->ops->reset_seat(session->app,
                                                              grant->seat) == 0;
  if (!ok) {
    fail_app(session);
    return false;
  }
  return true;
}

bool vt_session_neutralize(vt_session *session, uint64_t owner,
                           const vt_grant *grant) {
  return vt_router_owns_seat(&session->router, owner, grant) &&
         reset_input(session, grant);
}

static bool dispatch_inputs_raw(vt_session *session, const vt_input *inputs,
                                size_t count) {
  if (!count) {
    return true;
  }
  if (session->runner) {
    return vt_app_runner_inputs(session->runner, inputs, count);
  }
  for (size_t i = 0; i < count; i++) {
    if (!session->entry->ops->input(session->app, &inputs[i])) {
      fail_app(session);
      return false;
    }
  }
  return true;
}

bool vt_session_neutralize_inputs(vt_session *session, uint64_t owner,
                                  const vt_grant *grant,
                                  const uint8_t *held_keys,
                                  size_t held_key_bytes) {
  if (!session || (!session->runner && !session->app) ||
      !vt_router_owns_seat(&session->router, owner, grant)) {
    return false;
  }
  const vt_manifest *m = &session->router.manifest;
  for (size_t i = 0; i < m->endpoint_count; i++) {
    const vt_endpoint *ep = &m->endpoints[i];
    if (ep->seat != grant->seat) {
      continue;
    }
    uint64_t seq = session->router.sequences[i] ? session->router.sequences[i]
                                                : UINT64_C(1);
    if (ep->device == VT_DEVICE_KEYBOARD) {
      if (!held_keys || !held_key_bytes) {
        continue;
      }
      vt_input ups[256];
      size_t count = 0;
      size_t limit = held_key_bytes * 8u;
      if (limit > 256u) {
        limit = 256u;
      }
      for (size_t code = 0; code < limit; code++) {
        if (held_keys[code / 8u] & (1u << (code % 8u))) {
          ups[count++] = (vt_input){
              .seat = ep->seat,
              .endpoint = ep->endpoint,
              .device = VT_DEVICE_KEYBOARD,
              .sequence = seq,
              .state.key = {.code = (uint8_t)code, .pressed = false},
          };
        }
      }
      if (count && !dispatch_inputs_raw(session, ups, count)) {
        return false;
      }
    } else {
      vt_input neutral = {
          .seat = ep->seat,
          .endpoint = ep->endpoint,
          .device = ep->device,
          .sequence = seq,
      };
      if (!dispatch_inputs_raw(session, &neutral, 1)) {
        return false;
      }
    }
  }
  return true;
}

bool vt_session_release(vt_session *session, uint64_t owner,
                        const vt_grant *grant) {
  if (!vt_router_release(&session->router, owner, grant)) {
    return false;
  }
  if (session->runner) {
    vt_app_runner_set_seat_lease(session->runner, grant->seat, 0);
  }
  session->revision++;
  return reset_input(session, grant);
}

bool vt_session_inputs(vt_session *session, uint64_t owner,
                       const vt_grant *grant, const vt_input *inputs,
                       size_t count) {
  if (!count) {
    return false;
  }
  for (size_t i = 1; i < count; i++) {
    if (inputs[i].seat != inputs[0].seat ||
        inputs[i].endpoint != inputs[0].endpoint ||
        inputs[i].device != inputs[0].device ||
        inputs[i].sequence != inputs[0].sequence) {
      return false;
    }
  }
  if (!vt_router_input(&session->router, owner, grant, inputs)) {
    return false;
  }
  if (session->runner) {
    return vt_app_runner_inputs(session->runner, inputs, count);
  }
  for (size_t i = 0; i < count; i++) {
    if (!session->entry->ops->input(session->app, &inputs[i])) {
      fail_app(session);
      return false;
    }
  }
  return true;
}

bool vt_session_input(vt_session *session, uint64_t owner,
                      const vt_grant *grant, const vt_input *input) {
  return vt_session_inputs(session, owner, grant, input, 1);
}

static bool bind_media(vt_session *session, vt_media_endpoint endpoint,
                       uint64_t lease) {
  bool ok =
      session->runner
          ? vt_app_runner_bind_media(session->runner, endpoint, lease)
          : session->entry->ops->bind_media(session->app, endpoint, lease) == 0;
  if (!ok) {
    fail_app(session);
  }
  return ok;
}

bool vt_session_claim_media(vt_session *session, uint64_t owner,
                            vt_media_endpoint endpoint, vt_media_grant *grant) {
  if (!vt_router_claim_media(&session->router, owner, endpoint, grant)) {
    return false;
  }
  if (!bind_media(session, endpoint, grant->lease)) {
    vt_router_release_media(&session->router, owner, grant);
    *grant = (vt_media_grant){0};
    return false;
  }
  return true;
}

bool vt_session_release_media(vt_session *session, uint64_t owner,
                              const vt_media_grant *grant) {
  if (!vt_router_release_media(&session->router, owner, grant)) {
    return false;
  }
  return bind_media(session, grant->endpoint, 0);
}

bool vt_session_media(vt_session *session, uint64_t owner,
                      const vt_media_grant *grant,
                      const vt_media_input *input) {
  if (!vt_router_media(&session->router, owner, grant, input)) {
    return false;
  }
  return session->runner
             ? vt_app_runner_media(session->runner, grant->lease, input)
             : session->entry->ops->media(session->app, grant->lease, input);
}

bool vt_session_media_seat(vt_session *session, const vt_grant *grant,
                           const vt_media_input *input) {
  if (!session || !grant || !grant->seat || !grant->lease || !input ||
      !session->router.generation ||
      grant->generation != session->router.generation ||
      !session->router.manifest.multi_media) {
    return false;
  }
  size_t first = 0;
  while (first < session->router.manifest.endpoint_count &&
         session->router.manifest.endpoints[first].seat != grant->seat) {
    first++;
  }
  if (first >= session->router.manifest.endpoint_count ||
      session->router.seats[first].lease != grant->lease) {
    return false;
  }
  if (input->endpoint == VT_MEDIA_CAMERA && !session->router.manifest.camera) {
    return false;
  }
  if (input->endpoint == VT_MEDIA_MICROPHONE &&
      !session->router.manifest.microphone) {
    return false;
  }
  vt_media_input tagged = *input;
  tagged.seat = grant->seat;
  return session->runner
             ? vt_app_runner_media(session->runner, grant->lease, &tagged)
             : (session->entry && session->app && session->entry->ops->media &&
                session->entry->ops->media(session->app, grant->lease,
                                           &tagged));
}

static void reset_declared_input(vt_session *session, const char *name,
                                 uint64_t binding) {
  if (!session || !name || !*name || !binding) {
    return;
  }
  if (session->runner) {
    (void)vt_app_runner_input_reset(session->runner, name, binding);
  } else if (session->entry && session->app &&
             session->entry->ops->input_reset) {
    session->entry->ops->input_reset(session->app, name, binding);
  }
}

typedef struct {
  vt_session *session;
  vt_input_revoked_fn cb;
  void *ctx;
} input_revoke_trampoline;

static void on_input_revoked_trampoline(void *opaque, uint64_t owner,
                                        const vt_binding_grant *grant,
                                        const char *name) {
  input_revoke_trampoline *t = opaque;
  reset_declared_input(t->session, name, grant->binding);
  if (t->cb) {
    t->cb(t->ctx, owner, grant, name);
  }
}

void vt_session_sync_inputs(vt_session *session, const vt_input_offer *inputs,
                            size_t count, vt_input_revoked_fn on_removed,
                            void *context) {
  if (!session) {
    return;
  }
  input_revoke_trampoline tramp = {session, on_removed, context};
  vt_router_sync_inputs(&session->router, inputs, count,
                        on_input_revoked_trampoline, &tramp);
}

bool vt_session_claim_input(vt_session *session, uint64_t owner,
                            uint64_t binding, uint64_t now_ns,
                            vt_binding_grant *grant) {
  if (!session || (!session->runner && !session->app)) {
    return false;
  }
  return vt_router_claim_input(&session->router, owner, binding, now_ns, grant);
}

bool vt_session_release_input(vt_session *session, uint64_t owner,
                              const vt_binding_grant *grant) {
  if (!session) {
    return false;
  }
  char name[64] = {0};
  if (!vt_router_release_input(&session->router, owner, grant, name)) {
    return false;
  }
  reset_declared_input(session, name, grant->binding);
  return true;
}

bool vt_session_revoke_input(vt_session *session, uint64_t binding,
                             uint64_t *prev_owner,
                             vt_binding_grant *prev_grant) {
  if (!session) {
    return false;
  }
  char name[64] = {0};
  if (!vt_router_revoke_input(&session->router, binding, prev_owner, prev_grant,
                              name)) {
    return false;
  }
  reset_declared_input(session, name, binding);
  return true;
}

bool vt_session_input_data(vt_session *session, uint64_t owner,
                           const vt_binding_grant *grant, uint64_t sequence,
                           const uint8_t *data, size_t size, uint64_t now_ns) {
  if (!session || (!session->runner && !session->app)) {
    return false;
  }
  vt_input_offer offer = {0};
  if (!vt_router_validate_input_data(&session->router, owner, grant, sequence,
                                     size, &offer)) {
    return false;
  }
  if (session->runner) {
    if (!vt_app_runner_input_data(session->runner, owner, grant, offer.name,
                                  sequence, data, size, now_ns)) {
      return false;
    }
    /* advance sequence now; expiry timestamp updates when app callback accepts
     */
    vt_router_commit_input_data(&session->router, owner, grant, sequence,
                                now_ns, false);
    return true;
  }
  bool accepted =
      session->entry && session->entry->ops->input_data &&
      session->entry->ops->input_data(session->app, offer.name, offer.binding,
                                      sequence, data, size);
  vt_router_commit_input_data(&session->router, owner, grant, sequence, now_ns,
                              accepted);
  return accepted;
}

bool vt_session_find_input(const vt_session *session, uint64_t binding,
                           vt_input_offer *offer_out) {
  return session && vt_router_find_input(&session->router, binding, offer_out);
}

uint64_t vt_session_expire_input_grants(vt_session *session, uint64_t now_ns,
                                        vt_input_revoked_fn on_expired,
                                        void *context) {
  if (!session) {
    return UINT64_MAX;
  }
  drain_input_acks(session);
  input_revoke_trampoline tramp = {session, on_expired, context};
  return vt_router_expire_inputs(&session->router, now_ns,
                                 on_input_revoked_trampoline, &tramp);
}

void vt_session_disconnect(vt_session *session, uint64_t owner) {
  if (!owner) {
    return;
  }
  vt_router *router = &session->router;
  for (size_t index = 0; index < router->manifest.endpoint_count; index++) {
    if (router->seats[index].owner == owner) {
      vt_grant grant = {router->generation, router->seats[index].lease,
                        router->manifest.endpoints[index].seat};
      (void)vt_session_release(session, owner, &grant);
    }
  }
  for (size_t index = 0; index < 2; index++) {
    if (router->media[index].owner == owner) {
      vt_media_grant grant = {router->generation, router->media[index].lease,
                              index == 0 ? VT_MEDIA_CAMERA
                                         : VT_MEDIA_MICROPHONE};
      (void)vt_session_release_media(session, owner, &grant);
    }
  }
  for (size_t index = 0; index < router->input_slot_count; index++) {
    if (router->input_slots[index].owner == owner) {
      vt_binding_grant grant = {
          .generation = router->generation,
          .binding = router->input_slots[index].offer.binding,
          .lease = router->input_slots[index].lease,
      };
      (void)vt_session_release_input(session, owner, &grant);
    }
  }
}

const vt_video *vt_session_take_video(vt_session *session,
                                      uint64_t *generation) {
  if (session->runner) {
    *generation = session->router.generation;
    return vt_app_runner_take_video(session->runner);
  }
  if (session->encoded_count) {
    vt_picture tmp = session->encoded_borrowed;
    session->encoded_borrowed = session->encoded[session->encoded_head];
    session->encoded[session->encoded_head] = tmp;
    size_t sz = session->encoded_borrowed.frame.encoded_size;
    session->encoded_bytes =
        session->encoded_bytes >= sz ? session->encoded_bytes - sz : 0;
    session->encoded_head = (session->encoded_head + 1) % session->encoded_cap;
    session->encoded_count--;
    if (session->encoded_cur_slices > session->encoded_count) {
      session->encoded_cur_slices = session->encoded_count;
    }
    trim_encoded_queue(session);
    *generation = session->router.generation;
    return &session->encoded_borrowed.frame;
  }
  if (!session->video_pending) {
    return NULL;
  }
  session->video_pending = false;
  *generation = session->router.generation;
  return &session->video.frame;
}

bool vt_session_take_encoded_overflow(vt_session *session) {
  if (!session) {
    return false;
  }
  if (session->runner) {
    return vt_app_runner_take_encoded_overflow(session->runner);
  }
  bool overflow = session->encoded_overflow;
  session->encoded_overflow = false;
  return overflow;
}

const vt_audio *vt_session_take_audio(vt_session *session,
                                      uint64_t *generation) {
  if (session->runner) {
    *generation = session->router.generation;
    return vt_app_runner_take_audio(session->runner);
  }
  if (!session->audio_count) {
    return NULL;
  }
  session->borrowed_audio = session->audio[session->audio_head];
  session->borrowed_audio.block.samples = session->borrowed_audio.samples;
  session->audio_head = (session->audio_head + 1) % SESSION_AUDIO_SLOTS;
  session->audio_count--;
  *generation = session->router.generation;
  return &session->borrowed_audio.block;
}
