#define _POSIX_C_SOURCE 200809L

#include "ipc/helper.h"
#include "fabric/stream_source.h"
#include "ipc/codec.h"
#include "ipc/wire.h"
#include "platform/platform.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
  _Atomic uint32_t slot_busy[VT_IPC_SHM_SLOTS];
} shm_header;

typedef struct {
  const vt_app_ops_v1 *ops;
  uint32_t adapter_id;
  uint64_t generation;
  vt_app *app;
  vt_stream_source *streams;
  vt_manifest manifest;
  vt_ipc_rx control;
  vt_ipc_rx media;
  vt_ipc_queue output;
  uint64_t camera_lease;
  uint64_t microphone_lease;
  uint64_t seat_active_lease[VT_MAX_ENDPOINTS];
  uint64_t seat_revoked_lease[VT_MAX_ENDPOINTS];
  uint16_t *pixels;
  int16_t samples[VT_AUDIO_FRAMES * 2];
  bool manual_clock;
  bool running;
  bool closed;
  bool failed;
  bool used_ordered;
  bool h264_drop_until_key, encoded_input_more;
  uint64_t encoded_input_index, encoded_input_pts;
  uint64_t camera_ready_lease[VT_MAX_ENDPOINTS];
  bool slot_ordered[VT_CATALOG_TRACKS];
  uint8_t *shm_base;
  size_t shm_size;
  size_t shm_slot_bytes;
  uint32_t shm_slots;
  int shm_latest_slot;
} helper_ctx;

bool vt_app_config_get(const char *config_text, const char *key, char *out,
                       size_t capacity) {
  if (!config_text || !key || !*key || !out || !capacity) {
    return false;
  }
  size_t klen = strlen(key);
  const char *p = config_text;
  while (*p) {
    const char *line = p;
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - line) : strlen(line);
    p = nl ? nl + 1 : line + len;
    while (len && (line[len - 1] == '\r' || line[len - 1] == ' ' ||
                   line[len - 1] == '\t')) {
      len--;
    }
    while (len && (*line == ' ' || *line == '\t')) {
      line++;
      len--;
    }
    if (!len || *line == '#') {
      continue;
    }
    const char *eq = memchr(line, '=', len);
    if (!eq) {
      continue;
    }
    size_t lk = (size_t)(eq - line);
    while (lk && (line[lk - 1] == ' ' || line[lk - 1] == '\t')) {
      lk--;
    }
    if (lk != klen || memcmp(line, key, klen) != 0) {
      continue;
    }
    const char *val = eq + 1;
    size_t vlen = len - (size_t)(val - line);
    while (vlen && (*val == ' ' || *val == '\t')) {
      val++;
      vlen--;
    }
    if (vlen >= capacity) {
      return false;
    }
    memcpy(out, val, vlen);
    out[vlen] = '\0';
    return true;
  }
  return false;
}

bool vt_app_config_bool(const char *config_text, const char *key,
                        bool fallback) {
  char buf[32];
  if (!vt_app_config_get(config_text, key, buf, sizeof(buf))) {
    return fallback;
  }
  if (!strcmp(buf, "1") || !strcmp(buf, "true") || !strcmp(buf, "yes") ||
      !strcmp(buf, "on")) {
    return true;
  }
  if (!strcmp(buf, "0") || !strcmp(buf, "false") || !strcmp(buf, "no") ||
      !strcmp(buf, "off")) {
    return false;
  }
  return fallback;
}

bool vt_app_config_u64(const char *config_text, const char *key,
                       uint64_t *out) {
  char buf[32];
  if (!out || !vt_app_config_get(config_text, key, buf, sizeof(buf)) ||
      !isdigit((unsigned char)buf[0])) {
    return false;
  }
  errno = 0;
  char *end = NULL;
  unsigned long long val = strtoull(buf, &end, 10);
  if (errno != 0 || !end || *end || val > UINT64_MAX) {
    return false;
  }
  *out = (uint64_t)val;
  return true;
}

bool vt_app_config_u32(const char *config_text, const char *key,
                       uint32_t *out) {
  uint64_t val = 0;
  if (!out || !vt_app_config_u64(config_text, key, &val) || val > UINT32_MAX) {
    return false;
  }
  *out = (uint32_t)val;
  return true;
}

bool vt_app_config_has_word(const char *config_text, const char *word) {
  if (!config_text || !word || !*word) {
    return false;
  }
  size_t wlen = strlen(word);
  const char *p = config_text;
  while (*p) {
    const char *line = p;
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - line) : strlen(line);
    p = nl ? nl + 1 : line + len;
    const char *end = line + len;
    while (line < end && (*line == ' ' || *line == '\t' || *line == '\r')) {
      line++;
    }
    if (line >= end || *line == '#' ||
        memchr(line, '=', (size_t)(end - line))) {
      continue;
    }
    while (line < end) {
      while (line < end && (*line == ' ' || *line == '\t' || *line == '\r')) {
        line++;
      }
      const char *tok = line;
      while (line < end && *line != ' ' && *line != '\t' && *line != '\r') {
        line++;
      }
      if ((size_t)(line - tok) == wlen && memcmp(tok, word, wlen) == 0) {
        return true;
      }
    }
  }
  return false;
}

static bool safe_bundle_rel(const char *rel_path) {
  if (!rel_path || !*rel_path || rel_path[0] == '/') {
    return false;
  }
  const char *p = rel_path;
  while (*p) {
    const char *slash = strchr(p, '/');
    size_t len = slash ? (size_t)(slash - p) : strlen(p);
    if (len == 2 && p[0] == '.' && p[1] == '.') {
      return false;
    }
    if (!slash) {
      break;
    }
    p = slash + 1;
  }
  return true;
}

bool vt_app_bundle_path(const char *rel_path, char *out, size_t capacity) {
  if (!out || !capacity) {
    return false;
  }
  out[0] = '\0';
  if (!safe_bundle_rel(rel_path)) {
    return false;
  }
  char exe[PATH_MAX];
  if (!vt_executable_path(exe, sizeof(exe))) {
    return false;
  }
  char *slash = strrchr(exe, '/');
  if (!slash) {
    return false;
  }
  *slash = '\0';
  char *parent = strrchr(exe, '/');
  if (parent && strcmp(parent, "/bin") == 0) {
    if (parent == exe) {
      exe[1] = '\0';
    } else {
      *parent = '\0';
    }
  } else if (!exe[0]) {
    exe[0] = '/';
    exe[1] = '\0';
  }
  int n = strcmp(exe, "/") == 0
              ? snprintf(out, capacity, "/%s", rel_path)
              : snprintf(out, capacity, "%s/%s", exe, rel_path);
  if (n <= 0 || (size_t)n >= capacity || access(out, R_OK) != 0) {
    out[0] = '\0';
    return false;
  }
  return true;
}

static int send_reply(helper_ctx *h, uint64_t id, const uint8_t *bytes,
                      uint32_t length, uint64_t timeout_ms) {
  vt_ipc_header header = {VT_IPC_REPLY, length, h->generation, id};
  return vt_ipc_send(VT_IPC_CONTROL_FD, header, bytes,
                     vt_ipc_deadline_ms(timeout_ms));
}

static int flush_output_until(helper_ctx *h, uint64_t deadline) {
  while (vt_ipc_pending(&h->output)) {
    int flushed = vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output);
    if (flushed < 0) {
      return -1;
    }
    if (flushed == 1) {
      return 0;
    }
    int timeout = vt_ipc_poll_ms(deadline);
    if (timeout == 0) {
      return -1;
    }
    struct pollfd event = {VT_IPC_MEDIA_FD, POLLOUT, 0};
    int ready = poll(&event, 1, timeout);
    if (ready == 0 || (ready < 0 && errno != EINTR)) {
      return -1;
    }
  }
  return 0;
}

/* ordered DATA may be waiting for the host's bounded source FIFO to drain;
 * a synchronous control reply must release that host before waiting for more
 * socket space; media-only replay retains its complete-tick barrier */
static int flush_replay_output(helper_ctx *h) {
  if (h->used_ordered) {
    return vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output) < 0 ? -1 : 0;
  }
  return flush_output_until(h, vt_ipc_deadline());
}

static int register_helper(helper_ctx *h) {
  uint8_t data[4];
  vt_put32(data, h->adapter_id ? h->adapter_id : 2);
  uint64_t deadline = vt_ipc_deadline();
  vt_ipc_header req = {VT_IPC_REGISTER, 4, 0, 1};
  if (vt_ipc_send(VT_IPC_CONTROL_FD, req, data, deadline) != 0) {
    return -1;
  }
  vt_ipc_rx *rx = &h->control;
  for (;;) {
    int ready = vt_ipc_read(VT_IPC_CONTROL_FD, rx, VT_IPC_REPLY, VT_IPC_REPLY);
    if (ready == 1) {
      if (!rx->header.generation || rx->header.request != 1 ||
          rx->header.length != 4 || vt_get32(rx->payload) != 0) {
        return -1;
      }
      h->generation = rx->header.generation;
      memset(h->camera_ready_lease, 0, sizeof(h->camera_ready_lease));
      vt_ipc_consume(rx);
      return 0;
    }
    int timeout = vt_ipc_poll_ms(deadline);
    if (ready < 0 || timeout == 0) {
      break;
    }
    struct pollfd event = {VT_IPC_CONTROL_FD, POLLIN, 0};
    int polled = poll(&event, 1, timeout);
    if (polled == 0 || (polled < 0 && errno != EINTR)) {
      break;
    }
  }
  return -1;
}

static size_t video_shm_bytes(const vt_video *video) {
  if (!video) {
    return 0;
  }
  if (video->format == VT_PIXFMT_YUV420P) {
    size_t bytes;
    return vt_video_yuv420p_valid(video, &bytes) ? bytes : 0;
  }
  if (video->format != VT_PIXFMT_RGB565 || !video->pixels || !video->width ||
      !video->height || video->width > VT_VIDEO_MAX_WIDTH ||
      video->height > VT_VIDEO_MAX_HEIGHT ||
      video->width > VT_VIDEO_MAX_PIXELS / video->height ||
      video->pitch_bytes != 2 * video->width) {
    return 0;
  }
  return (size_t)video->pitch_bytes * video->height;
}

static bool write_shm_video(helper_ctx *h, uint64_t generation,
                            const vt_video *video, size_t bytes) {
  if (!h->manifest.width || !h->manifest.height ||
      video->echo_count > VT_MAX_ENDPOINTS) {
    return false;
  }
  if (vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output) < 0) {
    return false;
  }
  shm_header *hdr = (shm_header *)h->shm_base;
  uint32_t slot = h->shm_slots;
  if (h->output.latest[0].length && h->shm_latest_slot >= 0 &&
      (uint32_t)h->shm_latest_slot < h->shm_slots) {
    slot = (uint32_t)h->shm_latest_slot;
  } else {
    for (uint32_t s = 0; s < h->shm_slots; s++) {
      if (atomic_load_explicit(&hdr->slot_busy[s], memory_order_acquire) == 0) {
        slot = s;
        break;
      }
    }
  }
  if (slot >= h->shm_slots) {
    /* host has not released any slot yet; drop frame rather than tearing */
    return true;
  }
  uint8_t *dst =
      h->shm_base + VT_IPC_SHM_HEADER_BYTES + (size_t)slot * h->shm_slot_bytes;
  if (video->format == VT_PIXFMT_RGB565) {
    memcpy(dst, video->pixels, bytes);
  } else {
    vt_video_yuv420p_pack(video, dst);
  }
  atomic_store_explicit(&hdr->slot_busy[slot], 1u, memory_order_release);
  if (!vt_ipc_encode_video_shm(&h->output.latest[0], generation, slot, video)) {
    atomic_store_explicit(&hdr->slot_busy[slot], 0u, memory_order_release);
    return false;
  }
  h->shm_latest_slot = (int)slot;
  return vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output) >= 0;
}

/* keep space for catalog changes even if video or notices back up */
static vt_ipc_tx *enqueue_non_catalog(helper_ctx *h) {
  return h->output.ordered_count < VT_IPC_ORDERED_SLOTS - 2
             ? vt_ipc_enqueue_ordered(&h->output)
             : NULL;
}

static void on_video(void *context, uint64_t generation,
                     const vt_video *video) {
  helper_ctx *h = context;
  if (video &&
      (video->format == VT_PIXFMT_H264 || video->format == VT_PIXFMT_HEVC)) {
    bool first = !h->encoded_input_more ||
                 h->encoded_input_index != video->index ||
                 h->encoded_input_pts != video->pts_ns;
    h->encoded_input_more = video->slice_more;
    h->encoded_input_index = video->index;
    h->encoded_input_pts = video->pts_ns;
    if (h->h264_drop_until_key) {
      if (!video->keyframe || !first) {
        return;
      }
      h->h264_drop_until_key = false;
    }
    vt_ipc_tx *tx = enqueue_non_catalog(h);
    if (!tx) {
      if (vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output) < 0) {
        h->failed = true;
        return;
      }
      tx = enqueue_non_catalog(h);
    }
    if (!tx) {
      h->h264_drop_until_key = true;
      return;
    }
    if (!vt_ipc_encode_video(tx, generation, 0, video)) {
      h->failed = true;
      return;
    }
    if (vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output) < 0) {
      h->failed = true;
    }
    return;
  }
  if (h->shm_base) {
    size_t need = video_shm_bytes(video);
    if (need && need <= h->shm_slot_bytes) {
      if (!write_shm_video(h, generation, video, need)) {
        h->failed = true;
      }
      return;
    }
    /* release any unsent SHM slot before replacing latest[0] with socket video
     */
    if (h->output.latest[0].length && h->shm_latest_slot >= 0 &&
        (uint32_t)h->shm_latest_slot < h->shm_slots) {
      shm_header *hdr = (shm_header *)h->shm_base;
      atomic_store_explicit(&hdr->slot_busy[h->shm_latest_slot], 0u,
                            memory_order_release);
    }
    h->shm_latest_slot = -1;
  }
  if (!vt_ipc_encode_video(vt_ipc_latest(&h->output, 0), generation, 0,
                           video)) {
    h->failed = true;
  }
}

static void on_audio(void *context, uint64_t generation,
                     const vt_audio *audio) {
  helper_ctx *h = context;
  /* keep contiguous blocks ordered; drain promptly and drop the incoming
   * block only when the bounded FIFO remains full under real backpressure */
  if (vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output) < 0) {
    h->failed = true;
    return;
  }
  vt_ipc_tx *tx = vt_ipc_enqueue_audio(&h->output);
  if (!tx) {
    return;
  }
  if (!vt_ipc_encode_audio(tx, generation, 0, audio) ||
      vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output) < 0) {
    h->failed = true;
  }
}

static void on_notice(void *context, uint64_t generation, vt_notice_level level,
                      const char *message) {
  helper_ctx *h = context;
  vt_ipc_tx *tx = enqueue_non_catalog(h);
  if (tx) {
    (void)vt_ipc_encode_notice(tx, generation, level, message);
    (void)vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output);
  }
}

static bool on_stream_declare_catalog(void *context, uint64_t generation,
                                      const vt_stream_catalog *catalog) {
  helper_ctx *h = context;
  /* old ordered samples must precede the replacement declaration */
  for (unsigned slot = 2; slot < VT_IPC_MEDIA_SLOTS; slot++) {
    vt_ipc_drop(&h->output, slot);
  }
  memset(h->slot_ordered, 0, sizeof(h->slot_ordered));
  for (size_t i = 0; i < catalog->count && i < VT_CATALOG_TRACKS; i++) {
    h->slot_ordered[i] =
        catalog->tracks[i].queue_mode == VT_STREAM_QUEUE_ORDERED;
    h->used_ordered |= h->slot_ordered[i];
  }
  vt_ipc_tx *tx = vt_ipc_enqueue_ordered(&h->output);
  if (!tx || !vt_ipc_encode_catalog_declare(tx, generation, catalog)) {
    h->failed = true;
    return false;
  }
  if (vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output) < 0) {
    h->failed = true;
    return false;
  }
  return true;
}

static vt_stream_post_result on_stream_post_ex(void *context,
                                               uint64_t generation, size_t slot,
                                               uint64_t sequence,
                                               uint64_t pts_ns, bool keyframe,
                                               const void *data, size_t size) {
  helper_ctx *h = context;
  if (slot < VT_CATALOG_TRACKS && h->slot_ordered[slot]) {
    size_t wire_len = VT_IPC_HEADER + 24 + size;
    vt_ipc_tx *tx = vt_ipc_enqueue_stream_ordered(&h->output, wire_len);
    if (!tx) {
      int flushed = vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output);
      if (flushed < 0) {
        h->failed = true;
        return VT_STREAM_POST_ERROR;
      }
      tx = vt_ipc_enqueue_stream_ordered(&h->output, wire_len);
      if (!tx) {
        return VT_STREAM_POST_FULL;
      }
    }
    if (!vt_ipc_encode_stream_sample(tx, generation, (uint32_t)slot, sequence,
                                     pts_ns, keyframe, data, size)) {
      vt_ipc_abort_stream_ordered(&h->output);
      h->failed = true;
      return VT_STREAM_POST_ERROR;
    }
    vt_ipc_commit_stream_ordered(&h->output, tx->length);
    if (vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output) < 0) {
      h->failed = true;
      return VT_STREAM_POST_ERROR;
    }
    return VT_STREAM_POST_OK;
  }
  vt_ipc_tx *tx = vt_ipc_latest(&h->output, (unsigned)(2 + slot));
  if (!tx ||
      !vt_ipc_encode_stream_sample(tx, generation, (uint32_t)slot, sequence,
                                   pts_ns, keyframe, data, size)) {
    h->failed = true;
    return VT_STREAM_POST_ERROR;
  }
  if (!h->manual_clock && vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output) < 0) {
    h->failed = true;
    return VT_STREAM_POST_ERROR;
  }
  return VT_STREAM_POST_OK;
}

static size_t manifest_seat_slot(const vt_manifest *manifest, uint32_t seat) {
  for (size_t i = 0; i < manifest->endpoint_count && i < VT_MAX_ENDPOINTS;
       i++) {
    if (manifest->endpoints[i].seat == seat) {
      return i;
    }
  }
  return VT_MAX_ENDPOINTS;
}

static bool multi_media_lease_current(helper_ctx *h, uint32_t seat,
                                      uint64_t lease) {
  size_t slot = manifest_seat_slot(&h->manifest, seat);
  if (slot >= VT_MAX_ENDPOINTS || !lease ||
      lease <= h->seat_revoked_lease[slot] ||
      (h->seat_active_lease[slot] && lease < h->seat_active_lease[slot])) {
    return false;
  }
  h->seat_active_lease[slot] = lease;
  return true;
}

static int receive_media(helper_ctx *h, bool *got_any) {
  for (unsigned budget = 0; budget < 16; budget++) {
    vt_ipc_rx *rx = &h->media;
    int ready =
        vt_ipc_read(VT_IPC_MEDIA_FD, rx, VT_IPC_CAMERA, VT_IPC_MICROPHONE_SEAT);
    if (ready <= 0) {
      return ready;
    }
    if (got_any) {
      *got_any = true;
    }
    if (!h->running || rx->header.generation != h->generation ||
        rx->header.request) {
      return -1;
    }
    uint64_t lease = vt_get64(rx->payload);
    if (rx->header.kind == VT_IPC_CAMERA_H264 && lease &&
        (h->manifest.multi_media || lease == h->camera_lease) &&
        h->ops->media) {
      vt_media_input input = {.endpoint = VT_MEDIA_CAMERA};
      if (!vt_ipc_decode_camera_h264(rx, &input.seat, &input.data.video)) {
        return -1;
      }
      size_t slot = h->manifest.multi_media
                        ? manifest_seat_slot(&h->manifest, input.seat)
                        : 0;
      if (slot < VT_MAX_ENDPOINTS &&
          (!h->manifest.multi_media ||
           multi_media_lease_current(h, input.seat, lease)) &&
          (input.data.video.keyframe || h->camera_ready_lease[slot] == lease)) {
        bool accepted = h->ops->media(h->app, lease, &input);
        h->camera_ready_lease[slot] = accepted ? lease : 0;
      }
    } else if (rx->header.kind == VT_IPC_CAMERA && lease &&
               lease == h->camera_lease && h->ops->media) {
      vt_media_input input = {.endpoint = VT_MEDIA_CAMERA};
      if (!vt_ipc_decode_video(rx, &h->manifest, h->pixels,
                               (size_t)h->manifest.width * h->manifest.height,
                               &input.data.video)) {
        return -1;
      }
      (void)h->ops->media(h->app, lease, &input);
    } else if (rx->header.kind == VT_IPC_MICROPHONE_SEAT && lease &&
               h->manifest.multi_media && h->ops->media) {
      vt_media_input input = {.endpoint = VT_MEDIA_MICROPHONE};
      if (!vt_ipc_decode_mic_seat(rx, &input.seat, h->samples,
                                  &input.data.audio)) {
        return -1;
      }
      if (multi_media_lease_current(h, input.seat, lease) &&
          !h->ops->media(h->app, lease, &input)) {
        return -1;
      }
    } else if (rx->header.kind == VT_IPC_MICROPHONE && lease &&
               lease == h->microphone_lease && h->ops->media) {
      vt_media_input input = {.endpoint = VT_MEDIA_MICROPHONE};
      if (!vt_ipc_decode_audio(rx, h->samples, &input.data.audio) ||
          !h->ops->media(h->app, lease, &input)) {
        return -1;
      }
    }
    vt_ipc_consume(rx);
  }
  return 0;
}

static int open_app(helper_ctx *h, const uint8_t *payload, uint32_t length) {
  if (h->app) {
    return -1;
  }
  vt_ipc_open decoded = {0};
  if (!vt_ipc_decode_open(payload, length, &decoded)) {
    return -1;
  }
  h->streams = vt_stream_source_create();
  if (!h->streams) {
    free(decoded.config_text);
    return -1;
  }
  vt_stream_sink sink = {
      .context = h,
      .on_declare_catalog = on_stream_declare_catalog,
      .on_post_ex = on_stream_post_ex,
  };
  vt_stream_source_set_sink(h->streams, &sink);
  vt_config cfg = {
      .width = decoded.width,
      .height = decoded.height,
      .app_id = decoded.app_id[0] ? decoded.app_id : NULL,
      .save_dir = decoded.save_dir[0] ? decoded.save_dir : NULL,
      .config_text = decoded.config_text,
      .manual_clock = decoded.manual_clock,
      .streams = h->streams,
  };
  vt_outputs outputs = {h, on_video, on_audio, h->generation, on_notice};
  int rc = h->ops->open(&cfg, &outputs, &h->app);
  free(decoded.config_text);
  if (rc != 0 || !h->app) {
    h->app = NULL;
    return -1;
  }
  if (h->ops->describe(h->app, &h->manifest) != 0) {
    h->ops->close(h->app);
    h->app = NULL;
    return -1;
  }
  if (h->ops->snapshot && h->ops->restore) {
    h->manifest.checkpoints = true;
  }
  if (h->ops->reconfigure) {
    h->manifest.reconfigure = true;
  }
  if (h->ops->message) {
    h->manifest.app_messages = true;
  }
  if (h->manifest.camera && h->manifest.width && h->manifest.height) {
    h->pixels = malloc((size_t)h->manifest.width * h->manifest.height *
                       sizeof(*h->pixels));
    if (!h->pixels) {
      h->ops->close(h->app);
      h->app = NULL;
      return -1;
    }
  }
  h->manual_clock = decoded.manual_clock;
  if (flush_replay_output(h) != 0) {
    return -1;
  }
  return 0;
}

static int recv_fd_until(int sock, int *out_fd, uint64_t deadline) {
  for (;;) {
    int ready = vt_recv_fd(sock, out_fd);
    if (ready != 0) {
      return ready == 1 ? 0 : -1;
    }
    int timeout = vt_ipc_poll_ms(deadline);
    if (timeout == 0) {
      return -1;
    }
    struct pollfd event = {sock, POLLIN, 0};
    int polled = poll(&event, 1, timeout);
    if (polled == 0 || (polled < 0 && errno != EINTR)) {
      return -1;
    }
  }
}

static int init_video_shm(helper_ctx *h, const uint8_t *payload) {
  int fd = -1;
  if (recv_fd_until(VT_IPC_CONTROL_FD, &fd, vt_ipc_deadline()) != 0 || fd < 0) {
    return -1;
  }
  uint32_t slot_count = vt_get32(payload);
  uint32_t slot_bytes = vt_get32(payload + 4);
  if (!h->running || h->shm_base || h->manifest.encoded_video ||
      !h->manifest.width || !h->manifest.height ||
      slot_count != VT_IPC_SHM_SLOTS || (slot_bytes & 63u) != 0) {
    close(fd);
    return -1;
  }
  size_t min_slot = 2 * (size_t)h->manifest.width * h->manifest.height;
  if ((size_t)slot_bytes < min_slot ||
      (size_t)slot_bytes > (SIZE_MAX - VT_IPC_SHM_HEADER_BYTES) / slot_count) {
    close(fd);
    return -1;
  }
  size_t total = VT_IPC_SHM_HEADER_BYTES + (size_t)slot_count * slot_bytes;
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size < 0 || (size_t)st.st_size < total) {
    close(fd);
    return -1;
  }
  void *mapped = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (mapped == MAP_FAILED) {
    return -1;
  }
  h->shm_base = mapped;
  h->shm_size = total;
  h->shm_slot_bytes = slot_bytes;
  h->shm_slots = slot_count;
  h->shm_latest_slot = -1;
  return 0;
}

static int handle_control(helper_ctx *h, const vt_ipc_rx *rx) {
  uint8_t small[512] = {0};
  uint32_t length = 4;
  uint64_t id = rx->header.request;
  const uint8_t *payload = rx->payload;
  if (rx->header.generation != h->generation) {
    return -1;
  }
  if (rx->header.kind == VT_IPC_INPUT) {
    vt_input input;
    if (!h->running || id ||
        !vt_ipc_decode_input(payload, rx->header.length, &input)) {
      return -1;
    }
    return h->ops->input(h->app, &input) ? 0 : -1;
  }
  if (!id) {
    return -1;
  }
  int status = -1;
  switch (rx->header.kind) {
  case VT_IPC_OPEN:
    status = open_app(h, payload, rx->header.length);
    break;
  case VT_IPC_DESCRIBE:
    if (h->app) {
#if defined(__linux__) || defined(__APPLE__)
      bool shm_ok = true;
#else
      bool shm_ok = false;
#endif
      size_t mlen = vt_ipc_encode_manifest(small + 4, sizeof(small) - 4,
                                           &h->manifest, shm_ok);
      if (mlen) {
        length += (uint32_t)mlen;
        h->running = true;
        status = 0;
      }
    }
    break;
  case VT_IPC_VIDEO_SHM_INIT:
    status = init_video_shm(h, payload);
    break;
  case VT_IPC_RESET_SEAT:
    if (h->running) {
      uint32_t seat = vt_get32(payload);
      uint64_t revoked = rx->header.length >= 12 ? vt_get64(payload + 4) : 0;
      size_t slot = manifest_seat_slot(&h->manifest, seat);
      if (slot < VT_MAX_ENDPOINTS) {
        if (revoked > h->seat_revoked_lease[slot]) {
          h->seat_revoked_lease[slot] = revoked;
        }
        if (h->seat_active_lease[slot] > h->seat_revoked_lease[slot]) {
          h->seat_revoked_lease[slot] = h->seat_active_lease[slot];
        }
        h->seat_active_lease[slot] = 0;
        h->camera_ready_lease[slot] = 0;
      }
      status = h->ops->reset_seat(h->app, seat);
    }
    break;
  case VT_IPC_BIND_MEDIA:
    if (h->running && h->ops->bind_media) {
      uint32_t endpoint = vt_get32(payload);
      uint64_t lease = vt_get64(payload + 4);
      status = h->ops->bind_media(h->app, (vt_media_endpoint)endpoint, lease);
      if (status == 0) {
        if (endpoint == VT_MEDIA_CAMERA) {
          if (!h->manifest.multi_media && h->camera_lease != lease)
            h->camera_ready_lease[0] = 0;
          h->camera_lease = lease;
        } else {
          h->microphone_lease = lease;
        }
      }
    }
    break;
  case VT_IPC_TICK:
    if (h->running && h->manual_clock) {
      uint64_t next = UINT64_MAX;
      if (receive_media(h, NULL) == 0 &&
          h->ops->step(h->app, vt_get64(payload), &next) == 0 && !h->failed &&
          flush_replay_output(h) == 0) {
        vt_put64(small + 4, next);
        length += 8;
        status = 0;
      }
    }
    break;
  case VT_IPC_CONFIGURE:
    if (h->running && h->ops->reconfigure) {
      char *text = malloc((size_t)rx->header.length + 1);
      if (text) {
        if (rx->header.length) {
          memcpy(text, payload, rx->header.length);
        }
        text[rx->header.length] = '\0';
        status = h->ops->reconfigure(h->app, text) ? 0 : -1;
        free(text);
        if (status == 0) {
          (void)flush_replay_output(h);
        }
      }
    }
    break;
  case VT_IPC_MESSAGE:
    if (h->running && h->ops->message && rx->header.length <= VT_APP_MSG_MAX) {
      uint8_t *buf = calloc(1, 4 + VT_APP_MSG_MAX);
      if (buf) {
        size_t reply_len = VT_APP_MSG_MAX;
        bool ok = h->ops->message(h->app, payload, rx->header.length, buf + 4,
                                  &reply_len);
        if (reply_len > VT_APP_MSG_MAX) {
          reply_len = 0;
          ok = false;
        }
        if (ok) {
          (void)flush_replay_output(h);
        }
        vt_put32(buf, ok ? 0u : UINT32_MAX);
        int rc = send_reply(h, id, buf, (uint32_t)(4 + reply_len),
                            VT_IPC_SLOW_TIMEOUT_MS);
        free(buf);
        return rc;
      }
    }
    break;
  case VT_IPC_INPUT_DATA:
    if (h->running && h->ops->input_data && rx->header.length >= 21) {
      uint64_t binding = vt_get64(payload);
      uint64_t seq = vt_get64(payload + 8);
      uint16_t name_len = vt_get16(payload + 16);
      uint16_t data_len = vt_get16(payload + 18);
      if (binding && seq && name_len && name_len < 64 &&
          data_len <= VT_INPUT_DATA_MAX &&
          rx->header.length == 20u + name_len + data_len &&
          !memchr(payload + 20, 0, name_len)) {
        char name[64];
        memcpy(name, payload + 20, name_len);
        name[name_len] = '\0';
        const uint8_t *data = data_len ? payload + 20 + name_len : NULL;
        status = h->ops->input_data(h->app, name, binding, seq, data, data_len)
                     ? 0
                     : -1;
      }
    }
    break;
  case VT_IPC_INPUT_RESET:
    if (h->running && rx->header.length >= 11) {
      uint64_t binding = vt_get64(payload);
      uint16_t name_len = vt_get16(payload + 8);
      if (binding && name_len && name_len < 64 &&
          rx->header.length == 10u + name_len &&
          !memchr(payload + 10, 0, name_len)) {
        char name[64];
        memcpy(name, payload + 10, name_len);
        name[name_len] = '\0';
        if (h->ops->input_reset) {
          h->ops->input_reset(h->app, name, binding);
        }
        status = 0;
      }
    }
    break;
  case VT_IPC_SNAPSHOT:
    if (h->running && h->ops->snapshot) {
      size_t snap_len = 0;
      void *snap = h->ops->snapshot(h->app, &snap_len);
      if (snap && snap_len > 0 && snap_len <= VT_IPC_CHECKPOINT_MAX) {
        uint8_t *buf = malloc(4 + snap_len);
        if (buf) {
          vt_put32(buf, 0);
          memcpy(buf + 4, snap, snap_len);
          int rc = send_reply(h, id, buf, (uint32_t)(4 + snap_len),
                              VT_IPC_SLOW_TIMEOUT_MS);
          free(buf);
          free(snap);
          return rc;
        }
      }
      free(snap);
    }
    break;
  case VT_IPC_RESTORE:
    if (h->running && h->ops->restore) {
      status = h->ops->restore(h->app, payload, rx->header.length) ? 0 : -1;
    }
    break;
  case VT_IPC_CLOSE:
    if (h->app) {
      h->ops->close(h->app);
      h->app = NULL;
    }
    (void)flush_replay_output(h);
    h->closed = true;
    status = 0;
    break;
  default:
    return -1;
  }
  vt_put32(small, status != 0);
  return send_reply(h, id, small, length, VT_IPC_TIMEOUT_MS);
}

static int run_loop(helper_ctx *h) {
  uint64_t next = UINT64_MAX;
  bool stepped = false;
  bool app_ready = false;
  while (!h->closed) {
    bool had_event = false;
    for (unsigned budget = 0; budget < 16 && !h->closed; budget++) {
      vt_ipc_rx *rx = &h->control;
      int ready =
          vt_ipc_read(VT_IPC_CONTROL_FD, rx, VT_IPC_OPEN, VT_IPC_INPUT_RESET);
      if (ready < 0 || (ready == 1 && handle_control(h, rx) != 0)) {
        return -1;
      }
      if (!ready) {
        break;
      }
      had_event = true;
      vt_ipc_consume(rx);
    }
    if (h->closed) {
      break;
    }
    if (receive_media(h, &had_event) < 0) {
      return -1;
    }
    if (h->running && !h->manual_clock &&
        (app_ready || (next == UINT64_MAX && (!stepped || had_event)) ||
         (next != UINT64_MAX && vt_ipc_now() >= next))) {
      stepped = true;
      if (h->ops->step(h->app, vt_ipc_now(), &next) != 0) {
        return -1;
      }
    }
    if (h->failed || vt_ipc_flush(VT_IPC_MEDIA_FD, &h->output) < 0) {
      return -1;
    }
    int app_fd = h->running && !h->manual_clock && h->ops->wait_fd
                     ? h->ops->wait_fd(h->app)
                     : -1;
    struct pollfd events[] = {
        {VT_IPC_CONTROL_FD, POLLIN, 0},
        {VT_IPC_MEDIA_FD, POLLIN | (vt_ipc_pending(&h->output) ? POLLOUT : 0),
         0},
        {app_fd, POLLIN, 0},
    };
    int ready = poll(events, 3, vt_ipc_poll_ms(next));
    if ((ready < 0 && errno != EINTR) || (events[2].revents & POLLNVAL)) {
      return -1;
    }
    app_ready = ready > 0 && (events[2].revents & (POLLIN | POLLERR | POLLHUP));
  }
  return 0;
}

int vt_helper_run(const vt_app_ops_v1 *ops, uint32_t adapter_id) {
  if (!ops || ops->version != VT_APP_VERSION || !ops->open || !ops->describe ||
      !ops->input || !ops->reset_seat || !ops->step || !ops->close) {
    return EXIT_FAILURE;
  }
  helper_ctx h = {.ops = ops, .adapter_id = adapter_id, .shm_latest_slot = -1};
  int status = register_helper(&h) == 0 ? run_loop(&h) : -1;
  if (h.app) {
    ops->close(h.app);
  }
  if (h.shm_base) {
    munmap(h.shm_base, h.shm_size);
  }
  vt_stream_source_destroy(h.streams);
  free(h.pixels);
  vt_ipc_rx_free(&h.control);
  vt_ipc_rx_free(&h.media);
  vt_ipc_queue_free(&h.output);
  return status == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
