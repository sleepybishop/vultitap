/* let the real publisher and statistics paths run with controlled writes */
#define vt_ipc_now retry_now
#define vt_outputs_net_media_stats retry_stats
#define qlinq_stream_send retry_send
#include "fabric/qlinq_session.c"
#undef vt_ipc_now
#undef vt_outputs_net_media_stats
#undef qlinq_stream_send
#include <assert.h>
static uint64_t test_now = 1000000;
static unsigned sends;
static uint64_t last_seq;
static uint8_t last_payload[4];
static vt_track_send_stats counters;
uint64_t retry_now(void) { return test_now; }
vt_track_send_stats *retry_stats(vt_outputs_net *o,
                                 const qlinq_stream_config_t *c) {
  (void)o;
  (void)c;
  return &counters;
}
qlinq_send_result_t retry_send(qlinq_stream_t *s, const qlinq_record_t *r) {
  (void)s;
  assert(r->group_id == 3 && r->size == 4);
  last_seq = r->sequence;
  memcpy(last_payload, r->data, 4);
  return ++sends < 3 ? QLINQ_SEND_WOULD_BLOCK : QLINQ_SEND_SENT;
}
int main(void) {
  vt_net_host host = {0};
  encoded_video *frame = calloc(1, sizeof(*frame));
  assert(frame);
  frame->generation = 3;
  frame->video_sequence = 7;
  frame->captured_ns = test_now;
  memcpy(frame->raw, "raw!", 4);
  uint64_t deadline = test_now + 100000000;
  assert(retain_raw_video(&host.raw_pending[0], frame, 0, frame->raw, 4,
                          deadline));
  memset(frame->raw, 0, 4); /* worker output can be reused immediately */
  /* queue a newer final picture behind the in-flight transfer */
  frame->video_sequence = 8;
  frame->captured_ns = test_now + 8000000;
  memcpy(frame->raw, "fin!", 4);
  assert(retain_raw_video(&host.raw_next[0], frame, 0, frame->raw, 4,
                          frame->captured_ns + 100000000));
  host.predictive_send = QLINQ_SEND_SENT;
  note_video_tx(&host, 100, 7, test_now);
  for (unsigned i = 0; i < 3; i++) {
    test_now += 4000000;
    flush_raw_video(&host, 3);
    assert(host.predictive_send == QLINQ_SEND_SENT);
    assert(host.raw_pending[0].size == (i < 2 ? 4 : 0));
  }
  /* both in-flight seq 7 and waiting final seq 8 delivered cleanly */
  assert(sends == 4 && last_seq == 8 && !memcmp(last_payload, "fin!", 4));
  assert(!host.raw_pending[0].size && !host.raw_next[0].size);
  assert(counters.blocked == 2);
  assert(host.rate_frames == 2 && host.rate_bytes == 108);

  frame->video_sequence = 9;
  memcpy(frame->raw, "exp!", 4);
  frame->captured_ns = test_now;
  assert(retain_raw_video(&host.raw_pending[0], frame, 0, frame->raw, 4,
                          deadline));
  test_now = deadline;
  flush_raw_video(&host, 3);
  assert(!host.raw_pending[0].size && counters.expired == 1 && sends == 4);
  assert(retain_raw_video(&host.raw_pending[0], frame, 0, frame->raw, 4,
                          test_now + 100000000));
  flush_raw_video(&host, 4);
  assert(!host.raw_pending[0].size && sends == 4);
  assert(host.video_deadline_skips == 1 && counters.expired == 1);

  /* checkpoint restore invalidates passthrough prediction even when idle */
  host.passthrough_pending = false;
  host.passthrough_drop_until_key = false;
  host.app_keyframe_pending = false;
  vt_net_host_checkpoint_loaded(&host, test_now);
  assert(host.passthrough_drop_until_key && host.app_keyframe_pending);

  free(host.raw_pending[0].bytes);
  free(host.raw_next[0].bytes);
  free(frame);
  puts("Raw independent retry, next promotion, restore and expiry passed.");
}
