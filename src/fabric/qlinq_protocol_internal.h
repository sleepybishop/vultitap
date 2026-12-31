#ifndef VULTITAP_QLINQ_PROTOCOL_INTERNAL_H
#define VULTITAP_QLINQ_PROTOCOL_INTERNAL_H

#include "fabric/qlinq_protocol.h"

enum {
  VERSION = 1,
  STATE = 1,
  DECISION = 2,
  INPUT = 4,
  REFRESH = 5,
  KEYFRAME_REQUEST = 8,
  DESKTOP_STATE = 11,
  HELLO = 12,
  ROSTER = 13,
  WELCOME = 14,
  REPORT = 16,
  MICROPHONE = 18,
  APP_MESSAGE_REQ = 20,
  APP_MESSAGE_RESP = 21,
  INPUT_CLAIM_REQ = 22,
  INPUT_GRANT_RESP = 23,
  INPUT_DATA = 24,
  CAMERA = 25,
  KEYFRAME_REQUEST_SIZE = 20,
  APP_MESSAGE_REQ_HEADER = 32,
  APP_MESSAGE_RESP_HEADER = 28,
  INPUT_CLAIM_REQ_SIZE = 48,
  INPUT_GRANT_RESP_SIZE = 48,
  INPUT_DATA_HEADER = 40,
  DESKTOP_SIZE = 32 + VT_NET_KEY_BYTES + 2,
  STATE_PREFIX = 21 + 8 * VT_MAX_ENDPOINTS,
  REFRESH_SIZE = 32,
  VIDEO_PARITY_PERCENT = 2,
  LOSS_TOLERANT_MIN_PARITY = 2,
};

void vt_net_put_grant(uint8_t *bytes, const vt_grant *grant);
vt_grant vt_net_get_grant(const uint8_t *bytes);
size_t vt_net_sanitize_nickname(const char *src, char out[VT_INVITE_NICK_SIZE]);

#endif
