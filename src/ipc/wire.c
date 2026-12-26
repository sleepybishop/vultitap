#define _POSIX_C_SOURCE 200809L

#include "ipc/wire.h"
#include "platform/platform.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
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
  case VT_IPC_RESET_SEAT:
    return length == 4;
  case VT_IPC_OPEN:
    return length >= 24 && length <= VT_IPC_CONTROL_MAX;
  case VT_IPC_INPUT:
    return length == 32;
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
           length <= 28 + 12 * VT_MAX_ENDPOINTS + 2 * VT_VIDEO_PIXELS;
  case VT_IPC_CAMERA:
    return length >= 32 && length <= 32 + 2 * VT_VIDEO_PIXELS;
  case VT_IPC_AUDIO:
    return length >= 20 && length <= 20 + 4 * VT_AUDIO_FRAMES;
  case VT_IPC_MICROPHONE:
    return length >= 28 && length <= 28 + 4 * VT_AUDIO_FRAMES;
  case VT_IPC_CONFIGURE:
    return length <= VT_IPC_CONTROL_MAX;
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
    uint16_t version = vt_get16(rx->bytes + 4);
    unsigned kind = vt_get16(rx->bytes + 6);
    uint32_t length = vt_get32(rx->bytes);
    if (version != VT_IPC_VERSION || kind < (unsigned)first ||
        kind > (unsigned)last || !valid_length((vt_ipc_kind)kind, length)) {
      rx->received = 0;
      return -1;
    }
    if (length > rx->capacity) {
      uint8_t *payload = realloc(rx->payload, length);
      if (!payload) {
        rx->received = 0;
        return -1;
      }
      rx->payload = payload;
      rx->capacity = length;
    }
    rx->header =
        (vt_ipc_header){(vt_ipc_kind)kind, length, vt_get64(rx->bytes + 8),
                        vt_get64(rx->bytes + 16)};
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
    queue->latest[slot].length = 0;
  }
  if (!queue->active_ordered && queue->active_slot == slot &&
      queue->active.length && queue->active.sent == 0) {
    queue->dropped[slot]++;
    queue->active.length = 0;
  }
}

void vt_ipc_drop_streams(vt_ipc_queue *queue) {
  for (unsigned slot = 2; slot < VT_IPC_MEDIA_SLOTS; slot++) {
    vt_ipc_drop(queue, slot);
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
  return &queue->ordered[idx];
}

bool vt_ipc_pending(const vt_ipc_queue *queue) {
  if (queue->active.length || queue->ordered_count) {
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
      if (queue->ordered_count) {
        size_t idx = queue->ordered_head;
        vt_ipc_tx unused = queue->active;
        queue->active = queue->ordered[idx];
        queue->ordered[idx] = unused;
        queue->ordered[idx].length = 0;
        queue->ordered[idx].sent = 0;
        queue->ordered_head = (idx + 1) % VT_IPC_ORDERED_SLOTS;
        queue->ordered_count--;
        queue->active_ordered = true;
      } else {
        unsigned found = VT_IPC_MEDIA_SLOTS;
        for (unsigned offset = 0; offset < VT_IPC_MEDIA_SLOTS; offset++) {
          unsigned slot = (queue->next + offset) % VT_IPC_MEDIA_SLOTS;
          if (queue->latest[slot].length) {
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
        queue->next = (found + 1) % VT_IPC_MEDIA_SLOTS;
      }
    }
    int result = vt_ipc_write(fd, &queue->active);
    if (result != 1) {
      return result;
    }
  }
  return 1;
}

void vt_ipc_queue_free(vt_ipc_queue *queue) {
  free(queue->active.bytes);
  for (size_t i = 0; i < VT_IPC_ORDERED_SLOTS; i++) {
    free(queue->ordered[i].bytes);
  }
  for (unsigned i = 0; i < VT_IPC_MEDIA_SLOTS; i++) {
    free(queue->latest[i].bytes);
  }
}
