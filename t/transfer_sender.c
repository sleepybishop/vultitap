/* drive the real push-app file worker with a deterministic QLINQ peer; the
 * simulated clock advances on replies, independent of worker scheduling */
#define _POSIX_C_SOURCE 200809L
#include "admin/push_app.h"
#include "fabric/transfer.h"

#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SECOND UINT64_C(1000000000)
struct qlinq_context {
  int unused;
};
struct qlinq_endpoint {
  int unused;
};
struct qlinq_stream {
  int unused;
};
static qlinq_context_t context;
static qlinq_endpoint_t endpoint;
static qlinq_stream_t control, data, reply;

enum scenario { SLOW, HAVE, UNRESPONSIVE, NO_PROGRESS, BAD_CREDIT, SEND_ERROR };
static struct {
  enum scenario scenario;
  bool ready, offered, accepted, finished, cancelled, completed, event;
  unsigned ticks, before, after, writes;
  uint64_t now, sequence, written, ack, finish_time;
  uint8_t bytes[VT_XFER_HEADER];
  qlinq_event_t next;
} peer;

uint64_t vt_ipc_now(void) { return peer.now; }
qlinq_context_t *qlinq_context_create(const qlinq_context_config_t *cfg) {
  (void)cfg;
  return &context;
}
void qlinq_context_destroy(qlinq_context_t *ctx) { assert(ctx == &context); }
qlinq_endpoint_t *qlinq_connect(qlinq_context_t *ctx,
                                const qlinq_endpoint_config_t *cfg) {
  (void)cfg;
  assert(ctx == &context);
  return &endpoint;
}
void qlinq_endpoint_close(qlinq_endpoint_t *ep) { assert(ep == &endpoint); }
bool qlinq_endpoint_get_peer(qlinq_endpoint_t *ep, uint32_t id,
                             qlinq_peer_info_t *info) {
  assert(ep == &endpoint && id == 7);
  *info = (qlinq_peer_info_t){
      .max_reliable_record_bytes = VT_XFER_CHUNK + VT_XFER_HEADER,
      .max_subscriptions_per_peer = VT_XFER_SUBSCRIPTIONS};
  return true;
}
qlinq_stream_t *qlinq_publish(qlinq_endpoint_t *ep,
                              const qlinq_stream_config_t *cfg) {
  assert(ep == &endpoint);
  return cfg == &vt_transfer_data ? &data : &control;
}
qlinq_stream_t *qlinq_subscribe(qlinq_endpoint_t *ep,
                                const qlinq_stream_config_t *cfg) {
  assert(ep == &endpoint && cfg == &vt_transfer_control);
  return &reply;
}
void qlinq_stream_close(qlinq_stream_t *stream) { (void)stream; }
qlinq_status_t qlinq_endpoint_disconnect_peer(qlinq_endpoint_t *ep, uint32_t id,
                                              const char *why) {
  (void)ep;
  (void)id;
  (void)why;
  abort();
}
qlinq_send_result_t qlinq_stream_send_peer(qlinq_stream_t *stream, uint32_t id,
                                           const qlinq_record_t *record) {
  (void)stream;
  (void)id;
  (void)record;
  abort();
}

qlinq_send_result_t qlinq_stream_send(qlinq_stream_t *stream,
                                      const qlinq_record_t *record) {
  uint64_t id, offset, size;
  unsigned op;
  assert(
      vt_transfer_decode(record->data, record->size, &op, &id, &offset, &size));
  assert(size == VT_XFER_WINDOW && id == (op == VT_XFER_OFFER ? 0 : 1));
  assert(stream == (op == VT_XFER_DATA ? &data : &control));
  switch (op) {
  case VT_XFER_OFFER:
    assert(!peer.offered);
    peer.offered = true;
    break;
  case VT_XFER_DATA:
    assert(peer.accepted && offset == peer.written &&
           record->size == VT_XFER_CHUNK + VT_XFER_HEADER);
    if (peer.scenario == SEND_ERROR)
      return QLINQ_SEND_FAILED;
    peer.written += VT_XFER_CHUNK;
    ++peer.writes;
    break;
  case VT_XFER_FINISH:
    assert(offset == size && peer.written == size);
    peer.finished = true;
    peer.finish_time = peer.now;
    break;
  case VT_XFER_CANCEL:
    peer.cancelled = true;
    break;
  default:
    abort();
  }
  return QLINQ_SEND_SENT;
}

static void response(unsigned op, uint64_t id, uint64_t value) {
  vt_transfer_encode(peer.bytes, op, id, value, VT_XFER_WINDOW);
  peer.next = (qlinq_event_t){.type = QLINQ_EVENT_RECORD,
                              .peer_id = 7,
                              .stream = &reply,
                              .record = {.sequence = ++peer.sequence,
                                         .data = peer.bytes,
                                         .size = sizeof peer.bytes}};
  peer.event = true;
}

qlinq_status_t qlinq_service(qlinq_context_t *ctx, int timeout_ms) {
  assert(ctx == &context && ++peer.ticks < 20000);
  if (!peer.ready) {
    peer.ready = peer.event = true;
    peer.next = (qlinq_event_t){.type = QLINQ_EVENT_PEER_READY, .peer_id = 7};
  } else if (peer.cancelled) {
    peer.now += timeout_ms * UINT64_C(1000000);
  } else if (peer.offered && !peer.accepted && !peer.completed) {
    if (peer.before < 7 || peer.scenario == UNRESPONSIVE) {
      ++peer.before;
      peer.now += SECOND;
      response(VT_XFER_HEARTBEAT, 0, 0);
    } else if (peer.scenario == HAVE) {
      peer.completed = true;
      response(VT_XFER_HAVE, 1, VT_XFER_INSTALLED);
    } else {
      peer.accepted = true;
      response(VT_XFER_ACCEPT, 1, VT_XFER_WINDOW);
    }
  } else if (peer.written > peer.ack) {
    /* a whole transfer fits into the final window; sixteen ACKs take 32s,
     * longer than the deadline, but each one proves a fresh disk write */
    peer.now += 2 * SECOND;
    peer.ack = peer.written;
    response(VT_XFER_CREDIT, 1, peer.ack + (peer.scenario == BAD_CREDIT));
  } else if (peer.finished && !peer.completed) {
    peer.now += SECOND;
    if (peer.scenario == NO_PROGRESS)
      response(VT_XFER_CREDIT, 1, peer.ack);
    else if (peer.after < 7) {
      ++peer.after;
      response(VT_XFER_HEARTBEAT, 1, 0);
    } else {
      peer.completed = true;
      response(VT_XFER_COMMITTED, 1, VT_XFER_WINDOW);
    }
  } else {
    struct timespec pause = {.tv_nsec = 100000};
    nanosleep(&pause, NULL);
  }
  return QLINQ_STATUS_OK;
}

qlinq_status_t qlinq_service_fd(qlinq_context_t *ctx, int timeout_ms, int fd,
                                short events, short *revents) {
  if (revents)
    *revents = 0;
  qlinq_status_t rc = qlinq_service(ctx, timeout_ms);
  if (fd >= 0 && revents) {
    struct pollfd p = {.fd = fd, .events = events};
    if (poll(&p, 1, 0) > 0)
      *revents = p.revents;
  }
  return rc;
}

bool qlinq_next_event(qlinq_context_t *ctx, qlinq_event_t *event) {
  assert(ctx == &context);
  if (!peer.event)
    return false;
  *event = peer.next;
  peer.event = false;
  return true;
}
void qlinq_event_release(qlinq_event_t *event) { (void)event; }

int main(void) {
  char path[] = "/tmp/vt-sender-XXXXXX";
  int fd = mkstemp(path);
  assert(fd >= 0 && !ftruncate(fd, VT_XFER_WINDOW) && !close(fd));
  char *args[] = {"fixture", path};
  for (int mode = SLOW; mode <= SEND_ERROR; ++mode) {
    memset(&peer, 0, sizeof peer);
    peer.scenario = mode;
    int rc = vt_admin_push_app(NULL, 2, args);
    if (mode == SLOW || mode == HAVE) {
      assert(rc == EXIT_SUCCESS && peer.completed && peer.before == 7);
      if (mode == SLOW)
        assert(peer.writes == VT_XFER_RECORDS && peer.finished &&
               peer.after == 7);
      else
        assert(!peer.writes && !peer.finished);
    } else {
      assert(rc == EXIT_FAILURE && !peer.completed);
      if (mode == UNRESPONSIVE)
        assert(peer.now == VT_XFER_IDLE_NS && !peer.accepted);
      else {
        assert(peer.cancelled);
        if (mode == NO_PROGRESS)
          assert(peer.finished &&
                 peer.now - peer.finish_time >= VT_XFER_IDLE_NS &&
                 peer.now - peer.finish_time < VT_XFER_IDLE_NS + SECOND);
        else
          assert(!peer.finished && peer.now < VT_XFER_IDLE_NS);
      }
    }
  }
  assert(!unlink(path));
  puts("transfer sender: ok");
  return 0;
}
