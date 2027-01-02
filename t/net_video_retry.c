/* let the real publisher and statistics paths run with controlled writes */
#define vt_ipc_now retry_now
#define vt_outputs_net_media_stats retry_stats
#define qlinq_stream_send retry_send
#define qlinq_stream_get_stats retry_stream_stats
#define vt_frame_worker_output_pending retry_pending
#define vt_frame_worker_take retry_take
#include "fabric/qlinq_session.c"
#undef vt_ipc_now
#undef vt_outputs_net_media_stats
#undef qlinq_stream_send
#undef qlinq_stream_get_stats
#undef vt_frame_worker_output_pending
#undef vt_frame_worker_take
#include <assert.h>
static uint64_t test_now = 1000000;
static unsigned sends;
static bool force_block, block_predictive, newer_ready;
static const encoded_video *staged_take;
static uint64_t last_seq;
static uint8_t last_payload[4];
static vt_track_send_stats counters;
uint64_t retry_now(void) { return test_now; }
bool retry_stream_stats(qlinq_stream_t *s, qlinq_stream_stats_t *st) {
  (void)s;
  memset(st, 0, sizeof(*st));
  st->subscribers = 1;
  return true;
}
bool retry_pending(vt_frame_worker *w) {
  (void)w;
  return newer_ready;
}
const void *retry_take(vt_frame_worker *w, bool *ok) {
  (void)w;
  if (ok) {
    *ok = true;
  }
  const encoded_video *out = staged_take;
  staged_take = NULL;
  return out;
}
vt_track_send_stats *retry_stats(vt_outputs_net *o,
                                 const qlinq_stream_config_t *c) {
  (void)o;
  (void)c;
  return &counters;
}
qlinq_send_result_t retry_send(qlinq_stream_t *s, const qlinq_record_t *r) {
  assert((r->group_id & ~VT_NET_VIDEO_FRAMED) == 3 && r->size == 4);
  if (force_block || (block_predictive && s == (qlinq_stream_t *)2)) {
    return QLINQ_SEND_WOULD_BLOCK;
  }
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

  /* when raw and predictive both block, retrying publish_video on the same
   * frame must not copy that same raw frame into raw_next */
  host.raw_pending[0].size = 0;
  host.raw_next[0].size = 0;
  host.video_sending = frame;
  host.video_retry_at = 0;
  host.capture_floor = 0;
  host.video_budget_ns = UINT64_C(100000000);
  host.raw_send = QLINQ_SEND_WOULD_BLOCK;
  host.compact_send = QLINQ_SEND_NO_SUBSCRIBERS;
  host.predictive_send = QLINQ_SEND_WOULD_BLOCK;
  frame->generation = 3;
  frame->video_sequence = 12;
  frame->predictive_sequence = 12;
  frame->captured_ns = test_now;
  frame->raw_size = 4;
  frame->predictive_size = 4;
  memcpy(frame->raw, "dup!", 4);
  memcpy(frame->predictive, "h264", 4);
  host.video = (qlinq_stream_t *)1;
  host.predictive = (qlinq_stream_t *)2;
  force_block = true;
  assert(publish_video(&host, 3));
  assert(host.raw_pending[0].size == 4 && host.raw_pending[0].sequence == 12);
  assert(host.raw_next[0].size == 0);
  assert(host.video_sending == frame);
  /* second retry while predictive is still blocked must keep raw_next empty */
  test_now += 4000000;
  assert(publish_video(&host, 3));
  assert(host.raw_next[0].size == 0);
  /* a blocked recovery keyframe detaches into predictive_pending so raw/Zstd
   * subscribers keep receiving new frames while the keyframe retries for its
   * full deadline */
  newer_ready = true;
  force_block = false;
  block_predictive = true;
  host.raw_pending[0].size = 0;
  host.raw_next[0].size = 0;
  host.predictive_pending.size = 0;
  host.video_sending = frame;
  host.video_retry_at = 0;
  host.raw_send = QLINQ_SEND_WOULD_BLOCK;
  host.compact_send = QLINQ_SEND_NO_SUBSCRIBERS;
  host.predictive_send = QLINQ_SEND_WOULD_BLOCK;
  frame->keyframe = true;
  frame->video_sequence = 20;
  frame->predictive_sequence = 20;
  frame->captured_ns = test_now;
  memcpy(frame->raw, "raw1", 4);
  memcpy(frame->predictive, "key1", 4);
  assert(publish_video(&host, 3));
  assert(!host.video_sending);
  assert(host.predictive_pending.size == 4 &&
         host.predictive_pending.sequence == 20 &&
         host.predictive_pending.keyframe);
  assert(last_seq == 20 && !memcmp(last_payload, "raw1", 4));

  /* while keyframe 20 is still blocked, frame 21 delivers on raw immediately */
  encoded_video *frame2 = calloc(1, sizeof(*frame2));
  assert(frame2);
  frame2->generation = 3;
  frame2->video_sequence = 21;
  frame2->predictive_sequence = 21;
  frame2->captured_ns = test_now + 16000000;
  frame2->raw_size = 4;
  frame2->predictive_size = 4;
  frame2->keyframe = false;
  memcpy(frame2->raw, "raw2", 4);
  memcpy(frame2->predictive, "dlt2", 4);
  staged_take = frame2;
  test_now = frame->captured_ns + 40000000;
  assert(publish_video(&host, 3));
  assert(!host.video_sending);
  assert(last_seq == 21 && !memcmp(last_payload, "raw2", 4));
  assert(host.predictive_pending.size == 4 &&
         host.predictive_pending.retry_at > test_now);
  assert(host.predictive_next.size == 4 &&
         host.predictive_next.sequence == 21 && !host.predictive_next.keyframe);
  test_now = frame->captured_ns + 99000000;
  assert(publish_video(&host, 3));
  assert(host.predictive_pending.size == 4);
  atomic_store(&host.force_key, false);
  test_now = frame->captured_ns + 100000000;
  assert(publish_video(&host, 3));
  /* parent keyframe expiry also discards dependent delta in predictive_next */
  assert(!host.predictive_pending.size && !host.predictive_next.size &&
         atomic_load(&host.force_key));

  /* divergent picture vs predictive wire sequences: a blocked keyframe plus
   * its immediate delta successor both deliver when backpressure clears, and
   * FPS accounting deduplicates by picture sequence rather than H.264 seq */
  atomic_store(&host.force_key, false);
  host.rate_frames = 0;
  host.rate_bytes = 0;
  host.rate_window_start_ns = test_now;
  host.rate_last_video_sequence = 0;
  block_predictive = true;
  host.video_sending = frame;
  host.video_retry_at = 0;
  host.raw_send = QLINQ_SEND_WOULD_BLOCK;
  host.compact_send = QLINQ_SEND_NO_SUBSCRIBERS;
  host.predictive_send = QLINQ_SEND_WOULD_BLOCK;
  frame->keyframe = true;
  frame->video_sequence = 30;
  frame->predictive_sequence = 120;
  frame->captured_ns = test_now;
  memcpy(frame->raw, "rawA", 4);
  memcpy(frame->predictive, "keyA", 4);
  assert(publish_video(&host, 3));
  assert(!host.video_sending && host.predictive_pending.size == 4);
  assert(host.rate_frames == 1 && host.rate_last_video_sequence == 30);

  frame2->video_sequence = 31;
  frame2->predictive_sequence = 121;
  frame2->captured_ns = test_now + 8000000;
  frame2->raw_size = 4;
  frame2->predictive_size = 4;
  frame2->keyframe = false;
  memcpy(frame2->raw, "rawB", 4);
  memcpy(frame2->predictive, "dltB", 4);
  staged_take = frame2;
  test_now = frame->captured_ns + 10000000;
  assert(publish_video(&host, 3));
  assert(!host.video_sending && host.predictive_next.size == 4 &&
         host.predictive_next.sequence == 121);
  assert(host.rate_frames == 2 && host.rate_last_video_sequence == 31);
  assert(!atomic_load(&host.force_key));

  /* capture goes idle and predictive unblocks: keyframe 120 and final delta
   * 121 both deliver without inflating rate_frames or rate_last_video_sequence
   */
  block_predictive = false;
  test_now = frame->captured_ns + 14000000;
  assert(publish_video(&host, 3));
  assert(!host.predictive_pending.size && !host.predictive_next.size);
  assert(!atomic_load(&host.force_key));
  assert(last_seq == 121 && !memcmp(last_payload, "dltB", 4));
  assert(host.rate_frames == 2 && host.rate_last_video_sequence == 31);

  /* next raw picture at seq 32 still counts cleanly */
  frame->keyframe = false;
  frame->video_sequence = 32;
  frame->predictive_sequence = 0;
  frame->raw_size = 4;
  frame->predictive_size = 0;
  frame->captured_ns = test_now;
  memcpy(frame->raw, "rawC", 4);
  staged_take = frame;
  assert(publish_video(&host, 3));
  assert(host.rate_frames == 3 && host.rate_last_video_sequence == 32);

  /* multi-delta burst while keyframe retries breaks the delta chain and
   * requests a fresh keyframe, then clears once the retrying keyframe drains */
  block_predictive = true;
  host.video_sending = frame;
  host.video_retry_at = 0;
  host.raw_send = QLINQ_SEND_NO_SUBSCRIBERS;
  host.compact_send = QLINQ_SEND_NO_SUBSCRIBERS;
  host.predictive_send = QLINQ_SEND_WOULD_BLOCK;
  frame->keyframe = true;
  frame->video_sequence = 40;
  frame->predictive_sequence = 130;
  frame->predictive_size = 4;
  frame->captured_ns = test_now;
  memcpy(frame->predictive, "key3", 4);
  assert(publish_video(&host, 3));
  assert(host.predictive_pending.size == 4);

  /* delta 131 queues in predictive_next */
  frame2->video_sequence = 41;
  frame2->predictive_sequence = 131;
  frame2->captured_ns = test_now + 8000000;
  frame2->raw_size = 0;
  frame2->predictive_size = 4;
  frame2->keyframe = false;
  memcpy(frame2->predictive, "d131", 4);
  staged_take = frame2;
  assert(publish_video(&host, 3));
  assert(host.predictive_next.size == 4);

  /* delta 132 breaks the chain and latches force_key */
  frame2->video_sequence = 42;
  frame2->predictive_sequence = 132;
  frame2->captured_ns = test_now + 16000000;
  memcpy(frame2->predictive, "d132", 4);
  staged_take = frame2;
  assert(publish_video(&host, 3));
  assert(!host.predictive_next.size && host.predictive_chain_broken &&
         atomic_load(&host.force_key));

  /* once keyframe 130 finishes, chain_broken clears cleanly */
  block_predictive = false;
  test_now = frame->captured_ns + 4000000;
  assert(publish_video(&host, 3));
  assert(!host.predictive_pending.size && !host.predictive_chain_broken);
  free(frame2);

  /* deltas still yield promptly to newer images */
  force_block = true;
  block_predictive = false;
  host.video_sending = frame;
  host.video_retry_at = 0;
  host.raw_send = QLINQ_SEND_NO_SUBSCRIBERS;
  host.predictive_send = QLINQ_SEND_WOULD_BLOCK;
  frame->keyframe = false;
  frame->captured_ns = test_now - 40000000;
  assert(publish_video(&host, 3));
  assert(!host.video_sending);
  force_block = false;
  host.video = host.predictive = NULL;
  host.video_sending = NULL;

  free(host.raw_pending[0].bytes);
  free(host.raw_next[0].bytes);
  free(host.predictive_pending.bytes);
  free(host.predictive_next.bytes);
  free(frame);
  puts("Raw independent retry, next promotion, dedup, restore and expiry "
       "passed.");
}
