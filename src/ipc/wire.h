#ifndef VULTITAP_IPC_WIRE_H
#define VULTITAP_IPC_WIRE_H

#include "ipc/record.h"

enum {
  VT_IPC_CONTROL_FD = 3,
  VT_IPC_MEDIA_FD = 4,
  VT_IPC_MEDIA_SLOTS = 2 + 64,
  VT_IPC_ORDERED_SLOTS = 16,
  VT_IPC_AUDIO_SLOTS = 16,
  VT_IPC_STREAM_ORDERED_SLOTS = 64,
  VT_IPC_STREAM_ORDERED_MAX_BYTES = 4 * 1024 * 1024,
};

typedef struct {
  vt_ipc_tx active;
  vt_ipc_tx ordered[VT_IPC_ORDERED_SLOTS];
  vt_ipc_tx audio[VT_IPC_AUDIO_SLOTS];
  size_t audio_head, audio_count;
  bool audio_turn;
  uint64_t next_order;
  unsigned ordered_run;
  size_t ordered_head;
  size_t ordered_count;
  vt_ipc_tx *stream_ordered;
  size_t stream_ordered_head;
  size_t stream_ordered_count;
  size_t stream_ordered_bytes;
  vt_ipc_tx latest[VT_IPC_MEDIA_SLOTS];
  unsigned next;
  unsigned active_slot;
  bool active_ordered;
  bool active_audio;
  bool active_stream_ordered;
  uint64_t dropped[VT_IPC_MEDIA_SLOTS];
} vt_ipc_queue;

/* I/O results: 1 complete, 0 would block, -1 EOF or error */
int vt_ipc_read(int fd, vt_ipc_rx *, vt_ipc_kind first, vt_ipc_kind last);
int vt_ipc_write(int fd, vt_ipc_tx *);
int vt_ipc_send(int fd, vt_ipc_header, const uint8_t *, uint64_t deadline);

vt_ipc_tx *vt_ipc_latest(vt_ipc_queue *, unsigned slot);
vt_ipc_tx *vt_ipc_enqueue_audio(vt_ipc_queue *);
vt_ipc_tx *vt_ipc_enqueue_ordered(vt_ipc_queue *);
vt_ipc_tx *vt_ipc_enqueue_stream_ordered(vt_ipc_queue *, size_t record_bytes);
void vt_ipc_commit_stream_ordered(vt_ipc_queue *, size_t record_bytes);
void vt_ipc_abort_stream_ordered(vt_ipc_queue *);
void vt_ipc_drop(vt_ipc_queue *, unsigned slot);
void vt_ipc_drop_streams(vt_ipc_queue *);
void vt_ipc_drop_stream_ordered_seat(vt_ipc_queue *, uint32_t seat);
bool vt_ipc_pending(const vt_ipc_queue *);
int vt_ipc_flush(int fd, vt_ipc_queue *);
void vt_ipc_queue_free(vt_ipc_queue *);

#endif
