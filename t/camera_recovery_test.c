#define vt_session_status stub_vt_session_status
#define vt_session_media_seat stub_vt_session_media_seat
#define qlinq_stream_send stub_qlinq_stream_send
#include "fabric/qlinq_protocol.c"
#include "fabric/qlinq_session.c"
#undef vt_session_status
#undef vt_session_media_seat
#undef qlinq_stream_send
#include <assert.h>
static vt_net_host host;
static vt_manifest manifest = {.width = 64,
                               .height = 64,
                               .camera = true,
                               .multi_media = true,
                               .endpoint_count = 1,
                               .endpoints = {{1, 1, VT_DEVICE_GAMEPAD}}};
static uint64_t accepted;
static uint64_t skip;
static uint64_t relayed;
vt_session_view stub_vt_session_status(const vt_session *s) {
  (void)s;
  return (vt_session_view){
      .generation = 1, .manifest = &manifest, .leases = {1}};
}
bool stub_vt_session_media_seat(vt_session *s, const vt_grant *g,
                                const vt_media_input *m) {
  (void)s;
  (void)g;
  const vt_video *f = &m->data.video;
  bool rejected = f->pts_ns == 5;
  assert(f->index == f->pts_ns);
  assert(f->index == 1 || f->index == 4 || f->index == 5 || f->index == 7 ||
         f->index == 8);
  relayed++;
  if (!rejected)
    accepted++;
  return !rejected;
}
qlinq_send_result_t stub_qlinq_stream_send(qlinq_stream_t *s,
                                           const qlinq_record_t *r) {
  (void)s;
  qlinq_event_t e = {.type = QLINQ_EVENT_RECORD, .peer_id = 1, .record = *r};
  if (r->sequence != skip)
    handle_camera(&host, &e, r->sequence);
  return QLINQ_SEND_SENT;
}
int main(void) {
  host.peers[0].peer_id = 1;
  host.peer_count = 1;
  peer_map_insert(&host, 1, 0);
  vt_grant g = {.seat = 1, .lease = 1, .generation = 1};
  host.input_leases[0] = (input_lease){.grant = g, .owner = 1};
  unsigned char data[] = {0, 0, 1, 0x65};
  skip = 2;
  for (uint64_t seq = 1; seq <= 8; seq++) {
    bool key = seq == 1 || seq == 4 || seq == 7;
    data[3] = key ? 0x65 : 0x41;
    assert(vt_net_send_camera((qlinq_stream_t *)&host, &g, seq, 160, 120,
                              VT_VIDEO_H264, key, seq, data,
                              sizeof(data)) == QLINQ_SEND_SENT);
  }
  assert(accepted == 4 && relayed == 5);
  /* ignore stale keyframes from an earlier prediction chain */
  data[3] = 0x65;
  assert(vt_net_send_camera((qlinq_stream_t *)&host, &g, 4, 160, 120,
                            VT_VIDEO_H264, true, 4, data,
                            sizeof(data)) == QLINQ_SEND_SENT);
  assert(accepted == 4 && relayed == 5);
  /* new leases require a fresh keyframe */
  host.input_leases[0] = (input_lease){.grant = g, .owner = 1};
  assert(vt_net_send_camera((qlinq_stream_t *)&host, &g, 3, 160, 120,
                            VT_VIDEO_H264, false, 3, data,
                            sizeof(data)) == QLINQ_SEND_SENT);
  assert(accepted == 4 && relayed == 5);
  assert(vt_net_send_camera((qlinq_stream_t *)&host, &g, 1, 160, 120,
                            VT_VIDEO_H264, true, 1, data,
                            sizeof(data)) == QLINQ_SEND_SENT);
  assert(accepted == 5 && relayed == 6);
}
