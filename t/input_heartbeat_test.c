#define vt_ipc_now stub_vt_ipc_now
#define vt_streams_playable stub_vt_streams_playable
#define vt_net_send_input stub_vt_net_send_input
#define vt_net_send_refresh stub_vt_net_send_refresh
#define vt_net_send_desktop_state stub_vt_net_send_desktop_state
#include "client/runtime.c"
#undef vt_ipc_now
#undef vt_streams_playable
#undef vt_net_send_input
#undef vt_net_send_refresh
#undef vt_net_send_desktop_state
#include <assert.h>
static unsigned n_pad, n_dt, n_hb;
bool stub_vt_streams_playable(const vt_client_streams *s) {
  (void)s;
  return true;
}
uint64_t stub_vt_ipc_now(void) { return 1; }
qlinq_send_result_t stub_vt_net_send_input(qlinq_stream_t *s, const vt_grant *g,
                                           const vt_input *in) {
  (void)s;
  (void)g;
  if (in->device == VT_DEVICE_GAMEPAD)
    n_pad++;
  return QLINQ_SEND_SENT;
}
qlinq_send_result_t stub_vt_net_send_refresh(qlinq_stream_t *s,
                                             const vt_grant *g, uint64_t seq) {
  (void)s;
  (void)g;
  (void)seq;
  n_hb++;
  return QLINQ_SEND_SENT;
}
qlinq_send_result_t stub_vt_net_send_desktop_state(
    qlinq_stream_t *s, const vt_grant *g, uint64_t seq,
    const uint8_t keys[VT_NET_KEY_BYTES], uint16_t b) {
  (void)s;
  (void)g;
  (void)seq;
  (void)keys;
  (void)b;
  n_dt++;
  return QLINQ_SEND_SENT;
}
int main(void) {
  vt_client_runtime rt = {.priv = calloc(1, sizeof(vt_client_priv)),
                          .ready = true,
                          .seat = 1,
                          .focused = true,
                          .media_active = true,
                          .grant = {.seat = 1, .lease = 1}};
  strcpy(rt.state.app_id, "test");
  rt.state.manifest.endpoint_count = 3;
  rt.state.manifest.endpoints[0] = (vt_endpoint){1, 1, VT_DEVICE_KEYBOARD};
  rt.state.manifest.endpoints[1] = (vt_endpoint){1, 2, VT_DEVICE_GAMEPAD};
  rt.state.manifest.endpoints[2] = (vt_endpoint){1, 3, VT_DEVICE_PEN};
  assert(service_input(&rt, 1));
  assert(service_input(&rt, 26000000));
  assert(n_dt && n_hb);
  n_dt = n_hb = n_pad = 0;
  vt_client_set_focused(&rt, false);
  assert(service_input(&rt, 31000000));
  vt_client_set_focused(&rt, true);
  vt_client_queue_key(&rt, 4, true);
  for (unsigned i = 0; i < 200; i++) {
    vt_client_set_pad_state(&rt, 0,
                            &(vt_pad_axes){.left_x = (short)(1000 + i)});
    assert(service_input(&rt, UINT64_C(300000000) + UINT64_C(10000000) * i));
  }
  /* movement must never postpone recovery heartbeats */
  assert(n_hb >= 50);
  assert(n_dt >= 15 && n_pad >= 200);
  free(rt.priv);
}
