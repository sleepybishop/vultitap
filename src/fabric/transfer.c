#define _POSIX_C_SOURCE 200809L
#include "fabric/transfer.h"
#include "ipc/wire.h"
#include "platform/platform.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define REPLY_RETRY_NS UINT64_C(5000000)
#define REFUSAL_TIMEOUT_NS UINT64_C(3000000000)
#define HEARTBEAT_NS UINT64_C(1000000000)
enum { REFUSAL_SLOTS = 32 };

typedef struct {
  uint32_t peer, operator_id;
  uint64_t retry_at, deadline, size;
  unsigned reason;
} refusal;

const qlinq_stream_config_t vt_transfer_control = {
    .name = "transfer/control",
    .content_type = QLINQ_CONTENT_DATA,
    .delivery = QLINQ_DELIVERY_RELIABLE};
const qlinq_stream_config_t vt_transfer_data = {
    .name = "transfer/data",
    .content_type = QLINQ_CONTENT_DATA,
    .delivery = QLINQ_DELIVERY_RELIABLE};
void vt_transfer_encode(uint8_t *p, unsigned op, uint64_t id, uint64_t offset,
                        uint64_t size) {
  memcpy(p, "VTF1", 4);
  vt_put32(p + 4, op);
  vt_put64(p + 8, id);
  vt_put64(p + 16, offset);
  vt_put64(p + 24, size);
}

bool vt_transfer_decode(const void *v, size_t n, unsigned *op, uint64_t *id,
                        uint64_t *offset, uint64_t *size) {
  const uint8_t *p = v;
  if (!p || n < VT_XFER_HEADER || memcmp(p, "VTF1", 4))
    return false;
  *op = vt_get32(p + 4);
  *id = vt_get64(p + 8);
  *offset = vt_get64(p + 16);
  *size = vt_get64(p + 24);
  return true;
}

/* the context thread owns protocol state; it posts one job at a time under
 * mutex and leaves its payload untouched until the worker marks it done.
 * only the cancellation flag can change while the handler is running. */
struct vt_transfer {
  qlinq_endpoint_t *endpoint;
  qlinq_stream_t *control, *data, *reply;
  vt_transfer_handler handler;
  void *context;
  vt_wake wake;
  pthread_t thread;
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  bool stop, job, done, active, finish;
  atomic_bool cancel;
  unsigned operation;
  int result;
  uint32_t peer, operator_id;
  uint64_t retry_at, heartbeat_at;
  uint64_t id, next_id, size, offset, received, advertised, deadline, sequence;
  unsigned head, count;
  struct {
    size_t len;
    uint8_t bytes[VT_XFER_CHUNK];
  } queue[VT_XFER_RECORDS];
  size_t length, window;
  uint8_t payload[VT_XFER_CHUNK];
  char app[64], sha[65];
  uint8_t response[VT_XFER_HEADER];
  bool pending, admitted;
  refusal refusals[REFUSAL_SLOTS];
  size_t refusal_count;
};

static void *worker(void *arg) {
  vt_transfer *t = arg;
  pthread_mutex_lock(&t->mutex);
  for (;;) {
    while (!t->job && !t->stop)
      pthread_cond_wait(&t->cond, &t->mutex);
    if (t->stop)
      break;
    unsigned op = t->operation;
    pthread_mutex_unlock(&t->mutex);
    int r = t->handler(t->context, op, t->app, t->sha, t->size, t->offset,
                       t->payload, t->length, &t->cancel);
    pthread_mutex_lock(&t->mutex);
    t->result = r;
    t->job = false;
    t->done = true;
    vt_wake_signal(t->wake.write_fd);
  }
  pthread_mutex_unlock(&t->mutex);
  return NULL;
}

static void queue(vt_transfer *t, unsigned op) {
  t->operation = op;
  t->job = true;
  t->done = false;
  pthread_cond_signal(&t->cond);
}

static void response(vt_transfer *t, unsigned op, uint64_t value) {
  uint64_t id = op == VT_XFER_HEARTBEAT && !t->admitted ? 0 : t->id;
  vt_transfer_encode(t->response, op, id, value, t->size);
  t->pending = true;
}

vt_transfer *vt_transfer_open(qlinq_endpoint_t *ep, vt_transfer_handler fn,
                              void *ctx) {
  vt_transfer *t = calloc(1, sizeof(*t));
  if (!t)
    return NULL;
  atomic_init(&t->cancel, false);
  t->wake = (vt_wake){.read_fd = -1, .write_fd = -1};
  t->endpoint = ep;
  t->window = VT_XFER_WINDOW;
  t->handler = fn;
  t->context = ctx;
  t->control = qlinq_subscribe(ep, &vt_transfer_control);
  t->data = qlinq_subscribe(ep, &vt_transfer_data);
  t->reply = qlinq_publish(ep, &vt_transfer_control);
  if (!t->control || !t->data || !t->reply || !vt_wake_open(&t->wake)) {
    if (t->control)
      qlinq_stream_close(t->control);
    if (t->data)
      qlinq_stream_close(t->data);
    if (t->reply)
      qlinq_stream_close(t->reply);
    vt_wake_close(&t->wake);
    free(t);
    return NULL;
  }
  pthread_mutex_init(&t->mutex, NULL);
  pthread_cond_init(&t->cond, NULL);
  if (pthread_create(&t->thread, NULL, worker, t)) {
    qlinq_stream_close(t->control);
    qlinq_stream_close(t->data);
    qlinq_stream_close(t->reply);
    vt_wake_close(&t->wake);
    pthread_mutex_destroy(&t->mutex);
    pthread_cond_destroy(&t->cond);
    free(t);
    return NULL;
  }
  return t;
}

uint32_t vt_transfer_peer(const vt_transfer *t) {
  return t && (t->active || t->pending) ? t->peer : 0;
}

bool vt_transfer_needs_poll(const vt_transfer *t) {
  return t && (vt_transfer_peer(t) || t->refusal_count);
}

int vt_transfer_wake_fd(const vt_transfer *t) {
  return t ? t->wake.read_fd : -1;
}

uint64_t vt_transfer_retry_at(const vt_transfer *t) {
  if (!t)
    return UINT64_MAX;
  uint64_t next = UINT64_MAX;
  if (t->pending) {
    if (!t->retry_at)
      return 0;
    next = t->retry_at;
  }
  /* Once cancelled, an expired deadline would busy-poll the worker. */
  if (t->active && !t->cancel && t->operation != VT_XFER_CANCEL) {
    if (t->deadline < next)
      next = t->deadline;
    if (!t->pending && t->heartbeat_at < next)
      next = t->heartbeat_at;
  }
  for (size_t i = 0; i < t->refusal_count; ++i)
    if (t->refusals[i].retry_at < next)
      next = t->refusals[i].retry_at;
  return next;
}

bool vt_transfer_receives(const vt_transfer *t, const qlinq_stream_t *stream) {
  return t && (stream == t->control || stream == t->data);
}

void vt_transfer_record_limit(vt_transfer *t, size_t limit) {
  if (!t || t->active)
    return;
  size_t payload = limit > VT_XFER_HEADER ? limit - VT_XFER_HEADER : 0;
  t->window =
      (payload < VT_XFER_CHUNK ? payload : VT_XFER_CHUNK) * VT_XFER_RECORDS;
}

/* a terminal send failure cannot carry an error reply; close just this
 * operator connection so its CLI need not wait for the idle deadline */
enum send_status { SENT, RETRY, FAILED };
static enum send_status send_reply(vt_transfer *t, uint32_t peer,
                                   const uint8_t *bytes) {
  qlinq_record_t r = {.sequence = t->sequence + 1,
                      .group_id = vt_get64(bytes + 8),
                      .data = bytes,
                      .size = VT_XFER_HEADER,
                      .priority = 32};
  switch (qlinq_stream_send_peer(t->reply, peer, &r)) {
  case QLINQ_SEND_SENT:
  case QLINQ_SEND_BUFFERED:
    ++t->sequence;
    return SENT;
  case QLINQ_SEND_WOULD_BLOCK:
  case QLINQ_SEND_NO_SUBSCRIBERS:
    return RETRY;
  default:
    qlinq_endpoint_disconnect_peer(t->endpoint, peer, "transfer reply failed");
    return FAILED;
  }
}

void vt_transfer_poll(vt_transfer *t, uint32_t operator_id) {
  if (!vt_transfer_peer(t))
    return;
  bool authorized = operator_id && operator_id == t->operator_id;
  pthread_mutex_lock(&t->mutex);
  uint64_t now = vt_ipc_now();
  if (!authorized || now >= t->deadline)
    t->pending = false;
  if (t->active && (!authorized || now >= t->deadline))
    t->cancel = true;
  if (t->done) {
    t->done = false;
    unsigned op = t->operation;
    if (op == VT_XFER_CANCEL) {
      t->active = false;
      t->cancel = false;
      if (!t->pending)
        t->peer = 0;
    } else if (t->cancel) {
      queue(t, VT_XFER_CANCEL);
    } else if (t->result <= 0) {
      response(t, VT_XFER_ERROR,
               t->result ? (uint64_t)-t->result : VT_XFER_INVALID);
      queue(t, VT_XFER_CANCEL);
    } else if (op == VT_XFER_OFFER) {
      if (t->result >= VT_XFER_STAGED) {
        response(t, VT_XFER_HAVE, (uint64_t)t->result);
        t->active = false;
      } else {
        response(t, VT_XFER_ACCEPT, vt_transfer_limit(t->size, 0, t->window));
      }
    } else if (op == VT_XFER_DATA) {
      t->offset += t->length;
      response(t, VT_XFER_CREDIT, t->offset);
    } else if (op == VT_XFER_FINISH) {
      response(t, VT_XFER_COMMITTED, t->offset);
      t->active = false;
    }
    t->deadline = now + VT_XFER_IDLE_NS;
  }
  if (t->active && !t->job && !t->done) {
    if (t->cancel)
      queue(t, VT_XFER_CANCEL);
    else if (t->count) {
      t->length = t->queue[t->head].len;
      memcpy(t->payload, t->queue[t->head].bytes, t->length);
      t->head = (t->head + 1) % VT_XFER_RECORDS;
      t->count--;
      queue(t, VT_XFER_DATA);
    } else if (t->finish && t->offset == t->size)
      queue(t, VT_XFER_FINISH);
  }
  /* the listener's QUIC idle timeout is 5 s, shorter than disk operations
   * allowed here; ACK-eliciting control traffic must not count as progress */
  if (t->active && !t->pending && !t->cancel &&
      t->operation != VT_XFER_CANCEL && now >= t->heartbeat_at)
    response(t, VT_XFER_HEARTBEAT, 0);
  if (t->pending && authorized && now >= t->retry_at) {
    enum send_status sent = send_reply(t, t->peer, t->response);
    if (sent == SENT) {
      t->retry_at = 0;
      t->heartbeat_at = now + HEARTBEAT_NS;
      unsigned op = vt_get32(t->response + 4);
      if (op == VT_XFER_ACCEPT)
        t->admitted = true;
      if (op == VT_XFER_ACCEPT || op == VT_XFER_CREDIT)
        t->advertised = vt_transfer_limit(t->size, t->offset, t->window);
      t->pending = false;
    } else if (sent == RETRY) {
      t->retry_at = now + REPLY_RETRY_NS;
    } else {
      t->pending = false;
      t->cancel = true;
    }
  }
  pthread_mutex_unlock(&t->mutex);
}

/* refuse a second offer without changing the admitted transfer or returning
 * its identity; only an attached operator can reach this path */
static enum send_status send_refusal(vt_transfer *t, uint32_t peer,
                                     uint64_t size, unsigned reason) {
  uint8_t buf[VT_XFER_HEADER];
  vt_transfer_encode(buf, VT_XFER_ERROR, 0, reason, size);
  return send_reply(t, peer, buf);
}

static void forget_refusal(vt_transfer *t, uint32_t peer) {
  for (size_t i = 0; i < t->refusal_count; ++i)
    if (t->refusals[i].peer == peer) {
      t->refusals[i] = t->refusals[--t->refusal_count];
      return;
    }
}

static void refuse(vt_transfer *t, uint32_t peer, uint32_t operator_id,
                   uint64_t size, unsigned reason) {
  if (send_refusal(t, peer, size, reason) != RETRY ||
      t->refusal_count == REFUSAL_SLOTS)
    return;
  uint64_t now = vt_ipc_now();
  t->refusals[t->refusal_count++] =
      (refusal){.peer = peer,
                .operator_id = operator_id,
                .size = size,
                .reason = reason,
                .retry_at = now + REPLY_RETRY_NS,
                .deadline = now + REFUSAL_TIMEOUT_NS};
}

void vt_transfer_poll_refusals(vt_transfer *t,
                               uint32_t (*lookup)(void *, uint32_t),
                               void *context) {
  if (!t || !t->refusal_count)
    return;
  uint64_t now = vt_ipc_now();
  for (size_t i = t->refusal_count; i-- > 0;) {
    refusal *f = &t->refusals[i];
    if (now < f->retry_at)
      continue;
    if (now < f->deadline && lookup(context, f->peer) == f->operator_id &&
        send_refusal(t, f->peer, f->size, f->reason) == RETRY)
      f->retry_at = now + REPLY_RETRY_NS;
    else
      *f = t->refusals[--t->refusal_count];
  }
}

void vt_transfer_event(vt_transfer *t, const qlinq_event_t *e,
                       uint32_t operator_id) {
  if (!t || !e->peer_id)
    return;
  if (e->type == QLINQ_EVENT_PEER_DISCONNECTED) {
    forget_refusal(t, e->peer_id);
    if (e->peer_id == t->peer) {
      pthread_mutex_lock(&t->mutex);
      t->cancel = true;
      t->pending = false;
      if (!t->active && !t->job) {
        t->peer = 0;
        t->cancel = false;
      }
      pthread_mutex_unlock(&t->mutex);
    }
    return;
  }
  if (e->peer_id == t->peer && (t->active || t->pending) &&
      t->operator_id != operator_id) {
    t->cancel = true;
    t->pending = false;
    return;
  }
  if (!operator_id || e->type != QLINQ_EVENT_RECORD ||
      !vt_transfer_receives(t, e->stream))
    return;
  unsigned op;
  uint64_t id, offset, size;
  if (!vt_transfer_decode(e->record.data, e->record.size, &op, &id, &offset,
                          &size))
    return;
  pthread_mutex_lock(&t->mutex);
  const uint8_t *p = e->record.data;
  if (op == VT_XFER_OFFER) {
    forget_refusal(t, e->peer_id);
    if (t->active || t->job || t->pending) {
      refuse(t, e->peer_id, operator_id, size, VT_XFER_BUSY);
      goto done;
    }
    if (id || offset || !size || !t->window || e->stream != t->control ||
        e->record.size != VT_XFER_OFFER_BYTES || !p[32] || p[95] ||
        memchr(p + 96, 0, 64)) {
      refuse(t, e->peer_id, operator_id, size, VT_XFER_INVALID);
      goto done;
    }
    /* only one canonical, zero-padded representation per app ID */
    for (size_t i = 32 + strlen((const char *)p + 32); i < 96; ++i) {
      if (p[i]) {
        refuse(t, e->peer_id, operator_id, size, VT_XFER_INVALID);
        goto done;
      }
    }
    t->operator_id = operator_id;
    t->retry_at = 0;
    memcpy(t->app, p + 32, 64);
    memcpy(t->sha, p + 96, 64);
    t->app[63] = 0;
    t->sha[64] = 0;
    t->peer = e->peer_id;
    t->id = ++t->next_id;
    t->size = size;
    t->offset = t->received = t->advertised = 0;
    t->head = t->count = 0;
    t->finish = t->cancel = false;
    t->admitted = false;
    t->active = true;
    uint64_t now = vt_ipc_now();
    t->deadline = now + VT_XFER_IDLE_NS;
    t->heartbeat_at = now + HEARTBEAT_NS;
    queue(t, op);
  } else if (!t->active && !t->job && !t->pending && t->peer == e->peer_id &&
             t->operator_id == operator_id && id == t->id &&
             op == VT_XFER_FINISH && e->stream == t->control &&
             e->record.size == VT_XFER_HEADER && size == t->size &&
             offset == size && vt_get32(t->response + 4) == VT_XFER_COMMITTED) {
    t->pending = true;
    t->deadline = vt_ipc_now() + VT_XFER_IDLE_NS;
  } else if (t->active && t->peer == e->peer_id && id == t->id) {
    if (t->cancel)
      goto done;
    if (size != t->size)
      goto invalid;
    if (op == VT_XFER_CANCEL && e->stream == t->control &&
        e->record.size == VT_XFER_HEADER) {
      t->cancel = true;
      t->pending = false;
    } else if (op == VT_XFER_FINISH && t->admitted && offset == size &&
               e->stream == t->control && e->record.size == VT_XFER_HEADER)
      t->finish = true;
    else if (op == VT_XFER_DATA && e->stream == t->data) {
      size_t len = e->record.size - VT_XFER_HEADER;
      if (!t->admitted || offset != t->received || !len ||
          len > t->window / VT_XFER_RECORDS || offset > t->advertised ||
          len > t->advertised - offset ||
          t->count + ((t->job || t->done) && t->operation == VT_XFER_DATA) >=
              VT_XFER_RECORDS)
        goto invalid;
      else {
        unsigned tail = (t->head + t->count) % VT_XFER_RECORDS;
        memcpy(t->queue[tail].bytes, p + 32, len);
        t->queue[tail].len = len;
        t->count++;
        t->received += len;
      }
    } else
      goto invalid;
  }
  goto done;
invalid:
  t->cancel = true;
  response(t, VT_XFER_ERROR, VT_XFER_INVALID);
done:
  pthread_mutex_unlock(&t->mutex);
}

void vt_transfer_close(vt_transfer *t) {
  if (!t)
    return;
  pthread_mutex_lock(&t->mutex);
  t->cancel = true;
  t->stop = true;
  pthread_cond_signal(&t->cond);
  pthread_mutex_unlock(&t->mutex);
  pthread_join(t->thread, NULL);
  t->handler(t->context, VT_XFER_CANCEL, t->app, t->sha, t->size, 0, NULL, 0,
             &t->cancel);
  if (t->reply) {
    qlinq_stream_close(t->reply);
  }
  if (t->data) {
    qlinq_stream_close(t->data);
  }
  if (t->control) {
    qlinq_stream_close(t->control);
  }
  vt_wake_close(&t->wake);
  pthread_cond_destroy(&t->cond);
  pthread_mutex_destroy(&t->mutex);
  free(t);
}
