/* exercise the private reply queue with a deterministic clock and transport */
#define vt_ipc_now shutdown_test_now
#define qlinq_endpoint_get_peer shutdown_test_peer
#define qlinq_stream_send_peer shutdown_test_send
#include "fabric/qlinq_session.c"
#undef vt_ipc_now
#undef qlinq_endpoint_get_peer
#undef qlinq_stream_send_peer
#include <assert.h>

static uint64_t clock_ns;
static bool connected = true, closing;
static uint64_t retained;
static unsigned sends;
static qlinq_send_result_t send_result;

uint64_t shutdown_test_now(void) { return clock_ns; }

bool shutdown_test_peer(qlinq_endpoint_t *endpoint, uint32_t peer,
                        qlinq_peer_info_t *info) {
  (void)endpoint;
  assert(peer == 7);
  *info =
      (qlinq_peer_info_t){.closing = closing, .track_retained_bytes = retained};
  return connected;
}

qlinq_send_result_t shutdown_test_send(qlinq_stream_t *stream, uint32_t peer,
                                       const qlinq_record_t *record) {
  (void)stream;
  assert(peer == 7 && record->size == 1);
  sends++;
  if (send_result == QLINQ_SEND_BUFFERED || send_result == QLINQ_SEND_SENT)
    retained = 1;
  return send_result;
}

static vt_net_host make_host(void) {
  connected = true;
  closing = false;
  retained = sends = 0;
  clock_ns = 100;
  vt_net_host host = {.admin_request_peer = 7,
                      .admin_response = (qlinq_stream_t *)1};
  host.admin_replies[0] =
      (admin_pending_reply){.peer_id = 7,
                            .bytes = malloc(1),
                            .size = 1,
                            .deadline_ns = UINT64_C(3000000000)};
  assert(host.admin_replies[0].bytes);
  vt_net_host_begin_shutdown(&host);
  host.admin_request_peer = 0;
  return host;
}

int main(void) {
  vt_net_host local = {0};
  vt_net_host_begin_shutdown(&local);
  assert(!vt_net_host_shutdown_pending(&local));
  for (unsigned busy = 0; busy < 2; busy++) {
    vt_net_host host = make_host();
    /* another operator's reply must neither be retried nor delay exit */
    uint8_t unrelated = 0;
    host.admin_replies[1] =
        (admin_pending_reply){.peer_id = 8, .bytes = &unrelated, .size = 1};
    send_result = busy ? QLINQ_SEND_NO_SUBSCRIBERS : QLINQ_SEND_WOULD_BLOCK;
    assert(vt_net_host_shutdown_pending(&host) && sends == 1);
    clock_ns += 4999999;
    assert(vt_net_host_shutdown_pending(&host) && sends == 1);
    clock_ns++;
    send_result = busy ? QLINQ_SEND_BUFFERED : QLINQ_SEND_SENT;
    assert(vt_net_host_shutdown_pending(&host) && sends == 2);
    assert(!host.admin_replies[0].bytes);
    assert(vt_net_host_shutdown_pending(&host) && sends == 2);
    retained = 0; /* peer acknowledged the final response */
    assert(!vt_net_host_shutdown_pending(&host));
    assert(host.admin_replies[1].bytes == &unrelated);
  }
  vt_net_host host = make_host();
  send_result = QLINQ_SEND_WOULD_BLOCK;
  assert(vt_net_host_shutdown_pending(&host));
  clock_ns = host.shutdown_deadline;
  assert(!vt_net_host_shutdown_pending(&host));
  free(host.admin_replies[0].bytes);
  host = make_host();
  connected = false;
  assert(!vt_net_host_shutdown_pending(&host) && sends == 0);
  free(host.admin_replies[0].bytes);
  host = make_host();
  closing = true;
  assert(!vt_net_host_shutdown_pending(&host));
  free(host.admin_replies[0].bytes);
  puts("shutdown drain: ok");
}
