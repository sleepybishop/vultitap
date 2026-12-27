#ifndef VT_TRANSFER_H
#define VT_TRANSFER_H
#include "qlinq.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
enum {
  VT_XFER_OFFER = 1,
  VT_XFER_DATA = 2,
  VT_XFER_FINISH = 3,
  VT_XFER_CANCEL = 4,
  VT_XFER_ACCEPT = 5,
  VT_XFER_CREDIT = 6,
  VT_XFER_HAVE = 7,
  VT_XFER_COMMITTED = 8,
  VT_XFER_ERROR = 9,
  VT_XFER_HEARTBEAT = 10,
  VT_XFER_CHUNK = 16384,
  VT_XFER_WINDOW = 262144,
  VT_XFER_RECORDS = 16,
  /* five host subscriptions for the session and admin, two for delivery */
  VT_XFER_SUBSCRIPTIONS = 7,
  VT_XFER_HEADER = 32,
  VT_XFER_OFFER_BYTES = 160
};
#define VT_XFER_IDLE_NS UINT64_C(30000000000)
/* ACCEPT grants a fixed window; CREDIT acknowledges cumulative bytes written.
 * progress remains observable after the send limit reaches the object size.
 * HEARTBEAT has value zero, with ID zero until ACCEPT; it keeps QUIC alive
 * during disk work without extending either endpoint's work deadline. */
static inline uint64_t vt_transfer_limit(uint64_t size, uint64_t written,
                                         uint64_t window) {
  return size - written < window ? size : written + window;
}
/* called serially on a private worker. OFFER: 1 accepted, 2 staged, 3
 * installed. DATA/FINISH: 1 success. CANCEL cleans partial state. no QLINQ
 * calls here; return a negative ERROR reason for a rejected operation. */
enum {
  VT_XFER_FAILED = 0,
  VT_XFER_OK = 1,
  VT_XFER_STAGED = 2,
  VT_XFER_INSTALLED = 3
};
/* path-free reason in the offset field of an ERROR response */
enum {
  VT_XFER_REJECTED = 1,
  VT_XFER_BUSY,
  VT_XFER_STORAGE,
  VT_XFER_INVALID,
  VT_XFER_VERIFY
};
typedef int (*vt_transfer_handler)(void *, unsigned operation, const char *app,
                                   const char *sha256, uint64_t size,
                                   uint64_t offset, const void *, size_t,
                                   const atomic_bool *cancelled);
typedef struct vt_transfer vt_transfer;
extern const qlinq_stream_config_t vt_transfer_control, vt_transfer_data;
vt_transfer *vt_transfer_open(qlinq_endpoint_t *, vt_transfer_handler, void *);
void vt_transfer_close(vt_transfer *);
void vt_transfer_event(vt_transfer *, const qlinq_event_t *,
                       uint32_t operator_id);
bool vt_transfer_receives(const vt_transfer *, const qlinq_stream_t *);
void vt_transfer_record_limit(vt_transfer *, size_t);
void vt_transfer_poll(vt_transfer *, uint32_t operator_id);
bool vt_transfer_needs_poll(const vt_transfer *);
uint64_t vt_transfer_retry_at(const vt_transfer *);
int vt_transfer_wake_fd(const vt_transfer *);
void vt_transfer_poll_refusals(vt_transfer *,
                               uint32_t (*lookup)(void *, uint32_t),
                               void *context);
uint32_t vt_transfer_peer(const vt_transfer *);
void vt_transfer_encode(uint8_t *, unsigned, uint64_t, uint64_t, uint64_t);
bool vt_transfer_decode(const void *, size_t, unsigned *, uint64_t *,
                        uint64_t *, uint64_t *);
#endif
