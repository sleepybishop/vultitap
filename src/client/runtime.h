#ifndef VULTITAP_CLIENT_RUNTIME_H
#define VULTITAP_CLIENT_RUNTIME_H

#include "client/return_store.h"
#include "client/ui_state.h"
#include "fabric/frame_worker.h"
#include "fabric/invite_token.h"
#include "fabric/qlinq_protocol.h"
#include "media/codecs.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum {
  VT_CLIENT_INPUT_QUEUE = 64,
  VT_CLIENT_PROTECTED_AUDIO_QUEUE = 16,
  VT_CLIENT_PROTECTED_AUDIO_WAIT_MS = 30,
  VT_CLIENT_PREDICTIVE_QUEUE = 8,
  VT_MAX_DATA_SCHEMAS = 16,
};

typedef struct {
  char schema[64];
  char codec[32]; /* empty matches unencoded DATA tracks */
} vt_data_schema;

typedef enum {
  VT_STREAM_GAP_SEQUENCE = 1,
  VT_STREAM_GAP_OVERRUN = 2,
} vt_stream_gap_reason;

#define VT_CLIENT_REPORT_INTERVAL_NS UINT64_C(1000000000)

typedef struct {
  uint64_t frame;
  uint64_t sequence;
  uint64_t delivery_sequence;
  uint64_t arrival_ns;
  uint64_t decode_start_ns;
  uint64_t decode_end_ns;
  size_t payload_bytes;
  vt_video_codec codec_mode;
  bool keyframe;
} vt_client_video_timing;

typedef struct {
  void *opaque;
  void (*on_connected)(void *opaque, bool reconnected);
  void (*on_reconnecting)(void *opaque);
  /* return true if caller handles disconnect (e.g. return to launch) */
  bool (*on_disconnected)(void *opaque, const char *friendly,
                          const char *detail);
  /* called when app manifest changes or app becomes wanted/unwanted */
  bool (*on_playback_refresh)(void *opaque, bool wants_app, bool reconnecting);
  void (*on_state)(void *opaque, const vt_net_state *state, bool app_changed);
  void (*on_roster)(void *opaque, const vt_net_roster *prev, bool have_prev,
                    const vt_net_roster *next);
  void (*on_toast)(void *opaque, vt_toast_level level, const char *text);
  void (*on_seat_claimed)(void *opaque, const vt_grant *grant);
  bool (*on_video_frame)(void *opaque, const vt_video *frame,
                         const vt_client_video_timing *timing);
  /* optional raw Annex B H.264/HEVC callback when raw_encoded_video is set */
  bool (*on_encoded_video)(void *opaque, const vt_video *frame,
                           const vt_client_video_timing *timing);
  bool (*on_audio_prepare)(void *opaque);
  bool (*on_audio_block)(void *opaque, const vt_audio *block,
                         uint32_t sample_rate, bool opus, bool protected_audio,
                         bool concealed, uint64_t missing_samples,
                         size_t wire_bytes);
  void (*on_audio_reset)(void *opaque);
  void (*on_input_latency)(void *opaque, uint64_t input_sequence,
                           uint64_t frame_index, bool changed,
                           double latency_ms);
  void (*on_dirty)(void *opaque);
  /* Snapshot, selection indices, samples and pixels are borrowed for each
   * call. Shared selections produce a single callback per received record. */
  void (*on_discovery)(void *opaque, vt_discovery_status status,
                       const vt_stream_catalog *catalog,
                       const vt_stream_selection *selections, size_t count);
  void (*on_stream_record)(void *opaque, const vt_stream_offer *offer,
                           uint64_t sequence, uint64_t pts_ns,
                           const uint8_t *data, size_t size);
  void (*on_stream_gap)(void *opaque, const vt_stream_offer *offer,
                        vt_stream_gap_reason reason, uint64_t expected_sequence,
                        uint64_t received_sequence);
  bool (*on_stream_video)(void *opaque, const vt_stream_offer *offer,
                          const vt_video *frame, uint64_t sequence);
  bool (*on_stream_audio)(void *opaque, const vt_stream_offer *offer,
                          const vt_audio *block, uint32_t sample_rate,
                          bool opus, size_t wire_bytes);
  void (*on_app_message_reply)(void *opaque, uint64_t request_id, bool ok,
                               const uint8_t *reply, size_t reply_len);
  void (*on_input_grant)(void *opaque, uint64_t request_id,
                         vt_input_grant_status status,
                         const vt_binding_grant *grant);
} vt_client_callbacks;

typedef struct {
  /* discovery replaces automatic legacy video; allow_play keeps seat/audio */
  bool discover;
  bool allow_play;
  bool queued_records;
  size_t intent_count;
  const vt_stream_intent *intents;
  size_t data_schema_count;
  const vt_data_schema *data_schemas;
  bool observe;
  bool prefer_yuv420p;
  bool raw_encoded_video;
  bool follow;
  bool mute;
  bool multicast;
  uint32_t seat;
  char nickname[VT_INVITE_NICK_SIZE];
  char bind_address[64];
  char multicast_interface[64];
  vt_client_callbacks callbacks;
} vt_client_config;

typedef struct vt_client_priv vt_client_priv;

typedef struct {
  qlinq_context_t *context;
  qlinq_endpoint_t *endpoint;
  qlinq_stream_t *requests, *pad_stream, *events_stream, *mic_stream,
      *cam_stream;
  qlinq_stream_t *video_stream, *audio_stream;

  vt_net_state state;
  vt_net_roster roster;
  vt_grant grant;
  vt_client_perf perf;
  vt_client_video_timing presentation;
  vt_net_quality_report last_report;

  char target_app[VT_INVITE_APP_SIZE];
  char remote_host[64];
  char bind_address[64];
  char multicast_interface[64];
  char nickname[VT_INVITE_NICK_SIZE];
  uint16_t remote_port;

  uint64_t id;
  uint32_t member_id;
  uint32_t seat;
  vt_video_codec codec_mode;

  bool observe, prefer_yuv420p, raw_encoded_video, follow, mute, multicast;
  bool invited, joined, ready, reconnecting;
  bool returning, return_rejected;
  bool can_play, have_welcome, want_any_seat, host_opus;
  bool have_state, have_roster, have_video, have_latency;
  bool compact_video, protected_audio;
  bool focused, media_active, paused, seat_suspended, release;

  uint64_t reconnect_since_ns;
  uint64_t video_index, video_record_sequence, video_delivery_sequence;
  uint64_t frames, blocks;
  uint64_t video_received, video_missing;
  uint64_t audio_missing_samples, audio_gaps;
  uint32_t freeze_count, max_freeze_ms;
  uint64_t reports_sent;
  double latency_ms;

  vt_client_callbacks callbacks;
  vt_client_priv *priv;
} vt_client_runtime;

typedef struct {
  char stream[64];
  uint64_t binding, sequence, age_ms, max_gap_ms, skew_ms;
  bool have_skew;
} vt_client_display_health;
/* returns total active video subscriptions; writes at most capacity entries */
size_t vt_client_get_display_health(const vt_client_runtime *,
                                    vt_client_display_health *,
                                    size_t capacity);

vt_client_runtime *vt_client_create(const vt_client_config *config);
void vt_client_destroy(vt_client_runtime *rt);

bool vt_client_connect_invite(vt_client_runtime *rt, const vt_invite *invite,
                              char *err, size_t err_cap);
bool vt_client_connect_return(vt_client_runtime *rt,
                              const vt_return_record *record, char *err,
                              size_t err_cap);
bool vt_client_export_return(const vt_client_runtime *rt,
                             vt_return_record *out);
bool vt_client_connect_config(vt_client_runtime *rt,
                              const qlinq_endpoint_config_t *config,
                              const char *target_app, bool invited,
                              uint32_t seat, bool want_any_seat, char *err,
                              size_t err_cap);
void vt_client_disconnect(vt_client_runtime *rt);

/* service QLINQ, inputs, decoded media, requests and 1 hz quality reports */
bool vt_client_step(vt_client_runtime *rt, int service_timeout_ms);

/* Replace all intents between steps. Zero keeps only the catalog watch.
 * Available to clients created in discovery mode. */
bool vt_client_set_intents(vt_client_runtime *, const vt_stream_intent *,
                           size_t count);

void vt_client_set_focused(vt_client_runtime *rt, bool focused);
/* signal active local camera/mic uplink so focus loss neutralizes controls
 * without releasing the seat */
void vt_client_set_media_active(vt_client_runtime *rt, bool active);
void vt_client_set_paused(vt_client_runtime *rt, bool paused);
bool vt_client_set_mute(vt_client_runtime *rt, bool mute);
void vt_client_set_nickname(vt_client_runtime *rt, const char *nickname);
void vt_client_set_trace(vt_client_runtime *rt, FILE *trace);
void vt_client_set_report_interval(vt_client_runtime *rt, uint64_t interval_ns);

void vt_client_request_seat(vt_client_runtime *rt, uint32_t seat);
void vt_client_release_seat(vt_client_runtime *rt);
void vt_client_suspend_seat(vt_client_runtime *rt);

void vt_client_set_pad_held(vt_client_runtime *rt, uint16_t held_mask);
void vt_client_set_pad_state(vt_client_runtime *rt, uint16_t held_mask,
                             const vt_pad_axes *axes);
void vt_client_queue_key(vt_client_runtime *rt, uint8_t scancode, bool down);
void vt_client_queue_pointer(vt_client_runtime *rt, int32_t dx, int32_t dy,
                             uint16_t buttons);
void vt_client_queue_pointer_abs(vt_client_runtime *rt, uint16_t x, uint16_t y,
                                 uint16_t buttons);
void vt_client_queue_pointer_wheel(vt_client_runtime *rt, int16_t wheel_x,
                                   int16_t wheel_y, uint16_t buttons);
void vt_client_set_touch(vt_client_runtime *rt, int16_t x, int16_t y,
                         bool pressed);
void vt_client_set_pen_state(vt_client_runtime *rt, const vt_pen_state *pen);
bool vt_client_send_microphone(vt_client_runtime *rt, const int16_t *mono,
                               size_t frame_count, uint32_t sample_rate);
/* encode and send a local camera frame (YUV420P or RGB565) over media/camera */
bool vt_client_send_camera_frame(vt_client_runtime *rt, const vt_video *frame,
                                 unsigned fps, unsigned bitrate_kbps,
                                 bool force_key);
/* send an opaque app message on the active generation; returns request_id or 0
 */
uint64_t vt_client_send_app_message(vt_client_runtime *rt,
                                    const uint8_t *payload, size_t payload_len);
/* request or release a per-binding grant on a declared input; returns
 * request_id or 0 */
uint64_t vt_client_claim_input(vt_client_runtime *rt, uint64_t binding);
uint64_t vt_client_release_input(vt_client_runtime *rt,
                                 const vt_binding_grant *grant);
/* send opaque payload for an active binding grant; returns sequence or 0 */
uint64_t vt_client_send_input_data(vt_client_runtime *rt,
                                   const vt_binding_grant *grant,
                                   const uint8_t *data, size_t size);
void vt_client_neutralize_input(vt_client_runtime *rt);

bool vt_client_wants_app(const vt_client_runtime *rt);
bool vt_client_can_present(const vt_client_runtime *rt);
bool vt_client_uses_opus(const vt_client_runtime *rt);
const char *vt_client_codec_label(const vt_client_runtime *rt);
const char *vt_client_video_stream_name(const vt_client_runtime *rt);
const vt_endpoint *vt_client_input_endpoint(const vt_client_runtime *rt,
                                            vt_device_type device);
bool vt_client_seat_exists(const vt_net_state *state, uint32_t seat);
uint64_t vt_client_seat_lease(const vt_net_state *state, uint32_t seat);
bool vt_client_get_delivery_stats(const vt_client_runtime *rt,
                                  vt_net_delivery_stats *out);
int32_t vt_client_get_rtt_ms(const vt_client_runtime *rt);
vt_frame_worker_stats vt_client_get_decoder_stats(const vt_client_runtime *rt);
bool vt_client_has_pending_predictive(const vt_client_runtime *rt);

#endif
