/* early host wakes must not bypass the passthrough stream's cooldown */
#define vt_ipc_now pacing_now
#define qlinq_stream_send pacing_send
#define qlinq_stream_get_stats pacing_stats
#define vt_frame_worker_take pacing_worker_take
#define vt_frame_worker_busy pacing_worker_busy
#include "fabric/qlinq_session.c"
#undef vt_ipc_now
#undef qlinq_stream_send
#undef qlinq_stream_get_stats
#undef vt_frame_worker_take
#undef vt_frame_worker_busy
#include <assert.h>

const void *pacing_worker_take(vt_frame_worker *w, bool *ok) {
  (void)w;
  *ok = true;
  return NULL;
}
bool pacing_worker_busy(vt_frame_worker *w) {
  (void)w;
  return false;
}

static uint64_t now_ns = 1000000000, sequence, expires_ns;
static unsigned sends;
static bool subscribed = true;
static qlinq_send_result_t result = QLINQ_SEND_WOULD_BLOCK;
uint64_t pacing_now(void) { return now_ns; }
bool pacing_stats(qlinq_stream_t *stream, qlinq_stream_stats_t *stats) {
  (void)stream;
  *stats = (qlinq_stream_stats_t){.subscribers = subscribed ? 1 : 0};
  return true;
}
qlinq_send_result_t pacing_send(qlinq_stream_t *stream,
                                const qlinq_record_t *rec) {
  (void)stream;
  if (!sends) {
    sequence = rec->sequence;
    expires_ns = now_ns + rec->deadline_budget_us * 1000;
  }
  assert(sequence == rec->sequence);
  assert(rec->deadline_mode == QLINQ_DEADLINE_FINITE);
  assert(now_ns + rec->deadline_budget_us * 1000 == expires_ns);
  sends++;
  now_ns += 100000; /* transport work consumes time before backoff starts */
  return result;
}
static vt_net_host host_new(vt_outputs_net *outputs) {
  return (vt_net_host){.outputs = outputs,
                       .codec_mode = VT_VIDEO_H264,
                       .passthrough_h264 = (qlinq_stream_t *)2,
                       .opus = (qlinq_stream_t *)3,
                       .listener = (qlinq_endpoint_t *)1,
                       .predictive = (qlinq_stream_t *)2,
                       .passthrough_pending = true,
                       .passthrough_pending_gen = 5,
                       .passthrough_pending_seq = 9,
                       .passthrough_pending_expires = now_ns + 5000000};
}
int main(void) {
  vt_outputs_net *outputs = vt_outputs_net_open(NULL);
  vt_stream_catalog base = {.generation = 5, .revision = 1};
  vt_manifest manifest = {.width = 1920, .height = 1080};
  add_media_offer(&base, &manifest, &vt_net_h264_stream, "h264");
  assert(outputs && vt_outputs_net_reset(outputs, &base));
  vt_net_host host = host_new(outputs);
  const vt_track_send_stats *stats = vt_outputs_net_send_view(outputs).tracks;
  assert(flush_passthrough_pending(&host, 5) && sends == 1);
  uint64_t retry = host.passthrough_retry_at;
  assert(retry == now_ns + 1000000);
  assert(vt_net_host_retry_at(&host) == retry);
  assert(!vt_net_host_video_pending(&host));
  host.video_retry_at = now_ns + 500000;
  assert(vt_net_host_retry_at(&host) == host.video_retry_at);
  host.video_retry_at = now_ns + 2000000;
  assert(vt_net_host_retry_at(&host) == retry);
  for (unsigned i = 0; i < 10; i++) {
    now_ns += 10000;
    assert(publish_video(&host, 5));
    assert(flush_passthrough_pending(&host, 5));
    assert(sends == 1 && host.passthrough_retry_at == retry);
  }
  now_ns = retry;
  assert(flush_passthrough_pending(&host, 5) && sends == 2);
  result = QLINQ_SEND_PARTIAL;
  now_ns = host.passthrough_retry_at;
  assert(flush_passthrough_pending(&host, 5) && sends == 3);
  assert(!host.passthrough_pending && !host.passthrough_retry_at);
  assert(stats->blocked == 2 && stats->partial == 1 && !stats->sent);
  assert(!stats->expired && !stats->failed && !stats->replaced);
  host = host_new(outputs);
  host.passthrough_retry_at = now_ns + 1000000;
  assert(flush_passthrough_pending(&host, 6));
  assert(!host.passthrough_pending && !host.passthrough_retry_at);
  host = host_new(outputs);
  host.passthrough_retry_at = now_ns + 1000000;
  subscribed = false;
  assert(flush_passthrough_pending(&host, 5));
  assert(!host.passthrough_pending && !host.passthrough_retry_at);
  subscribed = true;
  host = host_new(outputs);
  host.passthrough_retry_at = now_ns + 1000000;
  host.passthrough_pending_expires = now_ns;
  assert(flush_passthrough_pending(&host, 5) && sends == 3);
  assert(!host.passthrough_pending && !host.passthrough_retry_at);
  assert(host.app_keyframe_pending && host.video_deadline_skips == 1);
  /* expiry never reached the transport, so it adds no blocked attempt */
  assert(stats->expired == 1 && stats->blocked == 2);
  vt_outputs_net_close(outputs);
  puts("passthrough pacing: ok");
}
