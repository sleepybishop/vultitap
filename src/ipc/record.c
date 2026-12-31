#define _POSIX_C_SOURCE 200809L

#include "ipc/record.h"

#include <limits.h>
#include <stdlib.h>
#include <time.h>

void vt_put16(uint8_t *bytes, uint16_t value) {
  bytes[0] = (uint8_t)(value >> 8);
  bytes[1] = (uint8_t)value;
}

void vt_put32(uint8_t *bytes, uint32_t value) {
  vt_put16(bytes, (uint16_t)(value >> 16));
  vt_put16(bytes + 2, (uint16_t)value);
}

void vt_put64(uint8_t *bytes, uint64_t value) {
  vt_put32(bytes, (uint32_t)(value >> 32));
  vt_put32(bytes + 4, (uint32_t)value);
}

uint16_t vt_get16(const uint8_t *bytes) {
  return (uint16_t)((uint16_t)bytes[0] << 8 | bytes[1]);
}

uint32_t vt_get32(const uint8_t *bytes) {
  return (uint32_t)vt_get16(bytes) << 16 | vt_get16(bytes + 2);
}

uint64_t vt_get64(const uint8_t *bytes) {
  return (uint64_t)vt_get32(bytes) << 32 | vt_get32(bytes + 4);
}

int16_t vt_get_s16(const uint8_t *bytes) {
  uint16_t value = vt_get16(bytes);
  return value <= INT16_MAX ? (int16_t)value
                            : (int16_t)(-1 - (int)(UINT16_MAX - value));
}

int32_t vt_get_s32(const uint8_t *bytes) {
  uint32_t value = vt_get32(bytes);
  return value <= INT32_MAX ? (int32_t)value
                            : -1 - (int32_t)(UINT32_MAX - value);
}

uint64_t vt_ipc_now(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
    abort();
  }
  return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
}

uint64_t vt_ipc_deadline_ms(uint64_t ms) {
  return vt_ipc_now() + ms * UINT64_C(1000000);
}

uint64_t vt_ipc_deadline(void) { return vt_ipc_deadline_ms(VT_IPC_TIMEOUT_MS); }

int vt_ipc_poll_ms(uint64_t deadline) {
  if (deadline == UINT64_MAX) {
    return -1;
  }
  uint64_t now = vt_ipc_now();
  if (now >= deadline) {
    return 0;
  }
  uint64_t ns = deadline - now;
  uint64_t ms = ns / 1000000 + (ns % 1000000 != 0);
  return ms > INT_MAX ? INT_MAX : (int)ms;
}

static bool valid_length(vt_ipc_kind kind, uint32_t length) {
  switch (kind) {
  case VT_IPC_REGISTER:
    return length == 4;
  case VT_IPC_RESET_SEAT:
    return length == 4 || length == 12;
  case VT_IPC_OPEN:
    return length >= 24 && length <= VT_IPC_CONTROL_MAX;
  case VT_IPC_INPUT:
    return length == 32 || length == 40;
  case VT_IPC_BIND_MEDIA:
    return length == 12;
  case VT_IPC_DESCRIBE:
  case VT_IPC_CLOSE:
    return length == 0;
  case VT_IPC_TICK:
    return length == 8;
  case VT_IPC_REPLY:
    return length >= 4 && length <= 4 + VT_IPC_CHECKPOINT_MAX;
  case VT_IPC_VIDEO:
    return length >= 28 &&
           length <= 28 + 12 * VT_MAX_ENDPOINTS + 2 * VT_VIDEO_MAX_PIXELS;
  case VT_IPC_VIDEO_H264:
  case VT_IPC_VIDEO_HEVC:
    return length > 29 &&
           length <= 29 + 12 * VT_MAX_ENDPOINTS + VT_VIDEO_ENCODED_MAX;
  case VT_IPC_VIDEO_SHM_INIT:
    return length == 8;
  case VT_IPC_VIDEO_SHM:
    return length >= 36 && length <= 36 + 12 * VT_MAX_ENDPOINTS;
  case VT_IPC_VIDEO_YUV:
    return length >= 28 &&
           length <= 28 + 12 * VT_MAX_ENDPOINTS + (3 * VT_VIDEO_MAX_PIXELS) / 2;
  case VT_IPC_CAMERA:
    return length >= 32 && length <= 32 + 2 * VT_VIDEO_PIXELS;
  case VT_IPC_CAMERA_H264:
    return length > 29 && length <= 29 + VT_VIDEO_ENCODED_MAX;
  case VT_IPC_AUDIO:
    return length >= 20 && length <= 20 + 4 * VT_AUDIO_FRAMES;
  case VT_IPC_MICROPHONE:
    return length >= 28 && length <= 28 + 4 * VT_AUDIO_FRAMES;
  case VT_IPC_MICROPHONE_SEAT:
    return length >= 32 && length <= 32 + 4 * VT_AUDIO_FRAMES;
  case VT_IPC_CONFIGURE:
    return length <= VT_IPC_CONTROL_MAX;
  case VT_IPC_MESSAGE:
    return length <= VT_APP_MSG_MAX;
  case VT_IPC_INPUT_DATA:
    return length >= 21 && length <= 20 + 63 + VT_INPUT_DATA_MAX;
  case VT_IPC_INPUT_RESET:
    return length >= 11 && length <= 10 + 63;
  case VT_IPC_SNAPSHOT:
    return length == 0;
  case VT_IPC_RESTORE:
    return length > 0 && length <= VT_IPC_CHECKPOINT_MAX;
  case VT_IPC_STREAMS_DECLARE:
    return length >= 28 && length <= 16384;
  case VT_IPC_STREAM_SAMPLE:
    return length > 24 && length <= 24 + VT_IPC_SAMPLE_MAX;
  case VT_IPC_NOTICE:
    return length >= 5 && length <= 4 + VT_NOTICE_MAX;
  }
  return false;
}

static bool valid_kind_in_range(vt_ipc_kind kind, vt_ipc_kind first,
                                vt_ipc_kind last) {
  if (kind < first || kind > last) {
    return false;
  }
  if (first == VT_IPC_VIDEO && last == VT_IPC_VIDEO_HEVC) {
    /* media socket from helper to host */
    switch (kind) {
    case VT_IPC_VIDEO:
    case VT_IPC_AUDIO:
    case VT_IPC_STREAMS_DECLARE:
    case VT_IPC_STREAM_SAMPLE:
    case VT_IPC_NOTICE:
    case VT_IPC_VIDEO_H264:
    case VT_IPC_VIDEO_SHM:
    case VT_IPC_VIDEO_YUV:
    case VT_IPC_VIDEO_HEVC:
      return true;
    default:
      return false;
    }
  }
  if (first == VT_IPC_OPEN && last == VT_IPC_INPUT_RESET) {
    /* control socket from host to helper */
    switch (kind) {
    case VT_IPC_OPEN:
    case VT_IPC_DESCRIBE:
    case VT_IPC_INPUT:
    case VT_IPC_RESET_SEAT:
    case VT_IPC_BIND_MEDIA:
    case VT_IPC_CLOSE:
    case VT_IPC_TICK:
    case VT_IPC_CONFIGURE:
    case VT_IPC_SNAPSHOT:
    case VT_IPC_RESTORE:
    case VT_IPC_VIDEO_SHM_INIT:
    case VT_IPC_MESSAGE:
    case VT_IPC_INPUT_DATA:
    case VT_IPC_INPUT_RESET:
      return true;
    default:
      return false;
    }
  }
  if (first == VT_IPC_CAMERA && last == VT_IPC_MICROPHONE_SEAT) {
    /* media socket from host to helper */
    switch (kind) {
    case VT_IPC_CAMERA:
    case VT_IPC_MICROPHONE:
    case VT_IPC_CAMERA_H264:
    case VT_IPC_MICROPHONE_SEAT:
      return true;
    default:
      return false;
    }
  }
  return true;
}

bool vt_ipc_prepare_payload(vt_ipc_rx *rx, vt_ipc_kind first,
                            vt_ipc_kind last) {
  uint16_t version = vt_get16(rx->bytes + 4);
  unsigned kind = vt_get16(rx->bytes + 6);
  uint32_t length = vt_get32(rx->bytes);
  if (version != VT_IPC_VERSION ||
      !valid_kind_in_range((vt_ipc_kind)kind, first, last) ||
      !valid_length((vt_ipc_kind)kind, length)) {
    return false;
  }
  if (length > rx->capacity) {
    uint8_t *payload = realloc(rx->payload, length);
    if (!payload) {
      return false;
    }
    rx->payload = payload;
    rx->capacity = length;
  }
  rx->header =
      (vt_ipc_header){(vt_ipc_kind)kind, length, vt_get64(rx->bytes + 8),
                      vt_get64(rx->bytes + 16)};
  return true;
}

void vt_ipc_consume(vt_ipc_rx *rx) { rx->received = 0; }

void vt_ipc_rx_free(vt_ipc_rx *rx) {
  free(rx->payload);
  rx->payload = NULL;
  rx->capacity = 0;
  rx->received = 0;
}

uint8_t *vt_ipc_record(vt_ipc_tx *tx, vt_ipc_header header) {
  size_t length = VT_IPC_HEADER + (size_t)header.length;
  if (!valid_length(header.kind, header.length)) {
    return NULL;
  }
  if (length > tx->capacity) {
    uint8_t *bytes = realloc(tx->bytes, length);
    if (!bytes) {
      return NULL;
    }
    tx->bytes = bytes;
    tx->capacity = length;
  }
  vt_put32(tx->bytes, header.length);
  vt_put16(tx->bytes + 4, VT_IPC_VERSION);
  vt_put16(tx->bytes + 6, (uint16_t)header.kind);
  vt_put64(tx->bytes + 8, header.generation);
  vt_put64(tx->bytes + 16, header.request);
  tx->length = length;
  tx->sent = 0;
  return tx->bytes + VT_IPC_HEADER;
}
