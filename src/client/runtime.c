#define _GNU_SOURCE

#include "client/runtime.h"
#include "client/streams.h"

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
  uint64_t received_at;
  uint64_t playout_expires_ns;
  bool has_deadline;
  size_t length;
  uint8_t bytes[VT_IPC_HEADER + 8 + VT_OPUS_PACKET_MAX];
} pending_audio;

typedef struct {
  vt_net_state state;
  vt_video_codec codec_mode;
  uint64_t epoch;
  uint64_t sequence;
  uint64_t assembled_seq;
  uint64_t arrival_ns;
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
  vt_net_state state;
  vt_video_codec codec_mode;
  uint64_t epoch;
  uint64_t sequence;
  uint64_t assembled_seq;
  uint64_t arrival_ns;
  size_t length;
  uint8_t *bytes;
} queued_predictive;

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
  uint64_t next_audio_sample;
  uint64_t next_key_request_ns;
  uint64_t video_rx_at_ns;
  uint64_t video_recover_at_ns;
  uint64_t predictive_epoch;
  uint64_t predictive_last_decoded;
  uint64_t assembled_seq;
  uint8_t *slice_buf;
  size_t slice_size;
  size_t slice_cap;
  uint64_t slice_index;
  uint64_t slice_last_seq;
  uint64_t slice_first_arrival;
  vt_video_codec slice_codec;
  bool slice_key;
  bool have_audio_sample;
  bool hello_dirty;
  bool occupied_notified;
  bool record_cb_failed;
  bool disconnecting;
  bool have_return;
  vt_return_record return_rec;
  uint64_t keyframe_gap_sequence;
  uint64_t last_keyframe_sequence;

  vt_client_streams *streams;
  qlinq_stream_t *state_stream;
  const qlinq_stream_config_t *audio_config;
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
  uint16_t pointer_buttons;

  pending_audio audio_reorder[VT_CLIENT_PROTECTED_AUDIO_QUEUE];
  size_t audio_reorder_count;

  vt_predictive *predictive_decoder;
  uint32_t predictive_width;
  uint32_t predictive_height;
  vt_opus *opus_decoder;
  vt_frame_worker *decoder;
  queued_predictive predictive_queue[VT_CLIENT_PREDICTIVE_QUEUE];
  size_t predictive_head;
  size_t predictive_count;
  FILE *trace;

  uint8_t video_scratch[VT_NET_VIDEO_PAYLOAD_MAX];
  int16_t pcm[VT_AUDIO_FRAMES * 2];
};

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

static bool vt_client_uses_predictive(const vt_client_runtime *rt) {
  if (!rt) {
    return false;
  }
  const vt_manifest *manifest = &rt->state.manifest;
  return vt_predictive_dimensions_supported(rt->codec_mode, manifest->width,
                                            manifest->height);
}

bool vt_client_uses_opus(const vt_client_runtime *rt) {
  if (!rt) {
    return false;
  }
  unsigned rate = rt->state.manifest.audio_rate;
  return (rt->codec_mode != VT_VIDEO_RAW || rt->protected_audio) &&
         rate >= 8000 && rate <= 192000;
}

static const qlinq_stream_config_t *
video_stream_config(const vt_client_runtime *rt) {
  if (vt_client_uses_predictive(rt)) {
    return rt->codec_mode == VT_VIDEO_HEVC ? &vt_net_hevc_stream
                                           : &vt_net_h264_stream;
  }
  return rt->compact_video ? &vt_net_compact_video_stream
                           : &vt_net_video_stream;
}

const char *vt_client_codec_label(const vt_client_runtime *rt) {
  if (!rt) {
    return "Raw";
  }
  if (vt_client_uses_predictive(rt)) {
    return rt->codec_mode == VT_VIDEO_HEVC ? "HEVC" : "H.264";
  }
  return rt->compact_video ? "Zstd" : "Raw";
}

const char *vt_client_video_stream_name(const vt_client_runtime *rt) {
  return rt ? video_stream_config(rt)->name : vt_net_video_stream.name;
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
  return rt && rt->priv && rt->priv->predictive_count > 0;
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

static bool app_has_video(const vt_client_runtime *rt) {
  return rt && rt->state.manifest.width && rt->state.manifest.height;
}

bool vt_client_can_present(const vt_client_runtime *rt) {
  if (!rt || !rt->priv || !vt_client_wants_app(rt)) {
    return false;
  }
  return rt->priv->streams ? vt_streams_playable(rt->priv->streams)
                           : app_has_video(rt);
}

static bool app_has_audio(const vt_client_runtime *rt) {
  return rt && rt->state.manifest.audio_rate != 0;
}

static bool subscribe_video(vt_client_runtime *rt) {
  if (!app_has_video(rt)) {
    return true;
  }
  rt->video_stream = qlinq_subscribe(rt->endpoint, video_stream_config(rt));
  if (rt->video_stream && rt->priv) {
    rt->priv->video_rx_at_ns = vt_ipc_now();
  }
  return rt->video_stream != NULL;
}

static void close_audio_stream(vt_client_runtime *rt) {
  if (!rt || !rt->audio_stream) {
    return;
  }
  if (!rt->priv || !vt_streams_uses_handle(rt->priv->streams, rt->audio_stream))
    qlinq_stream_close(rt->audio_stream);
  rt->audio_stream = NULL;
  if (rt->priv) {
    rt->priv->audio_config = NULL;
  }
}

bool vt_client_audio_matches(const vt_client_runtime *rt,
                             const vt_stream_offer *o) {
  if (!rt || !rt->priv || !rt->audio_stream || !rt->priv->audio_config || !o) {
    return false;
  }
  const qlinq_stream_config_t *cfg = rt->priv->audio_config;
  return o->type == cfg->content_type && o->delivery == cfg->delivery &&
         !strcmp(o->name, cfg->name);
}

static bool subscribe_audio_if_needed(vt_client_runtime *rt) {
  if ((rt->priv->streams && !rt->priv->allow_play) || rt->observe || rt->mute ||
      rt->audio_stream || !rt->endpoint || !vt_client_can_present(rt) ||
      !app_has_audio(rt)) {
    return true;
  }
  if (rt->callbacks.on_audio_prepare &&
      !rt->callbacks.on_audio_prepare(rt->callbacks.opaque)) {
    return false;
  }
  const qlinq_stream_config_t *config = &vt_net_audio_stream;
  if (vt_client_uses_opus(rt)) {
    config = rt->protected_audio ? &vt_net_protected_audio_stream
                                 : &vt_net_opus_stream;
  }
  qlinq_stream_t *shared = vt_streams_find_handle(rt->priv->streams, config);
  rt->audio_stream = shared ? shared : qlinq_subscribe(rt->endpoint, config);
  if (rt->audio_stream) {
    rt->priv->audio_config = config;
  }
  return rt->audio_stream != NULL;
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

/* catalog can arrive independently of state and take away or restore
 * selected displays; discard queued audio when playback is suspended */
static bool sync_stream_audio(vt_client_runtime *rt) {
  vt_client_priv *p = rt->priv;
  if (!vt_client_can_present(rt) || !app_has_audio(rt) || rt->mute) {
    if (rt->audio_stream) {
      close_audio_stream(rt);
      p->have_audio_sample = false;
      p->audio_reorder_count = 0;
      vt_opus_close(&p->opus_decoder);
      if (rt->callbacks.on_audio_reset)
        rt->callbacks.on_audio_reset(rt->callbacks.opaque);
    }
    return true;
  }
  return subscribe_audio_if_needed(rt);
}

static bool refresh_playback(vt_client_runtime *rt) {
  vt_client_priv *p = rt->priv;
  rt->have_latency = false;
  if (!rt->reconnecting) {
    rt->have_video = false;
  }
  p->video_epoch++;
  clear_predictive_queue(rt);
  p->slice_size = 0;
  p->last_received_sequence = 0;
  p->have_audio_sample = false;
  p->audio_reorder_count = 0;
  p->next_key_request_ns = 0;
  p->video_rx_at_ns = 0;
  p->video_recover_at_ns = 0;
  p->keyframe_gap_sequence = 0;
  p->last_keyframe_sequence = 0;
  reset_report_window(p);
  vt_opus_close(&p->opus_decoder);
  memset(p->echo, 0, sizeof(p->echo));
  if (rt->callbacks.on_audio_reset) {
    rt->callbacks.on_audio_reset(rt->callbacks.opaque);
  }
  notify_dirty(rt);
  if (p->streams) {
    vt_streams_sync(p->streams, rt, false);
    return !p->allow_play || sync_stream_audio(rt);
  }
  if (rt->observe) {
    if (!app_has_video(rt)) {
      if (rt->video_stream) {
        qlinq_stream_close(rt->video_stream);
        rt->video_stream = NULL;
      }
    } else if (!rt->video_stream && !subscribe_video(rt)) {
      return false;
    }
    return !rt->callbacks.on_playback_refresh ||
           rt->callbacks.on_playback_refresh(rt->callbacks.opaque, true,
                                             rt->reconnecting);
  }
  bool wants = vt_client_wants_app(rt);
  if (!wants) {
    if (rt->video_stream) {
      qlinq_stream_close(rt->video_stream);
      rt->video_stream = NULL;
    }
    close_audio_stream(rt);
    return !rt->callbacks.on_playback_refresh ||
           rt->callbacks.on_playback_refresh(rt->callbacks.opaque, false,
                                             rt->reconnecting);
  }
  rt->have_video = false;
  if (!app_has_video(rt)) {
    if (rt->video_stream) {
      qlinq_stream_close(rt->video_stream);
      rt->video_stream = NULL;
    }
  } else if (!rt->video_stream && !subscribe_video(rt)) {
    return false;
  }
  if (!app_has_audio(rt) || !app_has_video(rt)) {
    close_audio_stream(rt);
  } else if (!subscribe_audio_if_needed(rt)) {
    return false;
  }
  return !rt->callbacks.on_playback_refresh ||
         rt->callbacks.on_playback_refresh(rt->callbacks.opaque, true,
                                           rt->reconnecting);
}

static bool decode_predictive(vt_client_runtime *rt, const video_record *record,
                              decoded_video *decoded) {
  vt_client_priv *p = rt->priv;
  const uint8_t *payload;
  size_t length;
  bool key;
  if (!vt_net_predictive_payload(&record->state, record->bytes, record->length,
                                 &decoded->frame, &payload, &length, &key)) {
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
  decoded->waiting_for_keyframe = false;
  decoded->timing = (vt_client_video_timing){
      .sequence = record->sequence,
      .arrival_ns = record->arrival_ns,
      .decode_start_ns = vt_ipc_now(),
      .payload_bytes = record->length,
      .codec_mode = record->codec_mode,
  };
  qlinq_event_t event = {
      .type = QLINQ_EVENT_RECORD,
      .content_type = QLINQ_CONTENT_VIDEO,
      .record = {.data = record->bytes, .size = record->length},
  };
  bool ok = false;
  if (decoded->timing.codec_mode != VT_VIDEO_RAW) {
    ok = decode_predictive(rt, record, decoded);
  } else {
    const vt_manifest *m = &record->state.manifest;
    size_t need = 0;
    if (m->width && m->height && record->length >= VT_IPC_HEADER) {
      uint16_t kind = vt_get16(record->bytes + 6);
      if (kind == VT_IPC_VIDEO && record->length >= VT_IPC_HEADER + 8) {
        uint32_t w = vt_get32(record->bytes + VT_IPC_HEADER);
        uint32_t h = vt_get32(record->bytes + VT_IPC_HEADER + 4);
        if (w && h && w <= VT_VIDEO_MAX_WIDTH && h <= VT_VIDEO_MAX_HEIGHT &&
            w <= VT_VIDEO_PIXELS / h) {
          need = (size_t)w * h;
        }
      } else if (kind != VT_IPC_VIDEO) {
        need = VT_VIDEO_PIXELS;
      }
    }
    if (need) {
      if (need > decoded->pixels_cap) {
        uint16_t *grown = realloc(decoded->pixels, need * sizeof(*grown));
        if (!grown) {
          return false;
        }
        decoded->pixels = grown;
        decoded->pixels_cap = need;
      }
      ok = vt_net_decode_video(&record->state, &event, p->video_scratch,
                               decoded->pixels, decoded->pixels_cap,
                               &decoded->frame);
      if (ok) {
        decoded->frame.format = VT_PIXFMT_RGB565;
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
  if (config && (config->discover || config->intent_count)) {
    p->streams = vt_streams_create(config);
    if (!p->streams) {
      free(p);
      free(rt);
      return NULL;
    }
    return rt;
  }
  p->decoder = vt_frame_worker_open_ex(
      sizeof(video_record), sizeof(decoded_video), decode_video,
      free_video_record, free_decoded_video, rt);
  if (!p->decoder) {
    free(p);
    free(rt);
    return NULL;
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
  close_audio_stream(rt);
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
  rt->requests = rt->pad_stream = rt->events_stream = rt->mic_stream = NULL;
  rt->video_stream = rt->audio_stream = NULL;
  if (rt->callbacks.on_audio_reset) {
    rt->callbacks.on_audio_reset(rt->callbacks.opaque);
  }
  clear_deferred_ctrl(rt);
  clear_predictive_queue(rt);
  p->slice_size = 0;
  vt_opus_close(&p->opus_decoder);
  clear_grant(rt);
  rt->state = (vt_net_state){0};
  rt->roster = (vt_net_roster){0};
  rt->perf = (vt_client_perf){0};
  rt->last_report = (vt_net_quality_report){0};
  p->pending = (vt_net_request){0};
  p->claim_at = p->retry_at = p->next_key_request_ns = 0;
  p->keyframe_gap_sequence = 0;
  p->last_keyframe_sequence = 0;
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
    free(rt->priv->slice_buf);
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
  if (rt->observe || (rt->priv->streams && !rt->priv->allow_play))
    return true;
  rt->pad_stream = qlinq_publish(rt->endpoint, &vt_net_pad_stream);
  rt->events_stream = qlinq_publish(rt->endpoint, &vt_net_events_stream);
  rt->mic_stream = qlinq_publish(rt->endpoint, &vt_net_mic_stream);
  if (rt->pad_stream && rt->events_stream && rt->mic_stream)
    return true;
fail:
  if (rt->context) {
    qlinq_context_destroy(rt->context);
    rt->context = NULL;
  }
  rt->endpoint = NULL;
  rt->priv->state_stream = NULL;
  rt->requests = rt->pad_stream = rt->events_stream = rt->mic_stream = NULL;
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
  bool streams_only = rt->priv->streams && !rt->priv->allow_play;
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
  return !rt->priv->allow_play || sync_stream_audio(rt);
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
  if (!rt) {
    return false;
  }
  rt->mute = mute;
  if (!mute) {
    return subscribe_audio_if_needed(rt);
  }
  return true;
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
  if (!rt || !rt->priv || (rt->priv->streams && !rt->priv->allow_play) ||
      !seat) {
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

void vt_client_set_pad_held(vt_client_runtime *rt, uint16_t held_mask) {
  if (!rt || !rt->priv) {
    return;
  }
  vt_client_priv *p = rt->priv;
  if (p->pad_held == held_mask) {
    return;
  }
  p->pad_held = held_mask;
  queue_input(rt, (vt_input){.device = VT_DEVICE_GAMEPAD,
                             .state.pad_buttons = held_mask});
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
      !vt_client_can_present(rt) || !rt->mic_stream ||
      !rt->state.manifest.microphone || !mono || !frame_count) {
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
    bool observer = rt->observe || (p->streams && !p->allow_play);
    qlinq_send_result_t res = vt_net_send_hello(rt->requests, ++p->send_id,
                                                rt->id, observer, rt->nickname);
    bool retry_fast =
        res == QLINQ_SEND_WOULD_BLOCK || res == QLINQ_SEND_NO_SUBSCRIBERS;
    if (!retry_fast && res != QLINQ_SEND_FAILED && res != QLINQ_SEND_INVALID) {
      p->hello_dirty = false;
    }
    p->hello_retry_at = now + (retry_fast ? 20000000 : 250000000);
  }
  if (p->streams && !p->allow_play)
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
    } else if (!rt->grant.lease && rt->focused && rt->can_play &&
               (!rt->invited || rt->have_welcome) && playable &&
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
  if (!rt->ready || !rt->grant.lease || rt->release || !rt->focused) {
    return true;
  }
  const vt_endpoint *endpoint = vt_client_input_endpoint(rt, VT_DEVICE_GAMEPAD);
  if (!vt_client_can_present(rt)) {
    /* immediately neutralize held inputs while seat release is in flight */
    vt_client_neutralize_input(rt);
    if (endpoint && p->pad_mask) {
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
  bool changed = endpoint && (!p->pad_at || mask != p->pad_mask);
  if (!p->input_count && changed) {
    uint64_t sequence = ++p->sequence;
    vt_input input = {
        .device = VT_DEVICE_GAMEPAD,
        .seat = endpoint->seat,
        .endpoint = endpoint->endpoint,
        .sequence = sequence,
        .state.pad_buttons = mask,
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
          .state.pad_buttons = mask,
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
  bool was_predictive = vt_client_uses_predictive(rt);
  bool was_opus = vt_client_uses_opus(rt);
  rt->state = *state;
  if (rt->video_stream && was_predictive != vt_client_uses_predictive(rt)) {
    qlinq_stream_close(rt->video_stream);
    rt->video_stream = NULL;
  }
  if (rt->audio_stream && was_opus != vt_client_uses_opus(rt)) {
    close_audio_stream(rt);
  }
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
  for (size_t i = 0; i < frame->echo_count; i++) {
    p->echo[i] = frame->echoes[i].sequence;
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

void vt_client_note_keyframe_state(vt_client_runtime *rt, uint64_t sequence,
                                   bool is_key, bool need_key) {
  if (!rt || !rt->priv) {
    return;
  }
  vt_client_priv *p = rt->priv;
  if (is_key) {
    if (sequence > p->last_keyframe_sequence) {
      p->last_keyframe_sequence = sequence;
    }
    p->keyframe_gap_sequence = 0;
  } else if (need_key && sequence > p->last_keyframe_sequence) {
    p->keyframe_gap_sequence = sequence;
  }
}

static void request_keyframe_if_due(vt_client_runtime *rt, uint64_t now) {
  vt_client_priv *p = rt->priv;
  if (!p->keyframe_gap_sequence || !rt->ready || !rt->requests ||
      now < p->next_key_request_ns) {
    return;
  }
  qlinq_send_result_t result =
      vt_net_request_keyframe(rt->requests, ++p->send_id, rt->state.generation);
  if (result == QLINQ_SEND_WOULD_BLOCK || result == QLINQ_SEND_NO_SUBSCRIBERS) {
    /* no request was queued; retry even if the decoder gets no more frames */
    p->next_key_request_ns = now + UINT64_C(5000000);
    return;
  }
  if (result != QLINQ_SEND_FAILED && result != QLINQ_SEND_INVALID && p->trace) {
    fprintf(p->trace,
            "{\"event\":\"keyframe_request\",\"at_ns\":%" PRIu64
            ",\"sequence\":%" PRIu64 "}\n",
            now, p->keyframe_gap_sequence);
  }
  p->keyframe_gap_sequence = 0;
  p->next_key_request_ns = now + UINT64_C(40000000);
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
    if (decoded->timing.sequence > p->last_keyframe_sequence) {
      p->keyframe_gap_sequence = decoded->timing.sequence;
    }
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

static void submit_video(vt_client_runtime *rt, const vt_net_state *state,
                         vt_video_codec codec_mode, uint64_t epoch,
                         uint64_t sequence, uint64_t assembled_seq,
                         uint64_t arrival_ns, const uint8_t *bytes,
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
  record->state = *state;
  record->codec_mode = codec_mode;
  record->epoch = epoch;
  record->sequence = sequence;
  record->assembled_seq = assembled_seq;
  record->arrival_ns = arrival_ns;
  record->length = length;
  memcpy(record->bytes, bytes, length);
  vt_frame_worker_submit(rt->priv->decoder);
}

static void pump_predictive_queue(vt_client_runtime *rt) {
  vt_client_priv *p = rt->priv;
  while (p->predictive_count && !vt_frame_worker_input_pending(p->decoder)) {
    queued_predictive *item = &p->predictive_queue[p->predictive_head];
    p->predictive_head = (p->predictive_head + 1) % VT_CLIENT_PREDICTIVE_QUEUE;
    p->predictive_count--;
    if (item->epoch == p->video_epoch) {
      submit_video(rt, &item->state, item->codec_mode, item->epoch,
                   item->sequence, item->assembled_seq, item->arrival_ns,
                   item->bytes, item->length);
    }
    free(item->bytes);
    item->bytes = NULL;
  }
}

static bool play_audio(vt_client_runtime *rt, const uint8_t *bytes,
                       size_t length) {
  vt_client_priv *p = rt->priv;
  bool opus = vt_get16(bytes + 6) == VT_NET_OPUS_KIND;
  vt_audio block;
  uint64_t missing = 0;
  if (opus) {
    size_t metadata = VT_IPC_HEADER + 8;
    if (length <= metadata || length > metadata + VT_OPUS_PACKET_MAX) {
      return false;
    }
    uint64_t first = vt_get64(bytes + VT_IPC_HEADER);
    if (p->have_audio_sample && first < p->next_audio_sample) {
      if (p->next_audio_sample - first <= VT_OPUS_RATE) {
        return true;
      }
      /* large backward jump indicates an app seek or loop; resync timeline */
      vt_opus_close(&p->opus_decoder);
      p->have_audio_sample = false;
    }
    if (p->have_audio_sample) {
      missing = first - p->next_audio_sample;
    }
    if (missing > 3 * VT_OPUS_SAMPLES || missing % VT_OPUS_SAMPLES) {
      vt_opus_close(&p->opus_decoder);
    }
    block = (vt_audio){.samples = p->pcm,
                       .frame_count = VT_OPUS_SAMPLES,
                       .first_sample = first};
  } else {
    vt_ipc_rx rx = {
        .header = {.kind = VT_IPC_AUDIO, .length = vt_get32(bytes)},
        .payload = (uint8_t *)bytes + VT_IPC_HEADER,
    };
    if (rx.header.length < 20 || !vt_ipc_decode_audio(&rx, p->pcm, &block)) {
      return true;
    }
    if (p->have_audio_sample && block.first_sample > p->next_audio_sample) {
      missing = block.first_sample - p->next_audio_sample;
    }
  }
  uint32_t audio_rate = opus ? VT_OPUS_RATE : rt->state.manifest.audio_rate;
  if (!audio_rate || audio_rate > 192000) {
    return false;
  }
  if (opus) {
    if (missing && missing <= 3 * VT_OPUS_SAMPLES &&
        missing % VT_OPUS_SAMPLES == 0) {
      for (uint64_t skipped = 0; skipped < missing;
           skipped += VT_OPUS_SAMPLES) {
        if (!vt_opus_decode(&p->opus_decoder, NULL, 0, p->pcm)) {
          return false;
        }
        vt_audio plc = {.samples = p->pcm,
                        .frame_count = VT_OPUS_SAMPLES,
                        .first_sample = p->next_audio_sample + skipped};
        if (rt->callbacks.on_audio_block &&
            !rt->callbacks.on_audio_block(rt->callbacks.opaque, &plc,
                                          audio_rate, true, rt->protected_audio,
                                          true, 0, 0)) {
          return false;
        }
      }
    }
    if (!vt_opus_decode(&p->opus_decoder, bytes + VT_IPC_HEADER + 8,
                        length - VT_IPC_HEADER - 8, p->pcm)) {
      return true;
    }
  }
  vt_client_perf_note_audio(&rt->perf, vt_ipc_now(), length);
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
                                    opus, rt->protected_audio, false, missing,
                                    length)) {
    return false;
  }
  return true;
}

static bool queue_protected_audio(vt_client_runtime *rt, const uint8_t *bytes,
                                  size_t length, bool has_deadline,
                                  uint64_t playout_expires_ns) {
  vt_client_priv *p = rt->priv;
  if (length <= VT_IPC_HEADER + 8 ||
      length > sizeof(p->audio_reorder[0].bytes)) {
    return false;
  }
  uint64_t first = vt_get64(bytes + VT_IPC_HEADER);
  if (p->have_audio_sample && first < p->next_audio_sample) {
    if (p->next_audio_sample - first <= VT_OPUS_RATE) {
      return true;
    }
    /* large backward jump indicates a checkpoint restore, seek, or loop */
    p->audio_reorder_count = 0;
    vt_opus_close(&p->opus_decoder);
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
      return play_audio(rt, bytes, length);
    }
    pending_audio *oldest = &p->audio_reorder[0];
    if (!play_audio(rt, oldest->bytes, oldest->length)) {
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
  packet->received_at = vt_ipc_now();
  packet->has_deadline = has_deadline;
  packet->playout_expires_ns = playout_expires_ns;
  packet->length = length;
  memcpy(packet->bytes, bytes, length);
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
    if (!play_audio(rt, packet->bytes, packet->length)) {
      return false;
    }
    p->audio_reorder_count--;
    memmove(packet, packet + 1, p->audio_reorder_count * sizeof(*packet));
  }
  return true;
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

static bool append_slice_bytes(vt_client_priv *p, const uint8_t *data,
                               size_t len) {
  const size_t max_au = (size_t)VT_VIDEO_ENCODED_MAX * 8u;
  if (!len || len > max_au || p->slice_size > max_au - len) {
    return false;
  }
  size_t need = p->slice_size + len;
  if (need > p->slice_cap) {
    size_t cap = p->slice_cap ? p->slice_cap : (size_t)VT_VIDEO_ENCODED_MAX;
    while (cap < need) {
      cap *= 2;
      if (cap > max_au) {
        cap = max_au;
        break;
      }
    }
    uint8_t *grown = realloc(p->slice_buf, cap);
    if (!grown) {
      return false;
    }
    p->slice_buf = grown;
    p->slice_cap = cap;
  }
  memcpy(p->slice_buf + p->slice_size, data, len);
  p->slice_size += len;
  return true;
}

static bool receive_media(vt_client_runtime *rt, const qlinq_event_t *event) {
  vt_client_priv *p = rt->priv;
  if (event->content_type == QLINQ_CONTENT_VIDEO) {
    if (event->record.size > VT_IPC_HEADER + VT_NET_VIDEO_PAYLOAD_MAX) {
      return false;
    }
    uint64_t sequence = event->record.sequence;
    const uint8_t *bytes = event->record.data;
    uint16_t kind = vt_get16(bytes + 6);
    vt_video_codec codec_mode = kind == VT_NET_HEVC_KIND   ? VT_VIDEO_HEVC
                                : kind == VT_NET_H264_KIND ? VT_VIDEO_H264
                                                           : VT_VIDEO_RAW;
    vt_video probe;
    const uint8_t *payload = NULL;
    size_t payload_length = 0;
    bool key = false;
    bool slice_more = false;
    bool valid_pred = codec_mode != VT_VIDEO_RAW &&
                      vt_net_predictive_payload_ex(
                          &rt->state, bytes, event->record.size, &probe,
                          &payload, &payload_length, &key, &slice_more);
    bool is_key = valid_pred && key;
    if (sequence <= p->last_received_sequence &&
        (!is_key || sequence <= p->last_keyframe_sequence ||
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
    if (sequence > p->last_received_sequence)
      p->last_received_sequence = sequence;
    rt->video_received++;
    uint64_t arrival = vt_ipc_now();
    p->video_rx_at_ns = arrival;
    if (codec_mode != VT_VIDEO_RAW) {
      if (!valid_pred) {
        return true;
      }
      if (is_key) {
        p->last_keyframe_sequence = sequence;
        p->keyframe_gap_sequence = 0;
      } else if (seq_gap) {
        /* request a recovery IDR immediately rather than waiting for decoder */
        p->keyframe_gap_sequence = sequence;
      }

      /* reassemble multi-slice access units before handing to decoder or app */
      bool multi_slice = slice_more || p->slice_size > 0;
      const uint8_t *au_bytes = payload;
      size_t au_size = payload_length;
      bool au_key = is_key;
      uint64_t au_arrival = arrival;
      bool frame_gap = seq_gap;
      if (multi_slice) {
        bool continuing = p->slice_size > 0 && !seq_gap &&
                          sequence == p->slice_last_seq + 1 &&
                          probe.index == p->slice_index &&
                          codec_mode == p->slice_codec;
        if (p->slice_size > 0 && !continuing) {
          /* incomplete prior multi-slice frame: drop it and request a keyframe
           */
          p->slice_size = 0;
          frame_gap = true;
          if (!is_key) {
            p->keyframe_gap_sequence = sequence;
          }
        }
        if (p->slice_size == 0) {
          p->slice_index = probe.index;
          p->slice_codec = codec_mode;
          p->slice_key = is_key;
          p->slice_first_arrival = arrival;
        } else {
          p->slice_key |= is_key;
        }
        if (!append_slice_bytes(p, payload, payload_length)) {
          p->slice_size = 0;
          p->keyframe_gap_sequence = sequence;
          return true;
        }
        p->slice_last_seq = sequence;
        if (slice_more) {
          return true;
        }
        au_bytes = p->slice_buf;
        au_size = p->slice_size;
        au_key = p->slice_key;
        au_arrival = p->slice_first_arrival;
        p->slice_size = 0;
      }

      if (rt->raw_encoded_video && rt->callbacks.on_encoded_video &&
          (codec_mode == VT_VIDEO_H264 || codec_mode == VT_VIDEO_HEVC)) {
        return deliver_raw_encoded_video(rt, &probe, codec_mode, sequence,
                                         au_arrival, au_bytes, au_size, au_key);
      }

      p->assembled_seq += frame_gap ? 2u : 1u;
      uint64_t assembled_seq = p->assembled_seq;
      const uint8_t *submit_bytes = bytes;
      size_t submit_len = event->record.size;
      uint8_t *synth = NULL;
      if (multi_slice) {
        size_t header_len = VT_IPC_HEADER + 28 + 12 * probe.echo_count + 1;
        submit_len = header_len + au_size;
        synth = malloc(submit_len);
        if (!synth) {
          return false;
        }
        memcpy(synth, bytes, header_len);
        vt_put32(synth, (uint32_t)(submit_len - VT_IPC_HEADER));
        synth[header_len - 1] = au_key ? 1u : 0u;
        memcpy(synth + header_len, au_bytes, au_size);
        submit_bytes = synth;
      }

      pump_predictive_queue(rt);
      if (!p->predictive_count && !vt_frame_worker_input_pending(p->decoder)) {
        submit_video(rt, &rt->state, codec_mode, p->video_epoch, sequence,
                     assembled_seq, au_arrival, submit_bytes, submit_len);
        free(synth);
        return true;
      }
      if (au_key) {
        clear_predictive_queue(rt);
        submit_video(rt, &rt->state, codec_mode, p->video_epoch, sequence,
                     assembled_seq, au_arrival, submit_bytes, submit_len);
        free(synth);
        return true;
      }
      if (p->predictive_count == VT_CLIENT_PREDICTIVE_QUEUE) {
        clear_predictive_queue(rt);
      }
      uint8_t *copy = synth;
      if (!copy) {
        copy = malloc(submit_len);
        if (!copy) {
          return false;
        }
        memcpy(copy, submit_bytes, submit_len);
      }
      size_t slot = (p->predictive_head + p->predictive_count++) %
                    VT_CLIENT_PREDICTIVE_QUEUE;
      p->predictive_queue[slot] = (queued_predictive){
          .state = rt->state,
          .codec_mode = codec_mode,
          .epoch = p->video_epoch,
          .sequence = sequence,
          .assembled_seq = assembled_seq,
          .arrival_ns = au_arrival,
          .length = submit_len,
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
    submit_video(rt, &rt->state, VT_VIDEO_RAW, p->video_epoch, sequence, 0,
                 arrival, bytes, event->record.size);
    return true;
  }
  const uint8_t *bytes = event->record.data;
  if (rt->protected_audio && vt_get16(bytes + 6) == VT_NET_OPUS_KIND) {
    return queue_protected_audio(rt, bytes, event->record.size,
                                 event->record.has_playout_deadline,
                                 event->record.playout_expires_ns);
  }
  return play_audio(rt, bytes, event->record.size);
}

static bool on_qlinq_record(void *opaque, const qlinq_event_t *event) {
  vt_client_runtime *rt = opaque;
  if (!rt || !rt->priv || rt->priv->disconnecting || !event) {
    return true;
  }
  vt_client_priv *p = rt->priv;
  if (event->stream == p->state_stream ||
      (p->streams && (event->stream != rt->audio_stream ||
                      vt_streams_uses_handle(p->streams, event->stream)))) {
    /* control and discovery can change subscriptions; defer dispatch */
    bool control = event->stream == p->state_stream ||
                   (event->content_type == QLINQ_CONTENT_DATA &&
                    !strcmp(event->stream_name, vt_net_catalog_stream.name));
    size_t size = event->record.size;
    vt_defer_result admission = VT_DEFER_NORMAL;
    if (!control) {
      bool full = p->ordered_count >= VT_CLIENT_ORDERED_QUEUE ||
                  size > VT_CLIENT_ORDERED_BYTES - p->ordered_bytes;
      admission = vt_streams_defer_data(p->streams, event, full);
      if (admission == VT_DEFER_OVERRUN)
        return true;
    }
    size_t normal_count = p->ctrl_count - p->ordered_count;
    if (admission == VT_DEFER_NORMAL && !control &&
        (normal_count >= VT_CLIENT_CTRL_QUEUE - 8 || size > 4 * 1024 * 1024 ||
         p->deferred_bytes > 4 * 1024 * 1024 - size)) {
      /* apply QLINQ resource limit policy for reliable streams; drop lossy */
      return event->delivery != QLINQ_DELIVERY_RELIABLE;
    }
    if (control && normal_count >= VT_CLIENT_CTRL_QUEUE)
      return false;
    if (control && size > VT_CATALOG_BYTES)
      return true;
    uint8_t *copy = malloc(size ? size : 1);
    if (!copy)
      return false;
    if (size)
      memcpy(copy, event->record.data, size);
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
  if ((event->stream == rt->video_stream ||
       event->stream == rt->audio_stream) &&
      vt_client_wants_app(rt) && vt_net_media_current(&rt->state, event)) {
    if (!receive_media(rt, event)) {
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
  if (vt_net_advertises_catalog(rec)) {
    vt_streams_sync(p->streams, rt, true);
    return true;
  }
  if (vt_net_advertises_protected_audio(rec)) {
#ifdef VT_WITH_CODECS
    if (!rt->protected_audio) {
      rt->protected_audio = true;
      if (rt->audio_stream) {
        close_audio_stream(rt);
        if (rt->callbacks.on_audio_reset) {
          rt->callbacks.on_audio_reset(rt->callbacks.opaque);
        }
        p->have_audio_sample = false;
        p->audio_reorder_count = 0;
        vt_opus_close(&p->opus_decoder);
        if (rt->have_state && !rt->observe) {
          return subscribe_audio_if_needed(rt);
        }
      }
    }
#endif
    return true;
  }
  vt_video_codec mode = vt_net_advertised_codec(rec);
  if (mode != VT_VIDEO_RAW) {
    bool raw_ok = rt->raw_encoded_video &&
                  (mode == VT_VIDEO_H264 || mode == VT_VIDEO_HEVC);
    if (rt->codec_mode != mode && (vt_predictive_can_decode(mode) || raw_ok)) {
      rt->codec_mode = mode;
      if (rt->video_stream) {
        qlinq_stream_close(rt->video_stream);
        rt->video_stream = NULL;
      }
      close_audio_stream(rt);
      if (rt->have_state) {
        return refresh_playback(rt);
      }
    }
    return true;
  }
  if (vt_net_advertises_compact_video(rec)) {
    if (!rt->compact_video && vt_compact_available()) {
      rt->compact_video = true;
      if (rt->video_stream && !vt_client_uses_predictive(rt)) {
        qlinq_stream_close(rt->video_stream);
        rt->video_stream = NULL;
        p->video_epoch++;
        p->last_received_sequence = 0;
        return subscribe_video(rt);
      }
    }
    return true;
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
      rt->can_play = (!p->streams || p->allow_play) && welcome.can_play;
      vt_streams_sync(p->streams, rt, false);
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
  if (event->stream == p->state_stream)
    return handle_control_record(rt, &event->record);
  if (event->stream == rt->audio_stream && vt_client_wants_app(rt) &&
      vt_net_media_current(&rt->state, event)) {
    if (!receive_media(rt, event)) {
      return false;
    }
    if (!p->streams || !vt_streams_uses_handle(p->streams, event->stream)) {
      return true;
    }
  }
  if (p->streams)
    return vt_streams_receive(p->streams, rt, event, p->video_scratch);
  if ((event->stream == rt->video_stream ||
       event->stream == rt->audio_stream) &&
      vt_client_wants_app(rt) && vt_net_media_current(&rt->state, event)) {
    return receive_media(rt, event);
  }
  return true;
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
    vt_streams_ready(p->streams, rt, event->peer_id,
                     p->allow_play && !rt->observe && !rt->mute);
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
      close_audio_stream(rt);
      vt_streams_reset(p->streams, rt);
      if (p->streams)
        rt->have_video = false;
      rt->reconnect_since_ns = vt_ipc_now();
      if (rt->video_stream) {
        qlinq_stream_close(rt->video_stream);
        rt->video_stream = NULL;
      }
      if (rt->callbacks.on_audio_reset) {
        rt->callbacks.on_audio_reset(rt->callbacks.opaque);
      }
      clear_deferred_ctrl(rt);
      clear_predictive_queue(rt);
      p->slice_size = 0;
      vt_opus_close(&p->opus_decoder);
      clear_grant(rt);
      p->pending = (vt_net_request){0};
      p->claim_at = 0;
      rt->compact_video = false;
      rt->codec_mode = VT_VIDEO_RAW;
      rt->protected_audio = false;
      p->audio_reorder_count = 0;
      p->have_audio_sample = false;
      p->last_frame_present_ns = 0;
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
  if (p->streams)
    vt_streams_flush_overruns(p->streams, rt);
  if (!rt->context) {
    return true;
  }
  if (p->streams) {
    if (p->allow_play &&
        (!sync_stream_audio(rt) || !pump_protected_audio(rt))) {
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
  now = vt_ipc_now();
  if (!rt->observe && rt->ready && !rt->reconnecting && rt->video_stream &&
      rt->have_state && vt_client_wants_app(rt) && app_has_video(rt) &&
      (rt->mute || !app_has_audio(rt) || (rt->audio_stream && rt->blocks)) &&
      p->video_rx_at_ns && now - p->video_rx_at_ns >= UINT64_C(3000000000) &&
      now >= p->video_recover_at_ns) {
    qlinq_stream_close(rt->video_stream);
    rt->video_stream = NULL;
    if (!subscribe_video(rt)) {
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
