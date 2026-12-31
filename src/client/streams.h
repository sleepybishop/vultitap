#ifndef VULTITAP_CLIENT_STREAMS_H
#define VULTITAP_CLIENT_STREAMS_H
#include "client/runtime.h"

/* internal, driven exclusively outside QLINQ callbacks */
typedef struct vt_client_streams vt_client_streams;
/* device playback eligibility; raw subscriptions use the advertised contract */
bool vt_streams_audio_playable(const vt_stream_offer *, uint32_t fallback_rate);
vt_client_streams *vt_streams_create(const vt_client_config *);
void vt_streams_destroy(vt_client_streams *);
void vt_streams_reset(vt_client_streams *, vt_client_runtime *);
bool vt_streams_ready(vt_client_streams *, vt_client_runtime *,
                      uint32_t peer_id);
bool vt_streams_sync(vt_client_streams *, vt_client_runtime *);
bool vt_streams_resync_audio(vt_client_streams *, vt_client_runtime *);
bool vt_streams_resubscribe_video(vt_client_streams *, vt_client_runtime *);
bool vt_streams_set(vt_client_streams *, vt_client_runtime *,
                    const vt_stream_intent *, size_t count);
size_t vt_streams_health(vt_client_streams *, vt_client_display_health *,
                         size_t, uint64_t now);
void vt_streams_health_reset_window(vt_client_streams *);
bool vt_streams_playable(const vt_client_streams *);
bool vt_streams_offers_codec(const vt_client_streams *, const char *stream,
                             const char *codec);
qlinq_stream_t *vt_streams_watch_handle(const vt_client_streams *);
bool vt_streams_user_selected(const vt_client_streams *,
                              const qlinq_stream_t *);
/* a transport callback may record pressure, but cannot close a stream */
typedef enum {
  VT_DEFER_NORMAL,
  VT_DEFER_ORDERED,
  VT_DEFER_OVERRUN
} vt_defer_result;
vt_defer_result vt_streams_defer_data(vt_client_streams *,
                                      const qlinq_event_t *, bool full);
void vt_streams_flush_overruns(vt_client_streams *, vt_client_runtime *);
bool vt_streams_pump_audio(vt_client_streams *, vt_client_runtime *,
                           uint64_t now_ns);
bool vt_streams_receive(vt_client_streams *, vt_client_runtime *,
                        const qlinq_event_t *);
bool vt_streams_present_video(vt_client_streams *, vt_client_runtime *,
                              uint64_t generation, uint64_t epoch,
                              uint64_t binding, uint64_t delivery_seq,
                              const vt_video *frame,
                              const vt_client_video_timing *timing,
                              bool waiting_for_keyframe);
bool vt_client_submit_stream_video(vt_client_runtime *, uint64_t generation,
                                   uint64_t epoch, uint64_t binding,
                                   vt_video_codec codec_mode, bool compact,
                                   bool raw_fallback, bool keyframe,
                                   uint64_t sequence, uint64_t assembled_seq,
                                   uint64_t arrival_ns, size_t wire_bytes,
                                   const vt_video *meta, const uint8_t *bytes,
                                   size_t length);
void vt_client_cancel_stream_video(vt_client_runtime *, uint64_t binding);
void vt_client_on_video_offer_changed(vt_client_runtime *,
                                      const vt_stream_offer *,
                                      qlinq_stream_t *handle);
void vt_client_on_audio_offer_changed(vt_client_runtime *,
                                      const vt_stream_offer *,
                                      qlinq_stream_t *handle);
bool vt_client_receive_audio_sample(vt_client_runtime *,
                                    const vt_stream_offer *,
                                    const vt_stream_sample *, size_t wire_bytes,
                                    bool has_deadline,
                                    uint64_t playout_expires_ns);
void vt_client_note_stream_video(vt_client_runtime *, uint64_t sequence,
                                 size_t payload_bytes);
void vt_client_note_keyframe_state(vt_client_runtime *, uint64_t binding,
                                   uint64_t sequence, bool is_key,
                                   bool need_key);
#endif
