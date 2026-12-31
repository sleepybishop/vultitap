#define _GNU_SOURCE

#include "client/runtime.h"
#include "client/streams.h"
#include "client/video_assembly.h"

#include "fabric/stream_source.h"
#include "ipc/codec.h"
#include "media/compact.h"
#include "platform/base.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint64_t first_sample;
  uint64_t pts_ns;
  uint64_t received_at;
  uint64_t playout_expires_ns;
  uint32_t sample_rate;
  bool has_deadline;
  size_t wire_bytes;
  size_t length;
  uint8_t bytes[VT_OPUS_PACKET_MAX];
} pending_audio;

typedef struct {
  vt_video meta;
  uint64_t binding;
  vt_video_codec codec_mode;
  bool compact;
  bool raw_fallback;
  bool keyframe;
  uint64_t epoch;
  uint64_t sequence;
  uint64_t assembled_seq;
  uint64_t arrival_ns;
  size_t wire_bytes;
  size_t length;
  size_t capacity;
  uint8_t *bytes;
} video_record;

static void free_video_record(void *opaque) {
  video_record *record = opaque;
  free(record->bytes);
  record->bytes = NULL;
  record->capacity = 0;
  record->length = 0;
}

typedef struct {
  vt_video meta;
  uint64_t binding;
  vt_video_codec codec_mode;
  bool keyframe;
  uint64_t epoch;
  uint64_t sequence;
  uint64_t assembled_seq;
  uint64_t arrival_ns;
  size_t wire_bytes;
  size_t length;
  uint8_t *bytes;
} queued_predictive;

typedef struct {
  uint64_t binding;
  uint64_t gap_sequence;
  uint64_t last_key_sequence;
  uint64_t next_request_ns;
} keyframe_slot;

/* reserve the existing media/control budget independently of ordered DATA;
 * keep one dispatch FIFO so state changes stay in wire order */
enum {
  VT_CLIENT_CTRL_QUEUE = 64,
  VT_CLIENT_ORDERED_QUEUE = 2 * VT_STREAM_ORDERED_QUEUE,
  VT_CLIENT_ORDERED_BYTES = 2 * VT_STREAM_ORDERED_MAX_BYTES,
  VT_CLIENT_DEFERRED_QUEUE = VT_CLIENT_CTRL_QUEUE + VT_CLIENT_ORDERED_QUEUE
};

typedef struct {
  uint8_t *bytes;
  qlinq_event_t event;
  bool ordered;
} deferred_record;

typedef struct {
  uint64_t epoch;
  uint64_t binding;
  vt_client_video_timing timing;
  bool waiting_for_keyframe;
  vt_video frame;
  uint16_t *pixels;
  size_t pixels_cap;
  uint8_t *yuv;
  size_t yuv_cap;
} decoded_video;

static void free_decoded_video(void *opaque) {
  decoded_video *decoded = opaque;
  free(decoded->pixels);
  free(decoded->yuv);
  decoded->pixels = NULL;
  decoded->pixels_cap = 0;
  decoded->yuv = NULL;
  decoded->yuv_cap = 0;
}

typedef struct {
  vt_grant grant;
  uint32_t width;
  uint32_t height;
  uint32_t occupied;
  unsigned fps;
  unsigned bitrate_kbps;
  bool force_key;
  uint64_t pts_ns;
  vt_video_format format;
  uint8_t *pixels;
  size_t pixels_cap;
} cam_encode_job;

typedef struct {
  vt_grant grant;
  uint32_t width;
  uint32_t height;
  uint32_t occupied;
  uint64_t pts_ns;
  bool keyframe;
  uint8_t *bytes;
  size_t cap;
  size_t size;
} cam_encode_result;

static void free_cam_encode_job(void *opaque) {
  cam_encode_job *job = opaque;
  free(job->pixels);
  job->pixels = NULL;
  job->pixels_cap = 0;
}

static void free_cam_encode_result(void *opaque) {
  cam_encode_result *res = opaque;
  free(res->bytes);
  res->bytes = NULL;
  res->cap = res->size = 0;
}

struct vt_client_priv {
  vt_net_request pending;
  uint64_t request_id;
  uint64_t send_id;
  uint64_t sequence;
  uint64_t retry_at;
  uint64_t claim_at;
  uint64_t pad_at;
  uint64_t desktop_at;
  uint64_t hello_retry_at;
  uint64_t video_epoch;
  uint64_t last_received_sequence;
  uint64_t video_binding, video_generation;
  uint64_t next_audio_sample;
  uint64_t video_rx_at_ns;
  uint64_t video_recover_at_ns;
  uint64_t predictive_epoch;
  uint64_t predictive_last_decoded;
  uint64_t assembled_seq;
  vt_video_assembly assembly;
  bool have_audio_sample;
  bool hello_dirty;
  bool occupied_notified;
  bool record_cb_failed;
  bool disconnecting;
  bool have_return;
  vt_return_record return_rec;
  keyframe_slot keyframe_slots[VT_CATALOG_TRACKS];
  size_t keyframe_slot_count;

  vt_client_streams *streams;
  qlinq_stream_t *state_stream;
  vt_stream_offer video_offer;
  vt_stream_offer audio_offer;
  bool have_video_offer;
  bool have_audio_offer;
  bool explicit_discover;
  bool allow_play;
  bool queued_records;
  uint32_t configured_seat;
  size_t deferred_bytes;
  size_t ordered_count, ordered_bytes;
  int16_t touch_x, touch_y;
  int16_t touch_sent_x, touch_sent_y;
  bool touch_pressed, touch_sent_pressed;
  uint64_t touch_at, mic_sample;
  uint64_t stream_fps_last_seq;
  char last_app_id[VT_NET_APP_ID_MAX + 1];
  deferred_record ctrl_queue[VT_CLIENT_DEFERRED_QUEUE];
  size_t ctrl_head;
  size_t ctrl_count;

  /* 1 hz receiver quality report window */
  uint64_t report_interval_ns;
  uint64_t report_window_start_ns;
  uint64_t report_next_at_ns;
  uint64_t last_frame_present_ns;
  uint32_t report_window_frames;
  uint32_t report_window_max_freeze_ms;
  uint32_t report_window_audio_gaps;
  uint64_t report_last_video_missing;

  uint64_t echo[VT_MAX_ENDPOINTS];
  struct {
    uint64_t sequence;
    uint64_t queued_ns;
    bool changed;
  } samples[VT_CLIENT_INPUT_QUEUE];

  vt_input inputs[VT_CLIENT_INPUT_QUEUE];
  size_t input_head;
  size_t input_count;
  uint8_t keys[VT_NET_KEY_BYTES];
  uint16_t pad_held;
  uint16_t pad_mask;
  vt_pad_axes pad_axes;
  vt_pad_axes pad_sent_axes;
  uint16_t pointer_buttons;

  pending_audio audio_reorder[VT_CLIENT_PROTECTED_AUDIO_QUEUE];
  size_t audio_reorder_count;

  vt_predictive *predictive_decoder;
  vt_predictive *cam_encoder;
  vt_frame_worker *cam_worker;
  uint64_t cam_seq;
  uint64_t cam_last_key_ns;
  uint32_t cam_last_occupied;
  bool cam_submitted;
  uint32_t predictive_width;
  uint32_t predictive_height;
  vt_opus *opus_decoder;
  size_t opus_frame_samples;
  vt_frame_worker *decoder;
  queued_predictive predictive_queue[VT_CLIENT_PREDICTIVE_QUEUE];
  size_t predictive_head;
  size_t predictive_count;
  FILE *trace;

  uint8_t video_scratch[VT_NET_VIDEO_PAYLOAD_MAX];
  int16_t pcm[VT_OPUS_MAX_FRAMES * 2];
};

_Static_assert((size_t)VT_OPUS_MAX_FRAMES >= (size_t)VT_AUDIO_FRAMES,
               "client pcm buffer must fit both PCM16 and Opus blocks");

static bool random_id(uint64_t *id) {
  if (!vt_random_bytes(id, sizeof(*id))) {
    return false;
  }
  if (!*id) {
    *id = 1;
  }
  return true;
}

static void notify_dirty(vt_client_runtime *rt) {
  if (rt->callbacks.on_dirty) {
    rt->callbacks.on_dirty(rt->callbacks.opaque);
  }
}

static void notify_toast(vt_client_runtime *rt, vt_toast_level level,
                         const char *text) {
  if (!rt->observe && rt->callbacks.on_toast) {
    rt->callbacks.on_toast(rt->callbacks.opaque, level, text);
  }
}

static uint16_t clamp_u16(uint64_t value) {
  return value > UINT16_MAX ? UINT16_MAX : (uint16_t)value;
}

bool vt_client_wants_app(const vt_client_runtime *rt) {
  return rt && rt->state.app_id[0] &&
         (!rt->target_app[0] || !strcmp(rt->target_app, rt->state.app_id));
}

bool vt_client_uses_opus(const vt_client_runtime *rt) {
  if (!rt || !rt->priv) {
    return false;
  }
  if (rt->priv->have_audio_offer) {
    return !strcmp(rt->priv->audio_offer.codec, "opus");
  }
  return vt_opus_available() &&
         vt_streams_offers_codec(rt->priv->streams, "audio/main", "opus");
}

const char *vt_client_codec_label(const vt_client_runtime *rt) {
  if (!rt) {
    return "Raw";
  }
  if (rt->priv && rt->priv->have_video_offer) {
    const char *c = rt->priv->video_offer.codec;
    if (!strcmp(c, "hevc")) {
      return "HEVC";
    }
    if (!strcmp(c, "h264")) {
      return "H.264";
    }
    if (!strcmp(c, "zstd")) {
      return "Zstd";
    }
    return "Raw";
  }
  if (rt->codec_mode == VT_VIDEO_HEVC) {
    return "HEVC";
  }
  if (rt->codec_mode == VT_VIDEO_H264) {
    return "H.264";
  }
  return rt->compact_video ? "Zstd" : "Raw";
}

const char *vt_client_video_stream_name(const vt_client_runtime *rt) {
  if (rt && rt->priv && rt->priv->have_video_offer) {
    return rt->priv->video_offer.name;
  }
  return vt_net_video_stream.name;
}

const vt_endpoint *vt_client_input_endpoint(const vt_client_runtime *rt,
                                            vt_device_type device) {
  if (!rt) {
    return NULL;
  }
  for (size_t i = 0; i < rt->state.manifest.endpoint_count; i++) {
    const vt_endpoint *endpoint = &rt->state.manifest.endpoints[i];
    if (endpoint->seat == rt->seat && endpoint->device == device) {
      return endpoint;
    }
  }
  return NULL;
}

bool vt_client_seat_exists(const vt_net_state *state, uint32_t seat) {
  if (!state || !seat) {
    return false;
  }
  for (size_t i = 0; i < state->manifest.endpoint_count; i++) {
    if (state->manifest.endpoints[i].seat == seat) {
      return true;
    }
  }
  return false;
}

uint64_t vt_client_seat_lease(const vt_net_state *state, uint32_t seat) {
  if (!state || !seat) {
    return 0;
  }
  for (size_t i = 0; i < state->manifest.endpoint_count; i++) {
    if (state->manifest.endpoints[i].seat == seat) {
      return state->leases[i];
    }
  }
  return 0;
}

bool vt_client_get_delivery_stats(const vt_client_runtime *rt,
                                  vt_net_delivery_stats *out) {
  return rt && vt_net_delivery_stats_snapshot(rt->endpoint, out);
}

int32_t vt_client_get_rtt_ms(const vt_client_runtime *rt) {
  if (!rt || !rt->endpoint || !rt->ready) {
    return -1;
  }
  qlinq_path_info_t path = {0};
  if (qlinq_endpoint_get_path(rt->endpoint, 0, &path) &&
      (path.smoothed_rtt_ms > 0 || path.packets_acked > 0 ||
       path.bytes_received > 0)) {
    return (int32_t)path.smoothed_rtt_ms;
  }
  return -1;
}

vt_frame_worker_stats vt_client_get_decoder_stats(const vt_client_runtime *rt) {
  if (!rt || !rt->priv || !rt->priv->decoder) {
    return (vt_frame_worker_stats){0};
  }
  return vt_frame_worker_get_stats(rt->priv->decoder);
}

bool vt_client_has_pending_predictive(const vt_client_runtime *rt) {
  if (!rt || !rt->priv) {
    return false;
  }
  return rt->priv->predictive_count > 0 ||
         (rt->priv->cam_worker &&
          vt_frame_worker_output_pending(rt->priv->cam_worker));
}

static void clear_predictive_queue(vt_client_runtime *rt) {
  vt_client_priv *p = rt->priv;
  for (size_t i = 0; i < p->predictive_count; i++) {
    size_t slot = (p->predictive_head + i) % VT_CLIENT_PREDICTIVE_QUEUE;
    free(p->predictive_queue[slot].bytes);
    p->predictive_queue[slot].bytes = NULL;
  }
  p->predictive_head = p->predictive_count = 0;
}

static void clear_grant(vt_client_runtime *rt) {
  vt_client_priv *p = rt->priv;
  rt->grant = (vt_grant){0};
  rt->release = false;
  p->input_count = 0;
  p->pointer_buttons = 0;
  p->pad_at = p->desktop_at = 0;
  memset(p->keys, 0, sizeof(p->keys));
  p->pad_mask = 0;
  p->touch_at = 0;
  p->touch_sent_pressed = false;
}

bool vt_client_can_present(const vt_client_runtime *rt) {
  if (!rt || !rt->priv || !vt_client_wants_app(rt)) {
    return false;
  }
  return vt_streams_playable(rt->priv->streams);
}

static bool app_has_audio(const vt_client_runtime *rt) {
  return rt && rt->state.manifest.audio_rate != 0;
}

void vt_client_on_video_offer_changed(vt_client_runtime *rt,
                                      const vt_stream_offer *offer,
                                      qlinq_stream_t *handle) {
  if (!rt || !rt->priv) {
    return;
  }
  vt_client_priv *p = rt->priv;
  bool changed = rt->video_stream != handle ||
                 p->have_video_offer != (offer && handle) ||
                 (offer && p->have_video_offer &&
                  !vt_offer_same_binding(&p->video_offer, offer));
  bool replaced = offer && handle &&
                  (p->video_binding != offer->binding ||
                   p->video_generation != rt->state.generation);
  changed |= replaced;
  if (replaced) {
    p->video_binding = offer->binding;
    p->video_generation = rt->state.generation;
    rt->video_record_sequence = rt->video_index = 0;
    rt->have_video = false;
    p->last_received_sequence = p->assembled_seq = 0;
    p->stream_fps_last_seq = 0;
    p->assembly.sequence = p->assembly.index = 0;
  }
  if (offer && handle) {
    p->video_offer = *offer;
    p->have_video_offer = true;
    rt->video_stream = handle;
    rt->codec_mode = !strcmp(offer->codec, "hevc")   ? VT_VIDEO_HEVC
                     : !strcmp(offer->codec, "h264") ? VT_VIDEO_H264
                                                     : VT_VIDEO_RAW;
    rt->compact_video = !strcmp(offer->codec, "zstd");
    if (changed) {
      p->video_epoch++;
      clear_predictive_queue(rt);
      p->assembly.size = 0;
      p->assembly.dropping = p->assembly.need_key = p->assembly.completed =
          false;
      p->video_rx_at_ns = vt_ipc_now();
      p->video_recover_at_ns = 0;
    }
  } else {
    p->have_video_offer = false;
    p->video_offer = (vt_stream_offer){0};
    rt->video_stream = NULL;
    rt->codec_mode = VT_VIDEO_RAW;
    rt->compact_video = false;
    p->video_rx_at_ns = 0;
    if (changed) {
      p->video_epoch++;
      clear_predictive_queue(rt);
      p->assembly.size = 0;
      p->assembly.dropping = p->assembly.need_key = p->assembly.completed =
          false;
      notify_dirty(rt);
    }
  }
}

void vt_client_on_audio_offer_changed(vt_client_runtime *rt,
                                      const vt_stream_offer *offer,
                                      qlinq_stream_t *handle) {
  if (!rt || !rt->priv) {
    return;
  }
  vt_client_priv *p = rt->priv;
  bool had_audio = rt->audio_stream != NULL;
  bool changed = rt->audio_stream != handle ||
                 p->have_audio_offer != (offer && handle) ||
                 (offer && p->have_audio_offer &&
                  !vt_offer_same_binding(&p->audio_offer, offer));
  if (offer && handle) {
    p->audio_offer = *offer;
    p->have_audio_offer = true;
    rt->audio_stream = handle;
    rt->protected_audio = !strcmp(offer->codec, "opus") &&
                          offer->delivery == QLINQ_DELIVERY_FIXEDRATE;
  } else {
    p->have_audio_offer = false;
    p->audio_offer = (vt_stream_offer){0};
    rt->audio_stream = NULL;
    rt->protected_audio = false;
  }
  if (changed && (had_audio || !handle)) {
    p->have_audio_sample = false;
    p->audio_reorder_count = 0;
    vt_opus_close(&p->opus_decoder);
    p->opus_frame_samples = 0;
    if (had_audio && rt->callbacks.on_audio_reset) {
      rt->callbacks.on_audio_reset(rt->callbacks.opaque);
    }
  }
}

static void reset_report_window(vt_client_priv *p) {
  p->report_window_start_ns = 0;
  p->report_next_at_ns = 0;
  p->last_frame_present_ns = 0;
  p->stream_fps_last_seq = 0;
  p->report_window_frames = 0;
  p->report_window_max_freeze_ms = 0;
  p->report_window_audio_gaps = 0;
  p->report_last_video_missing = 0;
}

static bool refresh_playback(vt_client_runtime *rt) {
  vt_client_priv *p = rt->priv;
  rt->have_latency = false;
  if (!rt->reconnecting) {
    rt->have_video = false;
  }
  p->video_epoch++;
  clear_predictive_queue(rt);
  p->assembly.size = 0;
  p->assembly.dropping = p->assembly.need_key = p->assembly.completed = false;
  p->last_received_sequence = 0;
  p->have_audio_sample = false;
  p->audio_reorder_count = 0;
  p->video_rx_at_ns = 0;
  p->video_recover_at_ns = 0;
  p->keyframe_slot_count = 0;
  reset_report_window(p);
  vt_opus_close(&p->opus_decoder);
  p->opus_frame_samples = 0;
  memset(p->echo, 0, sizeof(p->echo));
  if (rt->callbacks.on_audio_reset) {
    rt->callbacks.on_audio_reset(rt->callbacks.opaque);
  }
  notify_dirty(rt);
  if (!vt_streams_sync(p->streams, rt)) {
    return false;
  }
  if (!p->explicit_discover && rt->callbacks.on_playback_refresh) {
    bool wants = rt->observe || vt_client_wants_app(rt);
    if (!rt->callbacks.on_playback_refresh(rt->callbacks.opaque, wants,
                                           rt->reconnecting)) {
      return false;
    }
  }
  return true;
}

static bool decode_predictive(vt_client_runtime *rt, const video_record *record,
                              decoded_video *decoded) {
  vt_client_priv *p = rt->priv;
  decoded->frame = record->meta;
  const uint8_t *payload = record->bytes;
  size_t length = record->length;
  bool key = record->keyframe;
  if (!payload || !length) {
    return false;
  }
  /* a late repair must not rewind a decoder that already made progress */
  uint64_t step_seq =
      record->assembled_seq ? record->assembled_seq : record->sequence;
  if (p->predictive_epoch == record->epoch && p->predictive_last_decoded &&
      step_seq <= p->predictive_last_decoded) {
    return false;
  }
  if (p->predictive_epoch != record->epoch ||
      p->predictive_width != decoded->frame.width ||
      p->predictive_height != decoded->frame.height ||
      (p->predictive_last_decoded &&
       step_seq != p->predictive_last_decoded + 1)) {
    vt_predictive_close(&p->predictive_decoder);
    p->predictive_epoch = record->epoch;
    p->predictive_width = decoded->frame.width;
    p->predictive_height = decoded->frame.height;
    p->predictive_last_decoded = 0;
  }
  if (key || p->predictive_decoder) {
    uint32_t w = decoded->frame.width;
    uint32_t h = decoded->frame.height;
    if (rt->prefer_yuv420p && (decoded->timing.codec_mode == VT_VIDEO_H264 ||
                               decoded->timing.codec_mode == VT_VIDEO_HEVC)) {
      size_t y_size = (size_t)w * h;
      size_t uv_size = (size_t)(w / 2) * (h / 2);
      size_t need = y_size + 2 * uv_size;
      if (need > decoded->yuv_cap) {
        uint8_t *grown = realloc(decoded->yuv, need);
        if (!grown) {
          return false;
        }
        decoded->yuv = grown;
        decoded->yuv_cap = need;
      }
      vt_decode_result dres = vt_predictive_decode_yuv_ex(
          &p->predictive_decoder, decoded->timing.codec_mode, w, h, payload,
          length, decoded->yuv, decoded->yuv_cap);
      if (dres == VT_DECODE_OK) {
        p->predictive_last_decoded = step_seq;
        decoded->frame.format = VT_PIXFMT_YUV420P;
        decoded->frame.pixels = NULL;
        decoded->frame.planes[0] = decoded->yuv;
        decoded->frame.planes[1] = decoded->yuv + y_size;
        decoded->frame.planes[2] = decoded->yuv + y_size + uv_size;
        decoded->frame.plane_pitch[0] = w;
        decoded->frame.plane_pitch[1] = w / 2;
        decoded->frame.plane_pitch[2] = w / 2;
        decoded->timing.keyframe = key;
        return true;
      }
      if (dres == VT_DECODE_BUFFERED) {
        p->predictive_last_decoded = step_seq;
        return false;
      }
    } else {
      size_t need = (size_t)w * h;
      if (need > decoded->pixels_cap) {
        uint16_t *grown = realloc(decoded->pixels, need * sizeof(*grown));
        if (!grown) {
          return false;
        }
        decoded->pixels = grown;
        decoded->pixels_cap = need;
      }
      vt_decode_result dres = vt_predictive_decode_ex(
          &p->predictive_decoder, decoded->timing.codec_mode, w, h, payload,
          length, decoded->pixels);
      if (dres == VT_DECODE_OK) {
        p->predictive_last_decoded = step_seq;
        decoded->frame.format = VT_PIXFMT_RGB565;
        decoded->frame.pixels = decoded->pixels;
        decoded->timing.keyframe = key;
        return true;
      }
      if (dres == VT_DECODE_BUFFERED) {
        p->predictive_last_decoded = step_seq;
        return false;
      }
    }
  }
  vt_predictive_close(&p->predictive_decoder);
  p->predictive_width = p->predictive_height = 0;
  p->predictive_last_decoded = 0;
  decoded->waiting_for_keyframe = true;
  return true;
}

static bool decode_video(void *opaque, const void *input, void *output) {
  vt_client_runtime *rt = opaque;
  vt_client_priv *p = rt->priv;
  const video_record *record = input;
  decoded_video *decoded = output;
  decoded->epoch = record->epoch;
  decoded->binding = record->binding;
  decoded->waiting_for_keyframe = false;
  decoded->timing = (vt_client_video_timing){
      .sequence = record->sequence,
      .arrival_ns = record->arrival_ns,
      .decode_start_ns = vt_ipc_now(),
      .payload_bytes = record->wire_bytes,
      .codec_mode = record->codec_mode,
  };
  bool ok = false;
  if (decoded->timing.codec_mode != VT_VIDEO_RAW) {
    ok = decode_predictive(rt, record, decoded);
  } else {
    uint32_t w = record->meta.width;
    uint32_t h = record->meta.height;
    if (w && h && w <= VT_VIDEO_MAX_WIDTH && h <= VT_VIDEO_MAX_HEIGHT &&
        w <= VT_VIDEO_PIXELS / h) {
      size_t need = (size_t)w * h;
      size_t raw_size = need * 2;
      if (need > decoded->pixels_cap) {
        uint16_t *grown = realloc(decoded->pixels, need * sizeof(*grown));
        if (!grown) {
          return false;
        }
        decoded->pixels = grown;
        decoded->pixels_cap = need;
      }
      const uint8_t *src = NULL;
      if (record->compact && !record->raw_fallback) {
        if (vt_compact_decode(p->video_scratch, raw_size, record->bytes,
                              record->length)) {
          src = p->video_scratch;
        }
      } else if (record->length == raw_size) {
        src = record->bytes;
      }
      if (src) {
        for (size_t i = 0; i < need; i++) {
          decoded->pixels[i] = vt_get16(src + 2 * i);
        }
        decoded->frame = record->meta;
        decoded->frame.format = VT_PIXFMT_RGB565;
        decoded->frame.pixels = decoded->pixels;
        decoded->frame.pitch_bytes = (size_t)w * 2;
        ok = true;
      }
    }
  }
  decoded->timing.decode_end_ns = vt_ipc_now();
  if (ok && !decoded->waiting_for_keyframe) {
    decoded->timing.frame = decoded->frame.index;
  }
  return ok;
}

vt_client_runtime *vt_client_create(const vt_client_config *config) {
  vt_client_runtime *rt = calloc(1, sizeof(*rt));
  vt_client_priv *p = calloc(1, sizeof(*p));
  if (!rt || !p) {
    free(rt);
    free(p);
    return NULL;
  }
  rt->priv = p;
  p->report_interval_ns = VT_CLIENT_REPORT_INTERVAL_NS;
  if (config) {
    p->explicit_discover = config->discover || config->intent_count != 0;
    p->allow_play = config->allow_play;
    p->queued_records = config->queued_records;
    rt->observe = config->observe;
    rt->prefer_yuv420p = config->prefer_yuv420p && !config->observe;
    rt->raw_encoded_video =
        config->raw_encoded_video && config->callbacks.on_encoded_video != NULL;
    rt->follow = config->follow;
    rt->mute = config->mute;
    rt->multicast = config->multicast;
    rt->seat = config->seat;
    p->configured_seat = config->seat;
    snprintf(rt->nickname, sizeof(rt->nickname), "%s", config->nickname);
    snprintf(rt->bind_address, sizeof(rt->bind_address), "%s",
             config->bind_address);
    snprintf(rt->multicast_interface, sizeof(rt->multicast_interface), "%s",
             config->multicast_interface);
    rt->callbacks = config->callbacks;
  }
  if (!random_id(&rt->id)) {
    free(p);
    free(rt);
    return NULL;
  }
  p->streams = vt_streams_create(config);
  if (!p->streams) {
    free(p);
    free(rt);
    return NULL;
  }
  if (!p->explicit_discover) {
    p->decoder = vt_frame_worker_open_ex(
        sizeof(video_record), sizeof(decoded_video), decode_video,
        free_video_record, free_decoded_video, rt);
    if (!p->decoder) {
      vt_streams_destroy(p->streams);
      free(p);
      free(rt);
      return NULL;
    }
  }
  return rt;
}

static void clear_deferred_ctrl(vt_client_runtime *rt) {
  vt_client_priv *p = rt->priv;
  for (size_t i = 0; i < p->ctrl_count; i++) {
    size_t slot = (p->ctrl_head + i) % VT_CLIENT_DEFERRED_QUEUE;
    free(p->ctrl_queue[slot].bytes);
    p->ctrl_queue[slot].bytes = NULL;
  }
  p->ctrl_head = p->ctrl_count = p->deferred_bytes = 0;
  p->ordered_count = p->ordered_bytes = 0;
}

static bool on_qlinq_record(void *opaque, const qlinq_event_t *event);

void vt_client_disconnect(vt_client_runtime *rt) {
  if (!rt || !rt->priv) {
    return;
  }
  vt_client_priv *p = rt->priv;
  p->disconnecting = true;
  p->video_binding = p->video_generation = 0;
  vt_streams_reset(p->streams, rt);
  if (rt->endpoint && rt->ready &&
      qlinq_endpoint_shutdown(rt->endpoint, "client closed") ==
          QLINQ_STATUS_OK) {
    uint64_t deadline = vt_ipc_now() + 500000000;
    while (!qlinq_endpoint_is_drained(rt->endpoint) &&
           vt_ipc_now() < deadline) {
      if (qlinq_service(rt->context, 5) < QLINQ_STATUS_OK) {
        break;
      }
      qlinq_event_t event;
      while (qlinq_next_event(rt->context, &event)) {
        qlinq_event_release(&event);
      }
    }
  }
  if (rt->context) {
    qlinq_context_destroy(rt->context);
    rt->context = NULL;
  }
  rt->endpoint = NULL;
  rt->priv->state_stream = NULL;
  rt->requests = rt->pad_stream = rt->events_stream = rt->mic_stream =
      rt->cam_stream = NULL;
  rt->video_stream = rt->audio_stream = NULL;
  if (rt->callbacks.on_audio_reset) {
    rt->callbacks.on_audio_reset(rt->callbacks.opaque);
  }
  clear_deferred_ctrl(rt);
  clear_predictive_queue(rt);
  p->assembly.size = 0;
  p->assembly.dropping = p->assembly.need_key = p->assembly.completed = false;
  vt_frame_worker_close(p->cam_worker);
  p->cam_worker = NULL;
  vt_predictive_close(&p->cam_encoder);
  p->cam_seq = 0;
  p->cam_last_key_ns = 0;
  p->cam_last_occupied = 0;
  p->cam_submitted = false;
  vt_opus_close(&p->opus_decoder);
  p->opus_frame_samples = 0;
  clear_grant(rt);
  rt->state = (vt_net_state){0};
  rt->roster = (vt_net_roster){0};
  rt->perf = (vt_client_perf){0};
  rt->last_report = (vt_net_quality_report){0};
  p->pending = (vt_net_request){0};
  p->claim_at = p->retry_at = 0;
  p->keyframe_slot_count = 0;
  p->hello_retry_at = 0;
  p->hello_dirty = false;
  p->occupied_notified = false;
  p->record_cb_failed = false;
  p->disconnecting = false;
  p->have_return = false;
  vt_return_record_cleanse(&p->return_rec);
  p->have_audio_sample = false;
  p->audio_reorder_count = 0;
  p->last_app_id[0] = '\0';
  reset_report_window(p);
  p->video_binding = 0;
  p->video_generation = 0;
  p->video_epoch++;
  rt->seat = 0;
  rt->member_id = 0;
  rt->frames = rt->blocks = 0;
  rt->video_received = rt->video_missing = 0;
  rt->audio_missing_samples = rt->audio_gaps = 0;
  rt->freeze_count = rt->max_freeze_ms = 0;
  rt->reports_sent = 0;
  rt->have_latency = false;
  rt->have_roster = rt->have_state = rt->have_video = false;
  rt->ready = rt->joined = rt->reconnecting = false;
  rt->returning = rt->return_rejected = false;
  rt->have_welcome = rt->want_any_seat = false;
  rt->compact_video = rt->protected_audio = false;
  rt->codec_mode = VT_VIDEO_RAW;
}

void vt_client_destroy(vt_client_runtime *rt) {
  if (!rt) {
    return;
  }
  vt_client_disconnect(rt);
  if (rt->priv) {
    vt_streams_destroy(rt->priv->streams);
    vt_frame_worker_close(rt->priv->decoder);
    vt_predictive_close(&rt->priv->predictive_decoder);
    free(rt->priv->assembly.bytes);
    free(rt->priv);
  }
  free(rt);
}

static bool connect_qlinq(vt_client_runtime *rt,
                          const qlinq_endpoint_config_t *config) {
  qlinq_context_config_t ctx_cfg = {
      .record_callback = rt->priv->queued_records ? NULL : on_qlinq_record,
      .record_user_data = rt,
  };
  rt->context = qlinq_context_create(&ctx_cfg);
  if (!rt->context || !(rt->endpoint = qlinq_connect(rt->context, config))) {
    goto fail;
  }
  rt->requests = qlinq_publish(rt->endpoint, &vt_net_request_stream);
  rt->priv->state_stream = qlinq_subscribe(rt->endpoint, &vt_net_state_stream);
  if (!rt->requests || !rt->priv->state_stream)
    goto fail;
  if (rt->observe || (rt->priv->explicit_discover && !rt->priv->allow_play))
    return true;
  rt->pad_stream = qlinq_publish(rt->endpoint, &vt_net_pad_stream);
  rt->events_stream = qlinq_publish(rt->endpoint, &vt_net_events_stream);
  rt->mic_stream = qlinq_publish(rt->endpoint, &vt_net_mic_stream);
  rt->cam_stream = qlinq_publish(rt->endpoint, &vt_net_cam_stream);
  if (rt->pad_stream && rt->events_stream && rt->mic_stream && rt->cam_stream)
    return true;
fail:
  if (rt->context) {
    qlinq_context_destroy(rt->context);
    rt->context = NULL;
  }
  rt->endpoint = NULL;
  rt->priv->state_stream = NULL;
  rt->requests = rt->pad_stream = rt->events_stream = rt->mic_stream =
      rt->cam_stream = NULL;
  rt->video_stream = rt->audio_stream = NULL;
  return false;
}

static bool connect_config_ex(vt_client_runtime *rt,
                              const qlinq_endpoint_config_t *config,
                              const char *target_app, bool invited,
                              uint32_t seat, bool want_any_seat,
                              uint64_t forced_id, char *err, size_t err_cap) {
  if (!rt || !config) {
    return false;
  }
  if (rt->context) {
    vt_client_disconnect(rt);
  }
  if (forced_id) {
    rt->id = forced_id;
  } else if (!random_id(&rt->id)) {
    if (err && err_cap) {
      snprintf(err, err_cap, "Could not generate participant identifier.");
    }
    return false;
  }
  if (!connect_qlinq(rt, config)) {
    if (err && err_cap) {
      snprintf(err, err_cap, "Could not open network socket to %s:%u.",
               config->remote_addresses[0] ? config->remote_addresses[0] : "",
               (unsigned)config->port);
    }
    return false;
  }
  bool streams_only = rt->priv->explicit_discover && !rt->priv->allow_play;
  rt->invited = invited;
  rt->returning = forced_id != 0;
  rt->return_rejected = false;
  rt->can_play = !streams_only && !invited;
  rt->have_welcome = false;
  rt->priv->hello_dirty = false;
  rt->priv->hello_retry_at = 0;
  rt->member_id = 0;
  rt->seat = streams_only ? 0 : seat;
  rt->want_any_seat = !streams_only && want_any_seat;
  rt->priv->occupied_notified = false;
  if (config->remote_addresses[0]) {
    snprintf(rt->remote_host, sizeof(rt->remote_host), "%s",
             config->remote_addresses[0]);
  } else {
    rt->remote_host[0] = '\0';
  }
  rt->remote_port = config->port;
  rt->target_app[0] = '\0';
  if (!streams_only && !rt->follow && !rt->observe && target_app &&
      *target_app) {
    snprintf(rt->target_app, sizeof(rt->target_app), "%s", target_app);
  }
  notify_dirty(rt);
  return true;
}

bool vt_client_connect_config(vt_client_runtime *rt,
                              const qlinq_endpoint_config_t *config,
                              const char *target_app, bool invited,
                              uint32_t seat, bool want_any_seat, char *err,
                              size_t err_cap) {
  return connect_config_ex(rt, config, target_app, invited, seat, want_any_seat,
                           0, err, err_cap);
}

static qlinq_endpoint_config_t
build_endpoint_config(const vt_client_runtime *rt, const char *address,
                      uint16_t port, const char *tls_name, const uint8_t *trust,
                      size_t trust_size, const uint8_t *auth,
                      size_t auth_size) {
  const char *bind = rt->bind_address[0] ? rt->bind_address
                     : vt_net_same_address_family(address, "::1") ? "::"
                                                                  : "0.0.0.0";
  qlinq_endpoint_config_t config = {
      .bind_addresses = {bind},
      .bind_address_count = 1,
      .remote_addresses = {address},
      .remote_address_count = 1,
      .port = port,
      .reconnect_enabled = true,
      .idle_timeout_ms = 5000,
      .security =
          {
              .trust_store_pem = {trust, trust_size},
              .tls_server_name = tls_name,
              .verify_peer = true,
              .shared_secret = auth,
              .shared_secret_size = auth_size,
          },
  };
  if (rt->multicast) {
    config.group_delivery.enabled = true;
    if (rt->multicast_interface[0]) {
      config.group_delivery.interface_address = rt->multicast_interface;
    }
  }
  return config;
}

bool vt_client_connect_invite(vt_client_runtime *rt, const vt_invite *invite,
                              char *err, size_t err_cap) {
  if (!rt || !invite) {
    return false;
  }
  uint8_t authorization[VT_INVITE_AUTH_SIZE] = {0};
  memcpy(authorization, invite->credential, VT_INVITE_KEY_SIZE);
  if (!vt_random_bytes(authorization + VT_INVITE_KEY_SIZE,
                       VT_INVITE_KEY_SIZE)) {
    vt_secure_zero(authorization, sizeof(authorization));
    if (err && err_cap) {
      snprintf(err, err_cap, "Could not generate reconnect credential.");
    }
    return false;
  }
  qlinq_endpoint_config_t config = build_endpoint_config(
      rt, invite->address, invite->port, invite->tls_name, invite->trust,
      invite->trust_size, authorization, sizeof(authorization));
  uint32_t seat = rt->observe
                      ? 0
                      : (rt->priv->configured_seat ? rt->priv->configured_seat
                                                   : invite->seat_hint);
  bool want_any = !rt->observe && seat == 0;
  bool ok = connect_config_ex(rt, &config, invite->app_id, true, seat, want_any,
                              0, err, err_cap);
  if (ok) {
    vt_return_record *rec = &rt->priv->return_rec;
    vt_return_record_cleanse(rec);
    snprintf(rec->address, sizeof(rec->address), "%s", invite->address);
    snprintf(rec->tls_name, sizeof(rec->tls_name), "%s", invite->tls_name);
    snprintf(rec->app_id, sizeof(rec->app_id), "%s", invite->app_id);
    snprintf(rec->app_profile, sizeof(rec->app_profile), "%s",
             invite->app_profile);
    rec->port = invite->port;
    rec->participant = rt->id;
    memcpy(rec->credential, authorization + VT_INVITE_KEY_SIZE,
           VT_INVITE_KEY_SIZE);
    memcpy(rec->trust, invite->trust, invite->trust_size);
    rec->trust_size = invite->trust_size;
    rt->priv->have_return = true;
  }
  vt_secure_zero(authorization, sizeof(authorization));
  return ok;
}

bool vt_client_connect_return(vt_client_runtime *rt,
                              const vt_return_record *record, char *err,
                              size_t err_cap) {
  if (!rt || !record || !vt_return_record_valid(record)) {
    if (err && err_cap) {
      snprintf(err, err_cap, "Invalid saved return record.");
    }
    return false;
  }
  /* zero first 32 bytes (no VT1 invite), bound resume credential in 32..63 */
  uint8_t authorization[VT_INVITE_AUTH_SIZE] = {0};
  memcpy(authorization + VT_INVITE_KEY_SIZE, record->credential,
         VT_INVITE_KEY_SIZE);
  qlinq_endpoint_config_t config = build_endpoint_config(
      rt, record->address, record->port, record->tls_name, record->trust,
      record->trust_size, authorization, sizeof(authorization));
  /* returning never switches the host app; follow the live session instead */
  uint32_t seat = rt->observe ? 0 : rt->priv->configured_seat;
  bool want_any = !rt->observe && seat == 0;
  bool ok = connect_config_ex(rt, &config, "", true, seat, want_any,
                              record->participant, err, err_cap);
  if (ok) {
    rt->priv->return_rec = *record;
    rt->priv->have_return = true;
  }
  vt_secure_zero(authorization, sizeof(authorization));
  return ok;
}

bool vt_client_export_return(const vt_client_runtime *rt,
                             vt_return_record *out) {
  if (!rt || !out || !rt->priv || !rt->priv->have_return || !rt->have_welcome) {
    return false;
  }
  *out = rt->priv->return_rec;
  out->participant = rt->id;
  out->player = rt->can_play;
  if (rt->have_state && rt->state.app_id[0]) {
    snprintf(out->app_id, sizeof(out->app_id), "%s", rt->state.app_id);
  }
  if (rt->have_state && rt->state.manifest.profile[0]) {
    snprintf(out->app_profile, sizeof(out->app_profile), "%s",
             rt->state.manifest.profile);
  }
  return vt_return_record_valid(out);
}

bool vt_client_set_intents(vt_client_runtime *rt,
                           const vt_stream_intent *intents, size_t count) {
  if (!rt || !rt->priv ||
      !vt_streams_set(rt->priv->streams, rt, intents, count)) {
    return false;
  }
  if (!vt_client_can_present(rt)) {
    vt_client_neutralize_input(rt);
  }
  return true;
}

void vt_client_set_focused(vt_client_runtime *rt, bool focused) {
  if (!rt) {
    return;
  }
  rt->focused = focused;
  if (focused && rt->priv && rt->grant.lease && rt->release &&
      !rt->priv->pending.id &&
      (rt->seat == rt->grant.seat || rt->want_any_seat)) {
    rt->release = false;
  }
}

void vt_client_set_paused(vt_client_runtime *rt, bool paused) {
  if (!rt) {
    return;
  }
  rt->paused = paused;
}

bool vt_client_set_mute(vt_client_runtime *rt, bool mute) {
  if (!rt || !rt->priv) {
    return false;
  }
  rt->mute = mute;
  return vt_streams_resync_audio(rt->priv->streams, rt);
}

void vt_client_set_nickname(vt_client_runtime *rt, const char *nickname) {
  if (!rt) {
    return;
  }
  snprintf(rt->nickname, sizeof(rt->nickname), "%s", nickname ? nickname : "");
  rt->priv->hello_dirty = true;
  rt->priv->hello_retry_at = 0;
}

void vt_client_set_trace(vt_client_runtime *rt, FILE *trace) {
  if (rt && rt->priv) {
    rt->priv->trace = trace;
  }
}

void vt_client_set_report_interval(vt_client_runtime *rt,
                                   uint64_t interval_ns) {
  if (rt && rt->priv && interval_ns >= UINT64_C(250000000)) {
    rt->priv->report_interval_ns = interval_ns;
  }
}

void vt_client_request_seat(vt_client_runtime *rt, uint32_t seat) {
  if (!rt || !rt->priv ||
      (rt->priv->explicit_discover && !rt->priv->allow_play) || !seat) {
    return;
  }
  if (rt->seat != seat) {
    rt->release = rt->grant.lease != 0 || rt->priv->pending.id != 0;
    rt->priv->input_count = 0;
    rt->seat = seat;
  }
  rt->want_any_seat = false;
  rt->priv->claim_at = 0;
  rt->priv->occupied_notified = false;
  notify_dirty(rt);
}

void vt_client_release_seat(vt_client_runtime *rt) {
  if (!rt || !rt->priv) {
    return;
  }
  rt->seat = 0;
  rt->want_any_seat = false;
  rt->release = rt->grant.lease != 0;
  notify_dirty(rt);
}

void vt_client_suspend_seat(vt_client_runtime *rt) {
  if (!rt || !rt->priv) {
    return;
  }
  rt->release = true;
  vt_client_neutralize_input(rt);
}

static void queue_input_raw(vt_client_runtime *rt, vt_input input) {
  vt_client_priv *p = rt->priv;
  const vt_endpoint *endpoint = vt_client_input_endpoint(rt, input.device);
  if (!endpoint || !rt->grant.lease || !rt->focused || rt->release) {
    return;
  }
  if (input.device == VT_DEVICE_POINTER && p->input_count) {
    size_t last = (p->input_head + p->input_count - 1) % VT_CLIENT_INPUT_QUEUE;
    vt_input *tail = &p->inputs[last];
    if (tail->device == VT_DEVICE_POINTER &&
        tail->state.pointer.buttons == input.state.pointer.buttons &&
        tail->state.pointer.absolute == input.state.pointer.absolute) {
      if (input.state.pointer.absolute) {
        tail->state.pointer.x = input.state.pointer.x;
        tail->state.pointer.y = input.state.pointer.y;
      } else {
        int64_t dx = (int64_t)tail->state.pointer.dx + input.state.pointer.dx;
        int64_t dy = (int64_t)tail->state.pointer.dy + input.state.pointer.dy;
        tail->state.pointer.dx = dx < INT32_MIN   ? INT32_MIN
                                 : dx > INT32_MAX ? INT32_MAX
                                                  : (int32_t)dx;
        tail->state.pointer.dy = dy < INT32_MIN   ? INT32_MIN
                                 : dy > INT32_MAX ? INT32_MAX
                                                  : (int32_t)dy;
      }
      int32_t wx =
          (int32_t)tail->state.pointer.wheel_x + input.state.pointer.wheel_x;
      int32_t wy =
          (int32_t)tail->state.pointer.wheel_y + input.state.pointer.wheel_y;
      tail->state.pointer.wheel_x = wx < INT16_MIN   ? INT16_MIN
                                    : wx > INT16_MAX ? INT16_MAX
                                                     : (int16_t)wx;
      tail->state.pointer.wheel_y = wy < INT16_MIN   ? INT16_MIN
                                    : wy > INT16_MAX ? INT16_MAX
                                                     : (int16_t)wy;
      return;
    }
  }
  if (input.device == VT_DEVICE_TOUCH && input.state.touch.pressed &&
      p->input_count) {
    size_t last = (p->input_head + p->input_count - 1) % VT_CLIENT_INPUT_QUEUE;
    vt_input *tail = &p->inputs[last];
    if (tail->device == VT_DEVICE_TOUCH && tail->state.touch.pressed) {
      tail->state.touch.x = input.state.touch.x;
      tail->state.touch.y = input.state.touch.y;
      return;
    }
  }
  if (input.device == VT_DEVICE_GAMEPAD && p->input_count) {
    size_t last = (p->input_head + p->input_count - 1) % VT_CLIENT_INPUT_QUEUE;
    vt_input *tail = &p->inputs[last];
    if (tail->device == VT_DEVICE_GAMEPAD &&
        tail->state.pad_buttons == input.state.pad_buttons) {
      tail->state.pad_axes = input.state.pad_axes;
      return;
    }
  }
  if (p->input_count == VT_CLIENT_INPUT_QUEUE) {
    /* recover to neutral rather than losing a key-up or button-up event */
    p->input_count = 0;
    rt->release = true;
    return;
  }
  input.endpoint = endpoint->endpoint;
  input.seat = endpoint->seat;
  input.sequence = ++p->sequence;
  size_t slot = (p->input_head + p->input_count++) % VT_CLIENT_INPUT_QUEUE;
  p->inputs[slot] = input;
  slot = input.sequence % VT_CLIENT_INPUT_QUEUE;
  p->samples[slot].sequence = input.sequence;
  p->samples[slot].queued_ns = vt_ipc_now();
  p->samples[slot].changed = true;
}

static void queue_input(vt_client_runtime *rt, vt_input input) {
  if (rt->paused || !vt_client_can_present(rt)) {
    return;
  }
  queue_input_raw(rt, input);
}

static bool pad_axes_equal(const vt_pad_axes *a, const vt_pad_axes *b) {
  return a->left_x == b->left_x && a->left_y == b->left_y &&
         a->right_x == b->right_x && a->right_y == b->right_y &&
         a->left_trigger == b->left_trigger &&
         a->right_trigger == b->right_trigger;
}

void vt_client_set_pad_state(vt_client_runtime *rt, uint16_t held_mask,
                             const vt_pad_axes *axes) {
  if (!rt || !rt->priv) {
    return;
  }
  vt_client_priv *p = rt->priv;
  vt_pad_axes next = axes ? *axes : (vt_pad_axes){0};
  if (p->pad_held == held_mask && pad_axes_equal(&p->pad_axes, &next)) {
    return;
  }
  p->pad_held = held_mask;
  p->pad_axes = next;
  queue_input(
      rt, (vt_input){.device = VT_DEVICE_GAMEPAD,
                     .state = {.pad_buttons = held_mask, .pad_axes = next}});
}

void vt_client_set_pad_held(vt_client_runtime *rt, uint16_t held_mask) {
  vt_client_set_pad_state(rt, held_mask, NULL);
}

void vt_client_queue_key(vt_client_runtime *rt, uint8_t scancode, bool down) {
  if (!rt || !rt->priv) {
    return;
  }
  vt_client_priv *p = rt->priv;
  if (rt->focused && rt->grant.lease && !rt->release &&
      vt_client_can_present(rt) &&
      vt_client_input_endpoint(rt, VT_DEVICE_KEYBOARD)) {
    uint8_t bit = (uint8_t)(1u << (scancode % 8));
    if (down) {
      p->keys[scancode / 8] |= bit;
    } else {
      p->keys[scancode / 8] &= (uint8_t)~bit;
    }
  }
  queue_input(rt, (vt_input){.device = VT_DEVICE_KEYBOARD,
                             .state.key = {scancode, down}});
}

static void queue_pointer_input(vt_client_runtime *rt, vt_input in) {
  if (!rt || !rt->priv) {
    return;
  }
  if (vt_client_can_present(rt)) {
    rt->priv->pointer_buttons = in.state.pointer.buttons;
  }
  in.device = VT_DEVICE_POINTER;
  queue_input(rt, in);
}

void vt_client_queue_pointer(vt_client_runtime *rt, int32_t dx, int32_t dy,
                             uint16_t buttons) {
  queue_pointer_input(
      rt,
      (vt_input){.state.pointer = {.dx = dx, .dy = dy, .buttons = buttons}});
}

void vt_client_queue_pointer_abs(vt_client_runtime *rt, uint16_t x, uint16_t y,
                                 uint16_t buttons) {
  queue_pointer_input(
      rt,
      (vt_input){.state.pointer = {
                     .buttons = buttons, .x = x, .y = y, .absolute = true}});
}

void vt_client_queue_pointer_wheel(vt_client_runtime *rt, int16_t wheel_x,
                                   int16_t wheel_y, uint16_t buttons) {
  queue_pointer_input(rt, (vt_input){.state.pointer = {.buttons = buttons,
                                                       .wheel_x = wheel_x,
                                                       .wheel_y = wheel_y}});
}

void vt_client_set_touch(vt_client_runtime *rt, int16_t x, int16_t y,
                         bool pressed) {
  if (!rt || !rt->priv) {
    return;
  }
  vt_client_priv *p = rt->priv;
  bool changed = pressed != p->touch_pressed ||
                 (pressed && (x != p->touch_x || y != p->touch_y));
  p->touch_x = x;
  p->touch_y = y;
  p->touch_pressed = pressed;
  if (!changed) {
    return;
  }
  queue_input(rt, (vt_input){.device = VT_DEVICE_TOUCH,
                             .state.touch = {.x = pressed ? x : 0,
                                             .y = pressed ? y : 0,
                                             .pressed = pressed}});
}

bool vt_client_send_microphone(vt_client_runtime *rt, const int16_t *mono,
                               size_t frame_count, uint32_t sample_rate) {
  if (!rt || !rt->priv || !rt->ready || !rt->grant.lease || rt->release ||
      (!rt->state.manifest.multi_media && !vt_client_can_present(rt)) ||
      !rt->mic_stream || !rt->state.manifest.microphone || !mono ||
      !frame_count) {
    return false;
  }
  vt_client_priv *p = rt->priv;
  size_t offset = 0;
  while (offset < frame_count) {
    size_t chunk = frame_count - offset;
    if (chunk > 512) {
      chunk = 512;
    }
    qlinq_send_result_t result =
        vt_net_send_microphone(rt->mic_stream, &rt->grant, sample_rate,
                               p->mic_sample, mono + offset, chunk);
    if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
      return false;
    }
    if (result == QLINQ_SEND_WOULD_BLOCK ||
        result == QLINQ_SEND_NO_SUBSCRIBERS) {
      break;
    }
    p->mic_sample += chunk;
    offset += chunk;
  }
  return offset > 0;
}

static bool encode_camera_job(void *opaque, const void *input, void *output) {
  vt_client_runtime *rt = opaque;
  const cam_encode_job *job = input;
  cam_encode_result *res = output;
  vt_client_priv *p = rt->priv;
  res->size = 0;
  res->keyframe = false;
  if (!job->pixels || !job->width || !job->height || !job->fps ||
      !job->bitrate_kbps) {
    return false;
  }
  if (!res->bytes) {
    res->bytes = malloc(VT_VIDEO_ENCODED_MAX);
    if (!res->bytes) {
      return false;
    }
    res->cap = VT_VIDEO_ENCODED_MAX;
  }
  vt_video frame = {
      .width = job->width,
      .height = job->height,
      .pts_ns = job->pts_ns,
      .format = job->format,
  };
  if (job->format == VT_PIXFMT_YUV420P) {
    size_t y_size = (size_t)job->width * job->height;
    size_t cw = job->width / 2u;
    size_t uv_size = cw * (job->height / 2u);
    frame.planes[0] = job->pixels;
    frame.planes[1] = job->pixels + y_size;
    frame.planes[2] = job->pixels + y_size + uv_size;
    frame.plane_pitch[0] = job->width;
    frame.plane_pitch[1] = cw;
    frame.plane_pitch[2] = cw;
  } else {
    frame.pixels = (const uint16_t *)job->pixels;
    frame.pitch_bytes = (size_t)job->width * 2u;
  }
  size_t n = vt_predictive_encode(&p->cam_encoder, VT_VIDEO_H264, &frame,
                                  job->fps, job->bitrate_kbps, job->force_key,
                                  res->bytes, res->cap, &res->keyframe);
  if (!n) {
    return false;
  }
  res->grant = job->grant;
  res->width = job->width;
  res->height = job->height;
  res->occupied = job->occupied;
  res->pts_ns = job->pts_ns;
  res->size = n;
  return true;
}

static void flush_camera_worker(vt_client_runtime *rt) {
  if (!rt || !rt->priv || !rt->priv->cam_worker) {
    return;
  }
  vt_client_priv *p = rt->priv;
  bool ok = false;
  const cam_encode_result *res = vt_frame_worker_take(p->cam_worker, &ok);
  if (!res || !ok || !res->size) {
    return;
  }
  if (!rt->ready || rt->release || !rt->cam_stream || !rt->grant.lease ||
      res->grant.generation != rt->grant.generation ||
      res->grant.seat != rt->grant.seat ||
      res->grant.lease != rt->grant.lease) {
    return;
  }
  uint64_t seq = ++p->cam_seq;
  qlinq_send_result_t sent = vt_net_send_camera(
      rt->cam_stream, &rt->grant, seq, res->width, res->height, VT_VIDEO_H264,
      res->keyframe, res->pts_ns, res->bytes, res->size);
  if (sent == QLINQ_SEND_SENT || sent == QLINQ_SEND_BUFFERED) {
    p->cam_last_occupied = res->occupied;
    if (res->keyframe) {
      p->cam_last_key_ns = vt_ipc_now();
    }
  }
}

bool vt_client_send_camera_frame(vt_client_runtime *rt, const vt_video *frame,
                                 unsigned fps, unsigned bitrate_kbps,
                                 bool force_key) {
  if (!rt || !rt->priv || !rt->ready || !rt->grant.lease || rt->release ||
      !rt->cam_stream || !rt->state.manifest.camera ||
      !rt->state.manifest.multi_media || !frame || !fps || !bitrate_kbps ||
      !vt_predictive_dimensions_supported(VT_VIDEO_H264, frame->width,
                                          frame->height)) {
    return false;
  }
  vt_client_priv *p = rt->priv;
  flush_camera_worker(rt);
  bool is_yuv = frame->format == VT_PIXFMT_YUV420P;
  size_t need = 0;
  if (is_yuv) {
    if (!frame->planes[0] || !frame->planes[1] || !frame->planes[2] ||
        frame->plane_pitch[0] < frame->width ||
        frame->plane_pitch[1] < frame->width / 2u ||
        frame->plane_pitch[2] < frame->width / 2u) {
      return false;
    }
    size_t y_size = (size_t)frame->width * frame->height;
    size_t uv_size = (size_t)(frame->width / 2u) * (frame->height / 2u);
    need = y_size + 2u * uv_size;
  } else if (frame->format == VT_PIXFMT_RGB565) {
    if (!frame->pixels || frame->pitch_bytes < (size_t)frame->width * 2u) {
      return false;
    }
    need = (size_t)frame->width * frame->height * 2u;
  } else {
    return false;
  }
  if (!p->cam_worker) {
    p->cam_worker = vt_frame_worker_open_ex(
        sizeof(cam_encode_job), sizeof(cam_encode_result), encode_camera_job,
        free_cam_encode_job, free_cam_encode_result, rt);
    if (!p->cam_worker) {
      return false;
    }
  }
  bool pending_input = vt_frame_worker_input_pending(p->cam_worker);
  cam_encode_job *job = vt_frame_worker_input(p->cam_worker);
  if (need > job->pixels_cap) {
    uint8_t *grown = realloc(job->pixels, need);
    if (!grown) {
      return false;
    }
    job->pixels = grown;
    job->pixels_cap = need;
  }
  if (is_yuv) {
    uint32_t w = frame->width;
    uint32_t h = frame->height;
    uint32_t cw = w / 2u;
    uint32_t ch = h / 2u;
    uint8_t *dy = job->pixels;
    uint8_t *du = dy + (size_t)w * h;
    uint8_t *dv = du + (size_t)cw * ch;
    for (uint32_t y = 0; y < h; y++) {
      memcpy(dy + (size_t)y * w,
             frame->planes[0] + (size_t)y * frame->plane_pitch[0], w);
    }
    for (uint32_t y = 0; y < ch; y++) {
      memcpy(du + (size_t)y * cw,
             frame->planes[1] + (size_t)y * frame->plane_pitch[1], cw);
      memcpy(dv + (size_t)y * cw,
             frame->planes[2] + (size_t)y * frame->plane_pitch[2], cw);
    }
  } else {
    size_t row = (size_t)frame->width * 2u;
    const uint8_t *src = (const uint8_t *)frame->pixels;
    for (uint32_t y = 0; y < frame->height; y++) {
      memcpy(job->pixels + (size_t)y * row,
             src + (size_t)y * frame->pitch_bytes, row);
    }
  }
  uint64_t now_ns = vt_ipc_now();
  bool need_key = force_key || !p->cam_submitted ||
                  p->cam_last_occupied != rt->state.occupied_endpoints ||
                  now_ns - p->cam_last_key_ns >= UINT64_C(3000000000);
  job->grant = rt->grant;
  job->width = frame->width;
  job->height = frame->height;
  job->occupied = rt->state.occupied_endpoints;
  job->fps = fps;
  job->bitrate_kbps = bitrate_kbps;
  job->force_key = need_key || (pending_input && job->force_key);
  job->pts_ns = frame->pts_ns ? frame->pts_ns : now_ns;
  job->format = frame->format;
  p->cam_submitted = true;
  if (need_key) {
    p->cam_last_occupied = rt->state.occupied_endpoints;
    p->cam_last_key_ns = now_ns;
  }
  vt_frame_worker_submit(p->cam_worker);
  return true;
}

uint64_t vt_client_send_app_message(vt_client_runtime *rt,
                                    const uint8_t *payload,
                                    size_t payload_len) {
  if (!rt || !rt->priv || !rt->ready || !rt->requests || !rt->have_state ||
      !rt->state.app_id[0] || !rt->state.manifest.app_messages ||
      payload_len > VT_APP_MSG_MAX || (payload_len && !payload)) {
    return 0;
  }
  vt_client_priv *p = rt->priv;
  uint64_t req_id = ++p->request_id;
  qlinq_send_result_t res =
      vt_net_send_app_message(rt->requests, ++p->send_id, rt->id, req_id,
                              rt->state.generation, payload, payload_len);
  if (res == QLINQ_SEND_FAILED || res == QLINQ_SEND_INVALID ||
      res == QLINQ_SEND_WOULD_BLOCK || res == QLINQ_SEND_NO_SUBSCRIBERS) {
    return 0;
  }
  return req_id;
}

uint64_t vt_client_claim_input(vt_client_runtime *rt, uint64_t binding) {
  if (!rt || !rt->priv || !rt->ready || !rt->requests || !rt->have_state ||
      !rt->state.generation || !binding) {
    return 0;
  }
  vt_client_priv *p = rt->priv;
  uint64_t req_id = ++p->request_id;
  vt_binding_grant grant = {
      .generation = rt->state.generation,
      .binding = binding,
      .lease = 0,
  };
  qlinq_send_result_t res = vt_net_send_input_claim(
      rt->requests, ++p->send_id, rt->id, req_id, VT_NET_CLAIM, &grant);
  if (res == QLINQ_SEND_FAILED || res == QLINQ_SEND_INVALID ||
      res == QLINQ_SEND_WOULD_BLOCK || res == QLINQ_SEND_NO_SUBSCRIBERS) {
    return 0;
  }
  return req_id;
}

uint64_t vt_client_release_input(vt_client_runtime *rt,
                                 const vt_binding_grant *grant) {
  if (!rt || !rt->priv || !rt->ready || !rt->requests || !grant ||
      !grant->generation || !grant->binding || !grant->lease) {
    return 0;
  }
  vt_client_priv *p = rt->priv;
  uint64_t req_id = ++p->request_id;
  qlinq_send_result_t res = vt_net_send_input_claim(
      rt->requests, ++p->send_id, rt->id, req_id, VT_NET_RELEASE, grant);
  if (res == QLINQ_SEND_FAILED || res == QLINQ_SEND_INVALID ||
      res == QLINQ_SEND_WOULD_BLOCK || res == QLINQ_SEND_NO_SUBSCRIBERS) {
    return 0;
  }
  return req_id;
}

uint64_t vt_client_send_input_data(vt_client_runtime *rt,
                                   const vt_binding_grant *grant,
                                   const uint8_t *data, size_t size) {
  if (!rt || !rt->priv || !rt->ready || !rt->events_stream || !grant ||
      !grant->generation || !grant->binding || !grant->lease || !data ||
      !size || size > VT_INPUT_DATA_MAX) {
    return 0;
  }
  vt_client_priv *p = rt->priv;
  uint64_t seq = ++p->sequence;
  qlinq_send_result_t res =
      vt_net_send_input_data(rt->events_stream, grant, seq, data, size);
  if (res == QLINQ_SEND_FAILED || res == QLINQ_SEND_INVALID ||
      res == QLINQ_SEND_WOULD_BLOCK || res == QLINQ_SEND_NO_SUBSCRIBERS) {
    return 0;
  }
  return seq;
}

void vt_client_neutralize_input(vt_client_runtime *rt) {
  if (!rt || !rt->priv) {
    return;
  }
  vt_client_priv *p = rt->priv;
  bool desktop = rt->grant.lease && !rt->release &&
                 !vt_client_input_endpoint(rt, VT_DEVICE_GAMEPAD);
  if (desktop) {
    for (unsigned code = 0; code < VT_NET_KEY_BYTES * 8; code++) {
      if (p->keys[code / 8] & (1u << (code % 8))) {
        queue_input_raw(rt, (vt_input){.device = VT_DEVICE_KEYBOARD,
                                       .state.key = {(uint8_t)code, false}});
      }
    }
    if (p->pointer_buttons) {
      queue_input_raw(rt, (vt_input){.device = VT_DEVICE_POINTER,
                                     .state.pointer = {.dx = 0, .dy = 0}});
    }
  } else {
    p->input_count = 0;
  }
  p->pointer_buttons = 0;
  memset(p->keys, 0, sizeof(p->keys));
  p->pad_held = 0;
  p->pad_axes = (vt_pad_axes){0};
  p->pad_at = 0;
  p->desktop_at = 0;
  p->touch_pressed = false;
  p->touch_at = 0;
}

void vt_client_note_stream_video(vt_client_runtime *rt, uint64_t sequence,
                                 size_t payload_bytes) {
  if (!rt || !rt->priv) {
    return;
  }
  vt_client_priv *p = rt->priv;
  flush_camera_worker(rt);
  uint64_t now = vt_ipc_now();
  /* deduplicate companion screens sharing or lagging on a frame sequence */
  if (sequence && sequence <= p->stream_fps_last_seq) {
    rt->perf.window_bytes += payload_bytes;
    return;
  }
  p->stream_fps_last_seq = sequence;
  if (p->last_frame_present_ns && now > p->last_frame_present_ns) {
    uint64_t gap_ms = (now - p->last_frame_present_ns) / UINT64_C(1000000);
    if (gap_ms > p->report_window_max_freeze_ms) {
      p->report_window_max_freeze_ms =
          gap_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)gap_ms;
    }
    if (gap_ms > rt->max_freeze_ms) {
      rt->max_freeze_ms = gap_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)gap_ms;
    }
    if (gap_ms > 50) {
      rt->freeze_count++;
    }
  }
  p->last_frame_present_ns = now;
  p->report_window_frames++;
  vt_client_perf_note_video(&rt->perf, now, payload_bytes, 0.0);
}

static void begin_request(vt_client_runtime *rt, vt_net_request request,
                          uint64_t now) {
  vt_client_priv *p = rt->priv;
  request.id = ++p->request_id;
  request.participant = rt->id;
  p->pending = request;
  p->retry_at = now;
}

size_t vt_client_get_display_health(const vt_client_runtime *rt,
                                    vt_client_display_health *out,
                                    size_t capacity) {
  return rt && rt->priv
             ? vt_streams_health(rt->priv->streams, out, capacity, vt_ipc_now())
             : 0;
}

static void service_quality_report(vt_client_runtime *rt, uint64_t now) {
  vt_client_priv *p = rt->priv;
  if (!rt->ready || !rt->requests || (rt->invited && !rt->have_welcome)) {
    return;
  }
  if (!p->report_window_start_ns) {
    p->report_window_start_ns = now;
    p->report_next_at_ns = now + p->report_interval_ns;
    p->report_last_video_missing = rt->video_missing;
    return;
  }
  if (now < p->report_next_at_ns) {
    return;
  }
  uint64_t elapsed_ms = (now - p->report_window_start_ns) / UINT64_C(1000000);
  if (!elapsed_ms) {
    elapsed_ms = 1;
  }
  uint32_t max_freeze = p->report_window_max_freeze_ms;
  vt_client_display_health health[VT_CATALOG_TRACKS];
  size_t displays = vt_client_get_display_health(rt, health, VT_CATALOG_TRACKS);
  for (size_t i = 0; i < displays && i < VT_CATALOG_TRACKS; i++) {
    uint64_t gap = health[i].age_ms > health[i].max_gap_ms
                       ? health[i].age_ms
                       : health[i].max_gap_ms;
    if (gap > max_freeze)
      max_freeze = gap > UINT16_MAX ? UINT16_MAX : (uint32_t)gap;
  }
  if (rt->have_video && vt_client_wants_app(rt) && p->last_frame_present_ns &&
      now > p->last_frame_present_ns) {
    uint64_t stall_ms = (now - p->last_frame_present_ns) / UINT64_C(1000000);
    if (stall_ms > max_freeze) {
      max_freeze = stall_ms > UINT16_MAX ? UINT16_MAX : (uint32_t)stall_ms;
    }
  }
  uint64_t dropped = rt->video_missing >= p->report_last_video_missing
                         ? rt->video_missing - p->report_last_video_missing
                         : 0;
  int32_t rtt = vt_client_get_rtt_ms(rt);
  vt_net_delivery_stats dstats = {0};
  vt_client_get_delivery_stats(rt, &dstats);
  uint8_t delivery = VT_NET_DELIVERY_UNICAST;
  if (rt->multicast) {
    if (dstats.group_packets_received > 0) {
      delivery = VT_NET_DELIVERY_NATIVE_SSM;
    } else if (dstats.group_fallbacks > 0) {
      delivery = VT_NET_DELIVERY_FALLBACK;
    }
  }
  uint64_t backlog =
      p->predictive_count +
      (p->decoder && vt_frame_worker_input_pending(p->decoder) ? 1u : 0u);
  vt_net_quality_report report = {
      .participant = rt->id,
      .fps_tenths = clamp_u16(
          ((uint64_t)p->report_window_frames * 10000u + elapsed_ms / 2) /
          elapsed_ms),
      .max_freeze_ms = clamp_u16(max_freeze),
      .freeze_count = clamp_u16(rt->freeze_count),
      .audio_gaps = clamp_u16(p->report_window_audio_gaps),
      .input_latency_ms = rt->have_latency
                              ? clamp_u16((uint64_t)(rt->latency_ms >= 0.0
                                                         ? rt->latency_ms + 0.5
                                                         : 0.0))
                              : UINT16_MAX,
      .rtt_ms = rtt >= 0 ? clamp_u16((uint64_t)rtt) : UINT16_MAX,
      .video_dropped = clamp_u16(dropped),
      .decode_backlog = clamp_u16(backlog),
      .delivery_mode = delivery,
  };
  if (report.rtt_ms == UINT16_MAX && rtt >= 0) {
    report.rtt_ms = UINT16_MAX - 1;
  }
  if (report.input_latency_ms == UINT16_MAX && rt->have_latency) {
    report.input_latency_ms = UINT16_MAX - 1;
  }
  qlinq_send_result_t res =
      vt_net_send_report(rt->requests, ++p->send_id, &report);
  if (res == QLINQ_SEND_WOULD_BLOCK || res == QLINQ_SEND_NO_SUBSCRIBERS) {
    p->report_next_at_ns = now + UINT64_C(50000000);
    return;
  }
  if (res != QLINQ_SEND_FAILED && res != QLINQ_SEND_INVALID) {
    rt->reports_sent++;
    rt->last_report = report;
  }
  vt_streams_health_reset_window(p->streams);
  p->report_window_start_ns = now;
  p->report_next_at_ns = now + p->report_interval_ns;
  p->report_window_frames = 0;
  p->report_window_max_freeze_ms = 0;
  p->report_window_audio_gaps = 0;
  p->report_last_video_missing = rt->video_missing;
}

static bool service_requests(vt_client_runtime *rt, uint64_t now) {
  vt_client_priv *p = rt->priv;
  if (!rt->ready) {
    return true;
  }
  if ((!rt->have_welcome || p->hello_dirty) && rt->requests &&
      now >= p->hello_retry_at) {
    bool observer = rt->observe || (p->explicit_discover && !p->allow_play);
    qlinq_send_result_t res = vt_net_send_hello(rt->requests, ++p->send_id,
                                                rt->id, observer, rt->nickname);
    bool retry_fast =
        res == QLINQ_SEND_WOULD_BLOCK || res == QLINQ_SEND_NO_SUBSCRIBERS;
    if (!retry_fast && res != QLINQ_SEND_FAILED && res != QLINQ_SEND_INVALID) {
      p->hello_dirty = false;
    }
    p->hello_retry_at = now + (retry_fast ? 20000000 : 250000000);
  }
  if (p->explicit_discover && !p->allow_play)
    return true;
  bool playable = vt_client_can_present(rt);
  if (playable) {
    service_quality_report(rt, now);
  } else if (p->report_window_start_ns) {
    reset_report_window(p);
  }
  if (rt->observe) {
    return true;
  }
  if (!p->pending.id) {
    if ((rt->release || !playable) && rt->grant.lease) {
      begin_request(
          rt, (vt_net_request){.operation = VT_NET_RELEASE, .grant = rt->grant},
          now);
    } else if (!rt->grant.lease &&
               (rt->focused || rt->state.manifest.multi_media) &&
               rt->can_play && (!rt->invited || rt->have_welcome) && playable &&
               now >= p->claim_at) {
      uint32_t target =
          rt->seat
              ? (vt_client_seat_exists(&rt->state, rt->seat) ? rt->seat : 0)
              : (rt->want_any_seat ? vt_find_open_seat(&rt->state) : 0);
      if (rt->seat && vt_client_seat_exists(&rt->state, rt->seat) &&
          vt_client_seat_lease(&rt->state, rt->seat)) {
        if (!p->occupied_notified) {
          char msg[96];
          snprintf(msg, sizeof(msg),
                   "Player %u is occupied - watching until available",
                   rt->seat);
          notify_toast(rt, VT_TOAST_WARN, msg);
          p->occupied_notified = true;
        }
      } else if (!rt->seat && rt->want_any_seat && !target) {
        if (rt->state.manifest.endpoint_count && !p->occupied_notified) {
          notify_toast(rt, VT_TOAST_WARN,
                       "All seats are occupied - watching until one opens");
          p->occupied_notified = true;
        }
      } else if (target) {
        rt->release = false;
        begin_request(
            rt,
            (vt_net_request){
                .operation = VT_NET_CLAIM,
                .grant = {.generation = rt->state.generation, .seat = target}},
            now);
      }
    }
  }
  if (!p->pending.id) {
    return true;
  }
  if (now >= p->retry_at) {
    uint8_t bytes[VT_NET_REQUEST_SIZE];
    vt_net_encode_request(bytes, &p->pending);
    qlinq_record_t record = {.sequence = ++p->send_id,
                             .data = bytes,
                             .size = sizeof(bytes),
                             .priority = VT_NET_PRIO_HIGH};
    qlinq_send_result_t result = qlinq_stream_send(rt->requests, &record);
    if (result == QLINQ_SEND_INVALID || result == QLINQ_SEND_FAILED) {
      fputs("Could not send Vultitap seat request.\n", stderr);
      return false;
    }
    p->retry_at = now + (result == QLINQ_SEND_WOULD_BLOCK ||
                                 result == QLINQ_SEND_NO_SUBSCRIBERS
                             ? 20000000
                             : 250000000);
  }
  return true;
}

static int send_neutral_input(vt_client_runtime *rt, vt_input input) {
  qlinq_send_result_t res =
      vt_net_send_input(rt->events_stream, &rt->grant, &input);
  if (res == QLINQ_SEND_FAILED || res == QLINQ_SEND_INVALID) {
    return -1;
  }
  return (res != QLINQ_SEND_WOULD_BLOCK && res != QLINQ_SEND_NO_SUBSCRIBERS)
             ? 1
             : 0;
}

static bool service_input(vt_client_runtime *rt, uint64_t now) {
  vt_client_priv *p = rt->priv;
  bool active = rt->focused || rt->state.manifest.multi_media;
  if (!rt->ready || !rt->grant.lease || rt->release || !active) {
    return true;
  }
  const vt_endpoint *endpoint = vt_client_input_endpoint(rt, VT_DEVICE_GAMEPAD);
  if (!vt_client_can_present(rt)) {
    /* immediately neutralize held inputs while seat release is in flight */
    vt_client_neutralize_input(rt);
    vt_pad_axes zero_axes = {0};
    if (endpoint &&
        (p->pad_mask || !pad_axes_equal(&p->pad_sent_axes, &zero_axes))) {
      int rc = send_neutral_input(rt, (vt_input){
                                          .device = VT_DEVICE_GAMEPAD,
                                          .seat = endpoint->seat,
                                          .endpoint = endpoint->endpoint,
                                          .sequence = ++p->sequence,
                                          .state.pad_buttons = 0,
                                      });
      if (rc < 0) {
        return false;
      }
      if (rc > 0) {
        p->pad_mask = 0;
        p->pad_sent_axes = zero_axes;
      }
    }
    const vt_endpoint *touch = vt_client_input_endpoint(rt, VT_DEVICE_TOUCH);
    if (touch && p->touch_sent_pressed) {
      int rc = send_neutral_input(rt, (vt_input){
                                          .device = VT_DEVICE_TOUCH,
                                          .seat = touch->seat,
                                          .endpoint = touch->endpoint,
                                          .sequence = ++p->sequence,
                                          .state.touch = {0},
                                      });
      if (rc < 0) {
        return false;
      }
      if (rc > 0) {
        p->touch_sent_pressed = false;
      }
    }
    while (p->input_count) {
      qlinq_send_result_t res = vt_net_send_input(rt->events_stream, &rt->grant,
                                                  &p->inputs[p->input_head]);
      if (res == QLINQ_SEND_WOULD_BLOCK || res == QLINQ_SEND_NO_SUBSCRIBERS) {
        break;
      }
      if (res == QLINQ_SEND_FAILED || res == QLINQ_SEND_INVALID) {
        return false;
      }
      p->input_head = (p->input_head + 1) % VT_CLIENT_INPUT_QUEUE;
      p->input_count--;
    }
    return true;
  }
  if (!endpoint && rt->paused) {
    /* flush queued release events, then pause refreshes so host neutralizes */
    while (p->input_count) {
      qlinq_send_result_t result = vt_net_send_input(
          rt->events_stream, &rt->grant, &p->inputs[p->input_head]);
      if (result == QLINQ_SEND_WOULD_BLOCK ||
          result == QLINQ_SEND_NO_SUBSCRIBERS) {
        break;
      }
      if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
        return false;
      }
      p->input_head = (p->input_head + 1) % VT_CLIENT_INPUT_QUEUE;
      p->input_count--;
    }
    return true;
  }
  /* deliver reliable state transitions and events first, in exact order */
  while (p->input_count) {
    const vt_input *ev = &p->inputs[p->input_head];
    qlinq_send_result_t result =
        vt_net_send_input(rt->events_stream, &rt->grant, ev);
    if (result == QLINQ_SEND_WOULD_BLOCK ||
        result == QLINQ_SEND_NO_SUBSCRIBERS) {
      break;
    }
    if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
      return false;
    }
    if (ev->device == VT_DEVICE_GAMEPAD) {
      p->pad_mask = ev->state.pad_buttons;
      p->pad_sent_axes = ev->state.pad_axes;
      p->pad_at = now + VT_NET_INPUT_INTERVAL_NS;
      p->desktop_at = now + 4 * VT_NET_INPUT_INTERVAL_NS;
    } else if (ev->device == VT_DEVICE_TOUCH) {
      p->touch_sent_x = ev->state.touch.x;
      p->touch_sent_y = ev->state.touch.y;
      p->touch_sent_pressed = ev->state.touch.pressed;
      p->touch_at = now + VT_NET_INPUT_INTERVAL_NS;
      p->desktop_at = now + 4 * VT_NET_INPUT_INTERVAL_NS;
    }
    p->input_head = (p->input_head + 1) % VT_CLIENT_INPUT_QUEUE;
    p->input_count--;
  }
  uint16_t mask = endpoint && !rt->paused ? p->pad_held : 0;
  vt_pad_axes axes = endpoint && !rt->paused ? p->pad_axes : (vt_pad_axes){0};
  bool changed = endpoint && (!p->pad_at || mask != p->pad_mask ||
                              !pad_axes_equal(&axes, &p->pad_sent_axes));
  if (!p->input_count && changed) {
    uint64_t sequence = ++p->sequence;
    vt_input input = {
        .device = VT_DEVICE_GAMEPAD,
        .seat = endpoint->seat,
        .endpoint = endpoint->endpoint,
        .sequence = sequence,
        .state = {.pad_buttons = mask, .pad_axes = axes},
    };
    qlinq_send_result_t result =
        vt_net_send_input(rt->events_stream, &rt->grant, &input);
    if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
      return false;
    }
    if (result != QLINQ_SEND_WOULD_BLOCK &&
        result != QLINQ_SEND_NO_SUBSCRIBERS) {
      size_t slot = sequence % VT_CLIENT_INPUT_QUEUE;
      p->samples[slot].sequence = sequence;
      p->samples[slot].queued_ns = now;
      p->samples[slot].changed = true;
      p->pad_mask = mask;
      p->pad_sent_axes = axes;
      p->pad_at = now + VT_NET_INPUT_INTERVAL_NS;
      p->desktop_at = now + 4 * VT_NET_INPUT_INTERVAL_NS;
    }
  }
  const vt_endpoint *touch = vt_client_input_endpoint(rt, VT_DEVICE_TOUCH);
  if (touch && !p->input_count) {
    bool pressed = !rt->paused && p->touch_pressed;
    int16_t tx = pressed ? p->touch_x : 0;
    int16_t ty = pressed ? p->touch_y : 0;
    bool touch_changed =
        !p->touch_at || pressed != p->touch_sent_pressed ||
        (pressed && (tx != p->touch_sent_x || ty != p->touch_sent_y));
    if (touch_changed) {
      vt_input input = {
          .device = VT_DEVICE_TOUCH,
          .seat = touch->seat,
          .endpoint = touch->endpoint,
          .sequence = ++p->sequence,
          .state.touch = {.x = tx, .y = ty, .pressed = pressed},
      };
      qlinq_send_result_t result =
          vt_net_send_input(rt->events_stream, &rt->grant, &input);
      if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
        return false;
      }
      if (result != QLINQ_SEND_WOULD_BLOCK &&
          result != QLINQ_SEND_NO_SUBSCRIBERS) {
        p->touch_sent_x = tx;
        p->touch_sent_y = ty;
        p->touch_sent_pressed = pressed;
        p->touch_at = now + VT_NET_INPUT_INTERVAL_NS;
        p->desktop_at = now + 4 * VT_NET_INPUT_INTERVAL_NS;
      }
    }
  }
  /* send steady-state resync on reliable events_stream so it stays strictly
   * ordered behind edges while still restoring held controls after outage */
  if (!p->input_count && now >= p->desktop_at) {
    bool resync_ok = true;
    if (endpoint) {
      uint64_t sequence = ++p->sequence;
      vt_input input = {
          .device = VT_DEVICE_GAMEPAD,
          .seat = endpoint->seat,
          .endpoint = endpoint->endpoint,
          .sequence = sequence,
          .state = {.pad_buttons = mask, .pad_axes = axes},
      };
      qlinq_send_result_t result =
          vt_net_send_input(rt->events_stream, &rt->grant, &input);
      if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
        return false;
      }
      if (result == QLINQ_SEND_WOULD_BLOCK ||
          result == QLINQ_SEND_NO_SUBSCRIBERS) {
        resync_ok = false;
      } else {
        if (p->trace) {
          size_t slot = sequence % VT_CLIENT_INPUT_QUEUE;
          p->samples[slot].sequence = sequence;
          p->samples[slot].queued_ns = now;
          p->samples[slot].changed = false;
        }
        p->pad_mask = mask;
        p->pad_at = now + VT_NET_INPUT_INTERVAL_NS;
      }
    }
    if (touch && resync_ok) {
      bool pressed = !rt->paused && p->touch_pressed;
      int16_t tx = pressed ? p->touch_x : 0;
      int16_t ty = pressed ? p->touch_y : 0;
      vt_input input = {
          .device = VT_DEVICE_TOUCH,
          .seat = touch->seat,
          .endpoint = touch->endpoint,
          .sequence = ++p->sequence,
          .state.touch = {.x = tx, .y = ty, .pressed = pressed},
      };
      qlinq_send_result_t result =
          vt_net_send_input(rt->events_stream, &rt->grant, &input);
      if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
        return false;
      }
      if (result == QLINQ_SEND_WOULD_BLOCK ||
          result == QLINQ_SEND_NO_SUBSCRIBERS) {
        resync_ok = false;
      } else {
        p->touch_sent_x = tx;
        p->touch_sent_y = ty;
        p->touch_sent_pressed = pressed;
        p->touch_at = now + VT_NET_INPUT_INTERVAL_NS;
      }
    }
    if (!endpoint && !touch && resync_ok) {
      qlinq_send_result_t result =
          vt_net_send_desktop_state(rt->events_stream, &rt->grant,
                                    ++p->sequence, p->keys, p->pointer_buttons);
      if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
        return false;
      }
      if (result == QLINQ_SEND_WOULD_BLOCK ||
          result == QLINQ_SEND_NO_SUBSCRIBERS) {
        resync_ok = false;
      }
    }
    if (resync_ok) {
      p->desktop_at = now + 4 * VT_NET_INPUT_INTERVAL_NS;
    }
  }
  /* keep the lease alive on the datagram channel without mutating app state */
  if (!p->input_count && now >= p->pad_at) {
    qlinq_send_result_t result =
        vt_net_send_refresh(rt->pad_stream, &rt->grant, ++p->sequence);
    if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
      return false;
    }
    if (result != QLINQ_SEND_WOULD_BLOCK &&
        result != QLINQ_SEND_NO_SUBSCRIBERS) {
      p->pad_at = now + VT_NET_INPUT_INTERVAL_NS;
    }
  }
  return true;
}

static void apply_decision(vt_client_runtime *rt,
                           const vt_net_decision *decision) {
  vt_client_priv *p = rt->priv;
  if (!p->pending.id || decision->id != p->pending.id ||
      decision->participant != rt->id) {
    return;
  }
  if (p->pending.operation == VT_NET_CLAIM) {
    if (decision->accepted && decision->grant.lease != 0 &&
        decision->grant.seat == p->pending.grant.seat &&
        decision->grant.generation == rt->state.generation &&
        decision->grant.lease ==
            vt_client_seat_lease(&rt->state, decision->grant.seat)) {
      rt->grant = decision->grant;
      if (rt->want_any_seat && !rt->seat) {
        rt->seat = decision->grant.seat;
        rt->want_any_seat = false;
      }
      rt->can_play = true;
      p->occupied_notified = false;
      if (rt->seat != rt->grant.seat || !vt_client_wants_app(rt)) {
        rt->release = true;
      }
      p->pad_at = 0;
      p->desktop_at = 0;
      if (rt->callbacks.on_seat_claimed) {
        rt->callbacks.on_seat_claimed(rt->callbacks.opaque, &rt->grant);
      }
      if (rt->state.manifest.multi_media) {
        (void)vt_streams_sync(p->streams, rt);
      }
      char msg[64];
      snprintf(msg, sizeof(msg), "Playing as Player %u", rt->grant.seat);
      notify_toast(rt, VT_TOAST_INFO, msg);
    } else {
      if (rt->want_any_seat && rt->can_play &&
          vt_client_seat_lease(&rt->state, p->pending.grant.seat)) {
        p->claim_at = vt_ipc_now() + UINT64_C(50000000);
      } else if (rt->invited && !rt->have_welcome &&
                 vt_client_seat_exists(&rt->state, p->pending.grant.seat) &&
                 !vt_client_seat_lease(&rt->state, p->pending.grant.seat)) {
        rt->can_play = false;
        rt->seat = 0;
        rt->want_any_seat = false;
        notify_toast(rt, VT_TOAST_WARN, "Spectator invitation - watching only");
      } else {
        p->claim_at = vt_ipc_now() + UINT64_C(750000000);
      }
    }
  } else if (p->pending.operation == VT_NET_RELEASE) {
    clear_grant(rt);
  }
  p->pending.id = 0;
  notify_dirty(rt);
}

static bool same_manifest(const vt_net_state *a, const vt_net_state *b) {
  if (strcmp(a->app_id, b->app_id) != 0 ||
      a->manifest.width != b->manifest.width ||
      a->manifest.height != b->manifest.height ||
      a->manifest.ticks_per_second != b->manifest.ticks_per_second ||
      a->manifest.audio_rate != b->manifest.audio_rate ||
      a->manifest.endpoint_count != b->manifest.endpoint_count ||
      a->manifest.camera != b->manifest.camera ||
      a->manifest.microphone != b->manifest.microphone) {
    return false;
  }
  for (size_t i = 0; i < a->manifest.endpoint_count; i++) {
    if (a->manifest.endpoints[i].seat != b->manifest.endpoints[i].seat ||
        a->manifest.endpoints[i].endpoint !=
            b->manifest.endpoints[i].endpoint ||
        a->manifest.endpoints[i].device != b->manifest.endpoints[i].device) {
      return false;
    }
  }
  return true;
}

static bool apply_state(vt_client_runtime *rt, const vt_net_state *state) {
  vt_client_priv *p = rt->priv;
  if (rt->have_state) {
    if (state->revision <= rt->state.revision ||
        state->generation < rt->state.generation) {
      return true;
    }
    if (state->generation == rt->state.generation &&
        same_manifest(&rt->state, state)) {
      if ((rt->seat && vt_client_seat_lease(&rt->state, rt->seat) &&
           !vt_client_seat_lease(state, rt->seat)) ||
          (rt->want_any_seat && !rt->seat && vt_find_open_seat(state) != 0)) {
        p->claim_at = 0;
        p->occupied_notified = false;
      }
      if (rt->grant.lease &&
          rt->grant.lease != vt_client_seat_lease(state, rt->grant.seat)) {
        bool host_released = !rt->release && !p->pending.id;
        clear_grant(rt);
        if (p->pending.operation == VT_NET_RELEASE) {
          p->pending.id = 0;
        }
        if (host_released) {
          rt->seat = 0;
          rt->want_any_seat = false;
          notify_toast(rt, VT_TOAST_WARN, "Your controller seat was released");
        }
      }
      rt->state = *state;
      if (rt->callbacks.on_state) {
        rt->callbacks.on_state(rt->callbacks.opaque, state, false);
      }
      notify_dirty(rt);
      return true;
    }
  }
  bool had_app = p->last_app_id[0] != '\0';
  bool app_changed =
      had_app && state->app_id[0] && strcmp(p->last_app_id, state->app_id) != 0;
  if (state->app_id[0]) {
    snprintf(p->last_app_id, sizeof(p->last_app_id), "%s", state->app_id);
  }
  rt->state = *state;
  if (app_changed) {
    char msg[96];
    snprintf(msg, sizeof(msg), "Switched to %s", state->app_id);
    notify_toast(rt, VT_TOAST_INFO, msg);
  }
  if (rt->callbacks.on_state) {
    rt->callbacks.on_state(rt->callbacks.opaque, state, app_changed);
  }
  rt->have_state = true;
  clear_grant(rt);
  p->pending.id = 0;
  p->claim_at = 0;
  p->occupied_notified = false;
  return refresh_playback(rt);
}

static void match_input_echoes(vt_client_runtime *rt, const vt_video *frame,
                               uint64_t now_ns) {
  vt_client_priv *p = rt->priv;
  for (size_t i = 0;
       i < rt->state.manifest.endpoint_count && i < VT_MAX_ENDPOINTS; i++) {
    uint32_t ep = rt->state.manifest.endpoints[i].endpoint;
    for (size_t j = 0; j < frame->echo_count; j++) {
      if (frame->echoes[j].endpoint == ep) {
        p->echo[i] = frame->echoes[j].sequence;
        break;
      }
    }
  }
  for (size_t i = 0; i < rt->state.manifest.endpoint_count && rt->grant.lease;
       i++) {
    if (rt->state.manifest.endpoints[i].seat != rt->grant.seat) {
      continue;
    }
    uint64_t echo = p->echo[i];
    size_t slot = echo % VT_CLIENT_INPUT_QUEUE;
    if (echo && p->samples[slot].sequence == echo) {
      double elapsed =
          (double)(now_ns - p->samples[slot].queued_ns) / 1000000.0;
      bool changed = p->samples[slot].changed;
      if (changed) {
        rt->latency_ms = elapsed;
        rt->have_latency = true;
      }
      p->samples[slot].sequence = 0;
      if (rt->callbacks.on_input_latency) {
        rt->callbacks.on_input_latency(rt->callbacks.opaque, echo, frame->index,
                                       changed, elapsed);
      }
    }
  }
}

static keyframe_slot *find_keyframe_slot(vt_client_priv *p, uint64_t binding,
                                         bool create) {
  for (size_t i = 0; i < p->keyframe_slot_count; i++) {
    if (p->keyframe_slots[i].binding == binding) {
      return &p->keyframe_slots[i];
    }
  }
  if (!create) {
    return NULL;
  }
  if (p->keyframe_slot_count < VT_CATALOG_TRACKS) {
    keyframe_slot *slot = &p->keyframe_slots[p->keyframe_slot_count++];
    *slot = (keyframe_slot){.binding = binding};
    return slot;
  }
  for (size_t i = 0; i < p->keyframe_slot_count; i++) {
    if (!p->keyframe_slots[i].gap_sequence) {
      p->keyframe_slots[i] = (keyframe_slot){.binding = binding};
      return &p->keyframe_slots[i];
    }
  }
  return NULL;
}

static uint64_t keyframe_last_key(const vt_client_priv *p, uint64_t binding) {
  for (size_t i = 0; i < p->keyframe_slot_count; i++) {
    if (p->keyframe_slots[i].binding == binding) {
      return p->keyframe_slots[i].last_key_sequence;
    }
  }
  return 0;
}

void vt_client_note_keyframe_state(vt_client_runtime *rt, uint64_t binding,
                                   uint64_t sequence, bool is_key,
                                   bool need_key) {
  if (!rt || !rt->priv) {
    return;
  }
  keyframe_slot *slot = find_keyframe_slot(rt->priv, binding, true);
  if (!slot) {
    return;
  }
  if (is_key) {
    if (sequence > slot->last_key_sequence) {
      slot->last_key_sequence = sequence;
    }
    slot->gap_sequence = 0;
  } else if (need_key && sequence > slot->last_key_sequence) {
    slot->gap_sequence = sequence;
  }
}

static void request_keyframe_if_due(vt_client_runtime *rt, uint64_t now) {
  vt_client_priv *p = rt->priv;
  if (!rt->ready || !rt->requests) {
    return;
  }
  for (size_t i = 0; i < p->keyframe_slot_count; i++) {
    keyframe_slot *slot = &p->keyframe_slots[i];
    if (!slot->gap_sequence || now < slot->next_request_ns) {
      continue;
    }
    qlinq_send_result_t result = vt_net_request_keyframe(
        rt->requests, ++p->send_id, rt->state.generation, slot->binding);
    if (result == QLINQ_SEND_WOULD_BLOCK ||
        result == QLINQ_SEND_NO_SUBSCRIBERS) {
      /* no request was queued; retry even if the decoder gets no more frames */
      slot->next_request_ns = now + UINT64_C(5000000);
      return;
    }
    if (result != QLINQ_SEND_FAILED && result != QLINQ_SEND_INVALID &&
        p->trace) {
      fprintf(p->trace,
              "{\"event\":\"keyframe_request\",\"at_ns\":%" PRIu64
              ",\"binding\":%" PRIu64 ",\"sequence\":%" PRIu64 "}\n",
              now, slot->binding, slot->gap_sequence);
    }
    slot->gap_sequence = 0;
    slot->next_request_ns = now + UINT64_C(40000000);
  }
}

static bool present_decoded_video(vt_client_runtime *rt) {
  vt_client_priv *p = rt->priv;
  bool ok;
  const decoded_video *decoded = vt_frame_worker_take(p->decoder, &ok);
  if (!decoded || decoded->epoch != p->video_epoch) {
    return true;
  }
  if (!ok) {
    /* drop malformed decoded video frame instead of killing the client */
    return true;
  }
  if (decoded->waiting_for_keyframe) {
    vt_client_note_keyframe_state(rt, decoded->binding,
                                  decoded->timing.sequence, false, true);
    return true;
  }
  const vt_video *frame = &decoded->frame;
  if (rt->have_video &&
      (rt->video_record_sequence
           ? decoded->timing.sequence <= rt->video_record_sequence
           : frame->index <= rt->video_index)) {
    return true;
  }
  uint64_t now = vt_ipc_now();
  if (p->last_frame_present_ns && now > p->last_frame_present_ns) {
    uint64_t gap_ms = (now - p->last_frame_present_ns) / UINT64_C(1000000);
    if (gap_ms > p->report_window_max_freeze_ms) {
      p->report_window_max_freeze_ms =
          gap_ms > UINT16_MAX ? UINT16_MAX : (uint32_t)gap_ms;
    }
    if (gap_ms > rt->max_freeze_ms) {
      rt->max_freeze_ms = gap_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)gap_ms;
    }
    if (gap_ms > 50) {
      rt->freeze_count++;
    }
  }
  p->last_frame_present_ns = now;
  p->report_window_frames++;

  double dec_ms = (double)(decoded->timing.decode_end_ns -
                           decoded->timing.decode_start_ns) /
                  1000000.0;
  vt_client_perf_note_video(&rt->perf, now, decoded->timing.payload_bytes,
                            dec_ms);
  rt->presentation = decoded->timing;
  bool accepted = true;
  if (rt->callbacks.on_video_frame) {
    accepted = rt->callbacks.on_video_frame(rt->callbacks.opaque, frame,
                                            &decoded->timing);
  }
  if (!accepted) {
    return false;
  }
  rt->video_index = frame->index;
  rt->video_record_sequence = decoded->timing.sequence;
  rt->have_video = true;
  rt->frames++;
  match_input_echoes(rt, frame, now);
  notify_dirty(rt);
  return true;
}

static void submit_video(vt_client_runtime *rt, const vt_video *meta,
                         uint64_t binding, vt_video_codec codec_mode,
                         bool compact, bool raw_fallback, bool keyframe,
                         uint64_t epoch, uint64_t sequence,
                         uint64_t assembled_seq, uint64_t arrival_ns,
                         size_t wire_bytes, const uint8_t *bytes,
                         size_t length) {
  video_record *record = vt_frame_worker_input(rt->priv->decoder);
  if (length > record->capacity) {
    uint8_t *grown = realloc(record->bytes, length);
    if (!grown) {
      vt_frame_worker_cancel(rt->priv->decoder);
      return;
    }
    record->bytes = grown;
    record->capacity = length;
  }
  record->meta = *meta;
  record->binding = binding;
  record->codec_mode = codec_mode;
  record->compact = compact;
  record->raw_fallback = raw_fallback;
  record->keyframe = keyframe;
  record->epoch = epoch;
  record->sequence = sequence;
  record->assembled_seq = assembled_seq;
  record->arrival_ns = arrival_ns;
  record->wire_bytes = wire_bytes;
  record->length = length;
  if (length) {
    memcpy(record->bytes, bytes, length);
  }
  vt_frame_worker_submit(rt->priv->decoder);
}

static void pump_predictive_queue(vt_client_runtime *rt) {
  vt_client_priv *p = rt->priv;
  while (p->predictive_count && !vt_frame_worker_input_pending(p->decoder)) {
    queued_predictive *item = &p->predictive_queue[p->predictive_head];
    p->predictive_head = (p->predictive_head + 1) % VT_CLIENT_PREDICTIVE_QUEUE;
    p->predictive_count--;
    if (item->epoch == p->video_epoch) {
      submit_video(rt, &item->meta, item->binding, item->codec_mode, false,
                   false, item->keyframe, item->epoch, item->sequence,
                   item->assembled_seq, item->arrival_ns, item->wire_bytes,
                   item->bytes, item->length);
    }
    free(item->bytes);
    item->bytes = NULL;
  }
}

static bool play_opus_packet(vt_client_runtime *rt, uint64_t first,
                             uint64_t pts_ns, uint32_t audio_rate,
                             const uint8_t *opus_bytes, size_t opus_len,
                             size_t wire_bytes) {
  vt_client_priv *p = rt->priv;
  if (!opus_bytes || !opus_len || opus_len > VT_OPUS_PACKET_MAX ||
      audio_rate < 8000 || audio_rate > 192000) {
    return false;
  }
  uint64_t missing = 0;
  if (p->have_audio_sample && first < p->next_audio_sample) {
    if (p->next_audio_sample - first <= audio_rate) {
      return true;
    }
    /* large backward jump indicates an app seek or loop; resync timeline */
    vt_opus_close(&p->opus_decoder);
    p->opus_frame_samples = 0;
    p->have_audio_sample = false;
  }
  if (p->have_audio_sample) {
    missing = first - p->next_audio_sample;
  }
  size_t step =
      p->opus_frame_samples ? p->opus_frame_samples : (size_t)VT_OPUS_SAMPLES;
  if (missing > 3 * step || missing % step) {
    vt_opus_close(&p->opus_decoder);
    p->opus_frame_samples = 0;
  }
  if (missing && missing <= 3 * step && missing % step == 0) {
    for (uint64_t skipped = 0; skipped < missing; skipped += step) {
      if (vt_opus_decode(&p->opus_decoder, NULL, 0, p->pcm, step) != step) {
        return false;
      }
      uint64_t ahead_samples = missing - skipped;
      uint64_t ahead_ns =
          (ahead_samples / audio_rate) * UINT64_C(1000000000) +
          (ahead_samples % audio_rate) * UINT64_C(1000000000) / audio_rate;
      vt_audio plc = {.samples = p->pcm,
                      .frame_count = step,
                      .first_sample = p->next_audio_sample + skipped,
                      .pts_ns = pts_ns >= ahead_ns ? pts_ns - ahead_ns : 0};
      if (rt->callbacks.on_audio_block &&
          !rt->callbacks.on_audio_block(rt->callbacks.opaque, &plc, audio_rate,
                                        true, rt->protected_audio, true, 0,
                                        0)) {
        return false;
      }
    }
  }
  size_t decoded = vt_opus_decode(&p->opus_decoder, opus_bytes, opus_len,
                                  p->pcm, VT_OPUS_MAX_FRAMES);
  if (!decoded) {
    return true;
  }
  p->opus_frame_samples = decoded;
  vt_audio block = {.samples = p->pcm,
                    .frame_count = decoded,
                    .first_sample = first,
                    .pts_ns = pts_ns};
  vt_client_perf_note_audio(&rt->perf, vt_ipc_now(), wire_bytes);
  rt->blocks++;
  if (missing) {
    rt->audio_missing_samples += missing;
    rt->audio_gaps++;
    p->report_window_audio_gaps++;
  }
  p->have_audio_sample = true;
  p->next_audio_sample = block.first_sample + block.frame_count;
  if (rt->callbacks.on_audio_block &&
      !rt->callbacks.on_audio_block(rt->callbacks.opaque, &block, audio_rate,
                                    true, rt->protected_audio, false, missing,
                                    wire_bytes)) {
    return false;
  }
  return true;
}

static bool play_pcm_sample(vt_client_runtime *rt, uint32_t audio_rate,
                            const vt_stream_sample *sample, size_t wire_bytes) {
  vt_client_priv *p = rt->priv;
  if (!audio_rate || audio_rate > 192000) {
    return false;
  }
  vt_audio block = {0};
  if (!vt_audio_v1_decode_pcm(sample, p->pcm, VT_AUDIO_FRAMES, &block)) {
    return true;
  }
  block.pts_ns = sample->pts_ns;
  uint64_t missing = 0;
  if (p->have_audio_sample && block.first_sample > p->next_audio_sample) {
    missing = block.first_sample - p->next_audio_sample;
  }
  vt_client_perf_note_audio(&rt->perf, vt_ipc_now(), wire_bytes);
  rt->blocks++;
  if (missing) {
    rt->audio_missing_samples += missing;
    rt->audio_gaps++;
    p->report_window_audio_gaps++;
  }
  p->have_audio_sample = true;
  p->next_audio_sample = block.first_sample + block.frame_count;
  if (rt->callbacks.on_audio_block &&
      !rt->callbacks.on_audio_block(rt->callbacks.opaque, &block, audio_rate,
                                    false, false, false, missing, wire_bytes)) {
    return false;
  }
  return true;
}

static bool queue_protected_audio(vt_client_runtime *rt, uint64_t first,
                                  uint64_t pts_ns, uint32_t audio_rate,
                                  const uint8_t *opus_bytes, size_t opus_len,
                                  size_t wire_bytes, bool has_deadline,
                                  uint64_t playout_expires_ns) {
  vt_client_priv *p = rt->priv;
  if (!opus_bytes || !opus_len ||
      opus_len > sizeof(p->audio_reorder[0].bytes) || audio_rate < 8000 ||
      audio_rate > 192000) {
    return false;
  }
  if (p->have_audio_sample && first < p->next_audio_sample) {
    if (p->next_audio_sample - first <= audio_rate) {
      return true;
    }
    /* large backward jump indicates a checkpoint restore, seek, or loop */
    p->audio_reorder_count = 0;
    vt_opus_close(&p->opus_decoder);
    p->opus_frame_samples = 0;
    p->opus_frame_samples = 0;
    p->have_audio_sample = false;
  }
  size_t count = p->audio_reorder_count;
  size_t at = 0;
  while (at < count && p->audio_reorder[at].first_sample < first) {
    at++;
  }
  if (at < count && p->audio_reorder[at].first_sample == first) {
    return true;
  }
  if (count == VT_CLIENT_PROTECTED_AUDIO_QUEUE) {
    if (at == 0) {
      return play_opus_packet(rt, first, pts_ns, audio_rate, opus_bytes,
                              opus_len, wire_bytes);
    }
    pending_audio *oldest = &p->audio_reorder[0];
    if (!play_opus_packet(rt, oldest->first_sample, oldest->pts_ns,
                          oldest->sample_rate, oldest->bytes, oldest->length,
                          oldest->wire_bytes)) {
      return false;
    }
    count--;
    memmove(oldest, oldest + 1, count * sizeof(*oldest));
    p->audio_reorder_count = count;
    at--;
  }
  memmove(&p->audio_reorder[at + 1], &p->audio_reorder[at],
          (count - at) * sizeof(p->audio_reorder[0]));
  pending_audio *packet = &p->audio_reorder[at];
  packet->first_sample = first;
  packet->pts_ns = pts_ns;
  packet->received_at = vt_ipc_now();
  packet->has_deadline = has_deadline;
  packet->playout_expires_ns = playout_expires_ns;
  packet->sample_rate = audio_rate;
  packet->wire_bytes = wire_bytes;
  packet->length = opus_len;
  memcpy(packet->bytes, opus_bytes, opus_len);
  p->audio_reorder_count = count + 1;
  return true;
}

static bool pump_protected_audio(vt_client_runtime *rt) {
  vt_client_priv *p = rt->priv;
  const uint64_t hold_ns =
      VT_CLIENT_PROTECTED_AUDIO_WAIT_MS * UINT64_C(1000000);
  uint64_t now = vt_ipc_now();
  while (p->audio_reorder_count) {
    pending_audio *packet = &p->audio_reorder[0];
    bool in_order =
        p->have_audio_sample && packet->first_sample == p->next_audio_sample;
    bool expired = packet->has_deadline && now >= packet->playout_expires_ns;
    if (!in_order && !expired && now - packet->received_at < hold_ns &&
        p->audio_reorder_count < VT_CLIENT_PROTECTED_AUDIO_QUEUE) {
      break;
    }
    if (!play_opus_packet(rt, packet->first_sample, packet->pts_ns,
                          packet->sample_rate, packet->bytes, packet->length,
                          packet->wire_bytes)) {
      return false;
    }
    p->audio_reorder_count--;
    memmove(packet, packet + 1, p->audio_reorder_count * sizeof(*packet));
  }
  return true;
}

bool vt_client_receive_audio_sample(vt_client_runtime *rt,
                                    const vt_stream_offer *offer,
                                    const vt_stream_sample *sample,
                                    size_t wire_bytes, bool has_deadline,
                                    uint64_t playout_expires_ns) {
  if (!rt || !rt->priv || !offer || !sample) {
    return true;
  }
  bool opus = !strcmp(offer->codec, "opus");
  uint32_t audio_rate =
      offer->sample_rate
          ? offer->sample_rate
          : (opus ? VT_OPUS_RATE : rt->state.manifest.audio_rate);
  if (opus) {
    uint64_t first = 0;
    const uint8_t *pkt = NULL;
    size_t pkt_len = 0;
    if (!vt_audio_v1_decode_opus(sample, &first, &pkt, &pkt_len)) {
      return true;
    }
    if (rt->protected_audio) {
      return queue_protected_audio(rt, first, sample->pts_ns, audio_rate, pkt,
                                   pkt_len, wire_bytes, has_deadline,
                                   playout_expires_ns);
    }
    return play_opus_packet(rt, first, sample->pts_ns, audio_rate, pkt, pkt_len,
                            wire_bytes);
  }
  return play_pcm_sample(rt, audio_rate, sample, wire_bytes);
}

static bool deliver_raw_encoded_video(vt_client_runtime *rt,
                                      const vt_video *meta,
                                      vt_video_codec codec_mode,
                                      uint64_t sequence, uint64_t arrival_ns,
                                      const uint8_t *encoded,
                                      size_t encoded_size, bool key) {
  vt_client_priv *p = rt->priv;
  if (rt->have_video &&
      (rt->video_record_sequence ? sequence <= rt->video_record_sequence
                                 : meta->index <= rt->video_index)) {
    return true;
  }
  uint64_t now = vt_ipc_now();
  if (p->last_frame_present_ns && now > p->last_frame_present_ns) {
    uint64_t gap_ms = (now - p->last_frame_present_ns) / UINT64_C(1000000);
    if (gap_ms > p->report_window_max_freeze_ms) {
      p->report_window_max_freeze_ms =
          gap_ms > UINT16_MAX ? UINT16_MAX : (uint32_t)gap_ms;
    }
    if (gap_ms > rt->max_freeze_ms) {
      rt->max_freeze_ms = gap_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)gap_ms;
    }
    if (gap_ms > 50) {
      rt->freeze_count++;
    }
  }
  p->last_frame_present_ns = now;
  p->report_window_frames++;

  vt_client_video_timing timing = {
      .frame = meta->index,
      .sequence = sequence,
      .arrival_ns = arrival_ns,
      .decode_start_ns = now,
      .decode_end_ns = now,
      .payload_bytes = encoded_size,
      .codec_mode = codec_mode,
      .keyframe = key,
  };
  vt_client_perf_note_video(&rt->perf, now, encoded_size, 0.0);
  rt->presentation = timing;
  vt_video frame = *meta;
  frame.format = codec_mode == VT_VIDEO_HEVC ? VT_PIXFMT_HEVC : VT_PIXFMT_H264;
  frame.pixels = NULL;
  frame.pitch_bytes = 0;
  frame.encoded = encoded;
  frame.encoded_size = encoded_size;
  frame.keyframe = key;
  frame.slice_more = false;
  if (!rt->callbacks.on_encoded_video(rt->callbacks.opaque, &frame, &timing)) {
    return false;
  }
  rt->video_index = frame.index;
  rt->video_record_sequence = sequence;
  rt->have_video = true;
  rt->frames++;
  match_input_echoes(rt, &frame, now);
  notify_dirty(rt);
  return true;
}

static bool receive_av_video(vt_client_runtime *rt,
                             const qlinq_event_t *event) {
  vt_client_priv *p = rt->priv;
  if (!p->have_video_offer) {
    return true;
  }
  const vt_stream_offer *offer = &p->video_offer;
  vt_stream_sample sample = {0};
  if (!vt_stream_sample_decode(&event->record, rt->state.generation,
                               offer->binding, &sample)) {
    return true;
  }
  vt_video_codec codec_mode = !strcmp(offer->codec, "hevc")   ? VT_VIDEO_HEVC
                              : !strcmp(offer->codec, "h264") ? VT_VIDEO_H264
                                                              : VT_VIDEO_RAW;
  bool compact = !strcmp(offer->codec, "zstd");
  uint32_t width = sample.has_dims ? sample.width : offer->width;
  uint32_t height = sample.has_dims ? sample.height : offer->height;
  uint64_t frame_index =
      sample.has_frame_index ? sample.frame_index : sample.sequence;
  vt_video probe = {
      .width = width,
      .height = height,
      .pitch_bytes = (size_t)width * 2,
      .index = frame_index,
      .pts_ns = sample.pts_ns,
      .echo_count = sample.echo_count,
  };
  for (size_t i = 0; i < sample.echo_count; i++) {
    probe.echoes[i] = sample.echoes[i];
  }
  uint64_t sequence = sample.sequence;
  bool is_key = codec_mode != VT_VIDEO_RAW && sample.keyframe;
  uint64_t last_key = keyframe_last_key(p, offer->binding);
  if (sequence <= p->last_received_sequence &&
      (!is_key || sequence <= last_key ||
       (rt->have_video &&
        (rt->video_record_sequence ? sequence <= rt->video_record_sequence
                                   : probe.index <= rt->video_index)))) {
    return true;
  }
  /* repair can deliver a recovery key after newer unusable deltas;
   * preserve the receive watermark when accepting that recovery point */
  bool seq_gap =
      p->last_received_sequence && sequence > p->last_received_sequence + 1;
  if (seq_gap) {
    rt->video_missing += sequence - p->last_received_sequence - 1;
  }
  if (sequence > p->last_received_sequence) {
    p->last_received_sequence = sequence;
  }
  rt->video_received++;
  uint64_t arrival = vt_ipc_now();
  p->video_rx_at_ns = arrival;
  if (codec_mode != VT_VIDEO_RAW) {
    if (!vt_predictive_dimensions_supported(codec_mode, width, height) ||
        !sample.size) {
      return true;
    }
    /* reassemble multi-slice access units before handing to decoder or app */
    const uint8_t *au_bytes = sample.data;
    size_t au_size = sample.size;
    bool au_key = is_key;
    uint64_t au_arrival = arrival;
    bool frame_gap = seq_gap;
    vt_video_boundary boundary =
        (event->record.group_id & VT_NET_VIDEO_FRAMED)
            ? ((event->record.priority & VT_NET_VIDEO_FIRST)
                   ? VT_VIDEO_BOUNDARY_FIRST
                   : VT_VIDEO_BOUNDARY_CONTINUATION)
            : (!sample.slice_more && !p->assembly.size
                   ? VT_VIDEO_BOUNDARY_FIRST
                   : VT_VIDEO_BOUNDARY_LEGACY);
    probe.index =
        vt_video_assemble_index(&p->assembly, boundary, sample.has_frame_index,
                                sample.frame_index, sample.sequence);
    if (!rt->raw_encoded_video && !rt->have_video && !p->assembly.size &&
        !p->predictive_count && !vt_frame_worker_input_pending(p->decoder)) {
      p->assembly.need_key = true;
    }
    if (!vt_video_assemble_framed(&p->assembly, boundary, probe.index, sequence,
                                  codec_mode, seq_gap, sample.slice_more,
                                  is_key, arrival, &au_bytes, &au_size, &au_key,
                                  &au_arrival)) {
      if (p->assembly.discontinuity) {
        vt_client_note_keyframe_state(rt, offer->binding, sequence, false,
                                      true);
      }
      return true;
    }
    frame_gap |= p->assembly.recovered;
    if (au_key) {
      vt_client_note_keyframe_state(rt, offer->binding, sequence, true, false);
    }

    if (rt->raw_encoded_video && rt->callbacks.on_encoded_video &&
        (codec_mode == VT_VIDEO_H264 || codec_mode == VT_VIDEO_HEVC)) {
      return deliver_raw_encoded_video(rt, &probe, codec_mode, sequence,
                                       au_arrival, au_bytes, au_size, au_key);
    }

    p->assembled_seq += frame_gap ? 2u : 1u;
    uint64_t assembled_seq = p->assembled_seq;
    size_t wire_bytes =
        au_size > event->record.size ? au_size : event->record.size;

    pump_predictive_queue(rt);
    if (!p->predictive_count && !vt_frame_worker_input_pending(p->decoder)) {
      submit_video(rt, &probe, offer->binding, codec_mode, false, false, au_key,
                   p->video_epoch, sequence, assembled_seq, au_arrival,
                   wire_bytes, au_bytes, au_size);
      return true;
    }
    if (au_key) {
      clear_predictive_queue(rt);
      submit_video(rt, &probe, offer->binding, codec_mode, false, false, au_key,
                   p->video_epoch, sequence, assembled_seq, au_arrival,
                   wire_bytes, au_bytes, au_size);
      return true;
    }
    if (p->predictive_count == VT_CLIENT_PREDICTIVE_QUEUE) {
      clear_predictive_queue(rt);
    }
    uint8_t *copy = malloc(au_size);
    if (!copy) {
      return false;
    }
    memcpy(copy, au_bytes, au_size);
    size_t slot = (p->predictive_head + p->predictive_count++) %
                  VT_CLIENT_PREDICTIVE_QUEUE;
    p->predictive_queue[slot] = (queued_predictive){
        .meta = probe,
        .binding = offer->binding,
        .codec_mode = codec_mode,
        .keyframe = au_key,
        .epoch = p->video_epoch,
        .sequence = sequence,
        .assembled_seq = assembled_seq,
        .arrival_ns = au_arrival,
        .wire_bytes = wire_bytes,
        .length = au_size,
        .bytes = copy,
    };
    return true;
  }
  if (event->record.has_playout_deadline &&
      arrival > event->record.playout_expires_ns && rt->have_video) {
    /* drop expired standalone video frame before wasting decode work */
    rt->video_missing++;
    return true;
  }
  if (!width || !height || width > VT_VIDEO_MAX_WIDTH ||
      height > VT_VIDEO_MAX_HEIGHT || width > VT_VIDEO_PIXELS / height) {
    return true;
  }
  submit_video(rt, &probe, offer->binding, VT_VIDEO_RAW, compact,
               sample.raw_fallback, false, p->video_epoch, sequence, 0, arrival,
               event->record.size, sample.data, sample.size);
  return true;
}

static bool receive_av_audio(vt_client_runtime *rt,
                             const qlinq_event_t *event) {
  vt_client_priv *p = rt->priv;
  if (!p->have_audio_offer) {
    return true;
  }
  vt_stream_sample sample = {0};
  if (!vt_stream_sample_decode(&event->record, rt->state.generation,
                               p->audio_offer.binding, &sample)) {
    return true;
  }
  return vt_client_receive_audio_sample(
      rt, &p->audio_offer, &sample, event->record.size,
      event->record.has_playout_deadline, event->record.playout_expires_ns);
}

static bool on_qlinq_record(void *opaque, const qlinq_event_t *event) {
  vt_client_runtime *rt = opaque;
  if (!rt || !rt->priv || rt->priv->disconnecting || !event) {
    return true;
  }
  vt_client_priv *p = rt->priv;
  bool is_watch = event->stream == vt_streams_watch_handle(p->streams);
  bool user_sel = vt_streams_user_selected(p->streams, event->stream);
  if (event->stream == p->state_stream || is_watch || user_sel ||
      (p->explicit_discover && event->stream != rt->audio_stream)) {
    /* control and discovery can change subscriptions; defer dispatch */
    bool control = event->stream == p->state_stream || is_watch;
    size_t size = event->record.size;
    vt_defer_result admission = VT_DEFER_NORMAL;
    if (!control) {
      bool full = p->ordered_count >= VT_CLIENT_ORDERED_QUEUE ||
                  size > VT_CLIENT_ORDERED_BYTES - p->ordered_bytes;
      admission = vt_streams_defer_data(p->streams, event, full);
      if (admission == VT_DEFER_OVERRUN) {
        return true;
      }
    }
    size_t normal_count = p->ctrl_count - p->ordered_count;
    if (admission == VT_DEFER_NORMAL && !control &&
        (normal_count >= VT_CLIENT_CTRL_QUEUE - 8 || size > 4 * 1024 * 1024 ||
         p->deferred_bytes > 4 * 1024 * 1024 - size)) {
      /* apply QLINQ resource limit policy for reliable streams; drop lossy */
      return event->delivery != QLINQ_DELIVERY_RELIABLE;
    }
    if (control && normal_count >= VT_CLIENT_CTRL_QUEUE) {
      return false;
    }
    if (control && size > VT_CATALOG_BYTES) {
      return true;
    }
    uint8_t *copy = malloc(size ? size : 1);
    if (!copy) {
      return false;
    }
    if (size) {
      memcpy(copy, event->record.data, size);
    }
    size_t slot = (p->ctrl_head + p->ctrl_count++) % VT_CLIENT_DEFERRED_QUEUE;
    deferred_record *item = &p->ctrl_queue[slot];
    item->event = *event;
    item->bytes = copy;
    item->event.record.data = copy;
    item->event.record.size = size;
    item->ordered = admission == VT_DEFER_ORDERED;
    if (item->ordered) {
      p->ordered_count++;
      p->ordered_bytes += size;
    } else {
      p->deferred_bytes += size;
    }
    return true;
  }
  if (!vt_client_wants_app(rt) || !rt->have_state) {
    return true;
  }
  if (!p->explicit_discover && event->stream == rt->video_stream) {
    if (!receive_av_video(rt, event)) {
      p->record_cb_failed = true;
    }
  } else if (event->stream == rt->audio_stream) {
    if (!receive_av_audio(rt, event)) {
      p->record_cb_failed = true;
    }
  }
  return true;
}

static bool handle_control_record(vt_client_runtime *rt,
                                  const qlinq_record_t *rec) {
  vt_client_priv *p = rt->priv;
  vt_net_state state;
  vt_net_decision decision;
  vt_net_welcome welcome;
  vt_net_roster roster;
  uint16_t found_ver = 0, expected_ver = 0;
  if (vt_net_record_version_mismatch(rec, &found_ver, &expected_ver)) {
    char msg[160];
    snprintf(msg, sizeof(msg),
             "Protocol mismatch (host v%u, client v%u). Update host and client "
             "to matching builds.",
             (unsigned)found_ver, (unsigned)expected_ver);
    if (rt->callbacks.on_disconnected) {
      return rt->callbacks.on_disconnected(rt->callbacks.opaque, msg, "");
    }
    fprintf(stderr, "%s\n", msg);
    return false;
  }
  if (vt_net_decode_state(rec, &state)) {
    return apply_state(rt, &state);
  }
  if (vt_net_decode_roster(rec, &roster)) {
    if (rt->callbacks.on_roster) {
      rt->callbacks.on_roster(rt->callbacks.opaque, &rt->roster,
                              rt->have_roster, &roster);
    }
    rt->roster = roster;
    rt->have_roster = true;
    notify_dirty(rt);
    return true;
  }
  if (vt_net_decode_welcome(rec, &welcome)) {
    if (welcome.participant == rt->id) {
      rt->have_welcome = true;
      rt->member_id = welcome.member_id;
      rt->can_play =
          (!p->explicit_discover || p->allow_play) && welcome.can_play;
      if (!vt_streams_sync(p->streams, rt)) {
        return false;
      }
      if (!rt->can_play) {
        rt->seat = 0;
        rt->want_any_seat = false;
        p->occupied_notified = false;
      }
      notify_dirty(rt);
    }
    return true;
  }
  if (vt_net_decode_decision(rec, &decision)) {
    apply_decision(rt, &decision);
    return true;
  }
  {
    uint64_t pid = 0, rid = 0;
    bool ok = false;
    const uint8_t *reply = NULL;
    size_t reply_len = 0;
    if (vt_net_decode_app_message_resp(rec, &pid, &rid, &ok, &reply,
                                       &reply_len)) {
      if (pid == rt->id && rt->callbacks.on_app_message_reply) {
        rt->callbacks.on_app_message_reply(rt->callbacks.opaque, rid, ok, reply,
                                           reply_len);
      }
      return true;
    }
  }
  {
    uint64_t pid = 0, rid = 0;
    vt_input_grant_status status = VT_INPUT_GRANT_REJECTED;
    vt_binding_grant grant = {0};
    if (vt_net_decode_input_grant(rec, &pid, &rid, &status, &grant)) {
      if (pid == rt->id && rt->callbacks.on_input_grant) {
        rt->callbacks.on_input_grant(rt->callbacks.opaque, rid, status, &grant);
      }
      return true;
    }
  }
  return true;
}

static bool dispatch_record(vt_client_runtime *rt, const qlinq_event_t *event) {
  vt_client_priv *p = rt->priv;
  if (event->stream == p->state_stream) {
    return handle_control_record(rt, &event->record);
  }
  if (!p->explicit_discover && event->stream == rt->video_stream &&
      !vt_streams_user_selected(p->streams, event->stream)) {
    return !rt->have_state || !vt_client_wants_app(rt) ||
           receive_av_video(rt, event);
  }
  if (event->stream == rt->audio_stream &&
      (!p->explicit_discover ||
       !vt_streams_user_selected(p->streams, event->stream))) {
    return !rt->have_state || !vt_client_wants_app(rt) ||
           receive_av_audio(rt, event);
  }
  return vt_streams_receive(p->streams, rt, event, p->video_scratch);
}

static bool drain_deferred_ctrl(vt_client_runtime *rt) {
  vt_client_priv *p = rt->priv;
  while (p->ctrl_count) {
    deferred_record item = p->ctrl_queue[p->ctrl_head];
    p->ctrl_queue[p->ctrl_head].bytes = NULL;
    p->ctrl_head = (p->ctrl_head + 1) % VT_CLIENT_DEFERRED_QUEUE;
    p->ctrl_count--;
    if (item.ordered) {
      p->ordered_count--;
      p->ordered_bytes -= item.event.record.size;
    } else {
      p->deferred_bytes -= item.event.record.size;
    }
    bool ok = dispatch_record(rt, &item.event);
    free(item.bytes);
    if (!ok) {
      return false;
    }
    if (!rt->context) {
      return true;
    }
  }
  return true;
}

static bool is_terminal_disconnect(const qlinq_disconnect_t *d) {
  if (!d) {
    return false;
  }
  if (d->application_error &&
      (d->error_code == VT_NET_ERR_MEMBERSHIP_REMOVED ||
       d->error_code == VT_NET_ERR_MEMBERSHIP_REATTACHED)) {
    return true;
  }
  return d->reason && (!strcmp(d->reason, "membership removed") ||
                       !strcmp(d->reason, "membership reattached"));
}

static bool receive(vt_client_runtime *rt, const qlinq_event_t *event) {
  vt_client_priv *p = rt->priv;
  if (event->type == QLINQ_EVENT_PEER_READY) {
    bool was_reconnecting = rt->reconnecting;
    rt->ready = rt->joined = true;
    rt->reconnecting = false;
    rt->have_welcome = false;
    if (!vt_streams_ready(p->streams, rt, event->peer_id)) {
      return false;
    }
    if (!rt->ready) {
      return true;
    }
    p->hello_retry_at = 0;
    if (rt->callbacks.on_connected) {
      rt->callbacks.on_connected(rt->callbacks.opaque, was_reconnecting);
    }
    if (was_reconnecting) {
      notify_toast(rt, VT_TOAST_INFO, "Reconnected to session");
    }
    notify_dirty(rt);
  } else if (event->type == QLINQ_EVENT_PEER_DISCONNECTED && rt->invited &&
             rt->joined && !is_terminal_disconnect(&event->disconnect)) {
    if (rt->ready) {
      rt->ready = rt->have_state = false;
      rt->reconnecting = true;
      vt_streams_reset(p->streams, rt);
      if (p->explicit_discover) {
        rt->have_video = false;
      }
      rt->reconnect_since_ns = vt_ipc_now();
      if (rt->callbacks.on_audio_reset) {
        rt->callbacks.on_audio_reset(rt->callbacks.opaque);
      }
      clear_deferred_ctrl(rt);
      clear_predictive_queue(rt);
      if (p->cam_worker) {
        vt_frame_worker_cancel(p->cam_worker);
      }
      p->cam_submitted = false;
      p->assembly.size = 0;
      p->assembly.dropping = p->assembly.need_key = p->assembly.completed =
          false;
      vt_opus_close(&p->opus_decoder);
      p->opus_frame_samples = 0;
      clear_grant(rt);
      p->pending = (vt_net_request){0};
      p->claim_at = 0;
      p->keyframe_slot_count = 0;
      p->audio_reorder_count = 0;
      p->have_audio_sample = false;
      p->last_frame_present_ns = 0;
      p->video_binding = 0;
      p->video_generation = 0;
      p->video_epoch++;
      if (rt->callbacks.on_reconnecting) {
        rt->callbacks.on_reconnecting(rt->callbacks.opaque);
      }
      notify_dirty(rt);
    }
  } else if (event->type == QLINQ_EVENT_PEER_REJECTED ||
             event->type == QLINQ_EVENT_PEER_DISCONNECTED ||
             event->type == QLINQ_EVENT_ERROR) {
    qlinq_disconnect_t close_info = event->disconnect;
    char close_reason[160] = {0};
    const char *reason = close_info.reason;
    if ((!reason || !*reason) && !close_info.application_error &&
        rt->endpoint &&
        qlinq_endpoint_get_client_close(rt->endpoint, &close_info, close_reason,
                                        sizeof(close_reason))) {
      reason = close_reason[0] ? close_reason : close_info.reason;
    }
    bool was_ready = rt->joined || close_info.was_ready;
    bool auth_rejected =
        event->type == QLINQ_EVENT_PEER_REJECTED ||
        (!was_ready &&
         ((reason && strstr(reason, "authentication failed")) ||
          (event->message && strstr(event->message, "authentication failed"))));
    if (rt->returning &&
        (auth_rejected ||
         (close_info.application_error &&
          close_info.error_code == VT_NET_ERR_MEMBERSHIP_REMOVED) ||
         (reason && !strcmp(reason, "membership removed")))) {
      rt->return_rejected = true;
    }
    char friendly[160], safe_msg[160] = {0};
    vt_friendly_disconnect_error(
        rt->invited, rt->joined || close_info.was_ready,
        event->type == QLINQ_EVENT_PEER_REJECTED, close_info.application_error,
        close_info.error_code, reason, event->message, friendly,
        sizeof(friendly));
    for (size_t i = 0; friendly[i]; i++) {
      unsigned char c = (unsigned char)friendly[i];
      if (c < 32 || c > 126) {
        friendly[i] = '?';
      }
    }
    if (event->message) {
      size_t out = 0;
      for (const unsigned char *c = (const unsigned char *)event->message;
           *c && out + 1 < sizeof(safe_msg); c++) {
        if (*c >= 32 && *c <= 126) {
          safe_msg[out++] = (char)*c;
        }
      }
      safe_msg[out] = '\0';
    }
    if (rt->callbacks.on_disconnected) {
      return rt->callbacks.on_disconnected(rt->callbacks.opaque, friendly,
                                           safe_msg);
    }
    fprintf(stderr, "%s%s%s\n", friendly, safe_msg[0] ? ": " : "", safe_msg);
    return false;
  } else if (event->type == QLINQ_EVENT_RECORD) {
    return dispatch_record(rt, event);
  }
  return true;
}

bool vt_client_step(vt_client_runtime *rt, int service_timeout_ms) {
  if (!rt || !rt->context) {
    return false;
  }
  vt_client_priv *p = rt->priv;
  flush_camera_worker(rt);
  uint64_t now = vt_ipc_now();
  if (!service_input(rt, now)) {
    fputs("Could not publish Vultitap input.\n", stderr);
    return false;
  }
  p->record_cb_failed = false;
  if (qlinq_service(rt->context, service_timeout_ms) < QLINQ_STATUS_OK) {
    return false;
  }
  qlinq_event_t event;
  while (qlinq_next_event(rt->context, &event)) {
    bool ok = receive(rt, &event);
    qlinq_event_release(&event);
    if (!ok) {
      return false;
    }
    if (!rt->context) {
      return true;
    }
  }
  if (p->record_cb_failed) {
    return false;
  }
  if (!drain_deferred_ctrl(rt)) {
    return false;
  }
  vt_streams_flush_overruns(p->streams, rt);
  if (!rt->context) {
    return true;
  }
  if (p->explicit_discover) {
    if (p->allow_play && !pump_protected_audio(rt)) {
      return false;
    }
    now = vt_ipc_now();
    request_keyframe_if_due(rt, now);
    if (!service_requests(rt, now)) {
      return false;
    }
    if (p->allow_play) {
      vt_client_perf_tick(&rt->perf, now);
    }
    return true;
  }
  pump_predictive_queue(rt);
  if (!pump_protected_audio(rt) || !present_decoded_video(rt)) {
    return false;
  }
  pump_predictive_queue(rt);
  flush_camera_worker(rt);
  now = vt_ipc_now();
  if (!rt->observe && rt->ready && !rt->reconnecting && rt->video_stream &&
      rt->have_state && vt_client_wants_app(rt) &&
      (rt->mute || !app_has_audio(rt) || (rt->audio_stream && rt->blocks)) &&
      p->video_rx_at_ns && now - p->video_rx_at_ns >= UINT64_C(3000000000) &&
      now >= p->video_recover_at_ns) {
    if (!vt_streams_resubscribe_video(p->streams, rt)) {
      return false;
    }
    p->video_recover_at_ns = now + UINT64_C(3000000000);
  }
  request_keyframe_if_due(rt, now);
  if (!service_requests(rt, now)) {
    return false;
  }
  vt_client_perf_tick(&rt->perf, now);
  return true;
}
