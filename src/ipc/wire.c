#define _POSIX_C_SOURCE 200809L

#include "ipc/wire.h"
#include "platform/platform.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

static int receive(int fd, uint8_t *bytes, size_t length, size_t *received) {
  while (*received < length) {
    ssize_t count = recv(fd, bytes + *received, length - *received, 0);
    if (count > 0) {
      *received += (size_t)count;
    } else if (count < 0 && errno == EINTR) {
      continue;
    } else {
      return count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
    }
  }
  return 1;
}

int vt_ipc_read(int fd, vt_ipc_rx *rx, vt_ipc_kind first, vt_ipc_kind last) {
  if (rx->received < VT_IPC_HEADER) {
    int result = receive(fd, rx->bytes, VT_IPC_HEADER, &rx->received);
    if (result != 1) {
      return result;
    }
    if (!vt_ipc_prepare_payload(rx, first, last)) {
      rx->received = 0;
      return -1;
    }
  }
  size_t payload_received = rx->received - VT_IPC_HEADER;
  int result = receive(fd, rx->payload, rx->header.length, &payload_received);
  if (result < 0) {
    rx->received = 0;
    return -1;
  }
  rx->received = VT_IPC_HEADER + payload_received;
  return result;
}

int vt_ipc_write(int fd, vt_ipc_tx *tx) {
  while (tx->sent < tx->length) {
    ssize_t count =
        vt_send_nosigpipe(fd, tx->bytes + tx->sent, tx->length - tx->sent);
    if (count > 0) {
      tx->sent += (size_t)count;
    } else if (count < 0 && errno == EINTR) {
      continue;
    } else {
      return count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
    }
  }
  tx->length = 0;
  tx->sent = 0;
  return 1;
}

int vt_ipc_send(int fd, vt_ipc_header header, const uint8_t *payload,
                uint64_t deadline) {
  uint8_t stack_buf[VT_IPC_HEADER + 512];
  uint8_t *heap_buf = NULL;
  vt_ipc_tx tx = {0};
  if (header.length <= sizeof(stack_buf) - VT_IPC_HEADER) {
    tx.bytes = stack_buf;
    tx.capacity = sizeof(stack_buf);
  } else {
    heap_buf = malloc(VT_IPC_HEADER + (size_t)header.length);
    if (!heap_buf) {
      return -1;
    }
    tx.bytes = heap_buf;
    tx.capacity = VT_IPC_HEADER + (size_t)header.length;
  }
  if (!vt_ipc_record(&tx, header)) {
    free(heap_buf);
    return -1;
  }
  if (header.length) {
    memcpy(tx.bytes + VT_IPC_HEADER, payload, header.length);
  }
  int result;
  while ((result = vt_ipc_write(fd, &tx)) == 0) {
    int timeout = vt_ipc_poll_ms(deadline);
    if (timeout == 0) {
      free(heap_buf);
      return -1;
    }
    struct pollfd event = {fd, POLLOUT, 0};
    int ready = poll(&event, 1, timeout);
    if (ready == 0 || (ready < 0 && errno != EINTR)) {
      free(heap_buf);
      return -1;
    }
  }
  free(heap_buf);
  return result == 1 ? 0 : -1;
}

void vt_ipc_drop(vt_ipc_queue *queue, unsigned slot) {
  if (slot >= VT_IPC_MEDIA_SLOTS) {
    return;
  }
  if (queue->latest[slot].length) {
    queue->dropped[slot]++;
    free(queue->latest[slot].bytes);
    memset(&queue->latest[slot], 0, sizeof(queue->latest[slot]));
  }
}

void vt_ipc_drop_streams(vt_ipc_queue *queue) {
  for (unsigned slot = 2; slot < VT_IPC_MEDIA_SLOTS; slot++) {
    vt_ipc_drop(queue, slot);
  }
  if (queue->stream_ordered) {
    for (size_t i = 0; i < queue->stream_ordered_count; i++) {
      size_t idx =
          (queue->stream_ordered_head + i) % VT_IPC_STREAM_ORDERED_SLOTS;
      free(queue->stream_ordered[idx].bytes);
      memset(&queue->stream_ordered[idx], 0,
             sizeof(queue->stream_ordered[idx]));
    }
    queue->stream_ordered_head = 0;
    queue->stream_ordered_count = 0;
    queue->stream_ordered_bytes = 0;
  }
  if (queue->active_stream_ordered && queue->active.length &&
      queue->active.sent == 0) {
    free(queue->active.bytes);
    memset(&queue->active, 0, sizeof(queue->active));
    queue->active_stream_ordered = false;
    queue->active_ordered = false;
  }
}

static bool record_matches_seat(const vt_ipc_tx *tx, uint32_t seat) {
  if (!tx->bytes || tx->length < VT_IPC_HEADER + 12u) {
    return false;
  }
  uint16_t kind = vt_get16(tx->bytes + 6);
  if (kind != VT_IPC_CAMERA_H264 && kind != VT_IPC_MICROPHONE_SEAT) {
    return false;
  }
  return vt_get32(tx->bytes + VT_IPC_HEADER + 8) == seat;
}

void vt_ipc_drop_stream_ordered_seat(vt_ipc_queue *queue, uint32_t seat) {
  if (!queue || !seat) {
    return;
  }
  if (queue->stream_ordered && queue->stream_ordered_count) {
    vt_ipc_tx kept[VT_IPC_STREAM_ORDERED_SLOTS];
    size_t kept_count = 0;
    size_t kept_bytes = 0;
    for (size_t i = 0; i < queue->stream_ordered_count; i++) {
      size_t idx =
          (queue->stream_ordered_head + i) % VT_IPC_STREAM_ORDERED_SLOTS;
      vt_ipc_tx *tx = &queue->stream_ordered[idx];
      if (record_matches_seat(tx, seat)) {
        free(tx->bytes);
      } else {
        kept[kept_count++] = *tx;
        kept_bytes += tx->length;
      }
      memset(tx, 0, sizeof(*tx));
    }
    for (size_t i = 0; i < kept_count; i++) {
      queue->stream_ordered[i] = kept[i];
    }
    queue->stream_ordered_head = 0;
    queue->stream_ordered_count = kept_count;
    queue->stream_ordered_bytes = kept_bytes;
  }
  if (queue->active_stream_ordered && queue->active.length &&
      queue->active.sent == 0 && record_matches_seat(&queue->active, seat)) {
    free(queue->active.bytes);
    memset(&queue->active, 0, sizeof(queue->active));
    queue->active_stream_ordered = false;
    queue->active_ordered = false;
  }
}

vt_ipc_tx *vt_ipc_latest(vt_ipc_queue *queue, unsigned slot) {
  if (slot >= VT_IPC_MEDIA_SLOTS) {
    return NULL;
  }
  vt_ipc_drop(queue, slot);
  return &queue->latest[slot];
}

vt_ipc_tx *vt_ipc_enqueue_audio(vt_ipc_queue *queue) {
  if (queue->audio_count == VT_IPC_AUDIO_SLOTS) {
    queue->dropped[1]++;
    return NULL;
  }
  size_t idx = (queue->audio_head + queue->audio_count++) % VT_IPC_AUDIO_SLOTS;
  queue->audio[idx].length = 0;
  queue->audio[idx].sent = 0;
  return &queue->audio[idx];
}

vt_ipc_tx *vt_ipc_enqueue_ordered(vt_ipc_queue *queue) {
  if (queue->ordered_count >= VT_IPC_ORDERED_SLOTS) {
    return NULL;
  }
  size_t idx =
      (queue->ordered_head + queue->ordered_count++) % VT_IPC_ORDERED_SLOTS;
  queue->ordered[idx].length = 0;
  queue->ordered[idx].sent = 0;
  queue->ordered[idx].order = ++queue->next_order;
  return &queue->ordered[idx];
}

vt_ipc_tx *vt_ipc_enqueue_stream_ordered(vt_ipc_queue *queue,
                                         size_t record_bytes) {
  if (queue->stream_ordered_count >= VT_IPC_STREAM_ORDERED_SLOTS) {
    return NULL;
  }
  if (record_bytes > VT_IPC_STREAM_ORDERED_MAX_BYTES ||
      queue->stream_ordered_bytes >
          VT_IPC_STREAM_ORDERED_MAX_BYTES - record_bytes) {
    return NULL;
  }
  if (!queue->stream_ordered) {
    queue->stream_ordered =
        calloc(VT_IPC_STREAM_ORDERED_SLOTS, sizeof(*queue->stream_ordered));
    if (!queue->stream_ordered) {
      return NULL;
    }
  }
  size_t idx = (queue->stream_ordered_head + queue->stream_ordered_count++) %
               VT_IPC_STREAM_ORDERED_SLOTS;
  queue->stream_ordered[idx].length = 0;
  queue->stream_ordered[idx].sent = 0;
  queue->stream_ordered[idx].order = ++queue->next_order;
  return &queue->stream_ordered[idx];
}

void vt_ipc_commit_stream_ordered(vt_ipc_queue *queue, size_t record_bytes) {
  queue->stream_ordered_bytes += record_bytes;
}

void vt_ipc_abort_stream_ordered(vt_ipc_queue *queue) {
  if (!queue->stream_ordered || !queue->stream_ordered_count) {
    return;
  }
  queue->stream_ordered_count--;
  size_t idx = (queue->stream_ordered_head + queue->stream_ordered_count) %
               VT_IPC_STREAM_ORDERED_SLOTS;
  free(queue->stream_ordered[idx].bytes);
  memset(&queue->stream_ordered[idx], 0, sizeof(queue->stream_ordered[idx]));
}

bool vt_ipc_pending(const vt_ipc_queue *queue) {
  if (queue->active.length || queue->audio_count || queue->ordered_count ||
      queue->stream_ordered_count) {
    return true;
  }
  for (unsigned slot = 0; slot < VT_IPC_MEDIA_SLOTS; slot++) {
    if (queue->latest[slot].length) {
      return true;
    }
  }
  return false;
}

static unsigned next_latest(const vt_ipc_queue *queue) {
  /* only declarations form a barrier for latest stream samples */
  bool declaration_pending = false;
  for (size_t i = 0; i < queue->ordered_count; i++) {
    const vt_ipc_tx *tx =
        &queue->ordered[(queue->ordered_head + i) % VT_IPC_ORDERED_SLOTS];
    if (tx->length >= VT_IPC_HEADER &&
        vt_get16(tx->bytes + 6) == VT_IPC_STREAMS_DECLARE) {
      declaration_pending = true;
      break;
    }
  }
  for (unsigned i = 0; i < VT_IPC_MEDIA_SLOTS; i++) {
    unsigned slot = (queue->next + i) % VT_IPC_MEDIA_SLOTS;
    if (queue->latest[slot].length && (slot < 2 || !declaration_pending)) {
      return slot;
    }
  }
  return VT_IPC_MEDIA_SLOTS;
}

static void start_ordered(vt_ipc_queue *queue) {
  vt_ipc_tx *head;
  if (queue->ordered_count &&
      (!queue->stream_ordered_count ||
       queue->ordered[queue->ordered_head].order <
           queue->stream_ordered[queue->stream_ordered_head].order)) {
    head = &queue->ordered[queue->ordered_head];
    queue->ordered_head = (queue->ordered_head + 1) % VT_IPC_ORDERED_SLOTS;
    queue->ordered_count--;
  } else {
    head = &queue->stream_ordered[queue->stream_ordered_head];
    queue->stream_ordered_head =
        (queue->stream_ordered_head + 1) % VT_IPC_STREAM_ORDERED_SLOTS;
    queue->stream_ordered_count--;
    queue->stream_ordered_bytes -= head->length;
    queue->active_stream_ordered = true;
  }
  free(queue->active.bytes);
  queue->active = *head;
  *head = (vt_ipc_tx){0};
  queue->active_ordered = true;
}

int vt_ipc_flush(int fd, vt_ipc_queue *queue) {
  for (;;) {
    if (!queue->active.length) {
      bool ordered = queue->ordered_count || queue->stream_ordered_count;
      unsigned slot = !ordered || queue->ordered_run >= 8 ? next_latest(queue)
                                                          : VT_IPC_MEDIA_SLOTS;
      if (queue->audio_count && (!ordered || queue->ordered_run >= 8) &&
          (queue->audio_turn || slot == VT_IPC_MEDIA_SLOTS)) {
        vt_ipc_tx *head = &queue->audio[queue->audio_head];
        free(queue->active.bytes);
        queue->active = *head;
        *head = (vt_ipc_tx){0};
        queue->audio_head = (queue->audio_head + 1) % VT_IPC_AUDIO_SLOTS;
        queue->audio_count--;
        queue->audio_turn = false;
        queue->ordered_run = 0;
        queue->active_audio = true;
      } else if (slot < VT_IPC_MEDIA_SLOTS) {
        /* Keep unsent records replaceable, including their SHM slots. */
        vt_ipc_tx *latest = &queue->latest[slot];
        int result = vt_ipc_write(fd, latest);
        if (result != 1 && !latest->sent) {
          return result;
        }
        queue->audio_turn = true;
        queue->next = (slot + 1) % VT_IPC_MEDIA_SLOTS;
        queue->ordered_run = 0;
        if (result == 1) {
          continue;
        }
        vt_ipc_tx unused = queue->active;
        queue->active = *latest;
        *latest = unused;
        queue->active_slot = slot;
        return result;
      }
      if (!queue->active.length) {
        if (!ordered) {
          return 1;
        }
        start_ordered(queue);
      }
    }
    int result = vt_ipc_write(fd, &queue->active);
    if (result != 1) {
      return result;
    }
    if (queue->active_ordered || queue->active_audio) {
      if (queue->active_ordered && queue->ordered_run < 8) {
        queue->ordered_run++;
      }
      free(queue->active.bytes);
      queue->active = (vt_ipc_tx){0};
      queue->active_ordered = false;
      queue->active_audio = false;
      queue->active_stream_ordered = false;
    }
  }
}

void vt_ipc_queue_free(vt_ipc_queue *queue) {
  free(queue->active.bytes);
  for (size_t i = 0; i < VT_IPC_AUDIO_SLOTS; i++) {
    free(queue->audio[i].bytes);
  }
  for (size_t i = 0; i < VT_IPC_ORDERED_SLOTS; i++) {
    free(queue->ordered[i].bytes);
  }
  if (queue->stream_ordered) {
    for (size_t i = 0; i < VT_IPC_STREAM_ORDERED_SLOTS; i++) {
      free(queue->stream_ordered[i].bytes);
    }
    free(queue->stream_ordered);
    queue->stream_ordered = NULL;
  }
  for (unsigned i = 0; i < VT_IPC_MEDIA_SLOTS; i++) {
    free(queue->latest[i].bytes);
  }
}
