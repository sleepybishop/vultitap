#ifndef VULTITAP_IPC_WIRE_H
#define VULTITAP_IPC_WIRE_H

#include "apps/app.h"

enum {
  VT_IPC_VERSION = 2,
  VT_IPC_HEADER = 24,
  VT_IPC_CONTROL_MAX = 65536,
  VT_IPC_CHECKPOINT_MAX = 16 * 1024 * 1024,
  VT_IPC_SAMPLE_MAX = 1024 * 1024,
  VT_IPC_TIMEOUT_MS = 500,
  VT_IPC_SLOW_TIMEOUT_MS = 5000,
  VT_IPC_CONTROL_FD = 3,
  VT_IPC_MEDIA_FD = 4,
  VT_IPC_MEDIA_SLOTS = 2 + 64,
  VT_IPC_ORDERED_SLOTS = 16,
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
} vt_ipc_tx;

typedef struct {
  vt_ipc_tx active;
  vt_ipc_tx ordered[VT_IPC_ORDERED_SLOTS];
  size_t ordered_head;
  size_t ordered_count;
  vt_ipc_tx latest[VT_IPC_MEDIA_SLOTS];
  unsigned next;
  unsigned active_slot;
  bool active_ordered;
  uint64_t dropped[VT_IPC_MEDIA_SLOTS];
} vt_ipc_queue;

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
/* I/O results: 1 complete, 0 would block, -1 EOF or error */
int vt_ipc_read(int fd, vt_ipc_rx *, vt_ipc_kind first, vt_ipc_kind last);
void vt_ipc_consume(vt_ipc_rx *);
void vt_ipc_rx_free(vt_ipc_rx *);
uint8_t *vt_ipc_record(vt_ipc_tx *, vt_ipc_header);
int vt_ipc_write(int fd, vt_ipc_tx *);
int vt_ipc_send(int fd, vt_ipc_header, const uint8_t *, uint64_t deadline);

vt_ipc_tx *vt_ipc_latest(vt_ipc_queue *, unsigned slot);
vt_ipc_tx *vt_ipc_enqueue_ordered(vt_ipc_queue *);
void vt_ipc_drop(vt_ipc_queue *, unsigned slot);
void vt_ipc_drop_streams(vt_ipc_queue *);
bool vt_ipc_pending(const vt_ipc_queue *);
int vt_ipc_flush(int fd, vt_ipc_queue *);
void vt_ipc_queue_free(vt_ipc_queue *);

#endif
