/* receiver state machine with a real worker and an in-memory QLINQ transport */
#define _POSIX_C_SOURCE 200809L
#include "fabric/transfer.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

struct qlinq_stream {
  int slot;
};

static struct qlinq_stream streams[3] = {{0}, {1}, {2}};
static unsigned sent, last_op, attempts, disconnects;
static uint32_t last_peer;
static uint64_t last_id, last_credit, last_size;
static qlinq_send_result_t send_result;
static uint64_t now = 1;
uint64_t vt_ipc_now(void) { return now; }
qlinq_stream_t *qlinq_subscribe(qlinq_endpoint_t *ep,
                                const qlinq_stream_config_t *cfg) {
  (void)ep;
  return &streams[strcmp(cfg->name, "transfer/data") == 0];
}

qlinq_stream_t *qlinq_publish(qlinq_endpoint_t *ep,
                              const qlinq_stream_config_t *cfg) {
  (void)ep;
  (void)cfg;
  return &streams[2];
}

void qlinq_stream_close(qlinq_stream_t *stream) { (void)stream; }
qlinq_status_t qlinq_endpoint_disconnect_peer(qlinq_endpoint_t *ep,
                                              uint32_t peer, const char *why) {
  (void)ep;
  assert((peer == 7 || peer == 8) && why);
  ++disconnects;
  return QLINQ_STATUS_OK;
}

qlinq_send_result_t qlinq_stream_send_peer(qlinq_stream_t *stream,
                                           uint32_t peer,
                                           const qlinq_record_t *record) {
  assert(stream == &streams[2] && (peer == 7 || peer == 8));
  attempts++;
  if (send_result != QLINQ_SEND_SENT)
    return send_result;
  last_peer = peer;
  assert(vt_transfer_decode(record->data, record->size, &last_op, &last_id,
                            &last_credit, &last_size));
  ++sent;
  return QLINQ_SEND_SENT;
}

struct backend {
  atomic_uint offers, writes, finishes, cancels;
  atomic_bool verifying;
  bool existing;
  unsigned char bytes[VT_XFER_CHUNK * 2];
};

static int handle(void *ctx, unsigned op, const char *app, const char *sha,
                  uint64_t size, uint64_t offset, const void *data, size_t len,
                  const atomic_bool *cancelled) {
  struct backend *b = ctx;
  assert(strcmp(app, "fixture") == 0 || op == VT_XFER_CANCEL);
  assert(strlen(sha) == 64 || op == VT_XFER_CANCEL);
  if (op == VT_XFER_OFFER) {
    atomic_fetch_add(&b->offers, 1);
    while (atomic_load(&b->verifying) && !atomic_load(cancelled)) {
      struct timespec delay = {.tv_nsec = 1000000};
      nanosleep(&delay, NULL);
    }
    if (b->existing)
      return VT_XFER_INSTALLED;
  }
  if (op == VT_XFER_DATA) {
    assert(offset + len <= size && size <= sizeof(b->bytes));
    memcpy(b->bytes + offset, data, len);
    atomic_fetch_add(&b->writes, 1);
  }
  if (op == VT_XFER_FINISH)
    atomic_fetch_add(&b->finishes, 1);
  if (op == VT_XFER_CANCEL)
    atomic_fetch_add(&b->cancels, 1);
  return 1;
}

static void record(vt_transfer *t, unsigned op, uint32_t peer, uint64_t id,
                   uint64_t offset, uint64_t size, size_t length) {
  unsigned char buf[VT_XFER_HEADER + VT_XFER_CHUNK];
  memset(buf, 0, sizeof(buf));
  vt_transfer_encode(buf, op, id, offset, size);
  if (op == VT_XFER_OFFER) {
    memcpy(buf + 32, "fixture", 7);
    memset(buf + 96, 'a', 64);
    length = 128;
  } else
    memset(buf + 32, 0x5a, length);
  qlinq_event_t e = {.type = QLINQ_EVENT_RECORD,
                     .peer_id = peer,
                     .stream = &streams[op == VT_XFER_DATA],
                     .record = {.data = buf, .size = 32 + length}};
  vt_transfer_event(t, &e, true);
}

/* scheduling is real, protocol time is fixed; bound hangs without timing
 * claims */
static void pump(vt_transfer *t, unsigned expected, bool cancelled) {
  for (unsigned i = 0; i < 5000; ++i) {
    vt_transfer_poll(t, true);
    if (cancelled ? vt_transfer_peer(t) == 0 : sent >= expected)
      return;
    struct timespec delay = {.tv_nsec = 1000000};
    nanosleep(&delay, NULL);
  }
  assert(!"transfer worker did not complete");
}

static vt_transfer *open_receiver(struct backend *b, uint64_t size) {
  memset(b, 0, sizeof(*b));
  sent = 0;
  send_result = QLINQ_SEND_SENT;
  vt_transfer *t = vt_transfer_open(NULL, handle, b);
  assert(t);
  record(t, VT_XFER_OFFER, 7, 0, 0, size, 0);
  pump(t, 1, false);
  assert(last_op == VT_XFER_ACCEPT && last_id && last_size == size);
  assert(last_credit <= VT_XFER_WINDOW);
  return t;
}

static void early_finish(void) {
  struct backend b;
  vt_transfer *t = open_receiver(&b, VT_XFER_CHUNK + 1);
  uint64_t id = last_id;
  record(t, VT_XFER_FINISH, 7, id, VT_XFER_CHUNK + 1, VT_XFER_CHUNK + 1, 0);
  vt_transfer_poll(t, true);
  assert(!atomic_load(&b.finishes));
  record(t, VT_XFER_DATA, 7, id, 0, VT_XFER_CHUNK + 1, VT_XFER_CHUNK);
  pump(t, 2, false);
  assert(last_op == VT_XFER_CREDIT && last_credit == VT_XFER_CHUNK &&
         !atomic_load(&b.finishes));
  record(t, VT_XFER_DATA, 7, id, VT_XFER_CHUNK, VT_XFER_CHUNK + 1, 1);
  pump(t, 4, false);
  assert(last_op == VT_XFER_COMMITTED && last_credit == VT_XFER_CHUNK + 1);
  record(t, VT_XFER_FINISH, 7, id, VT_XFER_CHUNK + 1, VT_XFER_CHUNK + 1, 0);
  pump(t, 5, false);
  assert(last_op == VT_XFER_COMMITTED && last_id == id);
  assert(atomic_load(&b.writes) == 2 && atomic_load(&b.finishes) == 1);
  for (unsigned i = 0; i < VT_XFER_CHUNK + 1; ++i)
    assert(b.bytes[i] == 0x5a);
  vt_transfer_close(t);
}

static void invalid_data(uint64_t offset, size_t length) {
  struct backend b;
  vt_transfer *t = open_receiver(&b, 8);
  record(t, VT_XFER_DATA, 7, last_id, offset, 8, length);
  pump(t, 0, true);
  assert(!atomic_load(&b.writes) && atomic_load(&b.cancels) == 1);
  vt_transfer_close(t);
}

static void stale_and_cancel(void) {
  struct backend b;
  vt_transfer *t = open_receiver(&b, 8);
  uint64_t id = last_id;
  record(t, VT_XFER_DATA, 8, id, 0, 8, 8);
  record(t, VT_XFER_DATA, 7, id + 1, 0, 8, 8);
  vt_transfer_poll(t, true);
  assert(!atomic_load(&b.writes));
  record(t, VT_XFER_CANCEL, 7, id, 0, 8, 0);
  pump(t, 0, true);
  record(t, VT_XFER_DATA, 7, id, 0, 8, 8);
  vt_transfer_poll(t, true);
  assert(!atomic_load(&b.writes));
  vt_transfer_close(t);
}

static void blocked_reply(void) {
  struct backend b;
  vt_transfer *t = open_receiver(&b, 8);
  send_result = QLINQ_SEND_WOULD_BLOCK;
  record(t, VT_XFER_DATA, 7, last_id, 0, 8, 8);
  for (unsigned i = 0; i < 5000 && !atomic_load(&b.writes); ++i) {
    vt_transfer_poll(t, true);
    struct timespec delay = {.tv_nsec = 1000000};
    nanosleep(&delay, NULL);
  }
  assert(atomic_load(&b.writes) == 1 && sent == 1);
  send_result = QLINQ_SEND_SENT;
  now += 5000000;
  pump(t, 2, false);
  assert(last_op == VT_XFER_CREDIT);
  record(t, VT_XFER_CANCEL, 7, last_id, 0, 8, 0);
  pump(t, 0, true);
  vt_transfer_close(t);
}

static void verification_heartbeat(bool existing) {
  struct backend b = {.existing = existing};
  atomic_init(&b.verifying, true);
  sent = 0;
  vt_transfer *t = vt_transfer_open(NULL, handle, &b);
  assert(t);
  record(t, VT_XFER_OFFER, 7, 0, 0, 8, 0);
  for (unsigned i = 1; i <= 7; ++i) {
    now += UINT64_C(1000000000);
    vt_transfer_poll(t, 1);
    assert(sent == i && last_op == VT_XFER_HEARTBEAT && !last_id &&
           !last_credit && last_size == 8);
    vt_transfer_poll(t, 1);
    assert(sent == i);
  }
  atomic_store(&b.verifying, false);
  pump(t, 8, false);
  assert(last_op == (existing ? VT_XFER_HAVE : VT_XFER_ACCEPT) && last_id);
  if (!existing) {
    uint64_t id = last_id;
    for (unsigned i = 0; i < 29; ++i) {
      now += UINT64_C(1000000000);
      vt_transfer_poll(t, 1);
      assert(last_op == VT_XFER_HEARTBEAT && last_id == id && !last_credit);
    }
    now += UINT64_C(1000000000);
    vt_transfer_poll(t, 1);
    /* Cancellation completes on the worker wake, not another idle timeout. */
    assert(vt_transfer_retry_at(t) == UINT64_MAX);
    pump(t, 0, true);
    assert(atomic_load(&b.cancels) == 1);
  }
  vt_transfer_close(t);
}

static uint32_t operator_for(void *ctx, uint32_t peer) {
  assert(peer == 8);
  return *(uint32_t *)ctx;
}

static void refusal_retry(void) {
  struct backend b;
  vt_transfer *t = open_receiver(&b, 8);
  uint64_t admitted = last_id;
  uint32_t other = 1;
  send_result = QLINQ_SEND_NO_SUBSCRIBERS;
  record(t, VT_XFER_OFFER, 8, 0, 0, 99, 0);
  unsigned initial = attempts;
  vt_transfer_poll_refusals(t, operator_for, &other);
  assert(attempts == initial && vt_transfer_peer(t) == 7);
  now += 5000000;
  send_result = QLINQ_SEND_WOULD_BLOCK;
  vt_transfer_poll_refusals(t, operator_for, &other);
  assert(attempts == initial + 1 && sent == 1);
  now += 5000000;
  send_result = QLINQ_SEND_SENT;
  vt_transfer_poll_refusals(t, operator_for, &other);
  assert(sent == 2 && last_peer == 8 && last_op == VT_XFER_ERROR &&
         last_credit == VT_XFER_BUSY && last_size == 99 && !last_id);
  record(t, VT_XFER_CANCEL, 7, admitted, 0, 8, 0);
  pump(t, 0, true);
  assert(!vt_transfer_needs_poll(t));

  /* with no active transfer, a malformed offer still needs a retry timer;
   * an expired or unauthorized refusal must never reach a new attachment */
  for (unsigned i = 0; i < 4; ++i) {
    send_result = QLINQ_SEND_WOULD_BLOCK;
    record(t, VT_XFER_OFFER, 8, 0, 1, 8, 0);
    assert(!vt_transfer_peer(t) && vt_transfer_needs_poll(t));
    now += i == 0 ? UINT64_C(4000000000) : 5000000;
    other = i == 1 ? 2 : 1;
    if (i == 2) {
      qlinq_event_t e = {.type = QLINQ_EVENT_PEER_DISCONNECTED, .peer_id = 8};
      vt_transfer_event(t, &e, 0);
    }
    send_result = QLINQ_SEND_SENT;
    vt_transfer_poll_refusals(t, operator_for, &other);
    assert(!vt_transfer_needs_poll(t) && sent == (i == 3 ? 3u : 2u));
  }
  assert(last_op == VT_XFER_ERROR && last_credit == VT_XFER_INVALID);
  vt_transfer_close(t);
}

static void terminal_reply(qlinq_send_result_t failure) {
  struct backend b;
  vt_transfer *t = open_receiver(&b, 8);
  unsigned before = disconnects;
  send_result = failure;
  record(t, VT_XFER_DATA, 7, last_id, 0, 8, 8);
  pump(t, 0, true);
  assert(disconnects == before + 1 && atomic_load(&b.cancels) == 1);
  assert(!vt_transfer_needs_poll(t));
  vt_transfer_close(t);
  send_result = QLINQ_SEND_SENT;
}

static void lost_authority(unsigned reason) {
  struct backend b;
  vt_transfer *t = open_receiver(&b, 8);
  if (reason == 0)
    vt_transfer_poll(t, false);
  if (reason == 1) {
    qlinq_event_t e = {.type = QLINQ_EVENT_PEER_DISCONNECTED, .peer_id = 7};
    vt_transfer_event(t, &e, true);
  }
  if (reason == 2)
    now += UINT64_C(31000000000);
  if (reason == 3)
    vt_transfer_poll(t, 2); /* different operator on the same peer */
  pump(t, 0, true);
  assert(!atomic_load(&b.writes) && atomic_load(&b.cancels) == 1);
  vt_transfer_close(t);
}

static void overlap(void) {
  struct backend b;
  vt_transfer *t = open_receiver(&b, 8);
  uint64_t id = last_id;
  record(t, VT_XFER_DATA, 7, id, 0, 8, 4);
  pump(t, 2, false);
  record(t, VT_XFER_DATA, 7, id, 0, 8, 4);
  pump(t, 0, true);
  assert(atomic_load(&b.writes) == 1 && atomic_load(&b.cancels) == 1);
  vt_transfer_close(t);
}

static void negotiated_limit(void) {
  struct backend b = {0};
  vt_transfer *t = vt_transfer_open(NULL, handle, &b);
  assert(t);
  sent = 0;
  vt_transfer_record_limit(t, VT_XFER_OFFER_BYTES);
  record(t, VT_XFER_OFFER, 7, 0, 0, 4096, 0);
  pump(t, 1, false);
  assert(last_credit ==
         (VT_XFER_OFFER_BYTES - VT_XFER_HEADER) * VT_XFER_RECORDS);
  record(t, VT_XFER_DATA, 7, last_id, 0, 4096, 129);
  pump(t, 0, true);
  assert(last_op == VT_XFER_ERROR && !atomic_load(&b.writes));
  vt_transfer_close(t);
}

static void incomplete_finish(void) {
  struct backend b;
  vt_transfer *t = open_receiver(&b, 8);
  record(t, VT_XFER_FINISH, 7, last_id, 7, 8, 0);
  pump(t, 0, true);
  assert(last_op == VT_XFER_ERROR && !atomic_load(&b.finishes));
  vt_transfer_close(t);
}

static void reused_peer_after_disconnect(void) {
  struct backend b;
  vt_transfer *t = open_receiver(&b, 8);
  assert(vt_transfer_wake_fd(t) >= 0);
  uint64_t id = last_id;
  record(t, VT_XFER_DATA, 7, id, 0, 8, 8);
  record(t, VT_XFER_FINISH, 7, id, 8, 8, 0);
  pump(t, 3, false);
  assert(last_op == VT_XFER_COMMITTED && vt_transfer_retry_at(t) == UINT64_MAX);
  qlinq_event_t disc = {.type = QLINQ_EVENT_PEER_DISCONNECTED, .peer_id = 7};
  vt_transfer_event(t, &disc, 0);
  /* a new operator reusing peer_id 7 must not inherit stale state or drop */
  unsigned char buf[VT_XFER_OFFER_BYTES];
  memset(buf, 0, sizeof(buf));
  vt_transfer_encode(buf, VT_XFER_FINISH, id, 8, 8);
  qlinq_event_t fin = {.type = QLINQ_EVENT_RECORD,
                       .peer_id = 7,
                       .stream = &streams[0],
                       .record = {.data = buf, .size = VT_XFER_HEADER}};
  vt_transfer_event(t, &fin, 2);
  vt_transfer_poll(t, 2);
  assert(sent == 3);
  memset(buf, 0, sizeof(buf));
  vt_transfer_encode(buf, VT_XFER_OFFER, 0, 0, 8);
  memcpy(buf + 32, "fixture", 7);
  memset(buf + 96, 'a', 64);
  qlinq_event_t offer = {.type = QLINQ_EVENT_RECORD,
                         .peer_id = 7,
                         .stream = &streams[0],
                         .record = {.data = buf, .size = sizeof(buf)}};
  vt_transfer_event(t, &offer, 2);
  for (unsigned i = 0; i < 5000 && sent < 4; ++i) {
    vt_transfer_poll(t, 2);
    struct timespec delay = {.tv_nsec = 1000000};
    nanosleep(&delay, NULL);
  }
  assert(sent == 4 && last_op == VT_XFER_ACCEPT && last_id == id + 1);
  assert(vt_transfer_retry_at(t) == now + UINT64_C(1000000000));
  vt_transfer_close(t);
}

int main(void) {
  early_finish();
  reused_peer_after_disconnect();
  incomplete_finish();
  negotiated_limit();
  invalid_data(1, 1); /* gap */
  invalid_data(0, 9); /* exceeds offered object */
  invalid_data(0, 0); /* empty data */
  stale_and_cancel();
  blocked_reply();
  verification_heartbeat(false);
  verification_heartbeat(true);
  refusal_retry();
  terminal_reply(QLINQ_SEND_INVALID);
  terminal_reply(QLINQ_SEND_FAILED);
  overlap();
  for (unsigned i = 0; i < 4; ++i)
    lost_authority(i);
  puts("transfer protocol: ok");
  return 0;
}
