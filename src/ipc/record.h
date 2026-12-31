#ifndef VULTITAP_IPC_RECORD_H
#define VULTITAP_IPC_RECORD_H

#include "apps/app.h"

enum {
  VT_IPC_VERSION = 2,
  VT_IPC_HEADER = 24,
  VT_IPC_CONTROL_MAX = 65536,
  VT_IPC_CHECKPOINT_MAX = 16 * 1024 * 1024,
  VT_IPC_SAMPLE_MAX = 1024 * 1024,
  VT_IPC_TIMEOUT_MS = 500,
  VT_IPC_SLOW_TIMEOUT_MS = 5000,
  VT_IPC_OPEN_TIMEOUT_MS = 15000,
};

typedef enum {
  VT_IPC_REGISTER = 1,
  VT_IPC_OPEN,
  VT_IPC_DESCRIBE,
  VT_IPC_INPUT,
  VT_IPC_RESET_SEAT,
  VT_IPC_BIND_MEDIA,
  VT_IPC_CLOSE,
  VT_IPC_TICK,
  VT_IPC_REPLY,
  VT_IPC_VIDEO,
  VT_IPC_AUDIO,
  VT_IPC_CAMERA,
  VT_IPC_MICROPHONE,
  VT_IPC_CONFIGURE,
  VT_IPC_SNAPSHOT,
  VT_IPC_RESTORE,
  VT_IPC_STREAMS_DECLARE,
  VT_IPC_STREAM_SAMPLE,
  VT_IPC_NOTICE,
  /* encoded Annex B H.264 access unit passthrough (value 20 retired) */
  VT_IPC_VIDEO_H264 = 21,
  /* shared-memory raw video ring setup (control) and frame handoff (media) */
  VT_IPC_VIDEO_SHM_INIT,
  VT_IPC_VIDEO_SHM,
  /* raw planar YUV420P video fallback over socket */
  VT_IPC_VIDEO_YUV,
  /* encoded Annex B HEVC (H.265) access unit or slice passthrough */
  VT_IPC_VIDEO_HEVC,
  /* opaque app request/reply message over the control socket */
  VT_IPC_MESSAGE,
  /* declared-input opaque payload and reset over the control socket */
  VT_IPC_INPUT_DATA,
  VT_IPC_INPUT_RESET,
  /* encoded Annex B H.264 camera frame from host to helper over media socket */
  VT_IPC_CAMERA_H264,
  /* per-seat microphone PCM with actual seat lease for multi-media apps */
  VT_IPC_MICROPHONE_SEAT,
} vt_ipc_kind;

typedef struct {
  vt_ipc_kind kind;
  uint32_t length;
  uint64_t generation;
  uint64_t request;
} vt_ipc_header;

typedef struct {
  vt_ipc_header header;
  uint8_t bytes[VT_IPC_HEADER];
  uint8_t *payload;
  size_t capacity;
  size_t received;
} vt_ipc_rx;

typedef struct {
  uint8_t *bytes;
  size_t capacity;
  size_t length;
  size_t sent;
  uint64_t order;
} vt_ipc_tx;

void vt_put16(uint8_t *, uint16_t);
void vt_put32(uint8_t *, uint32_t);
void vt_put64(uint8_t *, uint64_t);
uint16_t vt_get16(const uint8_t *);
uint32_t vt_get32(const uint8_t *);
uint64_t vt_get64(const uint8_t *);
int16_t vt_get_s16(const uint8_t *);
int32_t vt_get_s32(const uint8_t *);

uint64_t vt_ipc_now(void);
uint64_t vt_ipc_deadline(void);
uint64_t vt_ipc_deadline_ms(uint64_t ms);
int vt_ipc_poll_ms(uint64_t deadline);

/* validate a complete header in rx->bytes and reserve its payload buffer */
bool vt_ipc_prepare_payload(vt_ipc_rx *, vt_ipc_kind first, vt_ipc_kind last);
void vt_ipc_consume(vt_ipc_rx *);
void vt_ipc_rx_free(vt_ipc_rx *);
uint8_t *vt_ipc_record(vt_ipc_tx *, vt_ipc_header);

#endif
