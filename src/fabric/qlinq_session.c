#include "fabric/frame_worker.h"
#include "fabric/qlinq_protocol_internal.h"
#include "fabric/qlinq_provisioned.h"
#include "ipc/codec.h"
#include "media/codecs.h"
#include "media/compact.h"
#include "media/picture.h"
#include "platform/base.h"

#include <inttypes.h>
#include <openssl/crypto.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum {
  PEER_MAP_SIZE = 2048,
  PEER_PRIVATE_REQ_LIMIT = 256,
  APP_MESSAGE_QUEUE_LIMIT = 128,
  PEER_PRIVATE_MAX = 320,
};

typedef struct {
  uint64_t generation;
  uint8_t *bytes;
  size_t size;
} peer_private_msg;
/* coalesce requests from all viewers at the encoder; 50 ms still allows a
 * second recovery attempt inside the 100 ms deadline without IDR storms */
static const uint64_t keyframe_interval_ns = UINT64_C(50000000);
static const uint64_t neutral_after_ns = UINT64_C(150000000);
static const uint64_t revoke_after_ns = UINT64_C(2000000000);

/* subscribed peer always wants the newest snapshot on this track */
typedef struct {
  qlinq_stream_t *stream;
  bool admitted;
  uint64_t generation, revision, sequence;
  uint64_t retry_at, delay_ns;
} snapshot_delivery;

typedef struct {
  uint8_t *bytes;
  size_t size, capacity;
  uint64_t generation, binding, sequence, picture_sequence, captured_ns,
      expires_ns, retry_at;
  bool keyframe;
} pending_raw_video;

typedef struct {
  uint32_t peer_id;
  uint64_t participant;
  size_t record_limit;
  bool catalog_capable;
  snapshot_delivery state, catalog;
  bool roster_pending;
  bool pending;
  bool welcome_pending;
  bool observer;
  bool local_observer;
  bool client_nick_set;
  bool has_quality;
  uint64_t last_hello_ns;
  uint64_t last_dup_request_ns;
  uint64_t last_key_request_ns;
  uint64_t quality_at_ns;
  vt_net_quality_report quality;
  char nickname[VT_INVITE_NICK_SIZE];
  vt_net_decision decision;
  peer_private_msg *private_q;
  size_t private_cap, private_head, private_count;
} participant;

typedef struct {
  vt_grant grant;
  uint64_t owner, refreshed_at, control_refreshed_at, refresh_sequence;
  uint64_t desktop_resume_after, desktop_floor;
  uint64_t camera_sequence;
  bool camera_ready;
  bool neutralized, desktop_state, control_active, desktop_recovery;
  uint8_t held_keys[VT_NET_KEY_BYTES];
} input_lease;

enum { VIDEO_RECORD_MAX = QLINQ_MAX_FEC_OBJECT_BYTES };

typedef struct {
  uint64_t generation, queued_ns, capture_floor;
  uint64_t raw_binding, compact_binding, predictive_binding;
  uint32_t predictive_catalog_width, predictive_catalog_height;
  bool raw, compact, predictive;
  vt_video_codec codec_mode;
  unsigned fps, bitrate_kbps;
  vt_picture picture;
} video_job;

static void free_video_job(void *opaque) {
  video_job *job = opaque;
  free(job->picture.bytes);
}

typedef struct {
  uint64_t generation, frame, captured_ns, queued_ns, encode_start_ns,
      encode_end_ns;
  uint64_t raw_binding, compact_binding, predictive_binding;
  uint64_t video_sequence, predictive_sequence;
  bool keyframe;
  size_t raw_size, compressed_size, predictive_size;
  uint8_t raw[VIDEO_RECORD_MAX], predictive[VIDEO_RECORD_MAX];
  uint8_t compressed[]; /* allocated only when video/compact is enabled */
} encoded_video;

typedef struct {
  uint32_t peer_id;
  uint64_t sequence;
  uint64_t retry_at;
  uint64_t deadline_ns;
  uint8_t *bytes;
  size_t size;
} admin_pending_reply;

enum { ADMIN_REPLY_SLOTS = VT_OPERATOR_CAPACITY * 2 };

struct vt_net_host {
  vt_session *session;
  struct {
    uint32_t peer;
    uint64_t pid, id, generation;
    size_t length;
    uint8_t request[VT_APP_MSG_MAX];
  } message_queue[APP_MESSAGE_QUEUE_LIMIT];
  size_t message_head, message_count;
  bool message_pending;
  uint32_t message_peer;
  uint64_t message_pid, message_id, message_generation;
  qlinq_endpoint_t *listener;
  qlinq_stream_t *catalog;
  qlinq_stream_t *admin_request, *admin_response;
  vt_transfer *transfer;
  vt_operators *operators;
  vt_net_admin_handler admin_handler;
  void *admin_context;
  uint64_t admin_sequence;
  uint32_t admin_request_peer, shutdown_peer;
  uint64_t admin_request_id;
  uint64_t shutdown_deadline;
  admin_pending_reply admin_replies[ADMIN_REPLY_SLOTS];
  vt_outputs_net *outputs;
  qlinq_stream_t *state, *request, *pad, *events, *microphone, *camera, *video,
      *compact_video, *audio;
  vt_media_grant mic_grant;
  uint32_t mic_owner;
  uint64_t mic_refreshed_at;
  qlinq_stream_t *predictive, *passthrough_h264, *passthrough_hevc, *opus;
  qlinq_repair_policy_t video_repair_policy;
  uint8_t *passthrough_buf;
  bool passthrough_drop_until_key;
  bool passthrough_drop_has_index;
  uint64_t passthrough_drop_index;
  bool passthrough_pending;
  bool passthrough_pending_hevc;
  bool passthrough_pending_key;
  bool passthrough_pending_slice_more, passthrough_pending_first;
  size_t passthrough_pending_size;
  uint64_t passthrough_pending_seq;
  uint64_t passthrough_input_index, passthrough_input_pts;
  bool passthrough_input_more;
  uint64_t passthrough_pending_gen;
  uint64_t passthrough_pending_index;
  uint64_t passthrough_pending_captured_ns;
  uint64_t passthrough_retry_at;
  bool app_keyframe_pending;
  struct {
    uint64_t generation, requested_ns, binding;
    bool pending;
  } declared_keyframes[VT_CATALOG_TRACKS];
  bool app_bitrate_pending;
  uint64_t last_app_keyframe_ns;
  unsigned app_target_bitrate_kbps;
  vt_predictive *predictive_encoder;
  vt_video_codec codec_mode;
  bool codecs_explicit_off;
  uint64_t yuv_h264_gen;
  vt_opus *opus_encoder;
  atomic_bool force_key;
  /* A previous app's encoder can finish while the host sends passthrough. */
  _Atomic uint64_t predictive_sequence;
  uint64_t predictive_generation, predictive_output_replaced,
      last_predictive_key;
  uint64_t opus_generation, opus_sequence;
  uint64_t capture_floor, predictive_capture_floor;
  unsigned predictive_fps, video_fps, base_video_fps, h264_bitrate_kbps,
      base_h264_bitrate_kbps;
  bool explicit_h264_bitrate;
  bool loss_tolerant;
  bool audio_fec;
  bool adapt_enabled;
  unsigned adapt_level;
  unsigned adapt_bad_streak;
  unsigned adapt_good_streak;
  uint64_t adapt_eval_at_ns;
  uint64_t adapt_step_downs;
  uint64_t adapt_recoveries;
  bool multicast_enabled;
  char multicast_group[64];
  uint16_t multicast_port;
  char multicast_interface[64];
  participant peers[QLINQ_MAX_CONNECTIONS];
  size_t peer_count;
  uint16_t peer_map[PEER_MAP_SIZE]; /* slot + 1, or 0 if empty */
  input_lease input_leases[VT_MAX_ENDPOINTS];
  vt_opus *mic_decoders[VT_MAX_ENDPOINTS];
  uint64_t synced_inputs_gen, synced_inputs_rev;
  _Atomic uint64_t video_sequence;
  uint64_t audio_sequence;
  uint64_t switch_heartbeat, rate_generation;
  bool roster_pending;
  vt_invites *invites;
  vt_frame_worker *encoder;
  const encoded_video *video_sending;
  pending_raw_video raw_pending[2], raw_next[2];
  pending_raw_video predictive_pending, predictive_next;
  bool predictive_chain_broken;
  qlinq_send_result_t raw_send, compact_send, predictive_send;
  vt_compact_encoder *compressor;
  uint64_t video_generation, video_interval, video_due, capped_frames;
  uint64_t video_budget_ns, video_deadline_skips, video_retry_at;
  uint64_t audio_blocks, audio_payload_bytes, audio_backpressure;
  uint64_t rate_window_start_ns, rate_frames, rate_bytes;
  uint64_t rate_last_video_sequence;
  double measured_fps, measured_bps;
  FILE *trace;

  /* isolated pre-admission join-request listener (separate from session) */
  qlinq_context_t *context;
  char bind_address[64];
  char cert_file[512];
  char key_file[512];
  qlinq_endpoint_t *join_listener;
  qlinq_stream_t *join_req_stream;
  qlinq_stream_t *join_resp_stream;
  uint16_t join_port;
  uint64_t join_sequence;
  size_t join_peer_count;
  vt_join_queue join_queue;
};

static bool encode_video(void *opaque, const void *input, void *output);
static bool has_subscribers(qlinq_stream_t *stream);

static bool admit_member(void *context, uint32_t peer_id,
                         qlinq_bytes_t credential) {
  vt_net_host *host = context;
  if (host->shutdown_peer) {
    return false;
  }
  uint64_t now = vt_ipc_now();
  if (host->operators &&
      vt_operators_is_auth(credential.data, credential.size)) {
    return vt_operators_admit(host->operators, peer_id, credential.data,
                              credential.size, now);
  }
  return host->invites &&
         vt_invites_admit(host->invites, peer_id, credential.data,
                          credential.size, now);
}

static bool parse_range(const char *value, unsigned long min, unsigned long max,
                        unsigned long *out) {
  char *end;
  unsigned long parsed = value ? strtoul(value, &end, 10) : 0;
  if (!value || value[0] < '0' || value[0] > '9' || *end || parsed < min ||
      parsed > max) {
    return false;
  }
  *out = parsed;
  return true;
}

static bool parse_env_bool(const char *name, bool *out, bool *was_set) {
  const char *val = getenv(name);
  if (was_set) {
    *was_set = false;
  }
  if (!val || !*val) {
    return true;
  }
  if (!strcmp(val, "1")) {
    *out = true;
    if (was_set) {
      *was_set = true;
    }
    return true;
  }
  if (!strcmp(val, "0")) {
    *out = false;
    if (was_set) {
      *was_set = true;
    }
    return true;
  }
  fprintf(stderr, "%s must be 0 or 1.\n", name);
  return false;
}

static bool parse_host_env(vt_net_host *host,
                           qlinq_endpoint_config_t *transport,
                           unsigned long *video_parity_pct,
                           bool *explicit_video_parity) {
  const char *deadline = getenv("VULTITAP_VIDEO_DEADLINE_MS");
  unsigned long deadline_ms = 100;
  if (deadline && *deadline && !parse_range(deadline, 1, 1000, &deadline_ms)) {
    fputs("VULTITAP_VIDEO_DEADLINE_MS must be an integer from 1 to 1000.\n",
          stderr);
    return false;
  }
  host->video_budget_ns = deadline_ms * UINT64_C(1000000);

  bool codecs = false, codecs_set = false;
  if (!parse_env_bool("VULTITAP_CODECS", &codecs, &codecs_set)) {
    return false;
  }
  if (codecs_set) {
    if (codecs) {
      host->codec_mode = VT_VIDEO_H264;
    } else {
      host->codecs_explicit_off = true;
    }
  }
  if (!parse_env_bool("VULTITAP_LOSS_TOLERANT", &host->loss_tolerant, NULL)) {
    return false;
  }
  bool audio_fec = host->loss_tolerant;
  if (!parse_env_bool("VULTITAP_AUDIO_FEC", &audio_fec, NULL)) {
    return false;
  }
#ifndef VT_WITH_CODECS
  if (audio_fec) {
    fputs("Protected Opus audio (VULTITAP_LOSS_TOLERANT / VULTITAP_AUDIO_FEC) "
          "requires a build with Opus.\n",
          stderr);
    return false;
  }
#endif
  host->audio_fec = audio_fec;

  *video_parity_pct = VIDEO_PARITY_PERCENT;
  *explicit_video_parity = false;
  const char *parity_env = getenv("VULTITAP_VIDEO_PARITY");
  if (parity_env && *parity_env) {
    if (!parse_range(parity_env, 0, 50, video_parity_pct)) {
      fputs("VULTITAP_VIDEO_PARITY must be an integer from 0 to 50.\n", stderr);
      return false;
    }
    *explicit_video_parity = true;
  }

  const char *cc_env = getenv("VULTITAP_CC");
  if (cc_env && *cc_env) {
    if (!strcmp(cc_env, "default")) {
      transport->congestion_control = QLINQ_CC_DEFAULT;
    } else if (!strcmp(cc_env, "reno")) {
      transport->congestion_control = QLINQ_CC_RENO;
    } else if (!strcmp(cc_env, "cubic")) {
      transport->congestion_control = QLINQ_CC_CUBIC;
    } else if (!strcmp(cc_env, "bbr")) {
      transport->congestion_control = QLINQ_CC_BBR;
      transport->pacing = QLINQ_PACING_DEFAULT;
    } else {
      fputs("VULTITAP_CC must be default, reno, cubic, or bbr.\n", stderr);
      return false;
    }
    transport->experimental_cuback = false;
  } else if (transport->congestion_control == QLINQ_CC_DEFAULT &&
             !transport->experimental_cuback &&
             transport->pacing != QLINQ_PACING_DISABLED) {
    /* default only the unicast sender; QLINQ manages group CC separately */
    transport->congestion_control = QLINQ_CC_BBR;
  }

  if (!parse_env_bool("VULTITAP_ADAPT", &host->adapt_enabled, NULL)) {
    return false;
  }
  host->h264_bitrate_kbps = 1500;
  const char *bitrate = getenv("VULTITAP_H264_BITRATE_KBPS");
  if (codecs && bitrate && *bitrate) {
    unsigned long kbps;
    if (!parse_range(bitrate, 100, 100000, &kbps)) {
      fputs("VULTITAP_H264_BITRATE_KBPS must be an integer from 100 to "
            "100000.\n",
            stderr);
      return false;
    }
    host->h264_bitrate_kbps = (unsigned)kbps;
    host->explicit_h264_bitrate = true;
  }
  host->base_h264_bitrate_kbps = host->h264_bitrate_kbps;
  if (codecs && !vt_predictive_available(host->codec_mode)) {
    fputs("VULTITAP_CODECS requires an FFmpeg OpenH264 or x264 encoder "
          "and an H.264 decoder.\n",
          stderr);
    return false;
  }
  return true;
}

static vt_net_host *open_host(qlinq_context_t *context,
                              const qlinq_endpoint_config_t *config,
                              vt_session *session, vt_invites *invites,
                              vt_transfer_handler upload,
                              void *upload_context) {
  vt_net_host *host = calloc(1, sizeof(*host));
  if (!host) {
    return NULL;
  }
  qlinq_endpoint_config_t transport = *config;
  unsigned long video_parity_pct = VIDEO_PARITY_PERCENT;
  bool explicit_video_parity = false;
  if (!parse_host_env(host, &transport, &video_parity_pct,
                      &explicit_video_parity)) {
    free(host);
    return NULL;
  }
  bool codecs = host->codec_mode != VT_VIDEO_RAW;
  atomic_init(&host->force_key, false);
  atomic_init(&host->predictive_sequence, 0);
  host->session = session;
  host->invites = invites;
  host->roster_pending = true;
  bool compact_enabled = vt_compact_available();
  size_t output_size =
      sizeof(encoded_video) + (compact_enabled ? VIDEO_RECORD_MAX : 0);
  host->encoder = vt_frame_worker_open_ex(
      sizeof(video_job), output_size, encode_video, free_video_job, NULL, host);
  if (!host->encoder) {
    free(host);
    return NULL;
  }
  if (transport.group_delivery.enabled) {
    /* interactive video needs a higher initial group rate than 64 KiB/s */
    if (!transport.group_delivery.startup_rate_bytes_per_second) {
      transport.group_delivery.startup_rate_bytes_per_second =
          UINT64_C(1024) * 1024;
    }
    host->multicast_enabled = true;
    if (transport.group_delivery.group_address) {
      snprintf(host->multicast_group, sizeof(host->multicast_group), "%s",
               transport.group_delivery.group_address);
    }
    host->multicast_port = transport.group_delivery.port;
    if (transport.group_delivery.interface_address) {
      snprintf(host->multicast_interface, sizeof(host->multicast_interface),
               "%s", transport.group_delivery.interface_address);
    }
  }
  host->context = context;
  vt_join_queue_init(&host->join_queue);
  if (config->bind_address_count && config->bind_addresses[0]) {
    snprintf(host->bind_address, sizeof(host->bind_address), "%s",
             config->bind_addresses[0]);
  }
  if (config->security.certificate_file) {
    snprintf(host->cert_file, sizeof(host->cert_file), "%s",
             config->security.certificate_file);
  }
  if (config->security.private_key_file) {
    snprintf(host->key_file, sizeof(host->key_file), "%s",
             config->security.private_key_file);
  }
  host->listener = invites ? qlinq_listen_with_admission(context, &transport,
                                                         admit_member, host)
                           : qlinq_listen(context, &transport);
  bool discovery =
      !transport.limits.max_reliable_record_bytes ||
      transport.limits.max_reliable_record_bytes >= VT_CATALOG_BYTES;
  if (host->listener) {
    /* QLINQ activates subscriptions newest first; prioritize the existing
     * session subscriptions on peers with a small negotiated limit */
    if (upload) {
      host->transfer = vt_transfer_open(host->listener, upload, upload_context);
      if (!host->transfer) {
        vt_net_host_close(host);
        return NULL;
      }
    }
    host->state = qlinq_publish(host->listener, &vt_net_state_stream);
    if (invites) {
      host->admin_request =
          qlinq_subscribe(host->listener, &vt_net_admin_request_stream);
      host->admin_response =
          qlinq_publish(host->listener, &vt_net_admin_response_stream);
    }
    if (discovery) {
      host->catalog = qlinq_publish(host->listener, &vt_net_catalog_stream);
      host->outputs = vt_outputs_net_open(host->listener);
    }
    host->request = qlinq_subscribe(host->listener, &vt_net_request_stream);
    host->pad = qlinq_subscribe(host->listener, &vt_net_pad_stream);
    host->events = qlinq_subscribe(host->listener, &vt_net_events_stream);
    host->microphone = qlinq_subscribe(host->listener, &vt_net_mic_stream);
    host->camera = qlinq_subscribe(host->listener, &vt_net_cam_stream);
    qlinq_stream_config_t video = vt_net_video_stream;
    qlinq_stream_config_t compact = vt_net_compact_video_stream;
    qlinq_repair_policy_t vpolicy = vt_net_video_stream.repair_policy;
    if (explicit_video_parity) {
      vpolicy = (qlinq_repair_policy_t){
          .present = QLINQ_REPAIR_MAX_INITIAL_EXTRA,
          .max_initial_extra_percent = (uint16_t)video_parity_pct,
      };
      if (host->loss_tolerant) {
        vpolicy.present |= QLINQ_REPAIR_MIN_INITIAL;
        vpolicy.min_initial_parity_symbols = LOSS_TOLERANT_MIN_PARITY;
      }
      video.repair_policy = compact.repair_policy = vpolicy;
    } else if (host->loss_tolerant) {
      vpolicy = (qlinq_repair_policy_t){
          .present = QLINQ_REPAIR_MIN_INITIAL,
          .min_initial_parity_symbols = LOSS_TOLERANT_MIN_PARITY,
      };
      video.repair_policy = compact.repair_policy = vpolicy;
    }
    if (host->outputs) {
      vt_outputs_net_set_video_policy(host->outputs, &vpolicy,
                                      host->video_budget_ns);
    }
    host->video_repair_policy = vpolicy;
    host->video = qlinq_publish(host->listener, &video);
    if (compact_enabled) {
      host->compact_video = qlinq_publish(host->listener, &compact);
    }
    host->audio = qlinq_publish(host->listener, &vt_net_audio_stream);
    if (codecs) {
      qlinq_stream_config_t pred = vt_net_h264_stream;
      if (vpolicy.present) {
        pred.repair_policy = vpolicy;
      }
      /* predictive frames depend on earlier records, and recovery keys must
       * survive a missing source symbol even when the initial parity cap
       * rounds to zero; bound repair by each record's existing deadline */
      pred.repair_policy.present |= QLINQ_REPAIR_REACTIVE;
      pred.repair_policy.reactive_repair = true;
      host->predictive = qlinq_publish(host->listener, &pred);
    }
    if (codecs || host->audio_fec) {
      host->opus = qlinq_publish(
          host->listener, host->audio_fec ? &vt_net_protected_audio_stream
                                          : &vt_net_opus_stream);
    }
  }
  if ((discovery && (!host->catalog || !host->outputs)) || !host->state ||
      !host->request || !host->pad || !host->events || !host->microphone ||
      !host->camera || !host->video ||
      (compact_enabled && !host->compact_video) || !host->audio ||
      (codecs && !host->predictive) ||
      ((codecs || host->audio_fec) && !host->opus)) {
    vt_net_host_close(host);
    return NULL;
  }
  if (codecs) {
    fprintf(stderr, "H.264 video target: %u kbps%s\n", host->h264_bitrate_kbps,
            host->audio_fec ? " (protected Opus FEC)" : "");
  } else if (host->audio_fec) {
    fprintf(stderr, "%s video and protected Opus audio enabled\n",
            compact_enabled ? "Zstd" : "Raw");
  }
  return host;
}

vt_net_host *vt_net_host_open(qlinq_context_t *context,
                              const qlinq_endpoint_config_t *config,
                              vt_session *session) {
  return open_host(context, config, session, NULL, NULL, NULL);
}

vt_net_host *vt_net_host_open_invites(qlinq_context_t *context,
                                      const qlinq_endpoint_config_t *config,
                                      vt_session *session,
                                      vt_invites *invites) {
  return invites ? open_host(context, config, session, invites, NULL, NULL)
                 : NULL;
}

vt_net_host *vt_net_host_open_provisioned(qlinq_context_t *context,
                                          const qlinq_endpoint_config_t *config,
                                          vt_session *session,
                                          vt_invites *invites,
                                          vt_transfer_handler fn, void *ctx) {
  return invites && fn ? open_host(context, config, session, invites, fn, ctx)
                       : NULL;
}

int vt_net_host_transfer_wake_fd(const vt_net_host *host) {
  return host && host->transfer ? vt_transfer_wake_fd(host->transfer) : -1;
}

static void clear_peer_private_q(participant *peer) {
  if (!peer) {
    return;
  }
  for (size_t i = 0; i < peer->private_count; i++) {
    size_t idx = (peer->private_head + i) % peer->private_cap;
    free(peer->private_q[idx].bytes);
  }
  free(peer->private_q);
  peer->private_q = NULL;
  peer->private_cap = 0;
  peer->private_head = 0;
  peer->private_count = 0;
}

void vt_net_host_close(vt_net_host *host) {
  if (host) {
    (void)vt_net_host_set_join_requests(host, false, 0);
    vt_transfer_close(host->transfer);
    if (host->listener) {
      if (host->outputs) {
        vt_outputs_net_close(host->outputs);
      }
      for (size_t i = 0; i < host->peer_count; i++) {
        vt_session_disconnect(host->session, host->peers[i].peer_id);
        clear_peer_private_q(&host->peers[i]);
        if (host->invites) {
          vt_invites_detach(host->invites, host->peers[i].peer_id);
        }
      }
      if (host->invites) {
        for (size_t i = 0; i < VT_MEMBERSHIP_CAPACITY; i++) {
          if (host->invites->members[i].peer_id) {
            vt_invites_detach(host->invites, host->invites->members[i].peer_id);
          }
        }
      }
      qlinq_endpoint_close(host->listener);
    }
    for (size_t i = 0; i < ADMIN_REPLY_SLOTS; i++) {
      free(host->admin_replies[i].bytes);
    }
    free(host->passthrough_buf);
    free(host->raw_pending[0].bytes);
    free(host->raw_pending[1].bytes);
    free(host->raw_next[0].bytes);
    free(host->raw_next[1].bytes);
    free(host->predictive_pending.bytes);
    free(host->predictive_next.bytes);
    vt_frame_worker_close(host->encoder);
    vt_compact_close(host->compressor);
    vt_predictive_close(&host->predictive_encoder);
    vt_opus_close(&host->opus_encoder);
    for (size_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
      vt_opus_close(&host->mic_decoders[i]);
    }
    free(host);
  }
}

vt_outputs_net *vt_net_host_outputs(vt_net_host *host) {
  return host ? host->outputs : NULL;
}

static bool decode_request(const qlinq_record_t *record,
                           vt_net_request *request) {
  const uint8_t *bytes = record->data;
  if (!bytes || record->size != VT_NET_REQUEST_SIZE ||
      vt_get16(bytes) != VERSION) {
    return false;
  }
  *request = (vt_net_request){
      .operation = (vt_net_operation)vt_get16(bytes + 2),
      .participant = vt_get64(bytes + 4),
      .id = vt_get64(bytes + 12),
      .grant = vt_net_get_grant(bytes + 20),
  };
  if (!request->id || !request->participant) {
    return false;
  }
  switch (request->operation) {
  case VT_NET_CLAIM:
    return !request->grant.lease;
  case VT_NET_RELEASE:
    return true;
  }
  return false;
}

static size_t peer_map_hash(uint32_t id) {
  return (size_t)((id * UINT32_C(2654435761)) & (PEER_MAP_SIZE - 1));
}

static participant *find_peer(vt_net_host *host, uint32_t id) {
  if (!id) {
    return NULL;
  }
  size_t pos = peer_map_hash(id);
  for (;;) {
    uint16_t entry = host->peer_map[pos];
    if (!entry) {
      return NULL;
    }
    participant *peer = &host->peers[entry - 1];
    if (peer->peer_id == id) {
      return peer;
    }
    pos = (pos + 1) & (PEER_MAP_SIZE - 1);
  }
}

static const participant *find_peer_const(const vt_net_host *host,
                                          uint32_t id) {
  return find_peer((vt_net_host *)host, id);
}

static void peer_map_insert(vt_net_host *host, uint32_t id, size_t slot) {
  size_t pos = peer_map_hash(id);
  while (host->peer_map[pos]) {
    pos = (pos + 1) & (PEER_MAP_SIZE - 1);
  }
  host->peer_map[pos] = (uint16_t)(slot + 1);
}

static void peer_map_set_slot(vt_net_host *host, uint32_t id, size_t slot) {
  size_t pos = peer_map_hash(id);
  while (host->peer_map[pos]) {
    if (host->peers[host->peer_map[pos] - 1].peer_id == id) {
      host->peer_map[pos] = (uint16_t)(slot + 1);
      return;
    }
    pos = (pos + 1) & (PEER_MAP_SIZE - 1);
  }
}

static void peer_map_remove(vt_net_host *host, uint32_t id) {
  size_t pos = peer_map_hash(id);
  while (host->peer_map[pos]) {
    if (host->peers[host->peer_map[pos] - 1].peer_id == id) {
      /* backward-shift cluster entries to keep probes tombstone-free */
      size_t hole = pos;
      size_t cur = (hole + 1) & (PEER_MAP_SIZE - 1);
      while (host->peer_map[cur]) {
        uint32_t key = host->peers[host->peer_map[cur] - 1].peer_id;
        size_t home = peer_map_hash(key);
        size_t dist_cur = (cur - home) & (PEER_MAP_SIZE - 1);
        size_t dist_hole = (hole - home) & (PEER_MAP_SIZE - 1);
        if (dist_hole < dist_cur) {
          host->peer_map[hole] = host->peer_map[cur];
          hole = cur;
        }
        cur = (cur + 1) & (PEER_MAP_SIZE - 1);
      }
      host->peer_map[hole] = 0;
      return;
    }
    pos = (pos + 1) & (PEER_MAP_SIZE - 1);
  }
}

static participant *add_peer(vt_net_host *host, uint32_t id) {
  if (!id || host->peer_count >= QLINQ_MAX_CONNECTIONS) {
    return NULL;
  }
  size_t slot = host->peer_count++;
  participant *peer = &host->peers[slot];
  *peer = (participant){.peer_id = id};
  peer_map_insert(host, id, slot);
  return peer;
}

static void remove_peer(vt_net_host *host, participant *peer) {
  if (!peer || !peer->peer_id) {
    return;
  }
  clear_peer_private_q(peer);
  size_t slot = (size_t)(peer - host->peers);
  peer_map_remove(host, peer->peer_id);
  size_t last = --host->peer_count;
  if (slot != last) {
    uint32_t moved_id = host->peers[last].peer_id;
    host->peers[slot] = host->peers[last];
    /* update moved peer's map entry before clearing tail slot */
    peer_map_set_slot(host, moved_id, slot);
  }
  host->peers[last] = (participant){0};
}

static const uint64_t mic_idle_after_ns = UINT64_C(500000000);

static void release_mic_grant(vt_net_host *host) {
  if (host->mic_owner && host->mic_grant.lease) {
    vt_session_release_media(host->session, host->mic_owner, &host->mic_grant);
  }
  host->mic_owner = 0;
  host->mic_refreshed_at = 0;
  host->mic_grant = (vt_media_grant){0};
}

static void close_peer(vt_net_host *host, uint32_t peer_id,
                       vt_net_close_error code, const char *reason) {
  if (peer_id) {
    if (host->mic_owner == peer_id) {
      release_mic_grant(host);
    }
    qlinq_endpoint_disconnect_peer_with_error(host->listener, peer_id,
                                              (uint64_t)code, reason);
    vt_session_disconnect(host->session, peer_id);
    participant *peer = find_peer(host, peer_id);
    if (peer) {
      remove_peer(host, peer);
    }
  }
}

static void close_displaced_peers(vt_net_host *host) {
  if (host->invites) {
    for (size_t i = 0; i < VT_MEMBERSHIP_CAPACITY; i++) {
      vt_membership *member = &host->invites->members[i];
      if (member->displaced_peer) {
        close_peer(host, member->displaced_peer,
                   VT_NET_ERR_MEMBERSHIP_REATTACHED, "membership reattached");
        member->displaced_peer = 0;
      }
    }
  }
  if (host->operators) {
    uint32_t evicted;
    while ((evicted = vt_operators_take_evicted(host->operators)) != 0) {
      qlinq_endpoint_disconnect_peer_with_error(
          host->listener, evicted, (uint64_t)VT_NET_ERR_MEMBERSHIP_REATTACHED,
          "operator connection limit");
    }
  }
}

void vt_net_host_set_operators(vt_net_host *host, vt_operators *operators,
                               vt_net_admin_handler handler, void *context) {
  if (!host) {
    return;
  }
  host->operators = operators;
  host->admin_handler = handler;
  host->admin_context = context;
}

void vt_net_host_revoke_local_observer(vt_net_host *host) {
  if (!host || !host->invites) {
    return;
  }
  uint32_t peer_id = vt_invites_revoke_local_observer(host->invites);
  if (peer_id) {
    close_peer(host, peer_id, VT_NET_ERR_MEMBERSHIP_REMOVED,
               "local observer stopped");
  }
}

static uint32_t transfer_operator(void *ctx, uint32_t peer_id) {
  vt_net_host *host = ctx;
  const vt_operator_entry *entry =
      vt_operators_find_peer(host->operators, peer_id);
  return entry ? entry->id : 0;
}

static void poll_transfer(vt_net_host *host) {
  uint32_t peer = vt_transfer_peer(host->transfer);
  if (peer)
    vt_transfer_poll(host->transfer, transfer_operator(host, peer));
  if (host->transfer)
    vt_transfer_poll_refusals(host->transfer, transfer_operator, host);
}

bool vt_net_host_revoke_operator(vt_net_host *host, uint32_t operator_id) {
  if (!host || !host->operators) {
    return false;
  }
  uint32_t live_peers[VT_OPERATOR_MAX_PEERS];
  size_t live_count = 0;
  if (!vt_operators_revoke(host->operators, operator_id, live_peers,
                           &live_count)) {
    return false;
  }
  poll_transfer(host);
  for (size_t p = 0; p < live_count; p++) {
    uint32_t peer_id = live_peers[p];
    qlinq_endpoint_disconnect_peer_with_error(
        host->listener, peer_id, (uint64_t)VT_NET_ERR_MEMBERSHIP_REMOVED,
        "operator revoked");
    for (size_t i = 0; i < ADMIN_REPLY_SLOTS; i++) {
      if (host->admin_replies[i].peer_id == peer_id) {
        free(host->admin_replies[i].bytes);
        host->admin_replies[i] = (admin_pending_reply){0};
      }
    }
  }
  return true;
}

bool vt_net_host_remove_member(vt_net_host *host, uint32_t member_id) {
  if (!host || !host->invites) {
    return false;
  }
  close_displaced_peers(host);
  uint32_t peer_id;
  if (!vt_invites_remove(host->invites, member_id, &peer_id)) {
    return false;
  }
  close_peer(host, peer_id, VT_NET_ERR_MEMBERSHIP_REMOVED,
             "membership removed");
  host->roster_pending = true;
  return true;
}

bool vt_net_host_release_seat(vt_net_host *host, uint32_t seat) {
  if (!host || !seat) {
    return false;
  }
  bool released = false;
  for (size_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
    input_lease *lease = &host->input_leases[i];
    if (lease->owner && lease->grant.seat == seat) {
      if (host->mic_owner == lease->owner) {
        release_mic_grant(host);
      }
      if (vt_session_release(host->session, lease->owner, &lease->grant)) {
        released = true;
      }
      vt_opus_close(&host->mic_decoders[i]);
      *lease = (input_lease){0};
    }
  }
  if (released) {
    host->roster_pending = true;
  }
  return released;
}

bool vt_net_host_release_member_seat(vt_net_host *host, uint32_t member_id) {
  if (!host || !member_id) {
    return false;
  }
  close_displaced_peers(host);
  uint32_t peer_id = 0;
  if (host->invites) {
    for (size_t i = 0; i < VT_MEMBERSHIP_CAPACITY; i++) {
      if (host->invites->members[i].id == member_id) {
        peer_id = host->invites->members[i].peer_id;
        break;
      }
    }
  } else {
    peer_id = member_id;
  }
  if (!peer_id) {
    return false;
  }
  bool released = false;
  for (size_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
    input_lease *lease = &host->input_leases[i];
    if (lease->owner == peer_id) {
      if (host->mic_owner == peer_id) {
        release_mic_grant(host);
      }
      if (vt_session_release(host->session, lease->owner, &lease->grant)) {
        released = true;
      }
      vt_opus_close(&host->mic_decoders[i]);
      *lease = (input_lease){0};
    }
  }
  if (released) {
    host->roster_pending = true;
  }
  return released;
}

bool vt_net_host_set_nickname(vt_net_host *host, uint32_t member_id,
                              const char *nickname) {
  if (!host || !member_id) {
    return false;
  }
  if (host->invites) {
    if (!vt_invites_set_nickname(host->invites, member_id, nickname)) {
      return false;
    }
    for (size_t i = 0; i < VT_MEMBERSHIP_CAPACITY; i++) {
      const vt_membership *member = &host->invites->members[i];
      if (member->id == member_id && member->peer_id) {
        participant *peer = find_peer(host, member->peer_id);
        if (peer) {
          vt_str_copy(peer->nickname, sizeof(peer->nickname), member->nickname);
          peer->client_nick_set = false;
        }
        break;
      }
    }
    host->roster_pending = true;
    return true;
  }
  participant *peer = find_peer(host, member_id);
  if (!peer) {
    return false;
  }
  vt_net_sanitize_nickname(nickname, peer->nickname);
  host->roster_pending = true;
  return true;
}

static uint8_t peer_seat(const vt_net_host *host, uint32_t peer_id) {
  if (!peer_id) {
    return 0;
  }
  vt_session_view view = vt_session_status(host->session);
  for (size_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
    const input_lease *lease = &host->input_leases[i];
    if (lease->owner == peer_id && lease->grant.generation == view.generation &&
        lease->grant.lease && lease->grant.lease == view.leases[i]) {
      return (uint8_t)lease->grant.seat;
    }
  }
  return 0;
}

static void copy_peer_quality(vt_net_participant *entry,
                              const participant *peer, uint64_t now_ns) {
  if (!peer->has_quality ||
      now_ns - peer->quality_at_ns > UINT64_C(5000000000)) {
    return;
  }
  entry->has_quality = true;
  entry->fps_tenths = peer->quality.fps_tenths;
  entry->max_freeze_ms = peer->quality.max_freeze_ms;
  entry->freeze_count = peer->quality.freeze_count;
  entry->audio_gaps = peer->quality.audio_gaps;
  entry->input_latency_ms = peer->quality.input_latency_ms;
  entry->video_dropped = peer->quality.video_dropped;
  entry->decode_backlog = peer->quality.decode_backlog;
  entry->delivery_mode = peer->quality.delivery_mode;
  if (peer->quality.rtt_ms != UINT16_MAX) {
    entry->rtt_ms = (int32_t)peer->quality.rtt_ms;
  }
}

static void build_roster(const vt_net_host *host, vt_net_roster *roster,
                         size_t *online_out) {
  *roster = (vt_net_roster){0};
  size_t online = 0;
  uint64_t now_ns = vt_ipc_now();
  qlinq_path_info_t path = {0};
  bool have_path = host->listener &&
                   qlinq_endpoint_get_path(host->listener, 0, &path) &&
                   path.smoothed_rtt_ms > 0;
  if (host->invites) {
    for (size_t i = 0;
         i < VT_MEMBERSHIP_CAPACITY && roster->count < VT_NET_ROSTER_MAX; i++) {
      const vt_membership *member = &host->invites->members[i];
      if (!member->id) {
        continue;
      }
      vt_net_participant *entry = &roster->entries[roster->count++];
      entry->member_id = member->id;
      entry->peer_id = member->peer_id;
      entry->online = member->peer_id != 0;
      entry->player = member->player;
      entry->seat = peer_seat(host, member->peer_id);
      entry->rtt_ms = -1;
      entry->input_latency_ms = UINT16_MAX;
      vt_str_copy(entry->nickname, sizeof(entry->nickname), member->nickname);
      if (member->peer_id) {
        online++;
        const participant *peer = find_peer_const(host, member->peer_id);
        if (peer) {
          entry->observer = peer->observer;
          if (!entry->nickname[0] && peer->nickname[0]) {
            vt_str_copy(entry->nickname, sizeof(entry->nickname),
                        peer->nickname);
          }
          copy_peer_quality(entry, peer, now_ns);
        }
      }
    }
  } else {
    for (size_t i = 0; i < host->peer_count; i++) {
      const participant *peer = &host->peers[i];
      online++;
      if (roster->count >= VT_NET_ROSTER_MAX) {
        continue;
      }
      vt_net_participant *entry = &roster->entries[roster->count++];
      entry->member_id = peer->peer_id;
      entry->peer_id = peer->peer_id;
      entry->online = true;
      entry->player = !peer->observer;
      entry->observer = peer->observer;
      entry->seat = peer_seat(host, peer->peer_id);
      entry->rtt_ms = -1;
      entry->input_latency_ms = UINT16_MAX;
      vt_str_copy(entry->nickname, sizeof(entry->nickname), peer->nickname);
      copy_peer_quality(entry, peer, now_ns);
    }
  }
  const vt_manifest *manifest = vt_session_status(host->session).manifest;
  if (manifest) {
    uint32_t target = manifest->native_video_fps;
    if (manifest->width) {
      target = manifest->ticks_per_second;
      if (host->video_fps && host->video_fps < target)
        target = host->video_fps;
    }
    for (size_t i = 0; i < roster->count; i++)
      roster->entries[i].target_fps = target;
  }
  if (have_path && online == 1) {
    for (size_t i = 0; i < roster->count; i++) {
      if (roster->entries[i].online && roster->entries[i].rtt_ms < 0) {
        roster->entries[i].rtt_ms = (int32_t)path.smoothed_rtt_ms;
        break;
      }
    }
  }
  if (online_out) {
    *online_out = online;
  }
}

static vt_video_codec active_video_codec(const vt_net_host *host,
                                         const vt_manifest *m) {
  if (!host) {
    return VT_VIDEO_RAW;
  }
  if (host->codec_mode != VT_VIDEO_RAW) {
    return host->codec_mode;
  }
  if (m && m->width && m->height && !m->encoded_video &&
      !host->codecs_explicit_off && m->width > VT_VIDEO_PIXELS / m->height &&
      vt_predictive_available(VT_VIDEO_H264) &&
      vt_predictive_dimensions_supported(VT_VIDEO_H264, m->width, m->height)) {
    return VT_VIDEO_H264;
  }
  return VT_VIDEO_RAW;
}

void vt_net_host_get_info(const vt_net_host *host, vt_net_host_info *info) {
  *info = (vt_net_host_info){0};
  if (!host) {
    return;
  }
  const char *codec = "Raw";
  const vt_manifest *active_m =
      host->session ? vt_session_status(host->session).manifest : NULL;
  vt_video_codec mode = active_video_codec(host, active_m);
  if (active_m && active_m->encoded_video) {
    codec = active_m->encoded_format == VT_PIXFMT_HEVC ? "HEVC" : "H.264";
  } else if (mode == VT_VIDEO_H264) {
    codec = "H.264";
  } else if (has_subscribers(host->compact_video)) {
    codec = "Zstd";
  }
  snprintf(info->codec, sizeof(info->codec), "%s", codec);
  info->video_fps_cap = host->video_fps;
  if (mode == VT_VIDEO_H264) {
    info->h264_bitrate_kbps = host->h264_bitrate_kbps;
  }
  info->adapt_enabled = host->adapt_enabled;
  info->adapt_level = host->adapt_level;
  info->adapt_step_downs = host->adapt_step_downs;
  info->adapt_recoveries = host->adapt_recoveries;
  uint64_t now = vt_ipc_now();
  if (host->rate_window_start_ns &&
      now - host->rate_window_start_ns < UINT64_C(2000000000)) {
    info->video_fps = host->measured_fps;
    info->bitrate_mbps = host->measured_bps / 1000000.0;
  }
  build_roster(host, &info->roster, &info->online_count);
  vt_net_host_get_delivery_stats(host, &info->delivery);
}

uint16_t vt_net_host_local_port(const vt_net_host *host) {
  if (!host || !host->listener) {
    return 0;
  }
  qlinq_path_info_t path = {0};
  return qlinq_endpoint_get_path(host->listener, 0, &path) ? path.local_port
                                                           : 0;
}

bool vt_net_host_get_delivery_stats(const vt_net_host *host,
                                    vt_net_delivery_stats *out) {
  if (!out) {
    return false;
  }
  *out = (vt_net_delivery_stats){0};
  if (!host || !host->listener ||
      !vt_net_delivery_stats_snapshot(host->listener, out)) {
    return false;
  }
  out->multicast_enabled = host->multicast_enabled;
  out->video_deadline_skips = host->video_deadline_skips;
  snprintf(out->group_address, sizeof(out->group_address), "%s",
           host->multicast_group);
  out->group_port = host->multicast_port;
  snprintf(out->interface_address, sizeof(out->interface_address), "%s",
           host->multicast_interface);
  return true;
}

static bool membership_can_play(const vt_net_host *host, uint32_t peer_id) {
  const vt_membership *member =
      host->invites ? vt_invites_member(host->invites, peer_id) : NULL;
  return !host->invites || (member && member->player);
}

static bool can_play(const vt_net_host *host, uint32_t peer_id) {
  const participant *peer = find_peer_const(host, peer_id);
  if (peer && peer->observer) {
    return false;
  }
  return membership_can_play(host, peer_id);
}

static size_t seat_index(vt_session_view view, uint32_t seat) {
  if (view.manifest) {
    for (size_t i = 0; i < view.manifest->endpoint_count; i++) {
      if (view.manifest->endpoints[i].seat == seat) {
        return i;
      }
    }
  }
  return VT_MAX_ENDPOINTS;
}

static bool send_to_peer(participant *peer, snapshot_delivery *delivery,
                         uint64_t generation, const uint8_t *bytes,
                         size_t length);

static void flush_peer_private(participant *peer) {
  if (!peer || !peer->state.stream || !peer->private_cap) {
    return;
  }
  while (peer->private_count && peer->state.stream) {
    peer_private_msg *msg = &peer->private_q[peer->private_head];
    if (!send_to_peer(peer, &peer->state, msg->generation, msg->bytes,
                      msg->size)) {
      break;
    }
    free(msg->bytes);
    *msg = (peer_private_msg){0};
    peer->private_head = (peer->private_head + 1) % peer->private_cap;
    peer->private_count--;
  }
}

static bool grow_peer_private_q(participant *peer, size_t max_cap) {
  if (peer->private_count < peer->private_cap) {
    return true;
  }
  size_t next_cap = peer->private_cap ? peer->private_cap * 2 : 16;
  if (next_cap > max_cap) {
    next_cap = max_cap;
  }
  if (next_cap <= peer->private_cap) {
    return false;
  }
  peer_private_msg *next = calloc(next_cap, sizeof(*next));
  if (!next) {
    return false;
  }
  for (size_t i = 0; i < peer->private_count; i++) {
    next[i] = peer->private_q[(peer->private_head + i) % peer->private_cap];
  }
  free(peer->private_q);
  peer->private_q = next;
  peer->private_cap = next_cap;
  peer->private_head = 0;
  return true;
}

static bool enqueue_peer_private(participant *peer, uint64_t generation,
                                 const uint8_t *wire, size_t wire_len,
                                 bool priority) {
  if (!peer || !wire || !wire_len) {
    return false;
  }
  size_t limit = priority ? PEER_PRIVATE_MAX : PEER_PRIVATE_REQ_LIMIT;
  if (peer->private_count >= limit || !grow_peer_private_q(peer, limit)) {
    return false;
  }
  uint8_t *copy = malloc(wire_len);
  if (!copy) {
    return false;
  }
  memcpy(copy, wire, wire_len);
  size_t idx = (peer->private_head + peer->private_count++) % peer->private_cap;
  peer->private_q[idx] = (peer_private_msg){
      .generation = generation,
      .bytes = copy,
      .size = wire_len,
  };
  if (peer->state.stream && !peer->state.retry_at) {
    flush_peer_private(peer);
  }
  return true;
}

static bool send_input_grant_notice(vt_net_host *host, uint32_t peer_id,
                                    uint64_t request_id,
                                    vt_input_grant_status status,
                                    const vt_binding_grant *grant) {
  participant *peer = find_peer(host, peer_id);
  if (!peer || !peer->participant || !host->state) {
    return false;
  }
  uint8_t wire[INPUT_GRANT_RESP_SIZE];
  size_t wire_len = vt_net_encode_input_grant(
      wire, sizeof(wire), peer->participant, request_id, status, grant);
  if (!wire_len) {
    return false;
  }
  bool priority =
      status == VT_INPUT_GRANT_REVOKED || status == VT_INPUT_GRANT_RELEASED;
  return enqueue_peer_private(peer, grant->generation, wire, wire_len,
                              priority);
}

static void on_input_grant_revoked(void *context, uint64_t owner,
                                   const vt_binding_grant *grant,
                                   const char *name) {
  (void)name;
  vt_net_host *host = context;
  send_input_grant_notice(host, (uint32_t)owner, 0, VT_INPUT_GRANT_REVOKED,
                          grant);
}

bool vt_net_host_revoke_input(vt_net_host *host, uint64_t binding) {
  if (!host || !host->session || !binding) {
    return false;
  }
  uint64_t prev_owner = 0;
  vt_binding_grant prev_grant = {0};
  if (!vt_session_revoke_input(host->session, binding, &prev_owner,
                               &prev_grant)) {
    return false;
  }
  send_input_grant_notice(host, (uint32_t)prev_owner, 0, VT_INPUT_GRANT_REVOKED,
                          &prev_grant);
  return true;
}

uint64_t vt_net_host_expire_inputs(vt_net_host *host, uint64_t now_ns) {
  uint64_t wake = UINT64_MAX;
  for (size_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
    input_lease *lease = &host->input_leases[i];
    if (!lease->owner) {
      continue;
    }
    vt_session_view view = vt_session_status(host->session);
    if (lease->grant.generation != view.generation ||
        lease->grant.lease != view.leases[i]) {
      if (host->mic_owner == lease->owner)
        release_mic_grant(host);
      vt_opus_close(&host->mic_decoders[i]);
      *lease = (input_lease){0};
      host->roster_pending = true;
      continue;
    }

    uint64_t revoke_at = lease->refreshed_at + revoke_after_ns;
    uint64_t neutral_at = lease->control_refreshed_at + neutral_after_ns;
    if (now_ns >= revoke_at) {
      if (host->mic_owner == lease->owner) {
        release_mic_grant(host);
      }
      vt_session_release(host->session, lease->owner, &lease->grant);
      vt_opus_close(&host->mic_decoders[i]);
      *lease = (input_lease){0};
      host->roster_pending = true;
    } else {
      if (!lease->neutralized && now_ns >= neutral_at) {
        if (view.manifest && view.manifest->multi_media) {
          /* neutralize held controls without tearing down active media streams
           */
          if (lease->control_active &&
              !vt_session_neutralize_inputs(host->session, lease->owner,
                                            &lease->grant, lease->held_keys,
                                            sizeof(lease->held_keys))) {
            if (host->mic_owner == lease->owner) {
              release_mic_grant(host);
            }
            (void)vt_session_release(host->session, lease->owner,
                                     &lease->grant);
            vt_opus_close(&host->mic_decoders[i]);
            *lease = (input_lease){0};
            host->roster_pending = true;
            continue;
          }
          lease->control_active = false;
          memset(lease->held_keys, 0, sizeof(lease->held_keys));
          lease->neutralized = true;
          lease->desktop_recovery = lease->desktop_state;
          lease->desktop_resume_after = 0;
        } else if (!vt_session_neutralize(host->session, lease->owner,
                                          &lease->grant)) {
          if (host->mic_owner == lease->owner) {
            release_mic_grant(host);
          }
          (void)vt_session_release(host->session, lease->owner, &lease->grant);
          vt_opus_close(&host->mic_decoders[i]);
          *lease = (input_lease){0};
          host->roster_pending = true;
          continue;
        } else {
          lease->control_active = false;
          memset(lease->held_keys, 0, sizeof(lease->held_keys));
          lease->neutralized = true;
          lease->desktop_recovery = lease->desktop_state;
          lease->desktop_resume_after = 0;
        }
      }
      uint64_t deadline = lease->neutralized ? revoke_at : neutral_at;
      if (deadline < wake) {
        wake = deadline;
      }
    }
  }
  if (host->mic_owner && host->mic_grant.lease && host->mic_refreshed_at) {
    uint64_t mic_idle_at = host->mic_refreshed_at + mic_idle_after_ns;
    if (now_ns >= mic_idle_at) {
      release_mic_grant(host);
    } else if (mic_idle_at < wake) {
      wake = mic_idle_at;
    }
  }
  uint64_t input_wake = vt_session_expire_input_grants(
      host->session, now_ns, on_input_grant_revoked, host);
  if (input_wake < wake) {
    wake = input_wake;
  }
  return wake;
}

static bool restore_desktop(vt_session *session, const vt_session_view *view,
                            const input_lease *lease, const uint8_t *bytes,
                            uint64_t sequence) {
  const uint8_t *keys = bytes + REFRESH_SIZE;
  uint16_t buttons = vt_get16(keys + VT_NET_KEY_BYTES);
  for (size_t i = 0; i < view->manifest->endpoint_count; i++) {
    const vt_endpoint *endpoint = &view->manifest->endpoints[i];
    if (endpoint->seat != lease->grant.seat) {
      continue;
    }
    vt_input input = {.seat = endpoint->seat,
                      .endpoint = endpoint->endpoint,
                      .device = endpoint->device,
                      .sequence = sequence};
    if (endpoint->device == VT_DEVICE_KEYBOARD) {
      vt_input pressed[VT_NET_KEY_BYTES * 8];
      size_t count = 0;
      for (unsigned code = 0; code < VT_NET_KEY_BYTES * 8; code++) {
        if (keys[code / 8] & (1u << (code % 8))) {
          input.state.key.code = (uint8_t)code;
          input.state.key.pressed = true;
          pressed[count++] = input;
        }
      }
      if (count && !vt_session_inputs(session, lease->owner, &lease->grant,
                                      pressed, count)) {
        return false;
      }
    } else if (endpoint->device == VT_DEVICE_POINTER && buttons) {
      input.state.pointer.buttons = buttons;
      if (!vt_session_input(session, lease->owner, &lease->grant, &input)) {
        return false;
      }
    }
  }
  return true;
}

static void handle_input(vt_net_host *host, const qlinq_event_t *event,
                         uint64_t now_ns) {
  const uint8_t *bytes = event->record.data;
  if (!find_peer(host, event->peer_id) || !can_play(host, event->peer_id) ||
      !bytes || event->record.size < REFRESH_SIZE ||
      vt_get16(bytes) != VERSION) {
    return;
  }
  uint16_t kind = vt_get16(bytes + 2);
  if (kind == INPUT_DATA) {
    vt_binding_grant bgrant = {0};
    uint64_t seq = 0;
    const uint8_t *payload = NULL;
    size_t payload_len = 0;
    vt_input_offer offer = {0};
    if (!vt_net_decode_input_data(&event->record, &bgrant, &seq, &payload,
                                  &payload_len) ||
        !vt_session_find_input(host->session, bgrant.binding, &offer)) {
      return;
    }
    if (offer.contract == VT_INPUT_CONTRACT_ORDERED &&
        event->stream != host->events) {
      return;
    }
    if (event->stream != host->events && event->stream != host->pad) {
      return;
    }
    (void)vt_session_input_data(host->session, event->peer_id, &bgrant, seq,
                                payload, payload_len, now_ns);
    return;
  }
  vt_grant grant = vt_net_get_grant(bytes + 4);
  vt_session_view view = vt_session_status(host->session);
  size_t index = seat_index(view, grant.seat);
  if (index == VT_MAX_ENDPOINTS || grant.generation != view.generation ||
      !grant.lease || grant.lease != view.leases[index]) {
    return;
  }
  input_lease *lease = &host->input_leases[index];
  if (lease->owner != event->peer_id) {
    return;
  }

  if (kind == REFRESH) {
    if (event->stream == host->pad && event->record.size == REFRESH_SIZE) {
      uint64_t sequence = vt_get64(bytes + 24);
      if (sequence > lease->refresh_sequence) {
        lease->refresh_sequence = sequence;
        lease->refreshed_at = now_ns;
        lease->control_refreshed_at = now_ns;
        /* other devices may already have resumed without restoring desktop */
        if ((lease->neutralized || lease->desktop_recovery) &&
            !lease->desktop_resume_after && lease->desktop_state) {
          lease->desktop_resume_after = sequence;
        }
        lease->neutralized = false;
      }
    }
    return;
  }

  if (kind == DESKTOP_STATE) {
    if (event->stream == host->events && event->record.size == DESKTOP_SIZE) {
      lease->desktop_state = true;
      uint64_t sequence = vt_get64(bytes + 24);
      /* reliable desktop events can arrive from before the gap; resume
       * with a snapshot sent after the heartbeat that ended the gap */
      if (!lease->neutralized && lease->desktop_resume_after &&
          sequence > lease->desktop_resume_after) {
        if (restore_desktop(host->session, &view, lease, bytes, sequence)) {
          memcpy(lease->held_keys, bytes + REFRESH_SIZE, VT_NET_KEY_BYTES);
          lease->control_refreshed_at = now_ns;
          lease->control_active = true;
          lease->desktop_resume_after = 0;
          lease->desktop_recovery = false;
          lease->desktop_floor = sequence;
        } else if (view.manifest->multi_media) {
          (void)vt_session_neutralize_inputs(host->session, lease->owner,
                                             &lease->grant, lease->held_keys,
                                             sizeof(lease->held_keys));
          memset(lease->held_keys, 0, sizeof(lease->held_keys));
          lease->control_active = false;
        } else {
          vt_session_neutralize(host->session, lease->owner, &lease->grant);
          memset(lease->held_keys, 0, sizeof(lease->held_keys));
          lease->control_active = false;
        }
      }
    }
    return;
  }

  vt_input input;
  if (kind != INPUT ||
      (event->record.size != VT_NET_INPUT_SIZE &&
       event->record.size != VT_NET_INPUT_MAX_SIZE) ||
      !vt_ipc_decode_input(bytes + 24, event->record.size - 24, &input)) {
    return;
  }
  bool state_input = input.device == VT_DEVICE_GAMEPAD ||
                     input.device == VT_DEVICE_TOUCH ||
                     input.device == VT_DEVICE_PEN;
  bool desktop_pen_blocked =
      input.device == VT_DEVICE_PEN && event->stream == host->events &&
      lease->desktop_state &&
      (lease->neutralized ||
       (lease->desktop_recovery && !lease->desktop_resume_after) ||
       (lease->desktop_resume_after &&
        input.sequence <= lease->desktop_resume_after));
  if ((!state_input && event->stream != host->events) ||
      (state_input && event->stream != host->pad &&
       event->stream != host->events) ||
      desktop_pen_blocked ||
      (!state_input && (lease->neutralized || lease->desktop_recovery ||
                        lease->desktop_resume_after ||
                        input.sequence <= lease->desktop_floor))) {
    return;
  }
  bool applied =
      vt_session_input(host->session, event->peer_id, &grant, &input);
  if (applied) {
    lease->control_refreshed_at = now_ns;
    lease->control_active = true;
    if (input.device == VT_DEVICE_KEYBOARD) {
      uint8_t bit = (uint8_t)(1u << (input.state.key.code % 8u));
      if (input.state.key.pressed) {
        lease->held_keys[input.state.key.code / 8u] |= bit;
      } else {
        lease->held_keys[input.state.key.code / 8u] &= (uint8_t)~bit;
      }
    }
    if (state_input) {
      lease->refreshed_at = now_ns;
      lease->neutralized = false;
    }
  } else if (!state_input && lease->desktop_state) {
    /* queue overflow dropped a desktop event; resync on the next snapshot */
    lease->desktop_resume_after = input.sequence;
    memset(lease->held_keys, 0, sizeof(lease->held_keys));
    lease->control_active = false;
  }
}

static void handle_microphone(vt_net_host *host, const qlinq_event_t *event,
                              uint64_t now_ns) {
  const uint8_t *bytes = event->record.data;
  if (!find_peer(host, event->peer_id) || !can_play(host, event->peer_id) ||
      !bytes || event->record.size <= VT_NET_MIC_HEADER ||
      vt_get16(bytes) != VERSION || vt_get16(bytes + 2) != MICROPHONE) {
    return;
  }
  vt_grant grant = vt_net_get_grant(bytes + 4);
  vt_session_view view = vt_session_status(host->session);
  size_t index = seat_index(view, grant.seat);
  if (!view.manifest || !view.manifest->microphone ||
      index == VT_MAX_ENDPOINTS || grant.generation != view.generation ||
      !grant.lease || grant.lease != view.leases[index] ||
      host->input_leases[index].owner != event->peer_id) {
    return;
  }
  uint32_t sample_rate = vt_get32(bytes + 24);
  if (!sample_rate || sample_rate != view.manifest->audio_rate) {
    return;
  }
  uint64_t first_sample = vt_get64(bytes + 28);
  uint16_t raw_channels = vt_get16(bytes + 36);
  uint16_t frame_count = vt_get16(bytes + 38);
  int16_t stereo[VT_OPUS_MAX_FRAMES * 2];
  size_t decoded_frames = 0;
  if ((raw_channels & VT_NET_MIC_CODEC_OPUS) != 0) {
    size_t opus_len = event->record.size - VT_NET_MIC_HEADER;
    if (sample_rate != VT_OPUS_RATE || !vt_opus_available() ||
        host->codecs_explicit_off || !opus_len ||
        opus_len > VT_OPUS_PACKET_MAX) {
      return;
    }
    decoded_frames =
        vt_opus_decode(&host->mic_decoders[index], bytes + VT_NET_MIC_HEADER,
                       opus_len, stereo, VT_AUDIO_FRAMES);
    if (!decoded_frames || decoded_frames > VT_AUDIO_FRAMES) {
      return;
    }
  } else {
    uint16_t channels = raw_channels;
    if ((channels != 1 && channels != 2) || !frame_count ||
        frame_count > VT_AUDIO_FRAMES ||
        event->record.size !=
            VT_NET_MIC_HEADER + (size_t)frame_count * channels * 2) {
      return;
    }
    const uint8_t *pcm = bytes + VT_NET_MIC_HEADER;
    if (channels == 1) {
      for (size_t i = 0; i < frame_count; i++) {
        int16_t s = vt_get_s16(pcm + i * 2);
        stereo[i * 2] = s;
        stereo[i * 2 + 1] = s;
      }
    } else {
      for (size_t i = 0; i < (size_t)frame_count * 2; i++) {
        stereo[i] = vt_get_s16(pcm + i * 2);
      }
    }
    decoded_frames = frame_count;
  }
  vt_media_input media = {
      .endpoint = VT_MEDIA_MICROPHONE,
      .seat = grant.seat,
      .data.audio = {.samples = stereo,
                     .frame_count = decoded_frames,
                     .first_sample = first_sample,
                     .pts_ns = now_ns},
  };
  if (view.manifest->multi_media) {
    host->input_leases[index].refreshed_at = now_ns;
    (void)vt_session_media_seat(host->session, &grant, &media);
    return;
  }
  bool mic_active = host->mic_owner &&
                    host->mic_grant.generation == view.generation &&
                    host->mic_grant.lease;
  if (mic_active && host->mic_owner != event->peer_id &&
      host->mic_refreshed_at &&
      now_ns < host->mic_refreshed_at + mic_idle_after_ns) {
    return;
  }
  if (host->mic_owner != event->peer_id || !mic_active) {
    release_mic_grant(host);
    if (!vt_session_claim_media(host->session, event->peer_id,
                                VT_MEDIA_MICROPHONE, &host->mic_grant)) {
      return;
    }
    host->mic_owner = event->peer_id;
    host->mic_refreshed_at = now_ns;
  }
  if (vt_session_media(host->session, event->peer_id, &host->mic_grant,
                       &media)) {
    host->mic_refreshed_at = now_ns;
    host->input_leases[index].refreshed_at = now_ns;
  }
}

static void handle_camera(vt_net_host *host, const qlinq_event_t *event,
                          uint64_t now_ns) {
  const uint8_t *bytes = event->record.data;
  if (!find_peer(host, event->peer_id) || !can_play(host, event->peer_id) ||
      !bytes || event->record.size <= VT_NET_CAM_HEADER ||
      vt_get16(bytes) != VERSION || vt_get16(bytes + 2) != CAMERA) {
    return;
  }
  vt_grant grant = vt_net_get_grant(bytes + 4);
  vt_session_view view = vt_session_status(host->session);
  size_t index = seat_index(view, grant.seat);
  if (!view.manifest || !view.manifest->camera || !view.manifest->multi_media ||
      index == VT_MAX_ENDPOINTS || grant.generation != view.generation ||
      !grant.lease || grant.lease != view.leases[index] ||
      host->input_leases[index].owner != event->peer_id) {
    return;
  }
  uint32_t width = vt_get16(bytes + 24);
  uint32_t height = vt_get16(bytes + 26);
  uint8_t codec = bytes[28];
  bool keyframe = (bytes[29] & 1u) != 0;
  uint64_t pts_ns = vt_get64(bytes + 32);
  size_t payload_len = event->record.size - VT_NET_CAM_HEADER;
  if (codec != VT_VIDEO_H264 || !width || !height ||
      width > VT_VIDEO_MAX_WIDTH || height > VT_VIDEO_MAX_HEIGHT ||
      width > VT_VIDEO_MAX_PIXELS / height || !payload_len ||
      payload_len > VT_VIDEO_ENCODED_MAX) {
    return;
  }
  input_lease *lease = &host->input_leases[index];
  uint64_t sequence = event->record.sequence;
  /* only an admitted keyframe can establish a new prediction chain */
  if (sequence <= lease->camera_sequence) {
    return;
  }
  if (!keyframe &&
      (!lease->camera_ready || sequence != lease->camera_sequence + 1)) {
    lease->camera_ready = false;
    return;
  }
  vt_media_input media = {
      .endpoint = VT_MEDIA_CAMERA,
      .seat = grant.seat,
      .data.video =
          {
              .index = sequence,
              .width = width,
              .height = height,
              .pts_ns = pts_ns ? pts_ns : now_ns,
              .format = VT_PIXFMT_H264,
              .encoded = bytes + VT_NET_CAM_HEADER,
              .encoded_size = payload_len,
              .keyframe = keyframe,
          },
  };
  host->input_leases[index].refreshed_at = now_ns;
  lease->camera_ready = vt_session_media_seat(host->session, &grant, &media);
  if (lease->camera_ready) {
    lease->camera_sequence = sequence;
  }
}

static unsigned default_resolution_bitrate_kbps(size_t pixels,
                                                unsigned fallback) {
  if (pixels >= 3840u * 2160u) {
    return 24000u;
  }
  if (pixels >= 2560u * 1440u) {
    return 14000u;
  }
  if (pixels >= 1920u * 1080u) {
    return 8000u;
  }
  if (pixels >= 1280u * 720u) {
    return 4000u;
  }
  return fallback;
}

static void apply_adaptation_level(vt_net_host *host) {
  static const unsigned fps_tiers[] = {0, 30, 20};
  static const unsigned bitrate_pct[] = {100, 75, 50};
  unsigned lvl = host->adapt_level <= 2 ? host->adapt_level : 2;
  unsigned target_fps = host->base_video_fps;
  if (fps_tiers[lvl] && (!target_fps || fps_tiers[lvl] < target_fps)) {
    target_fps = fps_tiers[lvl];
  }
  host->video_fps = target_fps;
  host->video_interval = target_fps ? UINT64_C(1000000000) / target_fps : 0;
  host->video_due = 0;
  if (host->base_h264_bitrate_kbps) {
    unsigned base = host->base_h264_bitrate_kbps;
    unsigned floor = base < 300 ? base : 300;
    unsigned kbps = (base * bitrate_pct[lvl]) / 100;
    host->h264_bitrate_kbps = kbps < floor ? floor : kbps;
    vt_session_view view =
        host->session ? vt_session_status(host->session) : (vt_session_view){0};
    if (view.manifest && view.manifest->encoded_video && view.manifest->width &&
        view.manifest->height) {
      size_t need = (size_t)view.manifest->width * view.manifest->height;
      unsigned res_base = default_resolution_bitrate_kbps(need, base);
      unsigned target = (res_base * bitrate_pct[lvl]) / 100;
      if (target < 300u) {
        target = 300u;
      }
      if (target != host->app_target_bitrate_kbps) {
        host->app_target_bitrate_kbps = target;
        host->app_bitrate_pending = true;
      }
    }
  }
}

static void evaluate_adaptation(vt_net_host *host, uint64_t now_ns) {
  if (!host->adapt_enabled ||
      (host->adapt_eval_at_ns &&
       now_ns - host->adapt_eval_at_ns < UINT64_C(900000000))) {
    return;
  }
  host->adapt_eval_at_ns = now_ns;
  vt_session_view view = vt_session_status(host->session);
  /* legacy adaptation only governs main video tracks, not native streams */
  if (!view.manifest || !view.manifest->width || !view.manifest->height) {
    host->adapt_bad_streak = host->adapt_good_streak = 0;
    return;
  }
  unsigned nominal_fps =
      view.manifest->ticks_per_second ? view.manifest->ticks_per_second : 60;
  if (host->video_fps && host->video_fps < nominal_fps) {
    nominal_fps = host->video_fps;
  }
  unsigned frame_ms = nominal_fps ? (1000 / nominal_fps) : 17;
  unsigned degraded_freeze_ms = frame_ms * 4;
  if (degraded_freeze_ms < 120) {
    degraded_freeze_ms = 120;
  }
  unsigned healthy_freeze_ms = frame_ms + 30;
  if (healthy_freeze_ms < 45) {
    healthy_freeze_ms = 45;
  }
  size_t reporting_players = 0;
  bool any_degraded = false;
  bool all_healthy = true;
  for (size_t i = 0; i < host->peer_count; i++) {
    const participant *peer = &host->peers[i];
    if (peer->observer || !peer->has_quality ||
        now_ns - peer->quality_at_ns > UINT64_C(3000000000)) {
      continue;
    }
    if (!membership_can_play(host, peer->peer_id)) {
      continue;
    }
    reporting_players++;
    const vt_net_quality_report *q = &peer->quality;
    if (q->max_freeze_ms >= degraded_freeze_ms || q->audio_gaps >= 2 ||
        (q->fps_tenths > 0 && q->fps_tenths < nominal_fps * 7)) {
      any_degraded = true;
      all_healthy = false;
    } else if (q->max_freeze_ms >= healthy_freeze_ms || q->audio_gaps > 0 ||
               q->video_dropped > 0) {
      all_healthy = false;
    }
  }
  if (!reporting_players) {
    return;
  }
  if (any_degraded) {
    host->adapt_bad_streak++;
    host->adapt_good_streak = 0;
    if (host->adapt_bad_streak >= 3 && host->adapt_level < 2) {
      host->adapt_level++;
      host->adapt_step_downs++;
      host->adapt_bad_streak = 0;
      apply_adaptation_level(host);
    }
  } else if (all_healthy) {
    host->adapt_good_streak++;
    host->adapt_bad_streak = 0;
    if (host->adapt_good_streak >= 5 && host->adapt_level > 0) {
      host->adapt_level--;
      host->adapt_recoveries++;
      host->adapt_good_streak = 0;
      apply_adaptation_level(host);
    }
  } else {
    host->adapt_bad_streak = 0;
    host->adapt_good_streak = 0;
  }
}

static bool bind_peer_participant(vt_net_host *host, participant *peer,
                                  uint32_t peer_id, uint64_t pid,
                                  bool allow_local_observer) {
  if (!host || !peer || !pid) {
    return false;
  }
  if ((peer->participant && peer->participant != pid) ||
      (peer->decision.participant && peer->decision.participant != pid)) {
    return false;
  }
  if (host->invites && !(allow_local_observer && peer->local_observer) &&
      !vt_invites_bind_participant(host->invites, peer_id, pid)) {
    return false;
  }
  for (size_t i = 0; i < host->peer_count; i++) {
    if (&host->peers[i] != peer &&
        (host->peers[i].participant == pid ||
         host->peers[i].decision.participant == pid)) {
      return false;
    }
  }
  return true;
}

static void handle_report_req(vt_net_host *host, const qlinq_event_t *event,
                              uint64_t now_ns) {
  const uint8_t *bytes = event->record.data;
  participant *peer = find_peer(host, event->peer_id);
  uint64_t pid = vt_get64(bytes + 4);
  if (!peer || !pid ||
      (peer->quality_at_ns &&
       now_ns - peer->quality_at_ns < UINT64_C(250000000))) {
    return;
  }
  if (!bind_peer_participant(host, peer, event->peer_id, pid, true)) {
    return;
  }
  peer->quality = (vt_net_quality_report){
      .participant = pid,
      .fps_tenths = vt_get16(bytes + 12),
      .max_freeze_ms = vt_get16(bytes + 14),
      .freeze_count = vt_get16(bytes + 16),
      .audio_gaps = vt_get16(bytes + 18),
      .input_latency_ms = vt_get16(bytes + 20),
      .rtt_ms = vt_get16(bytes + 22),
      .video_dropped = vt_get16(bytes + 24),
      .decode_backlog = vt_get16(bytes + 26),
      .delivery_mode = bytes[28] <= VT_NET_DELIVERY_FALLBACK
                           ? bytes[28]
                           : VT_NET_DELIVERY_UNICAST,
  };
  peer->has_quality = true;
  peer->quality_at_ns = now_ns;
  /* spectator samples must not consume the next player evaluation slot */
  if (!peer->observer && membership_can_play(host, peer->peer_id)) {
    evaluate_adaptation(host, now_ns);
  }
}

static void handle_hello_req(vt_net_host *host, const qlinq_event_t *event,
                             uint64_t now_ns) {
  const uint8_t *bytes = event->record.data;
  participant *peer = find_peer(host, event->peer_id);
  uint64_t participant_id = vt_get64(bytes + 4);
  size_t name_len = bytes[13];
  if (!peer || !participant_id || bytes[12] > 1 || name_len > VT_NET_NICK_MAX ||
      event->record.size != 14 + name_len || memchr(bytes + 14, 0, name_len)) {
    return;
  }
  if (!bind_peer_participant(host, peer, event->peer_id, participant_id,
                             true)) {
    return;
  }
  char raw[VT_INVITE_NICK_SIZE];
  char clean[VT_INVITE_NICK_SIZE];
  memcpy(raw, bytes + 14, name_len);
  raw[name_len] = '\0';
  vt_net_sanitize_nickname(raw, clean);
  bool first_hello = peer->participant == 0;
  bool new_obs = peer->observer;
  if (!peer_seat(host, event->peer_id)) {
    new_obs = bytes[12] != 0;
  }
  bool nick_update = clean[0] != '\0' || peer->client_nick_set;
  bool changed = first_hello || new_obs != peer->observer ||
                 (nick_update && strcmp(peer->nickname, clean) != 0);
  if (!changed && peer->last_hello_ns &&
      now_ns - peer->last_hello_ns < UINT64_C(200000000)) {
    return;
  }
  peer->last_hello_ns = now_ns;
  peer->participant = participant_id;
  peer->welcome_pending = true;
  peer->observer = peer->local_observer ? true : new_obs;
  if (nick_update && !peer->local_observer) {
    vt_str_copy(peer->nickname, sizeof(peer->nickname), clean);
    peer->client_nick_set = clean[0] != '\0';
    if (host->invites) {
      const vt_membership *member =
          vt_invites_member(host->invites, event->peer_id);
      if (member) {
        vt_invites_set_nickname(host->invites, member->id, peer->nickname);
      }
    }
  }
  if (changed && !peer->local_observer) {
    host->roster_pending = true;
  }
}

static void handle_keyframe_req(vt_net_host *host, const qlinq_event_t *event,
                                uint64_t now_ns) {
  uint64_t generation = 0, binding = 0;
  if (!vt_net_decode_keyframe_request(&event->record, &generation, &binding)) {
    return;
  }
  participant *peer = find_peer(host, event->peer_id);
  vt_session_view view = vt_session_status(host->session);
  bool have_sub = has_subscribers(host->predictive) ||
                  has_subscribers(host->passthrough_h264) ||
                  has_subscribers(host->passthrough_hevc);
  if (!peer || generation != view.generation) {
    return;
  }
  bool declared = false;
  size_t declared_slot = 0;
  const vt_stream_catalog *catalog =
      host->outputs ? vt_outputs_net_catalog(host->outputs) : NULL;
  if (binding && catalog && catalog->generation == generation) {
    for (size_t i = 0; i < catalog->count; i++) {
      const vt_stream_offer *offer = &catalog->tracks[i];
      if (offer->binding == binding && offer->type == QLINQ_CONTENT_VIDEO &&
          (!strcmp(offer->codec, "h264") || !strcmp(offer->codec, "hevc"))) {
        declared = vt_outputs_net_declared_slot(host->outputs, binding,
                                                &declared_slot);
        break;
      }
    }
  }
  bool match = binding == 0;
  if (!match && host->outputs) {
    uint64_t h264_b =
        vt_outputs_net_media_binding(host->outputs, &vt_net_h264_stream);
    uint64_t hevc_b =
        vt_outputs_net_media_binding(host->outputs, &vt_net_hevc_stream);
    match = (h264_b && binding == h264_b) || (hevc_b && binding == hevc_b);
  }
  if ((declared && !has_subscribers(vt_outputs_net_binding_publisher(
                       host->outputs, binding))) ||
      (!declared && (!match || !have_sub))) {
    return;
  }
  if (declared) {
    size_t free_slot = VT_CATALOG_TRACKS;
    size_t cooldown_slot = VT_CATALOG_TRACKS;
    for (size_t i = 0; i < VT_CATALOG_TRACKS; i++) {
      if (host->declared_keyframes[i].binding == binding &&
          host->declared_keyframes[i].generation == generation) {
        free_slot = i;
        break;
      }
      if (host->declared_keyframes[i].generation != generation ||
          (!host->declared_keyframes[i].pending &&
           (!host->declared_keyframes[i].binding ||
            now_ns - host->declared_keyframes[i].requested_ns >=
                keyframe_interval_ns))) {
        if (free_slot == VT_CATALOG_TRACKS)
          free_slot = i;
      } else if (!host->declared_keyframes[i].pending &&
                 cooldown_slot == VT_CATALOG_TRACKS) {
        cooldown_slot = i;
      }
    }
    if (free_slot == VT_CATALOG_TRACKS)
      free_slot = cooldown_slot;
    if (free_slot == VT_CATALOG_TRACKS)
      return;
    declared_slot = free_slot;
    if (host->declared_keyframes[declared_slot].binding == binding &&
        host->declared_keyframes[declared_slot].generation == generation &&
        host->declared_keyframes[declared_slot].requested_ns &&
        now_ns - host->declared_keyframes[declared_slot].requested_ns <
            keyframe_interval_ns)
      return;
    host->declared_keyframes[declared_slot].generation = generation;
    host->declared_keyframes[declared_slot].requested_ns = now_ns;
    host->declared_keyframes[declared_slot].pending = true;
    host->declared_keyframes[declared_slot].binding = binding;
    return;
  }
  if (peer->last_key_request_ns &&
      now_ns - peer->last_key_request_ns < keyframe_interval_ns)
    return;
  peer->last_key_request_ns = now_ns;
  atomic_store(&host->force_key, true);
  if (view.manifest && view.manifest->encoded_video) {
    host->app_keyframe_pending = true;
  }
}

static void reply_app_message(vt_net_host *host, participant *peer,
                              uint64_t pid, uint64_t id, uint64_t generation,
                              bool ok, const uint8_t *reply, size_t length) {
  uint8_t wire[APP_MESSAGE_RESP_HEADER + VT_APP_MSG_MAX];
  if (length > VT_APP_MSG_MAX) {
    length = 0;
    ok = false;
  }
  size_t n = vt_net_encode_app_message_resp(wire, sizeof(wire), pid, id, ok,
                                            reply, length);
  if (n > peer->record_limit)
    n = vt_net_encode_app_message_resp(wire, sizeof(wire), pid, id, false, NULL,
                                       0);
  if (!n || n > peer->record_limit ||
      !enqueue_peer_private(peer, generation, wire, n, false))
    close_peer(host, peer->peer_id, 0, "private reply queue overflow");
}

static bool handle_app_message_req(vt_net_host *host,
                                   const qlinq_event_t *event) {
  uint64_t msg_pid = 0, msg_id = 0, msg_gen = 0;
  const uint8_t *msg_req = NULL;
  size_t msg_req_len = 0;
  if (!vt_net_decode_app_message_req(&event->record, &msg_pid, &msg_id,
                                     &msg_gen, &msg_req, &msg_req_len)) {
    return false;
  }
  participant *peer = find_peer(host, event->peer_id);
  if (!peer || !peer->state.stream ||
      !bind_peer_participant(host, peer, event->peer_id, msg_pid, false)) {
    return true;
  }
  if (!peer->state.retry_at) {
    flush_peer_private(peer);
  }
  if (peer->private_count >= PEER_PRIVATE_REQ_LIMIT) {
    close_peer(host, event->peer_id, 0, "private reply queue overflow");
    return true;
  }
  peer->participant = msg_pid;
  vt_session_view view = vt_session_status(host->session);
  uint8_t resp[VT_APP_MSG_MAX] = {0};
  size_t resp_len = sizeof(resp);
  bool ok = false;
  if (!can_play(host, event->peer_id)) {
    static const char msg[] = "player authorization required";
    memcpy(resp, msg, sizeof(msg) - 1);
    resp_len = sizeof(msg) - 1;
  } else if (!view.app_id || msg_gen != view.generation) {
    static const char msg[] = "stale generation";
    memcpy(resp, msg, sizeof(msg) - 1);
    resp_len = sizeof(msg) - 1;
  } else {
    if (vt_session_message_threaded(host->session) && view.manifest &&
        view.manifest->app_messages &&
        host->message_count < APP_MESSAGE_QUEUE_LIMIT) {
      size_t slot = (host->message_head + host->message_count++) %
                    APP_MESSAGE_QUEUE_LIMIT;
      host->message_queue[slot].peer = event->peer_id;
      host->message_queue[slot].pid = msg_pid;
      host->message_queue[slot].id = msg_id;
      host->message_queue[slot].generation = view.generation;
      host->message_queue[slot].length = msg_req_len;
      if (msg_req_len)
        memcpy(host->message_queue[slot].request, msg_req, msg_req_len);
      return true;
    }
    if (!vt_session_message_threaded(host->session)) {
      ok = vt_session_message(host->session, msg_req, msg_req_len, resp,
                              &resp_len);
    } else {
      static const char busy[] = "app message worker busy";
      memcpy(resp, busy, sizeof(busy) - 1);
      resp_len = sizeof(busy) - 1;
    }
    if (resp_len > VT_APP_MSG_MAX) {
      resp_len = 0;
      ok = false;
    }
  }
  reply_app_message(host, peer, msg_pid, msg_id, view.generation, ok, resp,
                    resp_len);
  return true;
}

static bool handle_input_claim_req(vt_net_host *host,
                                   const qlinq_event_t *event,
                                   uint64_t now_ns) {
  uint64_t claim_pid = 0, claim_rid = 0;
  vt_net_operation claim_op = 0;
  vt_binding_grant bgrant = {0};
  if (!vt_net_decode_input_claim(&event->record, &claim_pid, &claim_rid,
                                 &claim_op, &bgrant)) {
    return false;
  }
  participant *peer = find_peer(host, event->peer_id);
  if (!peer || !peer->state.stream ||
      !bind_peer_participant(host, peer, event->peer_id, claim_pid, false)) {
    return true;
  }
  if (!peer->state.retry_at) {
    flush_peer_private(peer);
  }
  /* never gate releases on request capacity so held inputs always reset */
  if (claim_op != VT_NET_RELEASE &&
      peer->private_count >= PEER_PRIVATE_REQ_LIMIT) {
    close_peer(host, event->peer_id, 0, "private reply queue overflow");
    return true;
  }
  peer->participant = claim_pid;
  vt_session_view view = vt_session_status(host->session);
  bool player = can_play(host, event->peer_id);
  vt_input_grant_status status = VT_INPUT_GRANT_REJECTED;
  vt_binding_grant out_grant = {
      .generation = view.generation,
      .binding = bgrant.binding,
      .lease = 0,
  };
  if (claim_op == VT_NET_CLAIM) {
    if (player && bgrant.generation == view.generation &&
        vt_session_claim_input(host->session, event->peer_id, bgrant.binding,
                               now_ns, &out_grant)) {
      status = VT_INPUT_GRANT_GRANTED;
    }
  } else if (claim_op == VT_NET_RELEASE) {
    if (player &&
        vt_session_release_input(host->session, event->peer_id, &bgrant)) {
      out_grant = bgrant;
      status = VT_INPUT_GRANT_RELEASED;
    }
  }
  if (!send_input_grant_notice(host, event->peer_id, claim_rid, status,
                               &out_grant)) {
    close_peer(host, event->peer_id, 0, "private reply queue overflow");
  }
  return true;
}

static void handle_seat_req(vt_net_host *host, const qlinq_event_t *event,
                            uint64_t now_ns) {
  vt_net_request request;
  if (!decode_request(&event->record, &request)) {
    return;
  }
  participant *peer = find_peer(host, event->peer_id);
  if (!peer ||
      (peer->participant && peer->participant != request.participant) ||
      (peer->decision.participant &&
       peer->decision.participant != request.participant) ||
      request.id < peer->decision.id) {
    return;
  }
  if (request.id == peer->decision.id) {
    if (!peer->last_dup_request_ns ||
        now_ns - peer->last_dup_request_ns >= UINT64_C(100000000)) {
      peer->last_dup_request_ns = now_ns;
      peer->pending = true;
    }
    return;
  }
  if (peer->pending) {
    return; /* one outstanding decision per authenticated peer */
  }
  if (!bind_peer_participant(host, peer, event->peer_id, request.participant,
                             false)) {
    return;
  }

  bool player = can_play(host, event->peer_id);
  vt_grant grant = request.grant;
  bool accepted = false;
  switch (request.operation) {
  case VT_NET_CLAIM: {
    vt_session_view view = vt_session_status(host->session);
    size_t index = seat_index(view, grant.seat);
    accepted =
        player && index < VT_MAX_ENDPOINTS &&
        grant.generation == view.generation &&
        vt_session_claim(host->session, event->peer_id, grant.seat, &grant);
    if (accepted) {
      vt_opus_close(&host->mic_decoders[index]);
      host->input_leases[index] = (input_lease){
          .grant = grant,
          .owner = event->peer_id,
          .refreshed_at = now_ns,
          .control_refreshed_at = now_ns,
      };
      host->roster_pending = true;
    }
    break;
  }
  case VT_NET_RELEASE:
    accepted =
        player && vt_session_release(host->session, event->peer_id, &grant);
    if (accepted) {
      if (host->mic_owner == event->peer_id) {
        release_mic_grant(host);
      }
      for (size_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
        if (host->input_leases[i].owner == event->peer_id &&
            host->input_leases[i].grant.lease == grant.lease) {
          vt_opus_close(&host->mic_decoders[i]);
          host->input_leases[i] = (input_lease){0};
        }
      }
      host->roster_pending = true;
    }
    break;
  }
  peer->decision = (vt_net_decision){
      request.participant,
      request.id,
      accepted ? grant : (vt_grant){0},
      accepted,
  };
  peer->pending = true;
}

static void handle_request(vt_net_host *host, const qlinq_event_t *event,
                           uint64_t now_ns) {
  const uint8_t *bytes = event->record.data;
  if (bytes && event->record.size == VT_NET_REPORT_SIZE &&
      vt_get16(bytes) == VERSION && vt_get16(bytes + 2) == REPORT) {
    handle_report_req(host, event, now_ns);
    return;
  }
  if (bytes && event->record.size >= 14 && vt_get16(bytes) == VERSION &&
      vt_get16(bytes + 2) == HELLO) {
    handle_hello_req(host, event, now_ns);
    return;
  }
  if (vt_net_decode_keyframe_request(&event->record, NULL, NULL)) {
    handle_keyframe_req(host, event, now_ns);
    return;
  }
  if (handle_app_message_req(host, event) ||
      handle_input_claim_req(host, event, now_ns)) {
    return;
  }
  handle_seat_req(host, event, now_ns);
}

static void flush_admin_replies(vt_net_host *host, uint64_t now_ns) {
  if (!host->admin_response) {
    return;
  }
  for (size_t i = 0; i < ADMIN_REPLY_SLOTS; i++) {
    admin_pending_reply *slot = &host->admin_replies[i];
    if ((host->shutdown_peer && slot->peer_id != host->shutdown_peer) ||
        !slot->peer_id || !slot->bytes || slot->retry_at > now_ns) {
      continue;
    }
    qlinq_record_t rec = {
        .sequence = slot->sequence,
        .group_id = 1,
        .data = slot->bytes,
        .size = slot->size,
        .priority = VT_NET_PRIO_HIGH,
    };
    qlinq_send_result_t res =
        qlinq_stream_send_peer(host->admin_response, slot->peer_id, &rec);
    if ((res == QLINQ_SEND_WOULD_BLOCK || res == QLINQ_SEND_NO_SUBSCRIBERS) &&
        now_ns < slot->deadline_ns) {
      slot->retry_at = now_ns + UINT64_C(5000000);
      continue;
    }
    free(slot->bytes);
    *slot = (admin_pending_reply){0};
  }
}

/* called by the accepted shutdown callback while its remote request is active;
 * local control and signals have no requester and need no drain */
void vt_net_host_begin_shutdown(vt_net_host *host) {
  if (host && host->admin_request_peer && !host->shutdown_peer) {
    host->shutdown_peer = host->admin_request_peer;
    host->shutdown_deadline = vt_ipc_now() + UINT64_C(1000000000);
  }
}

bool vt_net_host_shutdown_pending(vt_net_host *host) {
  if (!host || !host->shutdown_peer) {
    return false;
  }
  uint64_t now = vt_ipc_now();
  qlinq_peer_info_t info;
  if (now >= host->shutdown_deadline ||
      !qlinq_endpoint_get_peer(host->listener, host->shutdown_peer, &info) ||
      info.closing) {
    return false;
  }
  for (size_t i = 0; i < ADMIN_REPLY_SLOTS; i++) {
    const admin_pending_reply *slot = &host->admin_replies[i];
    if (slot->peer_id == host->shutdown_peer && slot->bytes) {
      flush_admin_replies(host, now);
      /* even a successful retry needs a service turn to transmit */
      return true;
    }
  }
  return info.track_retained_bytes != 0;
}

bool vt_net_host_current_admin_request(const vt_net_host *host,
                                       uint32_t *peer_id, uint64_t *req_id) {
  if (!host || !host->admin_request_peer) {
    return false;
  }
  if (peer_id) {
    *peer_id = host->admin_request_peer;
  }
  if (req_id) {
    *req_id = host->admin_request_id;
  }
  return true;
}

void vt_net_host_send_admin_reply(vt_net_host *host, uint32_t peer_id,
                                  uint64_t req_id, const uint8_t *reply,
                                  size_t rlen) {
  if (!host || !peer_id || !host->admin_response) {
    return;
  }
  if (rlen > 16384) {
    rlen = 0;
  }
  uint8_t *out = malloc(8 + rlen);
  if (!out) {
    return;
  }
  vt_put64(out, req_id);
  if (rlen && reply) {
    memcpy(out + 8, reply, rlen);
  }
  admin_pending_reply *slot = NULL;
  for (size_t i = 0; i < ADMIN_REPLY_SLOTS; i++) {
    if (host->admin_replies[i].peer_id == peer_id) {
      slot = &host->admin_replies[i];
      break;
    }
    if (!host->admin_replies[i].bytes && !slot) {
      slot = &host->admin_replies[i];
    }
  }
  if (!slot) {
    free(out);
    return;
  }
  free(slot->bytes);
  slot->peer_id = peer_id;
  slot->sequence = ++host->admin_sequence;
  slot->bytes = out;
  slot->size = 8 + rlen;
  slot->retry_at = 0;
  slot->deadline_ns = vt_ipc_now() + UINT64_C(3000000000);
  flush_admin_replies(host, vt_ipc_now());
}

static void handle_admin_request(vt_net_host *host,
                                 const qlinq_event_t *event) {
  if (!host->operators || !host->admin_handler || !host->admin_response) {
    return;
  }
  const vt_operator_entry *op =
      vt_operators_find_peer(host->operators, event->peer_id);
  if (!op) {
    return;
  }
  const uint8_t *bytes = event->record.data;
  if (!bytes || event->record.size < 8 || event->record.size > 16384) {
    return;
  }
  uint64_t req_id = vt_get64(bytes);
  size_t cmd_len = event->record.size - 8;
  char *cmd = malloc(cmd_len + 1);
  if (!cmd) {
    return;
  }
  if (cmd_len) {
    memcpy(cmd, bytes + 8, cmd_len);
  }
  cmd[cmd_len] = '\0';
  uint8_t reply[16384];
  host->admin_request_peer = event->peer_id;
  host->admin_request_id = req_id;
  size_t rlen = host->admin_handler(host->admin_context, op->id, op->name, cmd,
                                    reply, sizeof(reply));
  host->admin_request_peer = 0;
  host->admin_request_id = 0;
  free(cmd);
  if (rlen == VT_NET_ADMIN_DEFERRED) {
    return;
  }
  vt_net_host_send_admin_reply(host, event->peer_id, req_id, reply, rlen);
}

static bool admit_join_requester(void *context, uint32_t peer_id,
                                 qlinq_bytes_t credential) {
  (void)peer_id;
  vt_net_host *host = context;
  if (!host || host->shutdown_peer || !host->join_queue.enabled ||
      host->join_peer_count >= VT_JOIN_REQ_CAPACITY) {
    return false;
  }
  return credential.data && credential.size == VT_JOIN_AUTH_SIZE &&
         memcmp(credential.data, "VTJR", VT_JOIN_AUTH_SIZE) == 0;
}

static void send_join_reply(vt_net_host *host, uint32_t peer_id,
                            vt_join_status status, bool granted_player,
                            uint32_t req_id,
                            const uint8_t nonce[VT_JOIN_NONCE_SIZE],
                            const char *code, const char *token) {
  if (!host || !host->join_resp_stream || !peer_id) {
    return;
  }
  uint8_t buf[64 + VT_INVITE_TEXT_SIZE];
  size_t len = vt_join_encode_response(buf, sizeof(buf), status, granted_player,
                                       req_id, nonce, code, token);
  if (!len) {
    return;
  }
  qlinq_record_t rec = {
      .sequence = ++host->join_sequence,
      .group_id = req_id,
      .data = buf,
      .size = len,
      .priority = 128,
  };
  (void)qlinq_stream_send_peer(host->join_resp_stream, peer_id, &rec);
  OPENSSL_cleanse(buf, len);
}

static void flush_join_notifications(vt_net_host *host, uint64_t now_ns) {
  if (!host || !host->join_resp_stream) {
    return;
  }
  vt_join_queue_expire(&host->join_queue, host->invites, now_ns);
  for (size_t i = 0; i < VT_JOIN_REQ_CAPACITY; i++) {
    vt_join_request_entry *e = &host->join_queue.entries[i];
    if (!e->id || !e->notify_pending || !e->peer_id) {
      continue;
    }
    uint8_t buf[64 + VT_INVITE_TEXT_SIZE];
    const char *tok =
        e->state == VT_JOIN_STATUS_APPROVED ? e->approval_token : NULL;
    size_t len =
        vt_join_encode_response(buf, sizeof(buf), e->state, e->granted_player,
                                e->id, e->nonce, e->code, tok);
    if (!len) {
      e->notify_pending = false;
      continue;
    }
    qlinq_record_t rec = {
        .sequence = ++host->join_sequence,
        .group_id = e->id,
        .data = buf,
        .size = len,
        .priority = 128,
    };
    qlinq_send_result_t res =
        qlinq_stream_send_peer(host->join_resp_stream, e->peer_id, &rec);
    OPENSSL_cleanse(buf, len);
    if (res == QLINQ_SEND_SENT || res == QLINQ_SEND_BUFFERED) {
      e->notify_pending = false;
      if (e->state == VT_JOIN_STATUS_APPROVED) {
        /* token delivered once to the approved requester; cleanse copy */
        OPENSSL_cleanse(e->approval_token, sizeof(e->approval_token));
      } else if (e->state == VT_JOIN_STATUS_DECLINED ||
                 e->state == VT_JOIN_STATUS_EXPIRED) {
        OPENSSL_cleanse(e, sizeof(*e));
      }
    }
  }
}

static void sync_join_generation(vt_net_host *host, uint64_t generation,
                                 uint64_t now_ns) {
  if (!host || host->join_queue.generation == generation) {
    return;
  }
  for (size_t i = 0; i < VT_JOIN_REQ_CAPACITY; i++) {
    const vt_join_request_entry *e = &host->join_queue.entries[i];
    if (e->id && e->state == VT_JOIN_STATUS_PENDING && e->peer_id) {
      send_join_reply(host, e->peer_id, VT_JOIN_STATUS_EXPIRED, false, e->id,
                      e->nonce, e->code, NULL);
    }
  }
  vt_join_queue_set_generation(&host->join_queue, generation, host->invites,
                               now_ns);
}

static void handle_join_event(vt_net_host *host, const qlinq_event_t *event) {
  uint64_t now = vt_ipc_now();
  if (event->type == QLINQ_EVENT_PEER_READY) {
    host->join_peer_count++;
  } else if (event->type == QLINQ_EVENT_PEER_DISCONNECTED) {
    if (host->join_peer_count > 0) {
      host->join_peer_count--;
    }
    vt_join_queue_peer_left(&host->join_queue, event->peer_id);
  } else if ((event->type == QLINQ_EVENT_SUBSCRIBER_JOINED ||
              event->type == QLINQ_EVENT_STREAM_WRITABLE) &&
             event->stream == host->join_resp_stream) {
    flush_join_notifications(host, now);
  } else if (event->type == QLINQ_EVENT_RECORD &&
             event->stream == host->join_req_stream && event->record.data) {
    uint8_t op = 0;
    uint8_t nonce[VT_JOIN_NONCE_SIZE];
    bool want_player = false;
    char name[VT_INVITE_NICK_SIZE];
    if (!vt_join_decode_request(event->record.data, event->record.size, &op,
                                nonce, &want_player, name)) {
      return;
    }
    uint64_t gen = vt_session_status(host->session).generation;
    sync_join_generation(host, gen, now);
    vt_join_queue_expire(&host->join_queue, host->invites, now);
    if (op == VT_JOIN_OP_SUBMIT) {
      vt_join_request_entry *entry = NULL;
      vt_join_status st =
          vt_join_queue_submit(&host->join_queue, event->peer_id, nonce,
                               want_player, name, now, &entry);
      if (entry) {
        flush_join_notifications(host, now);
      } else {
        send_join_reply(host, event->peer_id, st, false, 0, nonce, NULL, NULL);
      }
    } else if (op == VT_JOIN_OP_CANCEL) {
      (void)vt_join_queue_cancel(&host->join_queue, nonce, host->invites, now);
      send_join_reply(host, event->peer_id, VT_JOIN_STATUS_CANCELLED, false, 0,
                      nonce, NULL, NULL);
    }
  }
}

bool vt_net_host_set_join_requests(vt_net_host *host, bool enabled,
                                   uint16_t port) {
  if (!host) {
    return false;
  }
  uint64_t now = vt_ipc_now();
  if (!enabled) {
    vt_join_queue_clear(&host->join_queue, host->invites, now);
    host->join_queue.enabled = false;
    if (host->join_listener) {
      qlinq_endpoint_close(host->join_listener);
      host->join_listener = NULL;
      host->join_req_stream = NULL;
      host->join_resp_stream = NULL;
      host->join_port = 0;
      host->join_peer_count = 0;
    }
    return true;
  }
  if (!host->context || !host->invites || !host->cert_file[0] ||
      !host->key_file[0]) {
    return false;
  }
  if (host->join_listener) {
    if (!port || port == host->join_port) {
      host->join_queue.enabled = true;
      return true;
    }
    (void)vt_net_host_set_join_requests(host, false, 0);
  }
  uint16_t try_ports[2] = {port, 0};
  size_t tries = port ? 1 : 2;
  if (!port) {
    uint16_t main_port = vt_net_host_local_port(host);
    try_ports[0] =
        (main_port > 0 && main_port < 65535) ? (uint16_t)(main_port + 1) : 0;
    try_ports[1] = 0;
  }
  const char *bind = host->bind_address[0] ? host->bind_address : "127.0.0.1";
  for (size_t i = 0; i < tries; i++) {
    qlinq_endpoint_config_t jcfg = {
        .bind_addresses = {bind},
        .bind_address_count = 1,
        .port = try_ports[i],
        .idle_timeout_ms = VT_JOIN_IDLE_MS,
        .security =
            {
                .certificate_file = host->cert_file,
                .private_key_file = host->key_file,
                .allow_insecure_peer = true,
            },
    };
    host->join_listener = qlinq_listen_with_admission(
        host->context, &jcfg, admit_join_requester, host);
    if (host->join_listener) {
      break;
    }
  }
  if (!host->join_listener) {
    return false;
  }
  host->join_req_stream =
      qlinq_subscribe(host->join_listener, &vt_net_join_request_stream);
  host->join_resp_stream =
      qlinq_publish(host->join_listener, &vt_net_join_response_stream);
  if (!host->join_req_stream || !host->join_resp_stream) {
    qlinq_endpoint_close(host->join_listener);
    host->join_listener = NULL;
    host->join_req_stream = NULL;
    host->join_resp_stream = NULL;
    return false;
  }
  qlinq_path_info_t path = {0};
  host->join_port = qlinq_endpoint_get_path(host->join_listener, 0, &path)
                        ? path.local_port
                        : 0;
  if (!host->join_port) {
    qlinq_endpoint_close(host->join_listener);
    host->join_listener = NULL;
    host->join_req_stream = NULL;
    host->join_resp_stream = NULL;
    host->join_queue.enabled = false;
    return false;
  }
  host->join_peer_count = 0;
  host->join_queue.enabled = true;
  host->join_queue.generation = vt_session_status(host->session).generation;
  return true;
}

bool vt_net_host_join_requests_enabled(const vt_net_host *host,
                                       uint16_t *join_port_out) {
  if (join_port_out) {
    *join_port_out = host && host->join_listener ? host->join_port : 0;
  }
  return host && host->join_listener && host->join_queue.enabled;
}

size_t vt_net_host_list_join_requests(vt_net_host *host,
                                      vt_join_request_entry *out, size_t cap) {
  if (!host || !host->join_queue.enabled) {
    return 0;
  }
  uint64_t now = vt_ipc_now();
  sync_join_generation(host, vt_session_status(host->session).generation, now);
  flush_join_notifications(host, now);
  size_t count = 0;
  for (size_t i = 0; i < VT_JOIN_REQ_CAPACITY && count < cap; i++) {
    const vt_join_request_entry *e = &host->join_queue.entries[i];
    if (e->id && e->state == VT_JOIN_STATUS_PENDING) {
      vt_join_request_entry pub = {
          .id = e->id,
          .want_player = e->want_player,
          .state = e->state,
          .generation = e->generation,
          .created_ns = e->created_ns,
          .expires_ns = e->expires_ns,
      };
      snprintf(pub.code, sizeof(pub.code), "%s", e->code);
      snprintf(pub.name, sizeof(pub.name), "%s", e->name);
      out[count++] = pub;
    }
  }
  return count;
}

bool vt_net_host_approve_join_request(vt_net_host *host, uint32_t req_id,
                                      bool grant_player, char *err,
                                      size_t err_cap) {
  if (!host || !host->join_queue.enabled || !host->invites) {
    if (err && err_cap) {
      snprintf(err, err_cap, "join requests are not enabled");
    }
    return false;
  }
  uint64_t now = vt_ipc_now();
  vt_session_view view = vt_session_status(host->session);
  sync_join_generation(host, view.generation, now);
  if (!vt_join_queue_approve(&host->join_queue, req_id, grant_player,
                             view.app_id ? view.app_id : "", host->invites, now,
                             err, err_cap)) {
    return false;
  }
  flush_join_notifications(host, now);
  return true;
}

bool vt_net_host_decline_join_request(vt_net_host *host, uint32_t req_id,
                                      char *err, size_t err_cap) {
  if (!host || !host->join_queue.enabled) {
    if (err && err_cap) {
      snprintf(err, err_cap, "join requests are not enabled");
    }
    return false;
  }
  if (!vt_join_queue_decline(&host->join_queue, req_id, err, err_cap)) {
    return false;
  }
  flush_join_notifications(host, vt_ipc_now());
  return true;
}

void vt_net_host_event(vt_net_host *host, const qlinq_event_t *event) {
  if (host->join_listener && event->endpoint == host->join_listener) {
    if (!host->shutdown_peer &&
        (event->peer_id || event->type == QLINQ_EVENT_STREAM_WRITABLE)) {
      handle_join_event(host, event);
    }
    return;
  }
  if (host->shutdown_peer || event->endpoint != host->listener ||
      (!event->peer_id && event->type != QLINQ_EVENT_STREAM_WRITABLE)) {
    return;
  }
  if (event->type == QLINQ_EVENT_RECORD &&
      vt_transfer_receives(host->transfer, event->stream)) {
    uint32_t id = transfer_operator(host, event->peer_id);
    if (id && !vt_transfer_peer(host->transfer)) {
      qlinq_peer_info_t info;
      if (!qlinq_endpoint_get_peer(host->listener, event->peer_id, &info) ||
          info.max_reliable_record_bytes < VT_XFER_OFFER_BYTES ||
          info.max_subscriptions_per_peer < VT_XFER_SUBSCRIPTIONS)
        return;
      vt_transfer_record_limit(host->transfer, info.max_reliable_record_bytes);
    }
    vt_transfer_event(host->transfer, event, id);
    return;
  }
  if (event->type == QLINQ_EVENT_PEER_READY) {
    close_displaced_peers(host);
    if (host->operators &&
        vt_operators_find_peer(host->operators, event->peer_id)) {
      return;
    }
    if (!find_peer(host, event->peer_id)) {
      participant *peer = add_peer(host, event->peer_id);
      if (peer) {
        if (host->invites &&
            vt_invites_is_local_observer(host->invites, event->peer_id)) {
          peer->observer = true;
          peer->local_observer = true;
        }
        qlinq_peer_info_t info;
        if (qlinq_endpoint_get_peer(host->listener, peer->peer_id, &info)) {
          peer->record_limit = info.max_reliable_record_bytes;
          peer->catalog_capable = peer->record_limit >= VT_CATALOG_BYTES &&
                                  info.max_subscriptions_per_peer >= 2;
        }
      }
    }
    if (!host->invites ||
        !vt_invites_is_local_observer(host->invites, event->peer_id)) {
      host->roster_pending = true;
    }
  } else if (event->type == QLINQ_EVENT_PEER_DISCONNECTED) {
    vt_transfer_event(host->transfer, event, 0);
    bool was_operator =
        host->operators &&
        vt_operators_find_peer(host->operators, event->peer_id) != NULL;
    if (host->operators) {
      vt_operators_detach(host->operators, event->peer_id);
      for (size_t i = 0; i < ADMIN_REPLY_SLOTS; i++) {
        if (host->admin_replies[i].peer_id == event->peer_id) {
          free(host->admin_replies[i].bytes);
          host->admin_replies[i] = (admin_pending_reply){0};
        }
      }
    }
    if (was_operator) {
      return;
    }
    bool was_local = host->invites && vt_invites_is_local_observer(
                                          host->invites, event->peer_id);
    if (host->invites) {
      vt_invites_detach(host->invites, event->peer_id);
    }
    if (host->mic_owner == event->peer_id) {
      release_mic_grant(host);
    }
    if (host->outputs) {
      vt_outputs_net_peer_left(host->outputs, event->peer_id);
    }
    participant *peer = find_peer(host, event->peer_id);
    if (peer) {
      vt_session_disconnect(host->session, event->peer_id);
      remove_peer(host, peer);
    }
    if (!was_local) {
      host->roster_pending = true;
    }
  } else if ((event->type == QLINQ_EVENT_SUBSCRIBER_JOINED ||
              event->type == QLINQ_EVENT_SUBSCRIBER_LEFT) &&
             (event->stream == host->state ||
              (host->catalog && event->stream == host->catalog))) {
    participant *peer = find_peer(host, event->peer_id);
    if (!peer) {
      return;
    }
    bool joined = event->type == QLINQ_EVENT_SUBSCRIBER_JOINED;
    if (event->stream == host->state) {
      peer->state = (snapshot_delivery){.stream = joined ? host->state : NULL};
      peer->roster_pending = joined;
      peer->welcome_pending = joined && peer->participant;
    } else {
      bool enabled = joined && peer->catalog_capable;
      peer->catalog =
          (snapshot_delivery){.stream = enabled ? host->catalog : NULL};
    }
  } else if (host->admin_response &&
             event->type == QLINQ_EVENT_SUBSCRIBER_JOINED &&
             event->stream == host->admin_response) {
    for (size_t i = 0; i < ADMIN_REPLY_SLOTS; i++) {
      if (host->admin_replies[i].peer_id == event->peer_id) {
        host->admin_replies[i].retry_at = 0;
      }
    }
    flush_admin_replies(host, vt_ipc_now());
  } else if (event->type == QLINQ_EVENT_SUBSCRIBER_JOINED &&
             ((host->predictive && event->stream == host->predictive) ||
              (host->passthrough_h264 &&
               event->stream == host->passthrough_h264) ||
              (host->passthrough_hevc &&
               event->stream == host->passthrough_hevc))) {
    atomic_store(&host->force_key, true);
    vt_session_view view = vt_session_status(host->session);
    if (view.manifest && view.manifest->encoded_video) {
      host->app_keyframe_pending = true;
    }
  } else if (host->outputs && (event->type == QLINQ_EVENT_SUBSCRIBER_JOINED ||
                               event->type == QLINQ_EVENT_SUBSCRIBER_LEFT)) {
    bool joined = event->type == QLINQ_EVENT_SUBSCRIBER_JOINED;
    if (!joined || find_peer(host, event->peer_id)) {
      vt_outputs_net_subscriber(host->outputs, event->stream, event->peer_id,
                                joined);
    }
  } else if (event->type == QLINQ_EVENT_STREAM_WRITABLE) {
    if (event->stream == host->state) {
      for (size_t i = 0; i < host->peer_count; i++) {
        host->peers[i].state.retry_at = 0;
        flush_peer_private(&host->peers[i]);
      }
    } else if (host->outputs) {
      vt_outputs_net_writable(host->outputs, event->stream);
    }
  } else if (event->type == QLINQ_EVENT_RECORD) {
    if (host->admin_request && event->stream == host->admin_request) {
      handle_admin_request(host, event);
      return;
    }
    uint64_t now_ns = vt_ipc_now();
    vt_net_host_expire_inputs(host, now_ns);
    if (event->stream == host->request) {
      handle_request(host, event, now_ns);
    } else if (event->stream == host->pad || event->stream == host->events) {
      handle_input(host, event, now_ns);
    } else if (event->stream == host->microphone) {
      handle_microphone(host, event, now_ns);
    } else if (event->stream == host->camera) {
      handle_camera(host, event, now_ns);
    }
  }
}

uint64_t vt_net_host_retry_at(const vt_net_host *host) {
  uint64_t next = vt_outputs_net_retry_at(host->outputs);
  if (host->transfer) {
    uint64_t transfer_retry = vt_transfer_retry_at(host->transfer);
    if (transfer_retry < next)
      next = transfer_retry;
  }
  if (host->passthrough_retry_at && host->passthrough_retry_at < next)
    next = host->passthrough_retry_at;
  for (size_t i = 0; i < 2; i++) {
    if (host->raw_pending[i].size && host->raw_pending[i].retry_at < next)
      next = host->raw_pending[i].retry_at;
    else if (!host->raw_pending[i].size && host->raw_next[i].size)
      next = 1;
  }
  if (host->predictive_pending.size && host->predictive_pending.retry_at < next)
    next = host->predictive_pending.retry_at;
  else if (!host->predictive_pending.size && host->predictive_next.size)
    next = 1;
  if (host->video_retry_at && host->video_retry_at < next)
    next = host->video_retry_at;
  if (host->switch_heartbeat && host->switch_heartbeat < next)
    next = host->switch_heartbeat;
  for (size_t i = 0; i < host->peer_count; i++) {
    const participant *peer = &host->peers[i];
    if (peer->state.retry_at && peer->state.retry_at < next) {
      next = peer->state.retry_at;
    }
    if (peer->catalog.retry_at && peer->catalog.retry_at < next) {
      next = peer->catalog.retry_at;
    }
  }
  for (size_t i = 0; i < ADMIN_REPLY_SLOTS; i++) {
    if (host->admin_replies[i].retry_at &&
        host->admin_replies[i].retry_at < next) {
      next = host->admin_replies[i].retry_at;
    }
  }
  return next;
}

/* stream writability covers every subscriber; back off independently per peer
 */
static bool send_to_peer(participant *peer, snapshot_delivery *delivery,
                         uint64_t generation, const uint8_t *bytes,
                         size_t length) {
  qlinq_record_t record = {
      .sequence = delivery->sequence + 1,
      .group_id = generation,
      .data = bytes,
      .size = length,
      .priority = VT_NET_PRIO_HIGH,
  };
  qlinq_send_result_t result =
      qlinq_stream_send_peer(delivery->stream, peer->peer_id, &record);
  if (result == QLINQ_SEND_SENT || result == QLINQ_SEND_BUFFERED) {
    delivery->sequence = record.sequence;
    delivery->retry_at = delivery->delay_ns = 0;
    return true;
  }
  if (result == QLINQ_SEND_WOULD_BLOCK) {
    /* retry in 1, 2, 4, ... 64 ms, including when the app is idle */
    if (delivery->delay_ns < UINT64_C(64000000)) {
      delivery->delay_ns =
          delivery->delay_ns ? 2 * delivery->delay_ns : UINT64_C(1000000);
    }
    delivery->retry_at = vt_ipc_now() + delivery->delay_ns;
    return false;
  }
  if (result != QLINQ_SEND_NO_SUBSCRIBERS) {
    fprintf(stderr, "QLINQ %s send failed for peer %" PRIu32 " (result %d)\n",
            delivery == &peer->state ? vt_net_state_stream.name
                                     : vt_net_catalog_stream.name,
            peer->peer_id, (int)result);
  }
  /* new subscription restarts synchronization from the current view */
  *delivery = (snapshot_delivery){0};
  return false;
}

static bool needs_snapshot(const snapshot_delivery *delivery,
                           uint64_t generation, uint64_t revision) {
  return !delivery->admitted || delivery->generation != generation ||
         delivery->revision != revision;
}

static bool send_snapshot(participant *peer, snapshot_delivery *delivery,
                          uint64_t generation, uint64_t revision,
                          const uint8_t *bytes, size_t length) {
  if (!send_to_peer(peer, delivery, generation, bytes, length)) {
    return false;
  }
  delivery->admitted = true;
  delivery->generation = generation;
  delivery->revision = revision;
  return true;
}

static size_t encode_state(const vt_net_host *host, vt_session_view view,
                           uint8_t *bytes) {
  size_t length = view.app_id ? strlen(view.app_id) : 0;
  if (length > VT_NET_APP_ID_MAX) {
    return 0;
  }
  vt_put16(bytes, VERSION);
  vt_put16(bytes + 2, STATE);
  vt_put64(bytes + 4, view.generation);
  vt_put64(bytes + 12, view.revision);
  bytes[20] = (uint8_t)length;
  for (size_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
    vt_put64(bytes + 21 + i * 8, view.leases[i]);
  }
  size_t size = STATE_PREFIX + length;
  if (length) {
    memcpy(bytes + STATE_PREFIX, view.app_id, length);
    size += vt_encode_session_manifest(bytes + size, view.manifest);
    const char *profile = view.manifest->profile;
    if ((!profile || !*profile) && host && host->invites &&
        host->invites->app_profile) {
      profile = host->invites->app_profile(host->invites->profile_context,
                                           view.app_id);
    }
    size_t plen = profile ? strlen(profile) : 0;
    if (plen && plen < VT_PROFILE_MAX) {
      bytes[size++] = (uint8_t)plen;
      memcpy(bytes + size, profile, plen);
      size += plen;
    }
  }
  return size;
}

static size_t encode_roster(vt_net_host *host, uint8_t *bytes) {
  vt_net_roster roster;
  build_roster(host, &roster, NULL);
  vt_put16(bytes, VERSION);
  vt_put16(bytes + 2, ROSTER);
  bytes[4] = (uint8_t)roster.count;
  size_t offset = 5;
  for (size_t i = 0; i < roster.count; i++) {
    const vt_net_participant *entry = &roster.entries[i];
    vt_put32(bytes + offset, entry->member_id);
    uint8_t flags =
        (uint8_t)((entry->online ? 1u : 0u) | (entry->player ? 2u : 0u) |
                  (entry->observer ? 4u : 0u));
    bytes[offset + 4] = flags;
    bytes[offset + 5] = entry->seat;
    uint16_t rtt =
        entry->rtt_ms < 0
            ? UINT16_MAX
            : (uint16_t)(entry->rtt_ms > 65534 ? 65534 : entry->rtt_ms);
    vt_put16(bytes + offset + 6, rtt);
    size_t name_len = strlen(entry->nickname);
    if (name_len > VT_NET_NICK_MAX) {
      name_len = VT_NET_NICK_MAX;
    }
    bytes[offset + 8] = (uint8_t)name_len;
    offset += 9;
    if (name_len) {
      memcpy(bytes + offset, entry->nickname, name_len);
      offset += name_len;
    }
  }
  return offset;
}

static bool send_welcome(vt_net_host *host, participant *peer,
                         uint64_t generation) {
  const vt_membership *member =
      host->invites ? vt_invites_member(host->invites, peer->peer_id) : NULL;
  uint32_t member_id = member ? member->id : peer->peer_id;
  bool player = membership_can_play(host, peer->peer_id);
  uint8_t bytes[VT_NET_WELCOME_SIZE];
  vt_put16(bytes, VERSION);
  vt_put16(bytes + 2, WELCOME);
  vt_put64(bytes + 4, peer->participant);
  vt_put32(bytes + 12, member_id);
  bool host_opus = vt_opus_available() && !host->codecs_explicit_off;
  bytes[16] = (uint8_t)((player ? 1u : 0u) | (host->invites ? 2u : 0u) |
                        (host_opus ? 4u : 0u));
  return send_to_peer(peer, &peer->state, generation, bytes, sizeof(bytes));
}

static bool send_decision(participant *peer, uint64_t generation) {
  const vt_net_decision *decision = &peer->decision;
  uint8_t bytes[VT_NET_DECISION_SIZE];
  vt_put16(bytes, VERSION);
  vt_put16(bytes + 2, DECISION);
  vt_put64(bytes + 4, decision->participant);
  vt_put64(bytes + 12, decision->id);
  vt_net_put_grant(bytes + 20, &decision->grant);
  vt_put32(bytes + 40, (uint32_t)decision->accepted);
  return send_to_peer(peer, &peer->state, generation, bytes, sizeof(bytes));
}

static void fill_media_offer(vt_stream_offer *offer,
                             const vt_manifest *manifest,
                             const qlinq_stream_config_t *config,
                             const char *codec) {
  bool video = config->content_type == QLINQ_CONTENT_VIDEO;
  offer->type = config->content_type;
  offer->delivery = config->delivery;
  vt_str_copy(offer->name, sizeof(offer->name), config->name);
  vt_str_copy(offer->codec, sizeof(offer->codec), codec);
  vt_str_copy(offer->stream, sizeof(offer->stream),
              video ? "video/main" : "audio/main");
  vt_str_copy(offer->label, sizeof(offer->label),
              video ? "Main display" : "Main audio");
  snprintf(offer->purpose, sizeof(offer->purpose), "%s",
           video ? "display" : "sound");
  vt_str_copy(offer->schema, sizeof(offer->schema),
              video ? "video-v1" : "audio-v1");
  if (video) {
    offer->width = manifest->width;
    offer->height = manifest->height;
  } else {
    offer->sample_rate =
        !strcmp(codec, "opus") ? VT_OPUS_RATE : manifest->audio_rate;
    offer->channels = 2u;
  }
}

static void add_media_offer(vt_stream_catalog *catalog,
                            const vt_manifest *manifest,
                            const qlinq_stream_config_t *config,
                            const char *codec) {
  vt_stream_offer *offer = &catalog->tracks[catalog->count++];
  fill_media_offer(offer, manifest, config, codec);
  offer->binding = catalog->count;
}

static qlinq_stream_t *ensure_passthrough_video(vt_net_host *host, bool hevc) {
  if (!host || !host->listener) {
    return NULL;
  }
  if (!hevc && host->predictive) {
    return host->predictive;
  }
  qlinq_stream_t **slot =
      hevc ? &host->passthrough_hevc : &host->passthrough_h264;
  if (!*slot) {
    qlinq_stream_config_t cfg = hevc ? vt_net_hevc_stream : vt_net_h264_stream;
    if (host->video_repair_policy.present) {
      cfg.repair_policy = host->video_repair_policy;
    }
    cfg.repair_policy.present |= QLINQ_REPAIR_REACTIVE;
    cfg.repair_policy.reactive_repair = true;
    *slot = qlinq_publish(host->listener, &cfg);
  }
#ifdef VT_WITH_CODECS
  if (*slot && !host->opus) {
    host->opus = qlinq_publish(host->listener,
                               host->audio_fec ? &vt_net_protected_audio_stream
                                               : &vt_net_opus_stream);
  }
#endif
  return *slot;
}

static qlinq_stream_t *ensure_predictive_h264(vt_net_host *host) {
  if (!host || !host->listener) {
    return NULL;
  }
  if (!host->predictive) {
    if (host->passthrough_h264) {
      host->predictive = host->passthrough_h264;
    } else {
      qlinq_stream_config_t pred = vt_net_h264_stream;
      if (host->video_repair_policy.present) {
        pred.repair_policy = host->video_repair_policy;
      }
      pred.repair_policy.present |= QLINQ_REPAIR_REACTIVE;
      pred.repair_policy.reactive_repair = true;
      host->predictive = qlinq_publish(host->listener, &pred);
    }
  }
#ifdef VT_WITH_CODECS
  if (host->predictive && !host->opus) {
    host->opus = qlinq_publish(host->listener,
                               host->audio_fec ? &vt_net_protected_audio_stream
                                               : &vt_net_opus_stream);
  }
#endif
  return host->predictive;
}

/* publish only encodings that can produce records for this app */
static bool reset_catalog(vt_net_host *host, vt_session_view view) {
  vt_stream_catalog base = {.generation = view.generation, .revision = 1};
  const vt_manifest *m = view.manifest;
  if (m && m->width && m->height) {
    if (m->encoded_video) {
      bool hevc = m->encoded_format == VT_PIXFMT_HEVC;
      if (ensure_passthrough_video(host, hevc)) {
        add_media_offer(&base, m,
                        hevc ? &vt_net_hevc_stream : &vt_net_h264_stream,
                        hevc ? "hevc" : "h264");
      }
    } else {
      bool added_video = false;
      if (m->width <= VT_VIDEO_PIXELS / m->height) {
        add_media_offer(&base, m, &vt_net_video_stream, "rgb565");
        if (host->compact_video) {
          add_media_offer(&base, m, &vt_net_compact_video_stream, "zstd");
        }
        added_video = true;
      }
      vt_video_codec mode = active_video_codec(host, m);
      if (mode == VT_VIDEO_RAW && host->yuv_h264_gen == view.generation &&
          !host->codecs_explicit_off &&
          vt_predictive_available(VT_VIDEO_H264)) {
        mode = VT_VIDEO_H264;
      }
      if (mode != VT_VIDEO_RAW &&
          vt_predictive_dimensions_supported(mode, m->width, m->height)) {
        if (!host->predictive && mode == VT_VIDEO_H264) {
          (void)ensure_predictive_h264(host);
        }
        if (host->predictive) {
          add_media_offer(&base, m, &vt_net_h264_stream, "h264");
          added_video = true;
        }
      }
      if (!added_video) {
        fprintf(stderr,
                "app %ux%u exceeds raw video limit and H.264 encoding is "
                "unavailable%s; no video track published\n",
                m->width, m->height,
                host->codecs_explicit_off ? " (VULTITAP_CODECS=0)" : "");
      }
    }
  }
  if (m && m->audio_rate && m->audio_rate <= 192000) {
    add_media_offer(&base, m, &vt_net_audio_stream, "pcm16");
    if (host->opus && m->audio_rate >= 8000 && m->audio_rate <= 192000) {
      add_media_offer(&base, m,
                      host->audio_fec ? &vt_net_protected_audio_stream
                                      : &vt_net_opus_stream,
                      "opus");
    }
  }
  return vt_outputs_net_reset(host->outputs, &base);
}

static void note_media_tx(vt_net_host *, size_t, bool, uint64_t);
static bool publish_control(vt_net_host *host, vt_session_view view) {
  close_displaced_peers(host);
  const vt_stream_catalog *catalog = NULL;
  if (host->rate_generation != view.generation) {
    host->rate_generation = view.generation;
    host->rate_window_start_ns = host->rate_frames = host->rate_bytes = 0;
    host->rate_last_video_sequence = 0;
    host->measured_fps = host->measured_bps = 0;
    host->adapt_eval_at_ns = 0;
    host->adapt_bad_streak = host->adapt_good_streak = 0;
    for (size_t i = 0; i < host->peer_count; i++) {
      host->peers[i].has_quality = false;
      host->peers[i].quality_at_ns = 0;
    }
  }
  if (host->outputs && view.switching) {
    /* leave catalog revision 1 for the new app, even if opening is slow */
    vt_outputs_net_clear(host->outputs);
    host->synced_inputs_gen = 0;
    host->synced_inputs_rev = 0;
  } else if (host->outputs) {
    catalog = vt_outputs_net_catalog(host->outputs);
    if ((!catalog->revision || catalog->generation != view.generation) &&
        !reset_catalog(host, view)) {
      return false;
    }
    if (view.streams &&
        !vt_outputs_net_update(host->outputs, view.streams, view.generation)) {
      return false;
    }
    catalog = vt_outputs_net_catalog(host->outputs);
    if (catalog && (host->synced_inputs_gen != catalog->generation ||
                    host->synced_inputs_rev != catalog->revision)) {
      vt_session_sync_inputs(host->session, catalog->inputs,
                             catalog->input_count, on_input_grant_revoked,
                             host);
      host->synced_inputs_gen = catalog->generation;
      host->synced_inputs_rev = catalog->revision;
    }
  }

  uint64_t native_bytes = 0, native_frames = 0;
  vt_outputs_net_take_stats(host->outputs, &native_bytes, &native_frames);
  host->rate_frames += native_frames;
  if (native_bytes)
    note_media_tx(host, native_bytes, false, vt_ipc_now());
  /* encode each shared snapshot at most once; retries pick up newer revisions
   */
  uint8_t state[STATE_PREFIX + VT_NET_APP_ID_MAX + VT_SESSION_MANIFEST_MAX + 1 +
                VT_PROFILE_MAX];
  uint8_t roster[5 + VT_NET_ROSTER_MAX * (9 + VT_NET_NICK_MAX)];
  size_t state_size = 0, roster_size = 0;
  uint64_t now = vt_ipc_now();
  /* refresh idle snapshot during long core loads to keep transport alive;
   * session revision only changes on a real state change */
  bool refresh = view.switching && now >= host->switch_heartbeat;
  if (refresh)
    host->switch_heartbeat = now + UINT64_C(1000000000);
  else if (!view.switching)
    host->switch_heartbeat = 0;
  for (size_t i = 0; i < host->peer_count; i++) {
    participant *peer = &host->peers[i];
    if (view.switching)
      peer->catalog.retry_at = peer->catalog.delay_ns = 0;
    if (refresh)
      peer->state.admitted = false;
    if (catalog && peer->catalog.stream && peer->catalog.retry_at <= now &&
        needs_snapshot(&peer->catalog, catalog->generation,
                       catalog->revision)) {
      size_t length;
      const uint8_t *encoded = vt_outputs_net_bytes(host->outputs, &length);
      send_snapshot(peer, &peer->catalog, catalog->generation,
                    catalog->revision, encoded, length);
    }
    peer->roster_pending |= host->roster_pending;
    if (!peer->state.stream || peer->state.retry_at > now) {
      continue;
    }
    if (needs_snapshot(&peer->state, view.generation, view.revision)) {
      if (!state_size) {
        state_size = encode_state(host, view, state);
        if (!state_size) {
          return false;
        }
      }
      if (state_size > peer->record_limit) {
        /* this revision cannot fit; a later app may fit on the same stream */
        peer->state.retry_at = peer->state.delay_ns = 0;
        continue;
      }
      if (!send_snapshot(peer, &peer->state, view.generation, view.revision,
                         state, state_size)) {
        continue;
      }
    }
    if (peer->roster_pending) {
      if (!roster_size) {
        roster_size = encode_roster(host, roster);
      }
      /* legacy peer may fit state and decisions but not a large roster */
      if (roster_size <= peer->record_limit &&
          !send_to_peer(peer, &peer->state, view.generation, roster,
                        roster_size)) {
        continue;
      }
      peer->roster_pending = false;
    }
    if (peer->welcome_pending) {
      if (!send_welcome(host, peer, view.generation)) {
        continue;
      }
      peer->welcome_pending = false;
    }
    /* keep seat decision ordered behind its own session snapshot */
    if (peer->pending) {
      if (!send_decision(peer, view.generation)) {
        continue;
      }
      peer->pending = false;
    }
    flush_peer_private(peer);
  }
  host->roster_pending = false;
  poll_transfer(host);
  flush_admin_replies(host, now);
  return true;
}

static bool has_subscribers(qlinq_stream_t *stream) {
  qlinq_stream_stats_t stats;
  return stream && qlinq_stream_get_stats(stream, &stats) && stats.subscribers;
}

static qlinq_send_result_t send_pcm(qlinq_stream_t *stream,
                                    const uint8_t *bytes, size_t length,
                                    uint64_t sequence, uint64_t generation) {
  qlinq_record_t record = {
      .sequence = sequence,
      .group_id = generation,
      .data = bytes,
      .size = length,
      .keyframe = true,
      .priority = VT_NET_PRIO_HIGH,
  };
  return qlinq_stream_send_independent(stream, &record);
}

static qlinq_send_result_t send_video(qlinq_stream_t *stream,
                                      qlinq_record_t record,
                                      uint64_t expires_ns,
                                      vt_track_send_stats *stats) {
  uint64_t now = vt_ipc_now();
  if (expires_ns <= now || expires_ns - now < 1000) {
    return QLINQ_SEND_WOULD_BLOCK;
  }
  record.deadline_mode = QLINQ_DEADLINE_FINITE;
  record.deadline_budget_us = (expires_ns - now) / 1000;
  qlinq_send_result_t result = qlinq_stream_send(stream, &record);
  vt_track_note_send(stats, result);
  return result;
}

static bool media_send_valid(qlinq_send_result_t result) {
  return result != QLINQ_SEND_INVALID && result != QLINQ_SEND_FAILED;
}

static bool encode_predictive(vt_net_host *host, const video_job *job,
                              encoded_video *frame) {
  if (!job->predictive_binding) {
    return false;
  }
  if (host->predictive_generation != job->generation ||
      host->predictive_fps != job->fps ||
      host->predictive_capture_floor != job->capture_floor) {
    vt_predictive_close(&host->predictive_encoder);
    host->predictive_generation = job->generation;
    host->predictive_fps = job->fps;
    host->predictive_capture_floor = job->capture_floor;
    host->last_predictive_key = 0;
  }
  const vt_video *video = &job->picture.frame;
  vt_stream_sample_meta meta = {
      .has_frame_index = true,
      .frame_index = video->index,
      .has_dims = video->width != job->predictive_catalog_width ||
                  video->height != job->predictive_catalog_height,
      .width = video->width,
      .height = video->height,
      .echo_count = video->echo_count,
      .echoes = video->echoes,
  };
  size_t hdr_len = vt_stream_sample_header_size(&meta);
  if (hdr_len >= sizeof(frame->predictive)) {
    return false;
  }
  bool key = false;
  bool force = (!host->last_predictive_key ||
                frame->encode_start_ns - host->last_predictive_key >=
                    keyframe_interval_ns) &&
               atomic_exchange(&host->force_key, false);
  bool skipped = false;
  size_t length = vt_predictive_encode_ex(
      &host->predictive_encoder, job->codec_mode, video, job->fps,
      job->bitrate_kbps, force, frame->predictive + hdr_len,
      sizeof(frame->predictive) - hdr_len, &key, &skipped);
  if (!length) {
    if (force) {
      atomic_store(&host->force_key, true);
    }
    return skipped;
  }
  if (force && !key) {
    /* hardware may defer a force request (notably during venus startup);
     * a successful delta does not satisfy a subscriber waiting for an IDR */
    atomic_store(&host->force_key, true);
  }
  if (key) {
    host->last_predictive_key = frame->encode_start_ns;
  }
  meta.keyframe = key;
  frame->keyframe = key;
  /* a completed access unit can be replaced before publishing; keep that gap
   * visible */
  frame->predictive_sequence = ++host->predictive_sequence;
  if (!vt_stream_sample_write_header(
          frame->predictive, sizeof(frame->predictive), job->generation,
          job->predictive_binding, frame->predictive_sequence, video->pts_ns,
          &meta)) {
    return false;
  }
  frame->predictive_size = hdr_len + length;
  return true;
}

static bool encode_video(void *opaque, const void *input, void *output) {
  vt_net_host *host = opaque;
  const video_job *job = input;
  encoded_video *frame = output;
  frame->generation = job->generation;
  frame->raw_binding = job->raw_binding;
  frame->compact_binding = job->compact_binding;
  frame->predictive_binding = job->predictive_binding;
  frame->frame = job->picture.frame.index;
  frame->captured_ns = job->picture.frame.captured_ns;
  frame->queued_ns = job->queued_ns;
  frame->encode_start_ns = vt_ipc_now();
  frame->keyframe = false;
  frame->video_sequence = 0;
  frame->raw_size = frame->compressed_size = frame->predictive_size = 0;
  if (frame->encode_start_ns >= frame->captured_ns + host->video_budget_ns) {
    frame->encode_end_ns = frame->encode_start_ns;
    return true;
  }
  if (job->predictive && !encode_predictive(host, job, frame)) {
    /* treat transient predictive encode failure as skipped frame */
    atomic_store(&host->force_key, true);
    frame->predictive_size = 0;
  }
  if (!job->raw && !job->compact) {
    frame->encode_end_ns = vt_ipc_now();
    return true;
  }
  const vt_video *video = &job->picture.frame;
  vt_stream_sample_meta meta = {
      .keyframe = true,
      .has_frame_index = true,
      .frame_index = video->index,
      /* raw and compact bindings can have different catalog dimensions */
      .has_dims = true,
      .width = video->width,
      .height = video->height,
      .echo_count = video->echo_count,
      .echoes = video->echoes,
  };
  size_t hdr_len = vt_stream_sample_header_size(&meta);
  size_t pixel_bytes = (size_t)video->width * video->height * 2u;
  if (hdr_len + pixel_bytes > sizeof(frame->raw)) {
    return false;
  }
  /* pack big-endian RGB565 pixels once for raw and/or compact emission */
  uint8_t *dst_pixels = frame->raw + hdr_len;
  size_t out_pos = 0;
  if (video->format == VT_PIXFMT_YUV420P) {
    for (uint32_t y = 0; y < video->height; y++) {
      const uint8_t *yp = video->planes[0] + (size_t)y * video->plane_pitch[0];
      const uint8_t *up =
          video->planes[1] + (size_t)(y / 2u) * video->plane_pitch[1];
      const uint8_t *vp =
          video->planes[2] + (size_t)(y / 2u) * video->plane_pitch[2];
      for (uint32_t x = 0; x < video->width; x++) {
        int c = (int)yp[x] - 16;
        int d = (int)up[x / 2u] - 128;
        int e = (int)vp[x / 2u] - 128;
        if (c < 0) {
          c = 0;
        }
        int r = (298 * c + 409 * e + 128) >> 8;
        int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
        int b = (298 * c + 516 * d + 128) >> 8;
        r = r < 0 ? 0 : (r > 255 ? 255 : r);
        g = g < 0 ? 0 : (g > 255 ? 255 : g);
        b = b < 0 ? 0 : (b > 255 ? 255 : b);
        uint16_t rgb565 =
            (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        vt_put16(dst_pixels + out_pos, rgb565);
        out_pos += 2u;
      }
    }
  } else {
    size_t row_words = video->pitch_bytes / sizeof(*video->pixels);
    for (uint32_t y = 0; y < video->height; y++) {
      const uint16_t *row = video->pixels + (size_t)y * row_words;
      for (uint32_t x = 0; x < video->width; x++) {
        vt_put16(dst_pixels + out_pos, row[x]);
        out_pos += 2u;
      }
    }
  }
  uint64_t seq = ++host->video_sequence;
  frame->video_sequence = seq;
  if (job->raw && job->raw_binding) {
    if (!vt_stream_sample_write_header(frame->raw, sizeof(frame->raw),
                                       job->generation, job->raw_binding, seq,
                                       video->pts_ns, &meta)) {
      return false;
    }
    frame->raw_size = hdr_len + pixel_bytes;
  }
  if (job->compact && job->compact_binding) {
    size_t zsize = 0;
    if (pixel_bytes > 1u) {
      zsize = vt_compact_encode(&host->compressor, frame->compressed + hdr_len,
                                pixel_bytes - 1u, dst_pixels, pixel_bytes);
    }
    vt_stream_sample_meta cmeta = meta;
    if (zsize && zsize < pixel_bytes) {
      if (!vt_stream_sample_write_header(frame->compressed, VIDEO_RECORD_MAX,
                                         job->generation, job->compact_binding,
                                         seq, video->pts_ns, &cmeta)) {
        return false;
      }
      frame->compressed_size = hdr_len + zsize;
    } else {
      cmeta.raw_fallback = true;
      if (!vt_stream_sample_write_header(frame->compressed, VIDEO_RECORD_MAX,
                                         job->generation, job->compact_binding,
                                         seq, video->pts_ns, &cmeta)) {
        return false;
      }
      memcpy(frame->compressed + hdr_len, dst_pixels, pixel_bytes);
      frame->compressed_size = hdr_len + pixel_bytes;
    }
  }
  frame->encode_end_ns = vt_ipc_now();
  return true;
}

void vt_net_host_set_trace(vt_net_host *host, FILE *trace) {
  host->trace = trace;
}

void vt_net_host_set_video_fps(vt_net_host *host, unsigned fps) {
  if (!host) {
    return;
  }
  host->base_video_fps = fps;
  if (host->adapt_enabled && host->adapt_level) {
    apply_adaptation_level(host);
  } else {
    host->video_fps = fps;
    host->video_interval = fps ? UINT64_C(1000000000) / fps : 0;
    host->video_due = 0;
  }
}

void vt_net_host_set_adapt(vt_net_host *host, bool enabled) {
  if (!host) {
    return;
  }
  host->adapt_enabled = enabled;
  if (!enabled) {
    host->adapt_level = 0;
    host->adapt_bad_streak = host->adapt_good_streak = 0;
    apply_adaptation_level(host);
  }
}

static void clear_passthrough_pending(vt_net_host *host) {
  host->passthrough_pending = false;
  host->passthrough_retry_at = 0;
}

void vt_net_host_checkpoint_loaded(vt_net_host *host, uint64_t floor_ns) {
  host->capture_floor =
      floor_ns > host->capture_floor ? floor_ns : host->capture_floor + 1;
  host->video_due = 0;
  host->passthrough_input_more = false;
  if (host->passthrough_pending &&
      host->passthrough_pending_captured_ns < host->capture_floor) {
    clear_passthrough_pending(host);
  }
  /* every restore switches reference history; gate deltas until a fresh IDR */
  host->passthrough_drop_until_key = true;
  host->passthrough_drop_has_index = false;
  host->app_keyframe_pending = true;
  vt_opus_close(&host->opus_encoder);
}

bool vt_net_host_video_pending(vt_net_host *host) {
  return (host->video_sending && !host->video_retry_at) ||
         (host->passthrough_pending && !host->passthrough_retry_at) ||
         vt_frame_worker_busy(host->encoder);
}

static void flush_passthrough_pending(vt_net_host *host, uint64_t generation) {
  if (!host->passthrough_pending) {
    return;
  }
  if (host->passthrough_pending_gen != generation) {
    clear_passthrough_pending(host);
    return;
  }
  uint64_t now = vt_ipc_now();
  qlinq_stream_t *pub =
      ensure_passthrough_video(host, host->passthrough_pending_hevc);
  if (!pub || !has_subscribers(pub)) {
    clear_passthrough_pending(host);
    return;
  }
  /* the encoder runs first on every host wake and has its own retry timer */
  uint64_t expires_ns =
      host->passthrough_pending_captured_ns + host->video_budget_ns;
  if (now < host->passthrough_retry_at && now + 1000 <= expires_ns) {
    return;
  }
  qlinq_record_t record = {
      .sequence = host->passthrough_pending_seq,
      .group_id = VT_NET_VIDEO_FRAMED | generation,
      .data = host->passthrough_buf,
      .size = host->passthrough_pending_size,
      .keyframe = host->passthrough_pending_key,
      .priority = (host->passthrough_pending_key ? VT_NET_PRIO_HIGH
                                                 : VT_NET_PRIO_DELTA) |
                  (host->passthrough_pending_first ? VT_NET_VIDEO_FIRST : 0),
  };
  vt_track_send_stats *stats = vt_outputs_net_media_stats(
      host->outputs, host->passthrough_pending_hevc ? &vt_net_hevc_stream
                                                    : &vt_net_h264_stream);
  qlinq_send_result_t res = send_video(pub, record, expires_ns, stats);
  if (res == QLINQ_SEND_SENT || res == QLINQ_SEND_BUFFERED ||
      res == QLINQ_SEND_PARTIAL) {
    note_media_tx(host, host->passthrough_pending_size,
                  !host->passthrough_pending_slice_more, now);
    clear_passthrough_pending(host);
    return;
  }
  now = vt_ipc_now();
  if (res == QLINQ_SEND_WOULD_BLOCK && now + 1000 <= expires_ns) {
    uint64_t retry = now + UINT64_C(1000000);
    host->passthrough_retry_at = retry < expires_ns ? retry : expires_ns;
    return;
  }
  clear_passthrough_pending(host);
  bool expired = res == QLINQ_SEND_WOULD_BLOCK;
  if (stats && expired) {
    stats->expired++;
  }
  if (expired) {
    host->video_deadline_skips++;
  }
  if (res != QLINQ_SEND_NO_SUBSCRIBERS) {
    host->passthrough_drop_until_key = true;
    host->passthrough_drop_has_index = true;
    host->passthrough_drop_index = host->passthrough_pending_index;
    host->app_keyframe_pending = true;
  }
}

static bool send_passthrough_video(vt_net_host *host, const vt_video *video,
                                   uint64_t generation) {
  if (!video->encoded || !video->encoded_size ||
      video->encoded_size > VT_VIDEO_ENCODED_MAX ||
      video->echo_count > VT_MAX_ENDPOINTS) {
    return false;
  }
  bool hevc = video->format == VT_PIXFMT_HEVC;
  qlinq_stream_t *pub = ensure_passthrough_video(host, hevc);
  if (host->video_generation != generation) {
    host->video_generation = generation;
    host->passthrough_input_more = false;
    host->passthrough_drop_until_key = false;
    host->passthrough_drop_has_index = false;
    clear_passthrough_pending(host);
  }
  bool first = !host->passthrough_input_more ||
               host->passthrough_input_index != video->index ||
               host->passthrough_input_pts != video->pts_ns;
  host->passthrough_input_more = video->slice_more;
  host->passthrough_input_index = video->index;
  host->passthrough_input_pts = video->pts_ns;
  uint64_t input_sequence = ++host->predictive_sequence;
  if (!pub || !has_subscribers(pub))
    return true;
  if (host->passthrough_drop_until_key) {
    if (!video->keyframe || !first ||
        (host->passthrough_drop_has_index &&
         video->index == host->passthrough_drop_index)) {
      return true;
    }
    host->passthrough_drop_until_key = false;
    host->passthrough_drop_has_index = false;
  }
  const vt_stream_offer *offer = vt_outputs_net_media_offer(
      host->outputs, hevc ? &vt_net_hevc_stream : &vt_net_h264_stream);
  if (!offer || !offer->binding) {
    return true;
  }
  if (!host->passthrough_buf) {
    host->passthrough_buf = malloc(VIDEO_RECORD_MAX);
    if (!host->passthrough_buf) {
      return false;
    }
  }
  vt_stream_sample_meta meta = {
      .keyframe = video->keyframe,
      .slice_more = video->slice_more,
      .has_frame_index = true,
      .frame_index = video->index,
      .has_dims =
          video->width != offer->width || video->height != offer->height,
      .width = video->width,
      .height = video->height,
      .echo_count = video->echo_count,
      .echoes = video->echoes,
  };
  size_t hdr_len = vt_stream_sample_header_size(&meta);
  size_t total = hdr_len + video->encoded_size;
  if (total > VIDEO_RECORD_MAX) {
    return false;
  }
  uint8_t *bytes = host->passthrough_buf;
  if (!vt_stream_sample_write_header(bytes, VIDEO_RECORD_MAX, generation,
                                     offer->binding, input_sequence,
                                     video->pts_ns, &meta)) {
    return false;
  }
  memcpy(bytes + hdr_len, video->encoded, video->encoded_size);
  host->passthrough_pending = true;
  host->passthrough_pending_hevc = hevc;
  host->passthrough_pending_key = video->keyframe;
  host->passthrough_pending_slice_more = video->slice_more;
  host->passthrough_pending_first = first;
  host->passthrough_pending_size = total;
  host->passthrough_pending_seq = input_sequence;
  host->passthrough_pending_gen = generation;
  host->passthrough_pending_index = video->index;
  host->passthrough_pending_captured_ns =
      video->captured_ns ? video->captured_ns : vt_ipc_now();
  flush_passthrough_pending(host, generation);
  return true;
}

static bool queue_video(vt_net_host *host, const vt_video *video,
                        uint64_t generation) {
  if (!video || !video->width || !video->height ||
      video->width > VT_VIDEO_MAX_WIDTH ||
      video->height > VT_VIDEO_MAX_HEIGHT ||
      video->width > VT_VIDEO_MAX_PIXELS / video->height) {
    return false;
  }
  if (video->captured_ns < host->capture_floor) {
    return true;
  }
  if (video->format == VT_PIXFMT_H264 || video->format == VT_PIXFMT_HEVC) {
    return send_passthrough_video(host, video, generation);
  }
  bool is_yuv = video->format == VT_PIXFMT_YUV420P;
  vt_session_view view = vt_session_status(host->session);
  const vt_manifest *manifest = view.manifest;
  vt_video_codec mode = active_video_codec(host, manifest);
  if (mode == VT_VIDEO_RAW && !host->codecs_explicit_off &&
      (is_yuv || host->yuv_h264_gen == generation ||
       video->width > VT_VIDEO_PIXELS / video->height) &&
      vt_predictive_available(VT_VIDEO_H264) &&
      vt_predictive_dimensions_supported(VT_VIDEO_H264, video->width,
                                         video->height)) {
    mode = VT_VIDEO_H264;
  }
  if (!vt_predictive_dimensions_supported(VT_VIDEO_H264, video->width,
                                          video->height) &&
      vt_outputs_net_media_offer(host->outputs, &vt_net_h264_stream)) {
    if (!vt_outputs_net_remove_media(host->outputs, &vt_net_h264_stream)) {
      return false;
    }
    host->predictive_pending.size = 0;
    host->predictive_next.size = 0;
    host->predictive_chain_broken = false;
  }
  if (mode != VT_VIDEO_RAW &&
      vt_predictive_dimensions_supported(mode, video->width, video->height) &&
      !vt_outputs_net_media_offer(host->outputs, &vt_net_h264_stream) &&
      ensure_predictive_h264(host)) {
    vt_stream_offer addition = {0};
    fill_media_offer(&addition, manifest, &vt_net_h264_stream, "h264");
    addition.width = video->width;
    addition.height = video->height;
    if (vt_outputs_net_add_media(host->outputs, view.streams, &addition))
      host->yuv_h264_gen = generation;
  }
  bool fits_raw = video->width <= VT_VIDEO_PIXELS / video->height;
  if (fits_raw) {
    if (!vt_outputs_net_media_offer(host->outputs, &vt_net_video_stream)) {
      vt_stream_offer addition = {0};
      fill_media_offer(&addition, manifest, &vt_net_video_stream, "rgb565");
      addition.width = video->width;
      addition.height = video->height;
      (void)vt_outputs_net_add_media(host->outputs, view.streams, &addition);
    }
    if (host->compact_video &&
        !vt_outputs_net_media_offer(host->outputs,
                                    &vt_net_compact_video_stream)) {
      vt_stream_offer addition = {0};
      fill_media_offer(&addition, manifest, &vt_net_compact_video_stream,
                       "zstd");
      addition.width = video->width;
      addition.height = video->height;
      (void)vt_outputs_net_add_media(host->outputs, view.streams, &addition);
    }
  } else {
    /* withdraw unusable raw/compact offers so raw-first clients switch to
     * H.264 instead of stalling on silent tracks */
    if (vt_outputs_net_media_offer(host->outputs, &vt_net_video_stream)) {
      if (!vt_outputs_net_remove_media(host->outputs, &vt_net_video_stream)) {
        return false;
      }
      host->raw_pending[0].size = 0;
      host->raw_next[0].size = 0;
    }
    if (vt_outputs_net_media_offer(host->outputs,
                                   &vt_net_compact_video_stream)) {
      if (!vt_outputs_net_remove_media(host->outputs,
                                       &vt_net_compact_video_stream)) {
        return false;
      }
      host->raw_pending[1].size = 0;
      host->raw_next[1].size = 0;
    }
  }
  const vt_stream_offer *raw_offer =
      vt_outputs_net_media_offer(host->outputs, &vt_net_video_stream);
  const vt_stream_offer *compact_offer =
      vt_outputs_net_media_offer(host->outputs, &vt_net_compact_video_stream);
  const vt_stream_offer *pred_offer =
      vt_outputs_net_media_offer(host->outputs, &vt_net_h264_stream);
  bool compact =
      fits_raw && compact_offer && has_subscribers(host->compact_video);
  bool raw = fits_raw && raw_offer && has_subscribers(host->video);
  bool predictive =
      mode != VT_VIDEO_RAW && pred_offer && has_subscribers(host->predictive) &&
      vt_predictive_dimensions_supported(mode, video->width, video->height);
  if (!raw && !compact && !predictive) {
    return true;
  }
  uint64_t now = vt_ipc_now();
  if (now >= video->captured_ns + host->video_budget_ns) {
    host->video_deadline_skips++;
    return true;
  }
  if (host->video_generation != generation || !host->video_due) {
    host->video_generation = generation;
    host->video_due = now;
  }
  if (now < host->video_due) {
    host->capped_frames++;
    return true;
  }
  host->video_due += host->video_interval;
  if (host->video_due < now) {
    host->video_due = now + host->video_interval;
  }
  size_t need = (size_t)video->width * video->height;
  video_job *job = vt_frame_worker_input(host->encoder);
  if (!vt_picture_copy(&job->picture, video)) {
    vt_frame_worker_cancel(host->encoder);
    return false;
  }
  job->generation = generation;
  job->queued_ns = vt_ipc_now();
  job->capture_floor = host->capture_floor;
  job->raw_binding = raw_offer ? raw_offer->binding : 0;
  job->compact_binding = compact_offer ? compact_offer->binding : 0;
  job->predictive_binding = pred_offer ? pred_offer->binding : 0;
  job->predictive_catalog_width = pred_offer ? pred_offer->width : video->width;
  job->predictive_catalog_height =
      pred_offer ? pred_offer->height : video->height;
  job->raw = raw;
  job->compact = compact;
  job->predictive = predictive;
  job->codec_mode = mode;
  job->fps =
      manifest && manifest->ticks_per_second ? manifest->ticks_per_second : 60;
  if (host->video_fps && host->video_fps < job->fps) {
    job->fps = host->video_fps;
  }
  unsigned bitrate_kbps = host->h264_bitrate_kbps;
  if (!host->explicit_h264_bitrate && host->base_h264_bitrate_kbps &&
      need > 640u * 360u) {
    unsigned res_base =
        default_resolution_bitrate_kbps(need, host->base_h264_bitrate_kbps);
    bitrate_kbps = (unsigned)(((uint64_t)res_base * host->h264_bitrate_kbps) /
                              host->base_h264_bitrate_kbps);
    if (bitrate_kbps < 300u) {
      bitrate_kbps = 300u;
    }
  }
  job->bitrate_kbps = bitrate_kbps;
  vt_frame_worker_submit(host->encoder);
  return true;
}

static void trace_video(const vt_net_host *host, const encoded_video *frame,
                        uint64_t sequence, qlinq_send_result_t raw,
                        qlinq_send_result_t compact,
                        qlinq_send_result_t predictive) {
  if (!host->trace) {
    return;
  }
  vt_frame_worker_stats worker = vt_frame_worker_get_stats(host->encoder);
  vt_app_thread_stats app = vt_session_app_stats(host->session);
  qlinq_endpoint_stats_t transport = {0};
  qlinq_endpoint_get_stats(host->listener, &transport);
  size_t compact_bytes = compact == QLINQ_SEND_NO_SUBSCRIBERS ? 0
                         : frame->compressed_size ? frame->compressed_size
                                                  : frame->raw_size;
  fprintf(host->trace,
          "{\"event\":\"video_tx\",\"generation\":%" PRIu64
          ",\"frame\":%" PRIu64 ",\"sequence\":%" PRIu64
          ",\"capture_ns\":%" PRIu64 ",\"queued_ns\":%" PRIu64
          ",\"encode_start_ns\":%" PRIu64 ",\"encode_end_ns\":%" PRIu64
          ",\"publish_ns\":%" PRIu64 ",\"raw_bytes\":%zu,\"compact_bytes\":%zu,"
          "\"raw_send\":%d,\"compact_send\":%d"
          ",\"h264_sequence\":%" PRIu64
          ",\"h264_bytes\":%zu,\"h264_send\":%d,\"keyframe\":%s"
          ",\"cap_skips\":%" PRIu64 ",\"audio_video_skips\":%" PRIu64
          ",\"video_deadline_skips\":%" PRIu64 ",\"source_replaced\":%" PRIu64
          ",\"encoder_input_replaced\":%" PRIu64
          ",\"encoder_output_replaced\":%" PRIu64 ",\"app_steps\":%" PRIu64
          ",\"app_step_ns\":%" PRIu64 ",\"app_late_max_ns\":%" PRIu64
          ",\"input_dropped\":%" PRIu64 ",\"audio_dropped\":%" PRIu64
          ",\"audio_blocks\":%" PRIu64 ",\"audio_payload_bytes\":%" PRIu64
          ",\"audio_backpressure\":%" PRIu64
          ",\"qlinq_expired_before_wire\":%" PRIu64
          ",\"qlinq_proactive_source_bytes\":%" PRIu64
          ",\"qlinq_proactive_parity_bytes\":%" PRIu64
          ",\"qlinq_group_packets_sent\":%" PRIu64
          ",\"qlinq_group_native_packets_sent\":%" PRIu64
          ",\"qlinq_group_fallbacks\":%" PRIu64
          ",\"qlinq_group_rekeys\":%" PRIu64 ",\"qlinq_active_group_flows\":%zu"
          ",\"qlinq_active_group_members\":%zu"
          ",\"qlinq_udp_bytes_sent\":%" PRIu64 "}\n",
          frame->generation, frame->frame, sequence, frame->captured_ns,
          frame->queued_ns, frame->encode_start_ns, frame->encode_end_ns,
          vt_ipc_now(), frame->raw_size, compact_bytes, raw, compact,
          frame->predictive_size ? frame->predictive_sequence : 0,
          frame->predictive_size, predictive,
          frame->predictive_size && frame->keyframe ? "true" : "false",
          host->capped_frames, UINT64_C(0), host->video_deadline_skips,
          app.video_replaced, worker.input_replaced, worker.output_replaced,
          app.steps, app.step_ns, app.late_ns_max, app.input_dropped,
          app.audio_dropped, host->audio_blocks, host->audio_payload_bytes,
          host->audio_backpressure, transport.publish_expired_before_wire,
          transport.proactive_source_bytes_sent,
          transport.proactive_parity_bytes_sent, transport.group_packets_sent,
          transport.group_native_packets_sent, transport.group_fallbacks,
          transport.group_rekeys, transport.active_group_flows,
          transport.active_group_members, transport.udp_bytes_sent);
}

static void note_media_tx(vt_net_host *host, size_t bytes, bool is_video,
                          uint64_t now) {
  if (!host->rate_window_start_ns) {
    host->rate_window_start_ns = now;
  }
  host->rate_bytes += bytes;
  if (is_video) {
    host->rate_frames++;
  }
  uint64_t elapsed = now - host->rate_window_start_ns;
  if (elapsed >= UINT64_C(1000000000)) {
    double secs = (double)elapsed / 1000000000.0;
    host->measured_fps = (double)host->rate_frames / secs;
    host->measured_bps = ((double)host->rate_bytes * 8.0) / secs;
    host->rate_window_start_ns = now;
    host->rate_frames = 0;
    host->rate_bytes = 0;
  }
}

/* the same picture can finish on several tracks in different service cycles;
 * predictive-only pictures have no raw sequence and finish just once */
static void note_video_tx(vt_net_host *host, size_t bytes, uint64_t sequence,
                          uint64_t now) {
  bool fresh = !sequence || sequence > host->rate_last_video_sequence;
  if (sequence && fresh)
    host->rate_last_video_sequence = sequence;
  note_media_tx(host, bytes, fresh, now);
}

static void note_abandoned_video(vt_track_send_stats *stats,
                                 qlinq_send_result_t result, bool expired) {
  if (stats && result == QLINQ_SEND_WOULD_BLOCK) {
    if (expired)
      stats->expired++;
    else
      stats->replaced++;
  }
}

static void trace_video_retry(const vt_net_host *host, uint64_t generation,
                              const char *track, uint64_t sequence,
                              size_t bytes, qlinq_send_result_t result,
                              uint64_t now) {
  if (!host->trace) {
    return;
  }
  fprintf(host->trace,
          "{\"event\":\"video_retry_tx\",\"generation\":%" PRIu64
          ",\"track\":\"%s\",\"sequence\":%" PRIu64
          ",\"bytes\":%zu,\"send\":%d,\"publish_ns\":%" PRIu64 "}\n",
          generation, track, sequence, bytes, (int)result, now);
}

static bool raw_binding_current(const vt_net_host *host, size_t track_idx,
                                uint64_t binding) {
  if (!binding) {
    return true;
  }
  const vt_stream_offer *offer = vt_outputs_net_media_offer(
      host->outputs,
      track_idx ? &vt_net_compact_video_stream : &vt_net_video_stream);
  return offer && offer->binding == binding;
}

static bool predictive_binding_current(const vt_net_host *host,
                                       uint64_t binding) {
  if (!binding) {
    return true;
  }
  const vt_stream_offer *offer =
      vt_outputs_net_media_offer(host->outputs, &vt_net_h264_stream);
  return offer && offer->binding == binding;
}

static void promote_raw_next(vt_net_host *host, size_t i, uint64_t generation,
                             uint64_t now) {
  pending_raw_video *p = &host->raw_pending[i];
  pending_raw_video *n = &host->raw_next[i];
  if (p->size || !n->size) {
    return;
  }
  if (n->generation != generation || n->captured_ns < host->capture_floor ||
      !raw_binding_current(host, i, n->binding)) {
    n->size = 0;
    return;
  }
  if (now + 1000 > n->expires_ns) {
    vt_track_send_stats *stats = vt_outputs_net_media_stats(
        host->outputs, i ? &vt_net_compact_video_stream : &vt_net_video_stream);
    host->video_deadline_skips++;
    note_abandoned_video(stats, QLINQ_SEND_WOULD_BLOCK, true);
    n->size = 0;
    return;
  }
  pending_raw_video tmp = *p;
  *p = *n;
  *n = tmp;
  n->size = 0;
  p->retry_at = now;
}

/* worker output is recycled by take(), so independently retrying raw
 * records own their bytes while predictive output continues to advance */
static void flush_raw_video(vt_net_host *host, uint64_t generation) {
  uint64_t now = vt_ipc_now();
  for (size_t i = 0; i < 2; i++) {
    pending_raw_video *p = &host->raw_pending[i];
    for (unsigned step = 0; step < 2; step++) {
      if (!p->size) {
        promote_raw_next(host, i, generation, now);
      }
      if (!p->size) {
        break;
      }
      if (p->generation != generation || p->captured_ns < host->capture_floor ||
          !raw_binding_current(host, i, p->binding)) {
        p->size = 0;
        continue;
      }
      vt_track_send_stats *stats = vt_outputs_net_media_stats(
          host->outputs,
          i ? &vt_net_compact_video_stream : &vt_net_video_stream);
      if (now + 1000 > p->expires_ns) {
        host->video_deadline_skips++;
        note_abandoned_video(stats, QLINQ_SEND_WOULD_BLOCK, true);
        p->size = 0;
        continue;
      }
      if (now < p->retry_at) {
        break;
      }
      qlinq_record_t record = {.sequence = p->sequence,
                               .group_id = generation,
                               .data = p->bytes,
                               .size = p->size,
                               .priority = VT_NET_PRIO_STANDARD};
      qlinq_send_result_t result = send_video(
          i ? host->compact_video : host->video, record, p->expires_ns, stats);
      if (result == QLINQ_SEND_WOULD_BLOCK) {
        uint64_t retry = now + UINT64_C(4000000);
        p->retry_at = retry < p->expires_ns ? retry : p->expires_ns;
        break;
      }
      if (result == QLINQ_SEND_SENT || result == QLINQ_SEND_BUFFERED ||
          result == QLINQ_SEND_PARTIAL) {
        note_video_tx(host, p->size, p->picture_sequence, now);
      }
      trace_video_retry(host, generation, i ? "compact" : "raw", p->sequence,
                        p->size, result, now);
      p->size = 0;
    }
  }
}

static bool retain_raw_video(pending_raw_video *p, const encoded_video *frame,
                             uint64_t binding, const uint8_t *bytes,
                             size_t size, uint64_t expires_ns) {
  if (p->capacity < size) {
    uint8_t *copy = realloc(p->bytes, size);
    if (!copy)
      return false;
    p->bytes = copy;
    p->capacity = size;
  }
  memcpy(p->bytes, bytes, size);
  p->size = size;
  p->generation = frame->generation;
  p->binding = binding;
  p->sequence = frame->video_sequence;
  p->picture_sequence = frame->video_sequence;
  p->captured_ns = frame->captured_ns;
  p->expires_ns = expires_ns;
  uint64_t retry = vt_ipc_now() + UINT64_C(4000000);
  p->retry_at = retry < expires_ns ? retry : expires_ns;
  return true;
}

static void promote_predictive_next(vt_net_host *host, uint64_t generation,
                                    uint64_t now) {
  pending_raw_video *p = &host->predictive_pending;
  pending_raw_video *n = &host->predictive_next;
  if (p->size || !n->size) {
    return;
  }
  if (n->generation != generation || n->captured_ns < host->capture_floor ||
      !predictive_binding_current(host, n->binding) ||
      !has_subscribers(host->predictive)) {
    n->size = 0;
    return;
  }
  if (now + 1000 > n->expires_ns) {
    vt_track_send_stats *stats =
        vt_outputs_net_media_stats(host->outputs, &vt_net_h264_stream);
    host->video_deadline_skips++;
    note_abandoned_video(stats, QLINQ_SEND_WOULD_BLOCK, true);
    atomic_store(&host->force_key, true);
    n->size = 0;
    return;
  }
  pending_raw_video tmp = *p;
  *p = *n;
  *n = tmp;
  n->size = 0;
  p->retry_at = now;
}

static void flush_predictive_video(vt_net_host *host, uint64_t generation) {
  uint64_t now = vt_ipc_now();
  pending_raw_video *p = &host->predictive_pending;
  for (unsigned step = 0; step < 2; step++) {
    if (!p->size) {
      promote_predictive_next(host, generation, now);
    }
    if (!p->size) {
      break;
    }
    if (p->generation != generation || p->captured_ns < host->capture_floor ||
        !predictive_binding_current(host, p->binding) ||
        !has_subscribers(host->predictive)) {
      p->size = 0;
      if (!host->predictive_next.keyframe) {
        host->predictive_next.size = 0;
      }
      continue;
    }
    vt_track_send_stats *stats =
        vt_outputs_net_media_stats(host->outputs, &vt_net_h264_stream);
    if (now + 1000 > p->expires_ns) {
      host->video_deadline_skips++;
      note_abandoned_video(stats, QLINQ_SEND_WOULD_BLOCK, true);
      atomic_store(&host->force_key, true);
      p->size = 0;
      if (host->predictive_next.size && !host->predictive_next.keyframe) {
        note_abandoned_video(stats, QLINQ_SEND_WOULD_BLOCK, false);
        host->predictive_next.size = 0;
      }
      continue;
    }
    if (now < p->retry_at) {
      break;
    }
    qlinq_record_t record = {
        .sequence = p->sequence,
        .group_id = VT_NET_VIDEO_FRAMED | generation,
        .data = p->bytes,
        .size = p->size,
        .keyframe = p->keyframe,
        .priority = (p->keyframe ? VT_NET_PRIO_HIGH : VT_NET_PRIO_DELTA) |
                    VT_NET_VIDEO_FIRST,
    };
    qlinq_send_result_t result =
        send_video(host->predictive, record, p->expires_ns, stats);
    if (result == QLINQ_SEND_WOULD_BLOCK) {
      uint64_t retry = now + UINT64_C(4000000);
      p->retry_at = retry < p->expires_ns ? retry : p->expires_ns;
      break;
    }
    bool parent_broken = !media_send_valid(result) ||
                         result == QLINQ_SEND_PARTIAL ||
                         result == QLINQ_SEND_NO_SUBSCRIBERS;
    if (parent_broken) {
      atomic_store(&host->force_key, true);
      if (host->predictive_next.size && !host->predictive_next.keyframe) {
        note_abandoned_video(stats, QLINQ_SEND_WOULD_BLOCK, false);
        host->predictive_next.size = 0;
      }
    }
    if (result == QLINQ_SEND_SENT || result == QLINQ_SEND_BUFFERED ||
        result == QLINQ_SEND_PARTIAL) {
      note_video_tx(host, p->size, p->picture_sequence, now);
    }
    trace_video_retry(host, generation, "predictive", p->sequence, p->size,
                      result, now);
    p->size = 0;
  }
  if (!p->size && !host->predictive_next.size) {
    host->predictive_chain_broken = false;
  }
}

static bool publish_video(vt_net_host *host, uint64_t generation) {
  flush_raw_video(host, generation);
  flush_predictive_video(host, generation);
  const encoded_video *frame = host->video_sending;
  if (frame && frame->generation == generation &&
      frame->captured_ns >= host->capture_floor && host->video_retry_at &&
      vt_ipc_now() < host->video_retry_at) {
    return true;
  }
  host->video_retry_at = 0;
  bool fresh_frame = false;
  if (!frame || frame->generation != generation ||
      frame->captured_ns < host->capture_floor) {
    bool ok;
    host->video_sending = NULL;
    frame = vt_frame_worker_take(host->encoder, &ok);
    if (!frame || frame->generation != generation ||
        frame->captured_ns < host->capture_floor) {
      return true;
    }
    if (!ok) {
      return false;
    }
    if (!frame->raw_size && !frame->compressed_size &&
        !frame->predictive_size &&
        frame->encode_start_ns >= frame->captured_ns + host->video_budget_ns) {
      host->video_deadline_skips++;
      return true;
    }
    fresh_frame = true;
    host->video_sending = frame;
    bool raw_valid = frame->raw_size && has_subscribers(host->video) &&
                     raw_binding_current(host, 0, frame->raw_binding);
    bool compact_valid = frame->compressed_size &&
                         has_subscribers(host->compact_video) &&
                         raw_binding_current(host, 1, frame->compact_binding);
    bool pred_valid =
        frame->predictive_size && has_subscribers(host->predictive) &&
        predictive_binding_current(host, frame->predictive_binding);
    host->raw_send = !host->raw_pending[0].size && raw_valid
                         ? QLINQ_SEND_WOULD_BLOCK
                         : QLINQ_SEND_NO_SUBSCRIBERS;
    host->compact_send = !host->raw_pending[1].size && compact_valid
                             ? QLINQ_SEND_WOULD_BLOCK
                             : QLINQ_SEND_NO_SUBSCRIBERS;
    host->predictive_send = !host->predictive_pending.size && pred_valid
                                ? QLINQ_SEND_WOULD_BLOCK
                                : QLINQ_SEND_NO_SUBSCRIBERS;
    if (host->predictive_send == QLINQ_SEND_WOULD_BLOCK) {
      vt_frame_worker_stats worker = vt_frame_worker_get_stats(host->encoder);
      if (worker.output_replaced != host->predictive_output_replaced) {
        host->predictive_output_replaced = worker.output_replaced;
        if (!frame->keyframe) {
          atomic_store(&host->force_key, true);
        }
      }
    }
  }

  /* retry only the tracks that blocked; a large raw frame may need several
   * service cycles to finish its FEC subblocks under the same sequence */
  uint64_t expires_ns = frame->captured_ns + host->video_budget_ns;
  uint64_t sequence = frame->video_sequence;
  vt_track_send_stats *raw = NULL, *compact = NULL, *predictive = NULL;
  if (host->raw_send == QLINQ_SEND_WOULD_BLOCK) {
    qlinq_record_t record = {
        .sequence = sequence,
        .group_id = generation,
        .data = frame->raw,
        .size = frame->raw_size,
        .priority = VT_NET_PRIO_STANDARD,
    };
    raw = vt_outputs_net_media_stats(host->outputs, &vt_net_video_stream);
    host->raw_send = send_video(host->video, record, expires_ns, raw);
  }
  if (host->compact_send == QLINQ_SEND_WOULD_BLOCK) {
    qlinq_record_t record = {
        .sequence = sequence,
        .group_id = generation,
        .data = frame->compressed,
        .size = frame->compressed_size,
        .priority = VT_NET_PRIO_STANDARD,
    };
    compact =
        vt_outputs_net_media_stats(host->outputs, &vt_net_compact_video_stream);
    host->compact_send =
        send_video(host->compact_video, record, expires_ns, compact);
  }
  if (host->predictive_send == QLINQ_SEND_WOULD_BLOCK) {
    qlinq_record_t record = {
        .sequence = frame->predictive_sequence,
        .group_id = VT_NET_VIDEO_FRAMED | generation,
        .data = frame->predictive,
        .size = frame->predictive_size,
        .keyframe = frame->keyframe,
        .priority = (frame->keyframe ? VT_NET_PRIO_HIGH : VT_NET_PRIO_DELTA) |
                    VT_NET_VIDEO_FIRST,
    };
    predictive = vt_outputs_net_media_stats(host->outputs, &vt_net_h264_stream);
    host->predictive_send =
        send_video(host->predictive, record, expires_ns, predictive);
  }
  qlinq_send_result_t trace_raw = host->raw_send;
  qlinq_send_result_t trace_compact = host->compact_send;
  qlinq_send_result_t trace_predictive = host->predictive_send;
  if (fresh_frame && host->predictive_pending.size && frame->predictive_size &&
      has_subscribers(host->predictive) &&
      predictive_binding_current(host, frame->predictive_binding)) {
    vt_track_send_stats *pstats =
        vt_outputs_net_media_stats(host->outputs, &vt_net_h264_stream);
    bool contiguous =
        !host->predictive_next.size && !host->predictive_chain_broken &&
        frame->predictive_sequence == host->predictive_pending.sequence + 1;
    if (frame->keyframe || contiguous) {
      if (host->predictive_next.size) {
        note_abandoned_video(pstats, QLINQ_SEND_WOULD_BLOCK, false);
      }
      if (!retain_raw_video(&host->predictive_next, frame,
                            frame->predictive_binding, frame->predictive,
                            frame->predictive_size, expires_ns)) {
        return false;
      }
      host->predictive_next.sequence = frame->predictive_sequence;
      host->predictive_next.keyframe = frame->keyframe;
      if (frame->keyframe) {
        host->predictive_chain_broken = false;
      }
      trace_predictive = QLINQ_SEND_WOULD_BLOCK;
    } else {
      if (host->predictive_next.size && !host->predictive_next.keyframe) {
        note_abandoned_video(pstats, QLINQ_SEND_WOULD_BLOCK, false);
        host->predictive_next.size = 0;
      }
      host->predictive_chain_broken = true;
      note_abandoned_video(pstats, QLINQ_SEND_WOULD_BLOCK, false);
      atomic_store(&host->force_key, true);
    }
  }
  if (host->raw_send == QLINQ_SEND_WOULD_BLOCK) {
    if (!retain_raw_video(&host->raw_pending[0], frame, frame->raw_binding,
                          frame->raw, frame->raw_size, expires_ns))
      return false;
    host->raw_send = QLINQ_SEND_NO_SUBSCRIBERS;
  } else if (fresh_frame && host->raw_pending[0].size &&
             frame->video_sequence != host->raw_pending[0].sequence &&
             frame->raw_size && has_subscribers(host->video) &&
             raw_binding_current(host, 0, frame->raw_binding)) {
    /* keep newest picture waiting behind an active raw transfer */
    if (!retain_raw_video(&host->raw_next[0], frame, frame->raw_binding,
                          frame->raw, frame->raw_size, expires_ns))
      return false;
    trace_raw = QLINQ_SEND_WOULD_BLOCK;
  }
  if (host->compact_send == QLINQ_SEND_WOULD_BLOCK) {
    if (!retain_raw_video(&host->raw_pending[1], frame, frame->compact_binding,
                          frame->compressed, frame->compressed_size,
                          expires_ns))
      return false;
    host->compact_send = QLINQ_SEND_NO_SUBSCRIBERS;
  } else if (fresh_frame && host->raw_pending[1].size &&
             frame->video_sequence != host->raw_pending[1].sequence &&
             frame->compressed_size && has_subscribers(host->compact_video) &&
             raw_binding_current(host, 1, frame->compact_binding)) {
    /* keep newest picture waiting behind an active compact transfer */
    if (!retain_raw_video(&host->raw_next[1], frame, frame->compact_binding,
                          frame->compressed, frame->compressed_size,
                          expires_ns))
      return false;
    trace_compact = QLINQ_SEND_WOULD_BLOCK;
  }
  if (!media_send_valid(host->raw_send) ||
      !media_send_valid(host->compact_send) ||
      !media_send_valid(host->predictive_send)) {
    if (!media_send_valid(host->predictive_send)) {
      atomic_store(&host->force_key, true);
    }
    host->video_sending = NULL;
    return true;
  }
  bool raw_sent = host->raw_send == QLINQ_SEND_SENT ||
                  host->raw_send == QLINQ_SEND_BUFFERED ||
                  host->raw_send == QLINQ_SEND_PARTIAL;
  bool compact_sent = host->compact_send == QLINQ_SEND_SENT ||
                      host->compact_send == QLINQ_SEND_BUFFERED ||
                      host->compact_send == QLINQ_SEND_PARTIAL;
  bool predictive_sent = host->predictive_send == QLINQ_SEND_SENT ||
                         host->predictive_send == QLINQ_SEND_BUFFERED ||
                         host->predictive_send == QLINQ_SEND_PARTIAL;
  bool any_sent = raw_sent || compact_sent || predictive_sent;
  if (host->predictive_send == QLINQ_SEND_WOULD_BLOCK) {
    uint64_t now = vt_ipc_now();
    bool fresher_ready = vt_frame_worker_output_pending(host->encoder);
    uint64_t stale_at = frame->captured_ns + UINT64_C(33000000);
    if (frame->keyframe && now + 1000 <= expires_ns) {
      /* detach a blocked recovery keyframe so raw and compact tracks keep
       * advancing while the keyframe retries up to its full deadline */
      if (!retain_raw_video(&host->predictive_pending, frame,
                            frame->predictive_binding, frame->predictive,
                            frame->predictive_size, expires_ns)) {
        return false;
      }
      host->predictive_pending.sequence = frame->predictive_sequence;
      host->predictive_pending.keyframe = true;
      host->predictive_chain_broken = false;
    } else if (now + 1000 <= expires_ns &&
               (!fresher_ready || (!any_sent && now < stale_at))) {
      uint64_t retry = now + UINT64_C(4000000);
      host->video_retry_at = retry < expires_ns ? retry : expires_ns;
      return true;
    } else {
      bool expired = now + 1000 > expires_ns;
      note_abandoned_video(predictive, host->predictive_send, expired);
      if (expired) {
        host->video_deadline_skips++;
      }
      atomic_store(&host->force_key, true);
    }
  }
  if (host->predictive_send == QLINQ_SEND_PARTIAL) {
    atomic_store(&host->force_key, true);
  }
  size_t sent_bytes = 0;
  if (predictive_sent) {
    sent_bytes += frame->predictive_size;
  }
  if (compact_sent) {
    sent_bytes +=
        frame->compressed_size ? frame->compressed_size : frame->raw_size;
  }
  if (raw_sent) {
    sent_bytes += frame->raw_size;
  }
  if (sent_bytes) {
    note_video_tx(host, sent_bytes, sequence, vt_ipc_now());
  }
  trace_video(host, frame, sequence, trace_raw, trace_compact,
              trace_predictive);
  host->video_sending = NULL;
  return true;
}

static bool publish_opus(void *context, uint64_t first_sample, uint64_t pts_ns,
                         const uint8_t *packet, size_t length) {
  vt_net_host *host = context;
  const qlinq_stream_config_t *cfg =
      host->audio_fec ? &vt_net_protected_audio_stream : &vt_net_opus_stream;
  uint64_t binding = vt_outputs_net_media_binding(host->outputs, cfg);
  if (!binding) {
    return true;
  }
  uint8_t bytes[VT_SAMPLE_HEADER + VT_AUDIO_V1_HEADER + VT_OPUS_PACKET_MAX];
  uint64_t seq = ++host->opus_sequence;
  size_t total = vt_audio_v1_encode_opus(bytes, sizeof(bytes),
                                         host->opus_generation, binding, seq,
                                         first_sample, pts_ns, packet, length);
  if (!total) {
    return true;
  }
  qlinq_record_t record = {
      .sequence = seq,
      .group_id = host->opus_generation,
      .data = bytes,
      .size = total,
      .priority = VT_NET_PRIO_HIGH,
  };
  if (host->audio_fec) {
    record.deadline_mode = QLINQ_DEADLINE_FINITE;
    record.deadline_budget_us = QLINQ_DEADLINE_MS(85);
  }
  qlinq_send_result_t sent = qlinq_stream_send(host->opus, &record);
  vt_track_note_send(vt_outputs_net_media_stats(host->outputs, cfg), sent);
  if (sent == QLINQ_SEND_WOULD_BLOCK || sent == QLINQ_SEND_PARTIAL) {
    host->audio_backpressure++;
  }
  if (sent == QLINQ_SEND_SENT || sent == QLINQ_SEND_BUFFERED ||
      sent == QLINQ_SEND_PARTIAL) {
    host->audio_blocks++;
    host->audio_payload_bytes += record.size;
    note_media_tx(host, record.size, false, vt_ipc_now());
  }
  if (!media_send_valid(sent)) {
    host->audio_backpressure++;
  }
  return true;
}

static void flush_app_reconfigure(vt_net_host *host, vt_session_view view) {
  if (view.manifest && view.manifest->reconfigure) {
    for (size_t i = 0; i < VT_CATALOG_TRACKS; i++) {
      if (!host->declared_keyframes[i].pending)
        continue;
      size_t slot;
      if (host->declared_keyframes[i].generation != view.generation ||
          !vt_outputs_net_declared_slot(
              host->outputs, host->declared_keyframes[i].binding, &slot)) {
        host->declared_keyframes[i].pending = false;
        continue;
      }
      if (!vt_session_reconfigure_keyframe_defer(
              host->session, host->declared_keyframes[i].binding, slot))
        return;
      host->declared_keyframes[i].pending = false;
    }
    uint64_t now = vt_ipc_now();
    if (host->app_keyframe_pending &&
        (!host->last_app_keyframe_ns ||
         now - host->last_app_keyframe_ns >= keyframe_interval_ns)) {
      if (vt_session_reconfigure_defer(host->session, "keyframe=1\n")) {
        host->app_keyframe_pending = false;
        host->last_app_keyframe_ns = now;
      }
    }
    if (view.manifest->encoded_video && host->app_bitrate_pending &&
        host->app_target_bitrate_kbps) {
      char cfg[48];
      snprintf(cfg, sizeof(cfg), "bitrate_kbps=%u\n",
               host->app_target_bitrate_kbps);
      if (vt_session_reconfigure_defer(host->session, cfg))
        host->app_bitrate_pending = false;
    }
  }
}

int vt_net_host_publish(vt_net_host *host) {
  close_displaced_peers(host);
  vt_session_view view = vt_session_status(host->session);
  if (host->message_pending) {
    uint8_t reply[VT_APP_MSG_MAX];
    size_t length = sizeof(reply);
    bool ok = false;
    if (view.generation != host->message_generation) {
      participant *peer = find_peer(host, host->message_peer);
      static const uint8_t unknown[] = "app changed; operation outcome unknown";
      if (peer && peer->state.stream && peer->participant == host->message_pid)
        reply_app_message(host, peer, host->message_pid, host->message_id,
                          host->message_generation, false, unknown,
                          sizeof(unknown) - 1);
      host->message_pending = false;
    } else if (vt_session_message_take(host->session, reply, &length, &ok)) {
      participant *peer = find_peer(host, host->message_peer);
      if (peer && peer->state.stream &&
          peer->participant == host->message_pid) {
        reply_app_message(host, peer, host->message_pid, host->message_id,
                          view.generation, ok, reply, length);
      }
      host->message_pending = false;
    }
  }
  while (!host->message_pending && host->message_count) {
    size_t slot = host->message_head;
    participant *peer = find_peer(host, host->message_queue[slot].peer);
    bool current = host->message_queue[slot].generation == view.generation &&
                   peer && peer->participant == host->message_queue[slot].pid &&
                   can_play(host, host->message_queue[slot].peer);
    if (!current && peer && peer->state.stream &&
        peer->participant == host->message_queue[slot].pid) {
      static const uint8_t cancelled[] =
          "app changed; request cancelled before dispatch";
      reply_app_message(host, peer, host->message_queue[slot].pid,
                        host->message_queue[slot].id,
                        host->message_queue[slot].generation, false, cancelled,
                        sizeof(cancelled) - 1);
    }
    if (current && !vt_session_message_available(host->session)) {
      reply_app_message(host, peer, host->message_queue[slot].pid,
                        host->message_queue[slot].id, view.generation, false,
                        NULL, 0);
    } else if (current) {
      if (!vt_session_message_start(host->session,
                                    host->message_queue[slot].request,
                                    host->message_queue[slot].length))
        break;
      host->message_pending = true;
      host->message_peer = host->message_queue[slot].peer;
      host->message_pid = host->message_queue[slot].pid;
      host->message_id = host->message_queue[slot].id;
      host->message_generation = view.generation;
    }
    host->message_head = (slot + 1) % APP_MESSAGE_QUEUE_LIMIT;
    host->message_count--;
  }
  if (host->join_listener) {
    uint64_t now = vt_ipc_now();
    sync_join_generation(host, view.generation, now);
    flush_join_notifications(host, now);
  }
  if (!publish_control(host, view)) {
    return -1;
  }
  uint64_t generation;
  bool audio_subscribed = view.manifest && view.manifest->audio_rate &&
                          has_subscribers(host->audio);
  bool opus_subscribed = view.manifest && view.manifest->audio_rate >= 8000 &&
                         view.manifest->audio_rate <= 192000 &&
                         has_subscribers(host->opus);
  if (host->opus_generation != view.generation || !opus_subscribed) {
    vt_opus_close(&host->opus_encoder);
    host->opus_generation = view.generation;
  }
  for (unsigned i = 0; i < 4; i++) {
    const vt_audio *audio = vt_session_take_audio(host->session, &generation);
    if (!audio) {
      break;
    }
    if (generation != view.generation) {
      continue;
    }
    if (opus_subscribed &&
        !vt_opus_encode(&host->opus_encoder, view.manifest->audio_rate, audio,
                        publish_opus, host)) {
      return -1;
    }
    if (audio_subscribed) {
      uint64_t audio_binding =
          vt_outputs_net_media_binding(host->outputs, &vt_net_audio_stream);
      if (audio_binding) {
        uint8_t pcm_wire[VT_SAMPLE_HEADER + VT_AUDIO_V1_HEADER +
                         VT_AUDIO_FRAMES * 4];
        uint64_t seq = ++host->audio_sequence;
        size_t wire_len = vt_audio_v1_encode_pcm(
            pcm_wire, sizeof(pcm_wire), generation, audio_binding, seq, audio);
        if (!wire_len) {
          return -1;
        }
        qlinq_send_result_t sent =
            send_pcm(host->audio, pcm_wire, wire_len, seq, generation);
        vt_track_note_send(
            vt_outputs_net_media_stats(host->outputs, &vt_net_audio_stream),
            sent);
        if (!media_send_valid(sent)) {
          host->audio_backpressure++;
        }
        if (sent == QLINQ_SEND_WOULD_BLOCK || sent == QLINQ_SEND_PARTIAL) {
          host->audio_backpressure++;
        }
        if (sent == QLINQ_SEND_SENT || sent == QLINQ_SEND_BUFFERED ||
            sent == QLINQ_SEND_PARTIAL) {
          host->audio_blocks++;
          host->audio_payload_bytes += wire_len;
          note_media_tx(host, wire_len, false, vt_ipc_now());
        }
      }
    }
  }
  if (vt_session_take_encoded_overflow(host->session)) {
    host->app_keyframe_pending = true;
  }
  flush_app_reconfigure(host, view);
  if (!publish_video(host, view.generation)) {
    return -1;
  }
  flush_passthrough_pending(host, view.generation);
  unsigned video_budget =
      view.manifest && view.manifest->encoded_video ? 16u : 1u;
  for (unsigned i = 0; i < video_budget && !host->passthrough_pending; i++) {
    const vt_video *video = vt_session_take_video(host->session, &generation);
    if (!video) {
      break;
    }
    if (generation == view.generation &&
        !queue_video(host, video, generation)) {
      return -1;
    }
  }
  return 0;
}
