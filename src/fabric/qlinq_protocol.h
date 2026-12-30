#ifndef VULTITAP_QLINQ_PROTOCOL_H
#define VULTITAP_QLINQ_PROTOCOL_H

#include "fabric/discovery.h"
#include "fabric/grant.h"
#include "fabric/invite_token.h"
#include "media/codecs.h"
#include "qlinq.h"

#define VT_NET_APP_ID_MAX 63
enum { VT_NET_KEY_BYTES = 32 };
/* A stable tagged group advertises AU boundary priority: 0/1 for delta
 * continuation/first, 2/3 for key continuation/first. Key priority stays >=2.
 * Existing receivers ignore group IDs; payload generation is unchanged. */
#define VT_NET_VIDEO_FRAMED (UINT64_C(1) << 29)
#define VT_NET_VIDEO_FIRST 1u

#define VT_NET_INPUT_INTERVAL_NS UINT64_C(25000000)

enum {
  VT_NET_H264_KIND = 0x8002,
  VT_NET_OPUS_KIND = 0x8003,
  VT_NET_HEVC_KIND = 0x8005
};

enum {
  VT_NET_VIDEO_PAYLOAD_MAX = 28 + 12 * VT_MAX_ENDPOINTS + 2 * VT_VIDEO_PIXELS
};

enum {
  VT_NET_REQUEST_SIZE = 40,
  VT_NET_INPUT_SIZE = 56,
  VT_NET_INPUT_MAX_SIZE = 64,
  VT_NET_DECISION_SIZE = 44,
  VT_NET_WELCOME_SIZE = 17,
  VT_NET_REPORT_SIZE = 32,
  VT_NET_MIC_HEADER = 40
};

typedef enum {
  VT_NET_DELIVERY_UNICAST = 0,
  VT_NET_DELIVERY_NATIVE_SSM = 1,
  VT_NET_DELIVERY_FALLBACK = 2
} vt_net_delivery_mode;

typedef enum {
  VT_NET_ERR_MEMBERSHIP_REMOVED = 0x56540001,
  VT_NET_ERR_MEMBERSHIP_REATTACHED = 0x56540002,
  VT_NET_ERR_HOST_SHUTDOWN = 0x56540003
} vt_net_close_error;

typedef enum {
  VT_NET_PRIO_DELTA = 0,
  VT_NET_PRIO_STANDARD = 1,
  VT_NET_PRIO_HIGH = 2
} vt_net_priority;

typedef struct {
  uint64_t participant;
  uint16_t fps_tenths;
  uint16_t max_freeze_ms;
  uint16_t freeze_count;
  uint16_t audio_gaps;
  uint16_t input_latency_ms;
  uint16_t rtt_ms;
  uint16_t video_dropped;
  uint16_t decode_backlog;
  uint8_t delivery_mode;
} vt_net_quality_report;

typedef struct {
  uint64_t participant;
  uint32_t member_id;
  bool can_play;
  bool invited;
} vt_net_welcome;
enum {
  VT_NET_ROSTER_MAX = VT_MEMBERSHIP_CAPACITY,
  VT_NET_NICK_MAX = VT_INVITE_NICK_SIZE - 1
};

typedef struct {
  uint32_t member_id, peer_id;
  uint8_t seat;
  bool online, player, observer;
  int32_t rtt_ms;
  bool has_quality;
  uint32_t target_fps; /* host-local display rate, zero if unknown */
  uint16_t fps_tenths;
  uint16_t max_freeze_ms;
  uint16_t freeze_count;
  uint16_t audio_gaps;
  uint16_t input_latency_ms;
  uint16_t video_dropped;
  uint16_t decode_backlog;
  uint8_t delivery_mode;
  char nickname[VT_INVITE_NICK_SIZE];
} vt_net_participant;

typedef struct {
  size_t count;
  vt_net_participant entries[VT_NET_ROSTER_MAX];
} vt_net_roster;

typedef struct {
  bool multicast_enabled;
  char group_address[64];
  uint16_t group_port;
  char interface_address[64];
  uint64_t group_packets_sent;
  uint64_t group_native_packets_sent;
  uint64_t group_packets_received;
  uint64_t group_fallbacks;
  uint64_t group_rekeys;
  size_t active_group_flows;
  size_t active_group_members;
  size_t active_connections;
  uint64_t udp_packets_sent;
  uint64_t udp_bytes_sent;
  uint64_t proactive_source_bytes_sent;
  uint64_t proactive_parity_bytes_sent;
  uint64_t reactive_repair_bytes_sent;
  uint64_t publish_blocked_path_budget;
  uint64_t publish_blocked_quic_datagram_queue;
  uint64_t publish_blocked_cwnd;
  uint64_t publish_blocked_sent_cache;
  uint64_t publish_expired_before_wire;
  uint64_t records_expired_at_playout;
  uint64_t obsolete_repairs_dropped;
  uint64_t fec_objects_recovered;
  uint64_t fec_objects_decoded;
  uint64_t fec_objects_lost;
  uint64_t fec_assembly_ms_max;
} vt_net_delivery_stats;

typedef enum { VT_NET_CLAIM = 1, VT_NET_RELEASE = 3 } vt_net_operation;

typedef struct {
  vt_net_operation operation;
  uint64_t participant, id;
  vt_grant grant;
} vt_net_request;

typedef struct {
  uint64_t participant, id;
  vt_grant grant;
  bool accepted;
} vt_net_decision;

typedef struct {
  uint64_t generation, revision;
  uint32_t occupied_endpoints;
  uint64_t leases[VT_MAX_ENDPOINTS];
  char app_id[VT_NET_APP_ID_MAX + 1];
  vt_manifest manifest;
} vt_net_state;

extern const qlinq_stream_config_t vt_net_state_stream, vt_net_request_stream;
extern const qlinq_stream_config_t vt_net_catalog_stream;
extern const qlinq_stream_config_t vt_net_pad_stream, vt_net_events_stream;
extern const qlinq_stream_config_t vt_net_mic_stream;
extern const qlinq_stream_config_t vt_net_video_stream,
    vt_net_compact_video_stream;
extern const qlinq_stream_config_t vt_net_audio_stream, vt_net_h264_stream,
    vt_net_hevc_stream, vt_net_opus_stream, vt_net_protected_audio_stream;

bool vt_net_delivery_stats_snapshot(qlinq_endpoint_t *,
                                    vt_net_delivery_stats *);
bool vt_net_valid_ip_address(const char *address);
bool vt_net_is_loopback_address(const char *address);
bool vt_net_valid_interface_address(const char *address);
bool vt_net_valid_multicast_address(const char *address);
bool vt_net_same_address_family(const char *a, const char *b);
const char *vt_net_quality_label(const vt_net_participant *);

void vt_net_encode_request(uint8_t[VT_NET_REQUEST_SIZE],
                           const vt_net_request *);
qlinq_send_result_t vt_net_send_input(qlinq_stream_t *, const vt_grant *,
                                      const vt_input *);
qlinq_send_result_t vt_net_send_microphone(qlinq_stream_t *, const vt_grant *,
                                           uint32_t sample_rate,
                                           uint64_t first_sample,
                                           const int16_t *mono,
                                           size_t frame_count);
qlinq_send_result_t vt_net_send_refresh(qlinq_stream_t *, const vt_grant *,
                                        uint64_t sequence);
qlinq_send_result_t
vt_net_send_desktop_state(qlinq_stream_t *, const vt_grant *, uint64_t sequence,
                          const uint8_t keys[VT_NET_KEY_BYTES],
                          uint16_t buttons);
qlinq_send_result_t vt_net_send_hello(qlinq_stream_t *, uint64_t sequence,
                                      uint64_t participant, bool observer,
                                      const char *nickname);
qlinq_send_result_t vt_net_send_report(qlinq_stream_t *, uint64_t sequence,
                                       const vt_net_quality_report *);
qlinq_send_result_t vt_net_send_app_message(qlinq_stream_t *, uint64_t sequence,
                                            uint64_t participant,
                                            uint64_t request_id,
                                            uint64_t generation,
                                            const uint8_t *payload,
                                            size_t payload_len);
size_t vt_net_encode_app_message_resp(uint8_t *buf, size_t cap,
                                      uint64_t participant, uint64_t request_id,
                                      bool ok, const uint8_t *payload,
                                      size_t payload_len);
bool vt_net_decode_app_message_req(const qlinq_record_t *,
                                   uint64_t *participant, uint64_t *request_id,
                                   uint64_t *generation,
                                   const uint8_t **payload,
                                   size_t *payload_len);
bool vt_net_decode_app_message_resp(const qlinq_record_t *,
                                    uint64_t *participant, uint64_t *request_id,
                                    bool *ok, const uint8_t **payload,
                                    size_t *payload_len);
qlinq_send_result_t vt_net_send_input_claim(qlinq_stream_t *, uint64_t sequence,
                                            uint64_t participant,
                                            uint64_t request_id,
                                            vt_net_operation op,
                                            const vt_binding_grant *);
bool vt_net_decode_input_claim(const qlinq_record_t *, uint64_t *participant,
                               uint64_t *request_id, vt_net_operation *op,
                               vt_binding_grant *);
size_t vt_net_encode_input_grant(uint8_t *buf, size_t cap, uint64_t participant,
                                 uint64_t request_id,
                                 vt_input_grant_status status,
                                 const vt_binding_grant *);
bool vt_net_decode_input_grant(const qlinq_record_t *, uint64_t *participant,
                               uint64_t *request_id,
                               vt_input_grant_status *status,
                               vt_binding_grant *);
qlinq_send_result_t vt_net_send_input_data(qlinq_stream_t *,
                                           const vt_binding_grant *,
                                           uint64_t sequence,
                                           const uint8_t *data, size_t size);
bool vt_net_decode_input_data(const qlinq_record_t *, vt_binding_grant *,
                              uint64_t *sequence, const uint8_t **data,
                              size_t *size);
bool vt_net_decode_decision(const qlinq_record_t *, vt_net_decision *);
bool vt_net_decode_welcome(const qlinq_record_t *, vt_net_welcome *);
bool vt_net_decode_roster(const qlinq_record_t *, vt_net_roster *);
bool vt_net_advertises_catalog(const qlinq_record_t *);
bool vt_net_advertises_compact_video(const qlinq_record_t *);
bool vt_net_advertises_protected_audio(const qlinq_record_t *);
bool vt_net_advertises_raw_video(const qlinq_record_t *);
vt_video_codec vt_net_advertised_codec(const qlinq_record_t *);
qlinq_send_result_t vt_net_request_keyframe(qlinq_stream_t *, uint64_t sequence,
                                            uint64_t generation);
bool vt_net_predictive_payload(const vt_net_state *, const uint8_t *, size_t,
                               vt_video *, const uint8_t **, size_t *, bool *);
bool vt_net_predictive_payload_ex(const vt_net_state *, const uint8_t *, size_t,
                                  vt_video *, const uint8_t **, size_t *,
                                  bool *key, bool *slice_more);
bool vt_net_record_version_mismatch(const qlinq_record_t *, uint16_t *found,
                                    uint16_t *expected);
bool vt_net_decode_state(const qlinq_record_t *, vt_net_state *);
/* participant displays media only after it has the matching app snapshot */
bool vt_net_media_current(const vt_net_state *, const qlinq_event_t *);
bool vt_net_decode_video(const vt_net_state *, const qlinq_event_t *,
                         uint8_t scratch[VT_NET_VIDEO_PAYLOAD_MAX], uint16_t *,
                         size_t pixels_cap, vt_video *);

#endif
