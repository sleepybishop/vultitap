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
  if (!queue->active_ordered && queue->active_slot == slot &&
      queue->active.length && queue->active.sent == 0) {
    queue->dropped[slot]++;
    free(queue->active.bytes);
    memset(&queue->active, 0, sizeof(queue->active));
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
  }
}

vt_ipc_tx *vt_ipc_latest(vt_ipc_queue *queue, unsigned slot) {
  if (slot >= VT_IPC_MEDIA_SLOTS) {
    return NULL;
  }
  vt_ipc_drop(queue, slot);
  return &queue->latest[slot];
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
  if (queue->stream_ordered_count &&
      queue->stream_ordered_bytes + record_bytes >
          VT_IPC_STREAM_ORDERED_MAX_BYTES) {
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
  if (queue->active.length || queue->ordered_count ||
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

int vt_ipc_flush(int fd, vt_ipc_queue *queue) {
  while (vt_ipc_pending(queue)) {
    if (!queue->active.length) {
      bool control_first =
          queue->ordered_count &&
          (!queue->stream_ordered_count ||
           queue->ordered[queue->ordered_head].order <
               queue->stream_ordered[queue->stream_ordered_head].order);
      bool media_turn = false;
      if (queue->ordered_run >= 8) {
        for (unsigned slot = 0; slot < VT_IPC_MEDIA_SLOTS; slot++) {
          media_turn |=
              queue->latest[slot].length && (!queue->ordered_count || slot < 2);
        }
      }
      if (control_first && !media_turn) {
        size_t idx = queue->ordered_head;
        free(queue->active.bytes);
        queue->active = queue->ordered[idx];
        memset(&queue->ordered[idx], 0, sizeof(queue->ordered[idx]));
        queue->ordered_head = (idx + 1) % VT_IPC_ORDERED_SLOTS;
        queue->ordered_count--;
        queue->active_ordered = true;
        queue->active_stream_ordered = false;
      } else if (queue->stream_ordered_count && !media_turn) {
        size_t idx = queue->stream_ordered_head;
        size_t len = queue->stream_ordered[idx].length;
        free(queue->active.bytes);
        queue->active = queue->stream_ordered[idx];
        memset(&queue->stream_ordered[idx], 0,
               sizeof(queue->stream_ordered[idx]));
        queue->stream_ordered_head = (idx + 1) % VT_IPC_STREAM_ORDERED_SLOTS;
        queue->stream_ordered_count--;
        if (queue->stream_ordered_bytes >= len) {
          queue->stream_ordered_bytes -= len;
        } else {
          queue->stream_ordered_bytes = 0;
        }
        queue->active_ordered = true;
        queue->active_stream_ordered = true;
      } else {
        unsigned found = VT_IPC_MEDIA_SLOTS;
        for (unsigned offset = 0; offset < VT_IPC_MEDIA_SLOTS; offset++) {
          unsigned slot = (queue->next + offset) % VT_IPC_MEDIA_SLOTS;
          if (queue->latest[slot].length &&
              (!queue->ordered_count || slot < 2)) {
            found = slot;
            break;
          }
        }
        if (found == VT_IPC_MEDIA_SLOTS) {
          break;
        }
        vt_ipc_tx unused = queue->active;
        queue->active = queue->latest[found];
        queue->latest[found] = unused;
        queue->active_slot = found;
        queue->active_ordered = false;
        queue->active_stream_ordered = false;
        queue->next = (found + 1) % VT_IPC_MEDIA_SLOTS;
      }
    }
    bool was_ordered = queue->active_ordered;
    int result = vt_ipc_write(fd, &queue->active);
    if (result != 1) {
      return result;
    }
    queue->ordered_run =
        was_ordered ? (queue->ordered_run < 8 ? queue->ordered_run + 1 : 8) : 0;
    if (was_ordered) {
      /* release ordered buffers so large records do not stay pinned in slots */
      free(queue->active.bytes);
      memset(&queue->active, 0, sizeof(queue->active));
    }
    queue->active_ordered = false;
    queue->active_stream_ordered = false;
  }
  return 1;
}

void vt_ipc_queue_free(vt_ipc_queue *queue) {
  free(queue->active.bytes);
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
