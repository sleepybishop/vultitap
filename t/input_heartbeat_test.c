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
static unsigned claimed;
static void on_claimed(void *opaque, const vt_grant *grant) {
  (void)opaque;
  (void)grant;
  ++claimed;
}
static void test_desktop_pause_and_pointer(void) {
  vt_client_priv priv = {0};
  vt_client_runtime rt = {
      .priv = &priv, .ready = true, .focused = true, .want_any_seat = true};
  strcpy(rt.state.app_id, "desktop");
  rt.state.manifest.endpoint_count = 3;
  rt.state.manifest.endpoints[0] = (vt_endpoint){1, 1, VT_DEVICE_KEYBOARD};
  rt.state.manifest.endpoints[1] = (vt_endpoint){1, 2, VT_DEVICE_POINTER};
  rt.state.manifest.endpoints[2] = (vt_endpoint){2, 3, VT_DEVICE_GAMEPAD};
  assert(suspend_desktop_on_pause(&rt, 1));
  assert(!suspend_desktop_on_pause(&rt, 2));
  rt.media_active = true;
  assert(!suspend_desktop_on_pause(&rt, 1));
  rt.media_active = false;
  rt.state.manifest.microphone = true;
  assert(!suspend_desktop_on_pause(&rt, 1));
  rt.state.manifest.microphone = false;
  rt.state.manifest.camera = true;
  assert(!suspend_desktop_on_pause(&rt, 1));
  rt.state.manifest.camera = false;
  rt.state.manifest.multi_media = true;
  assert(!suspend_desktop_on_pause(&rt, 1));
  rt.state.manifest.multi_media = false;
  priv.pending = (vt_net_request){
      .id = 1, .operation = VT_NET_CLAIM, .grant = {.seat = 1}};
  vt_client_set_paused(&rt, true);
  assert(rt.release); /* claim in flight must still be handed back */
  rt.state.generation = 3;
  rt.state.leases[0] = 7;
  priv.explicit_discover = true;
  rt.callbacks.on_seat_claimed = on_claimed;
  vt_net_decision decision = {
      .id = 1,
      .accepted = true,
      .grant = {.generation = 3, .seat = 1, .lease = 7}};
  apply_decision(&rt, &decision);
  assert(rt.grant.lease == 7 && rt.release && claimed == 0);
  assert(rt.seat == 1); /* resume retains seat intent */
  rt.paused = rt.release = false;
  rt.seat = 1;
  rt.grant = (vt_grant){.seat = 1, .lease = 1};
  for (unsigned absolute = 0; absolute < 2; ++absolute) {
    priv.input_count = priv.input_head = 0;
    priv.pointer_buttons = 0;
    if (absolute) {
      vt_client_queue_pointer_abs(&rt, 100, 200, 1);
      vt_client_queue_pointer_abs(&rt, 300, 400, 1);
      vt_client_queue_pointer_abs(&rt, 500, 600, 1);
    } else {
      vt_client_queue_pointer(&rt, 10, 20, 1);
      vt_client_queue_pointer(&rt, 30, 40, 1);
      vt_client_queue_pointer(&rt, 50, 60, 1);
    }
    assert(priv.input_count == 2);
    const vt_input *press_input = &priv.inputs[0];
    const vt_input *move_input = &priv.inputs[1];
    if (absolute) {
      assert(press_input->state.pointer.x == 100 &&
             press_input->state.pointer.y == 200);
      assert(move_input->state.pointer.x == 500 &&
             move_input->state.pointer.y == 600);
    } else {
      assert(press_input->state.pointer.dx == 10 &&
             press_input->state.pointer.dy == 20);
      assert(move_input->state.pointer.dx == 80 &&
             move_input->state.pointer.dy == 100);
    }
    vt_client_queue_pointer(&rt, 0, 0, 0);
    vt_client_queue_pointer(&rt, 5, 6, 0);
    assert(priv.input_count == 4); /* preserve release position too */
    rt.paused = true;
    vt_client_queue_pointer(&rt, 0, 0, 1);
    assert(priv.input_count == 4 && priv.pointer_buttons == 0);
    rt.paused = false;
    rt.focused = false;
    vt_client_queue_pointer(&rt, 0, 0, 1);
    assert(priv.input_count == 4 && priv.pointer_buttons == 0);
    rt.focused = true;
  }
}
int main(void) {
  test_desktop_pause_and_pointer();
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
