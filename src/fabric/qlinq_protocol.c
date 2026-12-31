#include "fabric/qlinq_protocol_internal.h"
#include "ipc/codec.h"

#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>

const qlinq_stream_config_t vt_net_state_stream = {
    .name = "session/state",
    .content_type = QLINQ_CONTENT_DATA,
    .delivery = QLINQ_DELIVERY_RELIABLE,
};
const qlinq_stream_config_t vt_net_catalog_stream = {
    .name = "vultitap/catalog",
    .content_type = QLINQ_CONTENT_DATA,
    .delivery = QLINQ_DELIVERY_RELIABLE,
};
const qlinq_stream_config_t vt_net_request_stream = {
    .name = "session/request",
    .content_type = QLINQ_CONTENT_DATA,
    .delivery = QLINQ_DELIVERY_RELIABLE,
};
const qlinq_stream_config_t vt_net_pad_stream = {
    .name = "input/state",
    .content_type = QLINQ_CONTENT_DATA,
    .delivery = QLINQ_DELIVERY_DATAGRAM,
};
const qlinq_stream_config_t vt_net_events_stream = {
    .name = "input/events",
    .content_type = QLINQ_CONTENT_DATA,
    .delivery = QLINQ_DELIVERY_RELIABLE,
};
const qlinq_stream_config_t vt_net_mic_stream = {
    .name = "media/microphone",
    .content_type = QLINQ_CONTENT_AUDIO,
    .delivery = QLINQ_DELIVERY_DATAGRAM,
};
const qlinq_stream_config_t vt_net_cam_stream = {
    .name = "media/camera",
    .content_type = QLINQ_CONTENT_VIDEO,
    .delivery = QLINQ_DELIVERY_FIXEDRATE,
    .repair_policy = {.present = QLINQ_REPAIR_MAX_INITIAL_EXTRA |
                                 QLINQ_REPAIR_REACTIVE,
                      .max_initial_extra_percent = VIDEO_PARITY_PERCENT,
                      .reactive_repair = true},
};
const qlinq_stream_config_t vt_net_video_stream = {
    .name = "video/main",
    .content_type = QLINQ_CONTENT_VIDEO,
    .delivery = QLINQ_DELIVERY_FIXEDRATE,
    .repair_policy = {.present = QLINQ_REPAIR_MAX_INITIAL_EXTRA,
                      .max_initial_extra_percent = VIDEO_PARITY_PERCENT},
};
const qlinq_stream_config_t vt_net_compact_video_stream = {
    .name = "video/compact",
    .content_type = QLINQ_CONTENT_VIDEO,
    .delivery = QLINQ_DELIVERY_FIXEDRATE,
    .repair_policy = {.present = QLINQ_REPAIR_MAX_INITIAL_EXTRA,
                      .max_initial_extra_percent = VIDEO_PARITY_PERCENT},
};
const qlinq_stream_config_t vt_net_audio_stream = {
    .name = "audio/main",
    .content_type = QLINQ_CONTENT_AUDIO,
    .delivery = QLINQ_DELIVERY_RELIABLE,
};

const qlinq_stream_config_t vt_net_h264_stream = {
    .name = "video/h264",
    .content_type = QLINQ_CONTENT_VIDEO,
    .delivery = QLINQ_DELIVERY_FIXEDRATE,
    .repair_policy = {.present = QLINQ_REPAIR_MAX_INITIAL_EXTRA |
                                 QLINQ_REPAIR_REACTIVE,
                      .reactive_repair = true,
                      .max_initial_extra_percent = VIDEO_PARITY_PERCENT},
};
const qlinq_stream_config_t vt_net_hevc_stream = {
    .name = "video/hevc",
    .content_type = QLINQ_CONTENT_VIDEO,
    .delivery = QLINQ_DELIVERY_FIXEDRATE,
    .repair_policy = {.present = QLINQ_REPAIR_MAX_INITIAL_EXTRA |
                                 QLINQ_REPAIR_REACTIVE,
                      .reactive_repair = true,
                      .max_initial_extra_percent = VIDEO_PARITY_PERCENT},
};
const qlinq_stream_config_t vt_net_opus_stream = {
    .name = "audio/opus",
    .content_type = QLINQ_CONTENT_AUDIO,
    .delivery = QLINQ_DELIVERY_DATAGRAM,
};
const qlinq_stream_config_t vt_net_protected_audio_stream = {
    .name = "audio/opus-fec",
    .content_type = QLINQ_CONTENT_AUDIO,
    .delivery = QLINQ_DELIVERY_FIXEDRATE,
    .repair_policy = {.present = QLINQ_REPAIR_MIN_INITIAL,
                      .min_initial_parity_symbols = LOSS_TOLERANT_MIN_PARITY},
};

void vt_net_put_grant(uint8_t *bytes, const vt_grant *grant) {
  vt_put64(bytes, grant->generation);
  vt_put32(bytes + 8, grant->seat);
  vt_put64(bytes + 12, grant->lease);
}

vt_grant vt_net_get_grant(const uint8_t *bytes) {
  return (vt_grant){
      .generation = vt_get64(bytes),
      .seat = vt_get32(bytes + 8),
      .lease = vt_get64(bytes + 12),
  };
}

void vt_net_encode_request(uint8_t bytes[VT_NET_REQUEST_SIZE],
                           const vt_net_request *request) {
  memset(bytes, 0, VT_NET_REQUEST_SIZE);
  vt_put16(bytes, VERSION);
  vt_put16(bytes + 2, (uint16_t)request->operation);
  vt_put64(bytes + 4, request->participant);
  vt_put64(bytes + 12, request->id);
  vt_net_put_grant(bytes + 20, &request->grant);
}

static qlinq_send_result_t send_granted_record(qlinq_stream_t *stream,
                                               const vt_grant *grant,
                                               uint16_t kind, uint64_t sequence,
                                               uint8_t *bytes, size_t size) {
  vt_put16(bytes, VERSION);
  vt_put16(bytes + 2, kind);
  vt_net_put_grant(bytes + 4, grant);
  qlinq_record_t record = {
      .sequence = sequence,
      .group_id = grant->generation,
      .data = bytes,
      .size = size,
      .priority = VT_NET_PRIO_HIGH,
  };
  return qlinq_stream_send(stream, &record);
}

qlinq_send_result_t vt_net_send_input(qlinq_stream_t *stream,
                                      const vt_grant *grant,
                                      const vt_input *input) {
  uint8_t bytes[VT_NET_INPUT_MAX_SIZE];
  size_t payload_len = vt_ipc_encode_input(bytes + 24, input);
  return send_granted_record(stream, grant, INPUT, input->sequence, bytes,
                             24 + payload_len);
}

qlinq_send_result_t
vt_net_send_microphone(qlinq_stream_t *stream, const vt_grant *grant,
                       uint32_t sample_rate, uint64_t first_sample,
                       const int16_t *mono, size_t frame_count) {
  if (!stream || !grant || !mono || !frame_count || frame_count > 512) {
    return QLINQ_SEND_INVALID;
  }
  uint8_t bytes[VT_NET_MIC_HEADER + 512 * 2];
  vt_put32(bytes + 24, sample_rate);
  vt_put64(bytes + 28, first_sample);
  vt_put16(bytes + 36, 1);
  vt_put16(bytes + 38, (uint16_t)frame_count);
  for (size_t i = 0; i < frame_count; i++) {
    vt_put16(bytes + VT_NET_MIC_HEADER + i * 2, (uint16_t)mono[i]);
  }
  return send_granted_record(stream, grant, MICROPHONE, first_sample + 1, bytes,
                             VT_NET_MIC_HEADER + frame_count * 2);
}

qlinq_send_result_t
vt_net_send_microphone_opus(qlinq_stream_t *stream, const vt_grant *grant,
                            uint32_t sample_rate, uint64_t first_sample,
                            uint16_t frame_count, const uint8_t *opus_bytes,
                            size_t opus_len) {
  if (!stream || !grant || !opus_bytes || !opus_len ||
      opus_len > VT_OPUS_PACKET_MAX || !frame_count ||
      frame_count > VT_AUDIO_FRAMES) {
    return QLINQ_SEND_INVALID;
  }
  uint8_t bytes[VT_NET_MIC_HEADER + VT_OPUS_PACKET_MAX];
  vt_put32(bytes + 24, sample_rate);
  vt_put64(bytes + 28, first_sample);
  vt_put16(bytes + 36, (uint16_t)(VT_NET_MIC_CODEC_OPUS | 2u));
  vt_put16(bytes + 38, frame_count);
  memcpy(bytes + VT_NET_MIC_HEADER, opus_bytes, opus_len);
  return send_granted_record(stream, grant, MICROPHONE, first_sample + 1, bytes,
                             VT_NET_MIC_HEADER + opus_len);
}

qlinq_send_result_t vt_net_send_camera(qlinq_stream_t *stream,
                                       const vt_grant *grant, uint64_t sequence,
                                       uint32_t width, uint32_t height,
                                       uint8_t codec, bool keyframe,
                                       uint64_t pts_ns, const uint8_t *bytes,
                                       size_t size) {
  if (!stream || !grant || !sequence || !width || !height ||
      width > VT_VIDEO_MAX_WIDTH || height > VT_VIDEO_MAX_HEIGHT ||
      width > VT_VIDEO_MAX_PIXELS / height || !bytes || !size ||
      size > VT_VIDEO_ENCODED_MAX) {
    return QLINQ_SEND_INVALID;
  }
  uint8_t *buf = malloc(VT_NET_CAM_HEADER + size);
  if (!buf) {
    return QLINQ_SEND_FAILED;
  }
  vt_put16(buf, VERSION);
  vt_put16(buf + 2, CAMERA);
  vt_net_put_grant(buf + 4, grant);
  vt_put16(buf + 24, (uint16_t)width);
  vt_put16(buf + 26, (uint16_t)height);
  buf[28] = codec;
  buf[29] = keyframe ? 1u : 0u;
  vt_put16(buf + 30, 0);
  vt_put64(buf + 32, pts_ns);
  memcpy(buf + VT_NET_CAM_HEADER, bytes, size);
  qlinq_record_t record = {
      .sequence = sequence,
      .group_id = grant->generation,
      .keyframe = keyframe,
      .data = buf,
      .size = VT_NET_CAM_HEADER + size,
      .priority = keyframe ? VT_NET_PRIO_HIGH : VT_NET_PRIO_DELTA,
  };
  qlinq_send_result_t res = qlinq_stream_send(stream, &record);
  free(buf);
  return res;
}

qlinq_send_result_t vt_net_send_refresh(qlinq_stream_t *stream,
                                        const vt_grant *grant,
                                        uint64_t sequence) {
  uint8_t bytes[REFRESH_SIZE];
  vt_put64(bytes + 24, sequence);
  return send_granted_record(stream, grant, REFRESH, sequence, bytes,
                             sizeof(bytes));
}

qlinq_send_result_t vt_net_send_desktop_state(
    qlinq_stream_t *stream, const vt_grant *grant, uint64_t sequence,
    const uint8_t keys[VT_NET_KEY_BYTES], uint16_t buttons) {
  uint8_t bytes[DESKTOP_SIZE];
  vt_put64(bytes + 24, sequence);
  memcpy(bytes + REFRESH_SIZE, keys, VT_NET_KEY_BYTES);
  vt_put16(bytes + REFRESH_SIZE + VT_NET_KEY_BYTES, buttons);
  return send_granted_record(stream, grant, DESKTOP_STATE, sequence, bytes,
                             sizeof(bytes));
}

size_t vt_net_sanitize_nickname(const char *src,
                                char out[VT_INVITE_NICK_SIZE]) {
  out[0] = '\0';
  if (!src) {
    return 0;
  }
  while (*src == ' ' || *src == '\t') {
    src++;
  }
  size_t len = strlen(src);
  while (len && (src[len - 1] == ' ' || src[len - 1] == '\t' ||
                 src[len - 1] == '\r' || src[len - 1] == '\n')) {
    len--;
  }
  if (len > VT_NET_NICK_MAX) {
    len = VT_NET_NICK_MAX;
  }
  size_t out_len = 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)src[i];
    if (c >= 32 && c <= 126) {
      out[out_len++] = (char)c;
    }
  }
  while (out_len && out[out_len - 1] == ' ') {
    out_len--;
  }
  out[out_len] = '\0';
  return out_len;
}

qlinq_send_result_t vt_net_send_hello(qlinq_stream_t *stream, uint64_t sequence,
                                      uint64_t participant_id, bool observer,
                                      const char *nickname) {
  char clean[VT_INVITE_NICK_SIZE];
  size_t name_len = vt_net_sanitize_nickname(nickname, clean);
  uint8_t bytes[14 + VT_NET_NICK_MAX];
  vt_put16(bytes, VERSION);
  vt_put16(bytes + 2, HELLO);
  vt_put64(bytes + 4, participant_id);
  bytes[12] = observer ? 1 : 0;
  bytes[13] = (uint8_t)name_len;
  if (name_len) {
    memcpy(bytes + 14, clean, name_len);
  }
  qlinq_record_t record = {
      .sequence = sequence,
      .data = bytes,
      .size = 14 + name_len,
      .priority = VT_NET_PRIO_HIGH,
  };
  return qlinq_stream_send(stream, &record);
}

qlinq_send_result_t vt_net_send_report(qlinq_stream_t *stream,
                                       uint64_t sequence,
                                       const vt_net_quality_report *report) {
  if (!stream || !report || !report->participant) {
    return QLINQ_SEND_INVALID;
  }
  uint8_t bytes[VT_NET_REPORT_SIZE] = {0};
  vt_put16(bytes, VERSION);
  vt_put16(bytes + 2, REPORT);
  vt_put64(bytes + 4, report->participant);
  vt_put16(bytes + 12, report->fps_tenths);
  vt_put16(bytes + 14, report->max_freeze_ms);
  vt_put16(bytes + 16, report->freeze_count);
  vt_put16(bytes + 18, report->audio_gaps);
  vt_put16(bytes + 20, report->input_latency_ms);
  vt_put16(bytes + 22, report->rtt_ms);
  vt_put16(bytes + 24, report->video_dropped);
  vt_put16(bytes + 26, report->decode_backlog);
  bytes[28] = report->delivery_mode <= VT_NET_DELIVERY_FALLBACK
                  ? report->delivery_mode
                  : VT_NET_DELIVERY_UNICAST;
  qlinq_record_t record = {
      .sequence = sequence,
      .data = bytes,
      .size = sizeof(bytes),
      .priority = VT_NET_PRIO_HIGH,
  };
  return qlinq_stream_send(stream, &record);
}

qlinq_send_result_t
vt_net_send_app_message(qlinq_stream_t *stream, uint64_t sequence,
                        uint64_t participant, uint64_t request_id,
                        uint64_t generation, const uint8_t *payload,
                        size_t payload_len) {
  if (!stream || !participant || !request_id || payload_len > VT_APP_MSG_MAX ||
      (payload_len && !payload)) {
    return QLINQ_SEND_INVALID;
  }
  uint8_t bytes[APP_MESSAGE_REQ_HEADER + VT_APP_MSG_MAX];
  vt_put16(bytes, VERSION);
  vt_put16(bytes + 2, APP_MESSAGE_REQ);
  vt_put64(bytes + 4, participant);
  vt_put64(bytes + 12, request_id);
  vt_put64(bytes + 20, generation);
  vt_put32(bytes + 28, (uint32_t)payload_len);
  if (payload_len) {
    memcpy(bytes + APP_MESSAGE_REQ_HEADER, payload, payload_len);
  }
  qlinq_record_t record = {
      .sequence = sequence,
      .group_id = generation,
      .data = bytes,
      .size = APP_MESSAGE_REQ_HEADER + payload_len,
      .priority = VT_NET_PRIO_HIGH,
  };
  return qlinq_stream_send(stream, &record);
}

size_t vt_net_encode_app_message_resp(uint8_t *buf, size_t cap,
                                      uint64_t participant, uint64_t request_id,
                                      bool ok, const uint8_t *payload,
                                      size_t payload_len) {
  if (!buf || !participant || !request_id || payload_len > VT_APP_MSG_MAX ||
      (payload_len && !payload) ||
      cap < APP_MESSAGE_RESP_HEADER + payload_len) {
    return 0;
  }
  vt_put16(buf, VERSION);
  vt_put16(buf + 2, APP_MESSAGE_RESP);
  vt_put64(buf + 4, participant);
  vt_put64(buf + 12, request_id);
  vt_put32(buf + 20, ok ? 1u : 0u);
  vt_put32(buf + 24, (uint32_t)payload_len);
  if (payload_len) {
    memcpy(buf + APP_MESSAGE_RESP_HEADER, payload, payload_len);
  }
  return APP_MESSAGE_RESP_HEADER + payload_len;
}

bool vt_net_decode_app_message_req(const qlinq_record_t *record,
                                   uint64_t *participant, uint64_t *request_id,
                                   uint64_t *generation,
                                   const uint8_t **payload,
                                   size_t *payload_len) {
  const uint8_t *bytes = record ? record->data : NULL;
  if (!bytes || record->size < APP_MESSAGE_REQ_HEADER ||
      vt_get16(bytes) != VERSION || vt_get16(bytes + 2) != APP_MESSAGE_REQ) {
    return false;
  }
  uint64_t pid = vt_get64(bytes + 4);
  uint64_t rid = vt_get64(bytes + 12);
  uint64_t gen = vt_get64(bytes + 20);
  uint32_t len = vt_get32(bytes + 28);
  if (!pid || !rid || len > VT_APP_MSG_MAX ||
      record->size != (size_t)APP_MESSAGE_REQ_HEADER + len) {
    return false;
  }
  if (participant) {
    *participant = pid;
  }
  if (request_id) {
    *request_id = rid;
  }
  if (generation) {
    *generation = gen;
  }
  if (payload) {
    *payload = len ? bytes + APP_MESSAGE_REQ_HEADER : NULL;
  }
  if (payload_len) {
    *payload_len = len;
  }
  return true;
}

bool vt_net_decode_app_message_resp(const qlinq_record_t *record,
                                    uint64_t *participant, uint64_t *request_id,
                                    bool *ok, const uint8_t **payload,
                                    size_t *payload_len) {
  const uint8_t *bytes = record ? record->data : NULL;
  if (!bytes || record->size < APP_MESSAGE_RESP_HEADER ||
      vt_get16(bytes) != VERSION || vt_get16(bytes + 2) != APP_MESSAGE_RESP) {
    return false;
  }
  uint64_t pid = vt_get64(bytes + 4);
  uint64_t rid = vt_get64(bytes + 12);
  uint32_t flag = vt_get32(bytes + 20);
  uint32_t len = vt_get32(bytes + 24);
  if (!pid || !rid || flag > 1u || len > VT_APP_MSG_MAX ||
      record->size != (size_t)APP_MESSAGE_RESP_HEADER + len) {
    return false;
  }
  if (participant) {
    *participant = pid;
  }
  if (request_id) {
    *request_id = rid;
  }
  if (ok) {
    *ok = flag != 0;
  }
  if (payload) {
    *payload = len ? bytes + APP_MESSAGE_RESP_HEADER : NULL;
  }
  if (payload_len) {
    *payload_len = len;
  }
  return true;
}

qlinq_send_result_t
vt_net_send_input_claim(qlinq_stream_t *stream, uint64_t sequence,
                        uint64_t participant, uint64_t request_id,
                        vt_net_operation op, const vt_binding_grant *grant) {
  if (!stream || !participant || !request_id || !grant || !grant->binding ||
      (op != VT_NET_CLAIM && op != VT_NET_RELEASE)) {
    return QLINQ_SEND_INVALID;
  }
  uint8_t bytes[INPUT_CLAIM_REQ_SIZE];
  vt_put16(bytes, VERSION);
  vt_put16(bytes + 2, INPUT_CLAIM_REQ);
  vt_put64(bytes + 4, participant);
  vt_put64(bytes + 12, request_id);
  vt_put64(bytes + 20, grant->generation);
  vt_put64(bytes + 28, grant->binding);
  vt_put64(bytes + 36, grant->lease);
  vt_put32(bytes + 44, (uint32_t)op);
  qlinq_record_t record = {
      .sequence = sequence,
      .group_id = grant->generation,
      .data = bytes,
      .size = sizeof(bytes),
      .priority = VT_NET_PRIO_HIGH,
  };
  return qlinq_stream_send(stream, &record);
}

bool vt_net_decode_input_claim(const qlinq_record_t *record,
                               uint64_t *participant, uint64_t *request_id,
                               vt_net_operation *op, vt_binding_grant *grant) {
  const uint8_t *bytes = record ? record->data : NULL;
  if (!bytes || record->size != INPUT_CLAIM_REQ_SIZE ||
      vt_get16(bytes) != VERSION || vt_get16(bytes + 2) != INPUT_CLAIM_REQ) {
    return false;
  }
  uint64_t pid = vt_get64(bytes + 4);
  uint64_t rid = vt_get64(bytes + 12);
  uint64_t gen = vt_get64(bytes + 20);
  uint64_t binding = vt_get64(bytes + 28);
  uint64_t lease = vt_get64(bytes + 36);
  uint32_t raw_op = vt_get32(bytes + 44);
  if (!pid || !rid || !binding ||
      (raw_op != VT_NET_CLAIM && raw_op != VT_NET_RELEASE)) {
    return false;
  }
  if (participant) {
    *participant = pid;
  }
  if (request_id) {
    *request_id = rid;
  }
  if (op) {
    *op = (vt_net_operation)raw_op;
  }
  if (grant) {
    *grant = (vt_binding_grant){
        .generation = gen,
        .binding = binding,
        .lease = lease,
    };
  }
  return true;
}

size_t vt_net_encode_input_grant(uint8_t *buf, size_t cap, uint64_t participant,
                                 uint64_t request_id,
                                 vt_input_grant_status status,
                                 const vt_binding_grant *grant) {
  if (!buf || cap < INPUT_GRANT_RESP_SIZE || !participant || !grant ||
      status > VT_INPUT_GRANT_REVOKED) {
    return 0;
  }
  vt_put16(buf, VERSION);
  vt_put16(buf + 2, INPUT_GRANT_RESP);
  vt_put64(buf + 4, participant);
  vt_put64(buf + 12, request_id);
  vt_put64(buf + 20, grant->generation);
  vt_put64(buf + 28, grant->binding);
  vt_put64(buf + 36, grant->lease);
  vt_put32(buf + 44, (uint32_t)status);
  return INPUT_GRANT_RESP_SIZE;
}

bool vt_net_decode_input_grant(const qlinq_record_t *record,
                               uint64_t *participant, uint64_t *request_id,
                               vt_input_grant_status *status,
                               vt_binding_grant *grant) {
  const uint8_t *bytes = record ? record->data : NULL;
  if (!bytes || record->size != INPUT_GRANT_RESP_SIZE ||
      vt_get16(bytes) != VERSION || vt_get16(bytes + 2) != INPUT_GRANT_RESP) {
    return false;
  }
  uint64_t pid = vt_get64(bytes + 4);
  uint32_t raw_status = vt_get32(bytes + 44);
  if (!pid || raw_status > VT_INPUT_GRANT_REVOKED) {
    return false;
  }
  if (participant) {
    *participant = pid;
  }
  if (request_id) {
    *request_id = vt_get64(bytes + 12);
  }
  if (status) {
    *status = (vt_input_grant_status)raw_status;
  }
  if (grant) {
    *grant = (vt_binding_grant){
        .generation = vt_get64(bytes + 20),
        .binding = vt_get64(bytes + 28),
        .lease = vt_get64(bytes + 36),
    };
  }
  return true;
}

qlinq_send_result_t vt_net_send_input_data(qlinq_stream_t *stream,
                                           const vt_binding_grant *grant,
                                           uint64_t sequence,
                                           const uint8_t *data, size_t size) {
  if (!stream || !grant || !grant->generation || !grant->binding ||
      !grant->lease || !sequence || !data || !size ||
      size > VT_INPUT_DATA_MAX) {
    return QLINQ_SEND_INVALID;
  }
  uint8_t bytes[INPUT_DATA_HEADER + VT_INPUT_DATA_MAX];
  vt_put16(bytes, VERSION);
  vt_put16(bytes + 2, INPUT_DATA);
  vt_put64(bytes + 4, grant->generation);
  vt_put64(bytes + 12, grant->binding);
  vt_put64(bytes + 20, grant->lease);
  vt_put64(bytes + 28, sequence);
  vt_put32(bytes + 36, (uint32_t)size);
  memcpy(bytes + INPUT_DATA_HEADER, data, size);
  qlinq_record_t record = {
      .sequence = sequence,
      .group_id = grant->generation,
      .data = bytes,
      .size = INPUT_DATA_HEADER + size,
      .priority = VT_NET_PRIO_HIGH,
  };
  return qlinq_stream_send(stream, &record);
}

bool vt_net_decode_input_data(const qlinq_record_t *record,
                              vt_binding_grant *grant, uint64_t *sequence,
                              const uint8_t **data, size_t *size) {
  const uint8_t *bytes = record ? record->data : NULL;
  if (!bytes || record->size <= INPUT_DATA_HEADER ||
      vt_get16(bytes) != VERSION || vt_get16(bytes + 2) != INPUT_DATA) {
    return false;
  }
  uint64_t gen = vt_get64(bytes + 4);
  uint64_t binding = vt_get64(bytes + 12);
  uint64_t lease = vt_get64(bytes + 20);
  uint64_t seq = vt_get64(bytes + 28);
  uint32_t len = vt_get32(bytes + 36);
  if (!gen || !binding || !lease || !seq || !len || len > VT_INPUT_DATA_MAX ||
      record->size != (size_t)INPUT_DATA_HEADER + len) {
    return false;
  }
  if (grant) {
    *grant = (vt_binding_grant){
        .generation = gen,
        .binding = binding,
        .lease = lease,
    };
  }
  if (sequence) {
    *sequence = seq;
  }
  if (data) {
    *data = bytes + INPUT_DATA_HEADER;
  }
  if (size) {
    *size = len;
  }
  return true;
}

const char *vt_net_quality_label(const vt_net_participant *p) {
  if (!p || !p->online || !p->has_quality) {
    return "-";
  }
  /* compare rates and freeze floors against the declared display cadence */
  double ratio = p->target_fps ? p->fps_tenths / (10.0 * p->target_fps) : 1.0;
  uint32_t frame_ms =
      p->target_fps ? (1000u + p->target_fps - 1u) / p->target_fps : 0;
  uint32_t good_freeze = frame_ms * 2 > 35 ? frame_ms * 2 : 35;
  uint32_t fair_freeze = frame_ms * 4 > 75 ? frame_ms * 4 : 75;
  uint32_t poor_freeze = frame_ms * 5 > 150 ? frame_ms * 5 : 150;
  if (ratio < 0.6 || p->max_freeze_ms >= poor_freeze || p->audio_gaps >= 3 ||
      (p->rtt_ms >= 0 && p->rtt_ms >= 150)) {
    return "Poor";
  }
  if (ratio < 0.8 || p->max_freeze_ms >= fair_freeze || p->audio_gaps > 0 ||
      (p->rtt_ms >= 0 && p->rtt_ms >= 80)) {
    return "Fair";
  }
  if (ratio < 0.9 || p->max_freeze_ms >= good_freeze ||
      (p->rtt_ms >= 0 && p->rtt_ms >= 35) || p->video_dropped > 0) {
    return "Good";
  }
  return "Excellent";
}

bool vt_net_decode_roster(const qlinq_record_t *record, vt_net_roster *roster) {
  const uint8_t *bytes = record->data;
  if (!bytes || record->size < 5 || vt_get16(bytes) != VERSION ||
      vt_get16(bytes + 2) != ROSTER || bytes[4] > VT_NET_ROSTER_MAX) {
    return false;
  }
  vt_net_roster decoded = {.count = bytes[4]};
  size_t offset = 5;
  for (size_t i = 0; i < decoded.count; i++) {
    if (record->size - offset < 9) {
      return false;
    }
    vt_net_participant *entry = &decoded.entries[i];
    entry->member_id = vt_get32(bytes + offset);
    uint8_t flags = bytes[offset + 4];
    entry->online = (flags & 1u) != 0;
    entry->player = (flags & 2u) != 0;
    entry->observer = (flags & 4u) != 0;
    entry->seat = bytes[offset + 5];
    uint16_t raw_rtt = vt_get16(bytes + offset + 6);
    entry->rtt_ms = raw_rtt == UINT16_MAX ? -1 : (int32_t)raw_rtt;
    size_t name_len = bytes[offset + 8];
    offset += 9;
    if (name_len > VT_NET_NICK_MAX || name_len > record->size - offset ||
        memchr(bytes + offset, 0, name_len)) {
      return false;
    }
    for (size_t j = 0; j < name_len; j++) {
      unsigned char c = bytes[offset + j];
      if (c < 32 || c > 126) {
        return false;
      }
    }
    memcpy(entry->nickname, bytes + offset, name_len);
    entry->nickname[name_len] = '\0';
    offset += name_len;
  }
  if (offset != record->size) {
    return false;
  }
  *roster = decoded;
  return true;
}

bool vt_net_decode_decision(const qlinq_record_t *record,
                            vt_net_decision *decision) {
  const uint8_t *bytes = record->data;
  if (!bytes || record->size != VT_NET_DECISION_SIZE ||
      vt_get16(bytes) != VERSION || vt_get16(bytes + 2) != DECISION ||
      vt_get32(bytes + 40) > 1) {
    return false;
  }
  *decision = (vt_net_decision){
      .participant = vt_get64(bytes + 4),
      .id = vt_get64(bytes + 12),
      .grant = vt_net_get_grant(bytes + 20),
      .accepted = vt_get32(bytes + 40) == 1,
  };
  return true;
}

bool vt_net_decode_welcome(const qlinq_record_t *record,
                           vt_net_welcome *welcome) {
  const uint8_t *bytes = record->data;
  if (!bytes || record->size != VT_NET_WELCOME_SIZE ||
      vt_get16(bytes) != VERSION || vt_get16(bytes + 2) != WELCOME ||
      bytes[16] > 7) {
    return false;
  }
  uint64_t participant_id = vt_get64(bytes + 4);
  if (!participant_id) {
    return false;
  }
  *welcome = (vt_net_welcome){
      .participant = participant_id,
      .member_id = vt_get32(bytes + 12),
      .can_play = (bytes[16] & 1u) != 0,
      .invited = (bytes[16] & 2u) != 0,
      .host_opus = (bytes[16] & 4u) != 0,
  };
  return true;
}

qlinq_send_result_t vt_net_request_keyframe(qlinq_stream_t *stream,
                                            uint64_t sequence,
                                            uint64_t generation,
                                            uint64_t binding) {
  uint8_t bytes[KEYFRAME_REQUEST_SIZE];
  vt_put16(bytes, VERSION);
  vt_put16(bytes + 2, KEYFRAME_REQUEST);
  vt_put64(bytes + 4, generation);
  vt_put64(bytes + 12, binding);
  qlinq_record_t record = {.sequence = sequence,
                           .data = bytes,
                           .size = sizeof(bytes),
                           .priority = VT_NET_PRIO_HIGH};
  return qlinq_stream_send(stream, &record);
}

bool vt_net_decode_keyframe_request(const qlinq_record_t *record,
                                    uint64_t *generation, uint64_t *binding) {
  const uint8_t *bytes = record ? record->data : NULL;
  if (!bytes || record->size != KEYFRAME_REQUEST_SIZE ||
      vt_get16(bytes) != VERSION || vt_get16(bytes + 2) != KEYFRAME_REQUEST) {
    return false;
  }
  if (generation) {
    *generation = vt_get64(bytes + 4);
  }
  if (binding) {
    *binding = vt_get64(bytes + 12);
  }
  return true;
}

bool vt_net_record_version_mismatch(const qlinq_record_t *record,
                                    uint16_t *found, uint16_t *expected) {
  if (!record || !record->data || record->size < 4) {
    return false;
  }
  uint16_t version = vt_get16(record->data);
  if (version == VERSION) {
    return false;
  }
  if (found) {
    *found = version;
  }
  if (expected) {
    *expected = VERSION;
  }
  return true;
}

bool vt_net_decode_state(const qlinq_record_t *record, vt_net_state *state) {
  const uint8_t *bytes = record ? record->data : NULL;
  if (!state || !bytes || record->size < STATE_PREFIX ||
      vt_get16(bytes) != VERSION || vt_get16(bytes + 2) != STATE) {
    return false;
  }
  size_t length = bytes[20];
  if (length > VT_NET_APP_ID_MAX || length > record->size - STATE_PREFIX ||
      memchr(bytes + STATE_PREFIX, '\0', length)) {
    return false;
  }
  for (size_t i = 0; i < length; i++) {
    unsigned char c = bytes[STATE_PREFIX + i];
    if (c < 32 || c > 126) {
      return false;
    }
  }
  vt_net_state decoded = {
      .generation = vt_get64(bytes + 4),
      .revision = vt_get64(bytes + 12),
  };
  memcpy(decoded.app_id, bytes + STATE_PREFIX, length);
  size_t offset = STATE_PREFIX + length;
  if (length) {
    if (record->size - offset < 24) {
      return false;
    }
    uint32_t count = vt_get32(bytes + offset + 16);
    if (count > VT_MAX_ENDPOINTS) {
      return false;
    }
    size_t manifest_len = 24 + 12 * (size_t)count;
    if (manifest_len > record->size - offset ||
        !vt_decode_session_manifest(bytes + offset, manifest_len,
                                    &decoded.manifest)) {
      return false;
    }
    size_t tail = record->size - (offset + manifest_len);
    if (tail) {
      const uint8_t *extra = bytes + offset + manifest_len;
      size_t plen = extra[0];
      if (!plen || plen >= sizeof(decoded.manifest.profile) ||
          tail != 1 + plen || memchr(extra + 1, '\0', plen)) {
        return false;
      }
      for (size_t i = 0; i < plen; i++) {
        unsigned char c = extra[1 + i];
        if (c < 32 || c > 126) {
          return false;
        }
      }
      memcpy(decoded.manifest.profile, extra + 1, plen);
      decoded.manifest.profile[plen] = '\0';
    }
  } else if (record->size != offset) {
    return false;
  }
  for (size_t i = 0; i < decoded.manifest.endpoint_count; i++) {
    decoded.leases[i] = vt_get64(bytes + 21 + i * 8);
    if (decoded.leases[i]) {
      decoded.occupied_endpoints |= UINT32_C(1) << i;
    }
  }
  *state = decoded;
  return true;
}

static int address_family_of(const char *address, struct in_addr *v4,
                             struct in6_addr *v6) {
  if (!address || !*address) {
    return 0;
  }
  if (inet_pton(AF_INET, address, v4) == 1) {
    return AF_INET;
  }
  if (inet_pton(AF_INET6, address, v6) == 1) {
    return AF_INET6;
  }
  return 0;
}

bool vt_net_valid_ip_address(const char *address) {
  struct in_addr v4;
  struct in6_addr v6;
  return address_family_of(address, &v4, &v6) != 0;
}

bool vt_net_is_loopback_address(const char *address) {
  struct in_addr v4;
  struct in6_addr v6;
  int family = address_family_of(address, &v4, &v6);
  if (family == AF_INET) {
    return (ntohl(v4.s_addr) >> 24) == 127;
  }
  return family == AF_INET6 &&
         (IN6_IS_ADDR_LOOPBACK(&v6) ||
          (IN6_IS_ADDR_V4MAPPED(&v6) && v6.s6_addr[12] == 127));
}

bool vt_net_valid_interface_address(const char *address) {
  struct in_addr v4;
  struct in6_addr v6;
  int family = address_family_of(address, &v4, &v6);
  if (family == AF_INET) {
    uint32_t h = ntohl(v4.s_addr);
    return h != 0 && (h & 0xF0000000U) != 0xE0000000U;
  }
  if (family == AF_INET6) {
    if (IN6_IS_ADDR_UNSPECIFIED(&v6) || IN6_IS_ADDR_MULTICAST(&v6) ||
        IN6_IS_ADDR_V4MAPPED(&v6)) {
      return false;
    }
    return true;
  }
  return false;
}

bool vt_net_valid_multicast_address(const char *address) {
  struct in_addr v4;
  struct in6_addr v6;
  int family = address_family_of(address, &v4, &v6);
  if (family == AF_INET) {
    /* QLINQ Flexicast requires IPv4 SSM (232.0.0.0/8) */
    uint32_t host_order = ntohl(v4.s_addr);
    return (host_order & 0xFF000000U) == 0xE8000000U;
  }
  if (family == AF_INET6) {
    /* QLINQ Flexicast requires IPv6 RFC 4607 SSM (ff3x::/96) */
    uint8_t scope = v6.s6_addr[1] & 0x0FU;
    bool valid_scope = (scope >= 1 && scope <= 5) || scope == 8 || scope == 14;
    if (v6.s6_addr[0] != 0xFFU || (v6.s6_addr[1] & 0xF0U) != 0x30U ||
        !valid_scope) {
      return false;
    }
    for (size_t i = 2; i < 12; i++) {
      if (v6.s6_addr[i] != 0) {
        return false;
      }
    }
    return true;
  }
  return false;
}

bool vt_net_same_address_family(const char *a, const char *b) {
  struct in_addr v4a, v4b;
  struct in6_addr v6a, v6b;
  int fa = address_family_of(a, &v4a, &v6a);
  int fb = address_family_of(b, &v4b, &v6b);
  return fa != 0 && fa == fb;
}

bool vt_net_delivery_stats_snapshot(qlinq_endpoint_t *endpoint,
                                    vt_net_delivery_stats *out) {
  if (!out) {
    return false;
  }
  *out = (vt_net_delivery_stats){0};
  qlinq_endpoint_stats_t stats = {0};
  if (!endpoint || !qlinq_endpoint_get_stats(endpoint, &stats)) {
    return false;
  }
  out->group_packets_sent = stats.group_packets_sent;
  out->group_native_packets_sent = stats.group_native_packets_sent;
  out->group_packets_received = stats.group_packets_received;
  out->group_fallbacks = stats.group_fallbacks;
  out->group_rekeys = stats.group_rekeys;
  out->active_group_flows = stats.active_group_flows;
  out->active_group_members = stats.active_group_members;
  out->active_connections = stats.active_connections;
  out->udp_packets_sent = stats.udp_packets_sent;
  out->udp_bytes_sent = stats.udp_bytes_sent;
  out->proactive_source_bytes_sent = stats.proactive_source_bytes_sent;
  out->proactive_parity_bytes_sent = stats.proactive_parity_bytes_sent;
  out->reactive_repair_bytes_sent = stats.reactive_repair_bytes_sent;
  out->publish_blocked_path_budget = stats.publish_blocked_path_budget;
  out->publish_blocked_quic_datagram_queue =
      stats.publish_blocked_quic_datagram_queue;
  out->publish_blocked_cwnd = stats.publish_blocked_cwnd;
  out->publish_blocked_sent_cache = stats.publish_blocked_sent_cache;
  out->publish_expired_before_wire = stats.publish_expired_before_wire;
  out->records_expired_at_playout = stats.records_expired_at_playout;
  out->obsolete_repairs_dropped = stats.obsolete_repairs_dropped;
  out->fec_objects_recovered = stats.fec_objects_recovered;
  out->fec_objects_decoded = stats.fec_objects_decoded;
  out->fec_objects_lost = stats.fec_objects_lost;
  out->fec_assembly_ms_max = stats.fec_assembly_ms_max;
  return true;
}
