/* early host wakes must not bypass the passthrough stream's cooldown */
#define vt_outputs_net_declared_slot pacing_declared_slot
#define vt_outputs_net_binding_publisher pacing_binding_publisher
#define vt_session_reconfigure_defer pacing_reconfigure_defer
#define vt_session_reconfigure_keyframe_defer pacing_reconfigure_keyframe_defer
#define vt_session_status pacing_session_status
#define vt_ipc_now pacing_now
#define qlinq_stream_send pacing_send
#define qlinq_stream_get_stats pacing_stats
#define vt_frame_worker_take pacing_worker_take
#define vt_frame_worker_busy pacing_worker_busy
#include "fabric/qlinq_session.c"
#undef vt_outputs_net_declared_slot
#undef vt_outputs_net_binding_publisher
#undef vt_session_reconfigure_defer
#undef vt_session_reconfigure_keyframe_defer
#undef vt_session_status
#undef vt_ipc_now
#undef qlinq_stream_send
#undef qlinq_stream_get_stats
#undef vt_frame_worker_take
#undef vt_frame_worker_busy
#include <assert.h>

static unsigned keyframe_reconfigures;
static bool declared_subscribed = true;
static bool declared_reordered;
bool pacing_declared_slot(const vt_outputs_net *outputs, uint64_t binding,
                          size_t *slot) {
  if (!outputs || binding < 7 || binding > 9)
    return false;
  *slot = declared_reordered && binding <= 8 ? 8 - binding : binding - 7;
  return true;
}
qlinq_stream_t *pacing_binding_publisher(const vt_outputs_net *outputs,
                                         uint64_t binding) {
  (void)outputs;
  return declared_subscribed && (binding == 7 || binding == 8)
             ? (qlinq_stream_t *)4
             : NULL;
}
bool pacing_reconfigure_defer(vt_session *session, const char *text) {
  (void)session;
  assert(!strcmp(text, keyframe_reconfigures
                           ? "keyframe=1\nkeyframe_slot=0\n"
                           : "keyframe=1\nkeyframe_slot=1\n"));
  keyframe_reconfigures++;
  return true;
}
bool pacing_reconfigure_keyframe_defer(vt_session *session, uint64_t binding,
                                       size_t fallback_slot) {
  (void)binding;
  char cfg[96];
  snprintf(cfg, sizeof(cfg), "keyframe=1\nkeyframe_slot=%zu\n", fallback_slot);
  return pacing_reconfigure_defer(session, cfg);
}

static vt_session_view keyframe_view;
vt_session_view pacing_session_status(const vt_session *session) {
  (void)session;
  return keyframe_view;
}

static void test_declared_keyframe_requests(void) {
  vt_outputs_net *outputs = vt_outputs_net_open(NULL);
  vt_stream_catalog catalog = {.generation = 5, .revision = 1};
  assert(vt_outputs_net_reset(outputs, &catalog));
  /* no legacy video offers, publishers, or subscribers */
  vt_stream_offer offers[] = {
      {.name = "camera",
       .stream = "camera",
       .codec = "h264",
       .type = QLINQ_CONTENT_VIDEO,
       .binding = 7},
      {.name = "display",
       .stream = "display",
       .codec = "hevc",
       .type = QLINQ_CONTENT_VIDEO,
       .binding = 8},
      {.name = "raw",
       .stream = "raw",
       .codec = "rgb565",
       .type = QLINQ_CONTENT_VIDEO,
       .binding = 9},
  };
  for (unsigned i = 0; i < 3; i++) {
    offers[i].width = 16;
    offers[i].height = 16;
    offers[i].delivery = QLINQ_DELIVERY_RATELESS;
    strcpy(offers[i].label, "Video");
    strcpy(offers[i].purpose, "display");
    strcpy(offers[i].schema, "video-v1");
  }
  catalog.count = 3;
  memcpy(catalog.tracks, offers, sizeof(offers));
  assert(vt_outputs_net_reset(outputs, &catalog));
  vt_manifest manifest = {.reconfigure = true};
  keyframe_view = (vt_session_view){.generation = 5, .manifest = &manifest};
  vt_net_host host = {.outputs = outputs, .peer_count = 1};
  host.peers[0].peer_id = 42;
  host.peer_map[peer_map_hash(42)] = 1;
  uint8_t bytes[20] = {0};
  vt_put16(bytes, 1);
  vt_put16(bytes + 2, 8);
  vt_put64(bytes + 4, 5);
  qlinq_event_t event = {.peer_id = 42,
                         .record = {.data = bytes, .size = sizeof(bytes)}};
  for (unsigned binding = 7; binding <= 8; binding++) {
    vt_put64(bytes + 12, binding);
    host.app_keyframe_pending = false;
    handle_keyframe_req(&host, &event, UINT64_C(7000000000));
    assert(host.declared_keyframes[binding - 7].pending);
  }
  /* pending bindings resolve to current app slots after reordering */
  declared_reordered = true;
  flush_app_reconfigure(&host, keyframe_view);
  assert(keyframe_reconfigures == 2);
  assert(!host.declared_keyframes[0].pending &&
         !host.declared_keyframes[1].pending);
  host.app_keyframe_pending = false;
  vt_put64(bytes + 12, 9);
  handle_keyframe_req(&host, &event, UINT64_C(10000000000));
  assert(!host.app_keyframe_pending && !host.declared_keyframes[2].pending);
  vt_put64(bytes + 12, 7);
  vt_put64(bytes + 4, 4);
  handle_keyframe_req(&host, &event, UINT64_C(11000000000));
  assert(!host.app_keyframe_pending && !host.declared_keyframes[0].pending);
  vt_put64(bytes + 4, 5);
  declared_subscribed = false;
  handle_keyframe_req(&host, &event, UINT64_C(12000000000));
  assert(!host.app_keyframe_pending && !host.declared_keyframes[0].pending);
  /* completed track retains cooldown while another uses an empty slot */
  declared_subscribed = true;
  memset(host.declared_keyframes, 0, sizeof(host.declared_keyframes));
  keyframe_reconfigures = 0;
  vt_put64(bytes + 12, 7);
  handle_keyframe_req(&host, &event, UINT64_C(20000000000));
  flush_app_reconfigure(&host, keyframe_view);
  vt_put64(bytes + 12, 8);
  handle_keyframe_req(&host, &event, UINT64_C(20000000000));
  flush_app_reconfigure(&host, keyframe_view);
  vt_put64(bytes + 12, 7);
  handle_keyframe_req(&host, &event, UINT64_C(20000000001));
  assert(!host.declared_keyframes[0].pending &&
         !host.declared_keyframes[1].pending);
  assert(keyframe_reconfigures == 2);
  host.outputs = NULL;
  handle_keyframe_req(&host, &event, UINT64_C(13000000000));
  flush_app_reconfigure(&host, keyframe_view);
  assert(keyframe_reconfigures == 2);
  vt_outputs_net_close(outputs);
}

static void test_base_audio_rates(void) {
  vt_outputs_net *outputs = vt_outputs_net_open(NULL);
  vt_net_host host = {.outputs = outputs, .opus = (qlinq_stream_t *)3};
  vt_manifest manifest = {.audio_rate = 4000};
  vt_session_view view = {.generation = 8, .manifest = &manifest};
  assert(reset_catalog(&host, view));
  const vt_stream_catalog *catalog = vt_outputs_net_catalog(outputs);
  assert(catalog->count == 1);
  assert(!strcmp(catalog->tracks[0].codec, "pcm16"));
  assert(catalog->tracks[0].sample_rate == 4000);
  manifest.audio_rate = 192001;
  assert(reset_catalog(&host, view));
  assert(vt_outputs_net_catalog(outputs)->count == 0);
  vt_outputs_net_close(outputs);
}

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
static uint64_t sent_group;
static uint8_t sent_priority;
static uint8_t sent_bytes[128];
static size_t sent_size;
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
  sent_group = rec->group_id;
  sent_priority = rec->priority;
  sent_size = rec->size;
  if (rec->data && rec->size <= sizeof(sent_bytes)) {
    memcpy(sent_bytes, rec->data, rec->size);
  }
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
                       .video_generation = 5,
                       .video_budget_ns = 5000000,
                       .predictive_sequence = 9,
                       .passthrough_pending = true,
                       .passthrough_pending_gen = 5,
                       .passthrough_pending_seq = 9,
                       .passthrough_pending_captured_ns = now_ns};
}
bool vt_session_reconfigure_defer(vt_session *, const char *config_text);
bool vt_session_reconfigure_keyframe_defer(vt_session *, uint64_t binding,
                                           size_t fallback_slot);

typedef struct {
  vt_stream_source *streams;
  unsigned slot0_calls;
  unsigned slot1_calls;
  unsigned base_kf_calls;
  unsigned br_calls;
  bool reject_slot0;
} reconfig_probe_app;

static int rprobe_open(const vt_config *cfg, const vt_outputs *out,
                       vt_app **app) {
  (void)out;
  *app = (vt_app *)cfg->options;
  return 0;
}

static int rprobe_describe(vt_app *app, vt_manifest *manifest) {
  (void)app;
  *manifest = (vt_manifest){
      .width = 16,
      .height = 16,
      .ticks_per_second = 60,
      .reconfigure = true,
      .encoded_video = true,
  };
  return 0;
}

static void rprobe_close(vt_app *app) { (void)app; }

static bool rprobe_input(vt_app *app, const vt_input *input) {
  (void)app;
  (void)input;
  return true;
}

static int rprobe_step(vt_app *app, uint64_t step_ns, uint64_t *next_ns) {
  (void)app;
  *next_ns = step_ns + 16666667;
  return 0;
}

static int rprobe_reset_seat(vt_app *app, uint32_t seat) {
  (void)app;
  (void)seat;
  return 0;
}

static bool rprobe_reconfigure(vt_app *app, const char *text) {
  reconfig_probe_app *a = (reconfig_probe_app *)app;
  if (strstr(text, "keyframe_slot=0")) {
    a->slot0_calls++;
    return !a->reject_slot0;
  }
  if (strstr(text, "keyframe_slot=1")) {
    a->slot1_calls++;
    return true;
  }
  if (strstr(text, "bitrate_kbps=")) {
    a->br_calls++;
    return true;
  }
  if (strstr(text, "keyframe=1")) {
    a->base_kf_calls++;
    return true;
  }
  return true;
}

static const vt_app_ops_v1 rprobe_ops = {
    .version = VT_APP_VERSION,
    .open = rprobe_open,
    .describe = rprobe_describe,
    .close = rprobe_close,
    .input = rprobe_input,
    .step = rprobe_step,
    .reset_seat = rprobe_reset_seat,
    .reconfigure = rprobe_reconfigure,
};

static void test_sync_reject_and_binding_resolution(void) {
  vt_stream_source *streams = vt_stream_source_create();
  assert(streams);
  reconfig_probe_app probe = {
      .streams = streams,
      .reject_slot0 = true,
  };
  vt_stream_offer offers[2] = {
      {.name = "cam/a",
       .stream = "cam/a",
       .label = "Cam A",
       .purpose = "camera",
       .schema = "video-v1",
       .codec = "h264",
       .type = QLINQ_CONTENT_VIDEO,
       .delivery = QLINQ_DELIVERY_FIXEDRATE,
       .width = 16,
       .height = 16,
       .binding = 101},
      {.name = "cam/b",
       .stream = "cam/b",
       .label = "Cam B",
       .purpose = "camera",
       .schema = "video-v1",
       .codec = "h264",
       .type = QLINQ_CONTENT_VIDEO,
       .delivery = QLINQ_DELIVERY_FIXEDRATE,
       .width = 16,
       .height = 16,
       .binding = 202},
  };
  vt_catalog_entry entry = {
      .id = "rprobe",
      .ops = &rprobe_ops,
      .config = {.streams = streams, .options = &probe},
  };
  vt_session *session = vt_session_create(&entry, 1);
  assert(session && vt_session_select(session, "rprobe") == VT_SELECT_OK);
  assert(vt_stream_source_declare(streams, 1, offers, 2));
  bool changed = false;
  vt_stream_catalog declared = {0};
  vt_stream_sample_buf bufs[VT_CATALOG_TRACKS] = {0};
  size_t bcount = 0;
  assert(
      vt_stream_source_take(streams, 1, 0, &changed, &declared, bufs, &bcount));
  assert(changed && declared.count == 2);
  uint64_t b0 = declared.tracks[0].binding;
  uint64_t b1 = declared.tracks[1].binding;
  assert(b0 && b1 && b0 != b1);

  /* sync rejection of slot 0 is final and must not starve other controls */
  assert(vt_session_reconfigure_keyframe_defer(session, b0, 0));
  assert(vt_session_reconfigure_keyframe_defer(session, b1, 1));
  assert(vt_session_reconfigure_defer(session, "keyframe=1\n"));
  assert(vt_session_reconfigure_defer(session, "bitrate_kbps=2000\n"));
  assert(probe.slot0_calls == 1 && probe.slot1_calls == 1 &&
         probe.base_kf_calls == 1 && probe.br_calls == 1);

  /* reordered declaration routes binding b0 to its updated slot 1 */
  vt_stream_offer swapped[2] = {offers[1], offers[0]};
  assert(vt_stream_source_declare(streams, 1, swapped, 2));
  assert(vt_session_reconfigure_keyframe_defer(session, b0, 0));
  assert(probe.slot0_calls == 1 && probe.slot1_calls == 2);

  /* removed track drops stale binding instead of hitting another camera */
  assert(vt_stream_source_declare(streams, 1, &offers[1], 1));
  assert(vt_session_reconfigure_keyframe_defer(session, b0, 0));
  assert(probe.slot0_calls == 1 && probe.slot1_calls == 2);

  vt_session_destroy(session);
  vt_stream_source_destroy(streams);
}

int main(void) {
  test_base_audio_rates();
  test_declared_keyframe_requests();
  test_sync_reject_and_binding_resolution();
  vt_outputs_net *outputs = vt_outputs_net_open(NULL);
  vt_stream_catalog base = {.generation = 5, .revision = 1};
  vt_manifest manifest = {.width = 1920, .height = 1080};
  add_media_offer(&base, &manifest, &vt_net_h264_stream, "h264");
  assert(outputs && vt_outputs_net_reset(outputs, &base));
  vt_net_host host = host_new(outputs);
  const vt_track_send_stats *stats = vt_outputs_net_send_view(outputs).tracks;
  flush_passthrough_pending(&host, 5);
  assert(sends == 1);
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
    flush_passthrough_pending(&host, 5);
    assert(sends == 1 && host.passthrough_retry_at == retry);
  }
  now_ns = retry;
  flush_passthrough_pending(&host, 5);
  assert(sends == 2);
  result = QLINQ_SEND_PARTIAL;
  now_ns = host.passthrough_retry_at;
  flush_passthrough_pending(&host, 5);
  assert(sends == 3);
  assert(!host.passthrough_pending && !host.passthrough_retry_at);
  assert(stats->blocked == 2 && stats->partial == 1 && !stats->sent);
  assert(!stats->expired && !stats->failed && !stats->replaced);
  host = host_new(outputs);
  host.passthrough_retry_at = now_ns + 1000000;
  flush_passthrough_pending(&host, 6);
  assert(!host.passthrough_pending && !host.passthrough_retry_at);
  host = host_new(outputs);
  host.passthrough_retry_at = now_ns + 1000000;
  subscribed = false;
  flush_passthrough_pending(&host, 5);
  assert(!host.passthrough_pending && !host.passthrough_retry_at);
  subscribed = true;
  host = host_new(outputs);
  host.passthrough_retry_at = now_ns + 1000000;
  host.passthrough_pending_captured_ns = now_ns - host.video_budget_ns;
  flush_passthrough_pending(&host, 5);
  assert(sends == 3);
  assert(!host.passthrough_pending && !host.passthrough_retry_at);
  assert(host.app_keyframe_pending && host.video_deadline_skips == 1);
  /* expiry never reached the transport, so it adds no blocked attempt */
  assert(stats->expired == 1 && stats->blocked == 2);

  /* A checkpoint can complete before the host sees the first restored frame,
   * or after the host already queued it. Respect the capture floor. */
  host = host_new(outputs);
  host.passthrough_retry_at = now_ns + 1000000;
  vt_net_host_checkpoint_loaded(&host, now_ns);
  assert(host.passthrough_pending && host.passthrough_retry_at);
  vt_net_host_checkpoint_loaded(&host, ++now_ns);
  assert(!host.passthrough_pending && !host.passthrough_retry_at);
  assert(host.app_keyframe_pending &&
         vt_net_host_retry_at(&host) == UINT64_MAX);
  now_ns += 1000000;
  flush_passthrough_pending(&host, 5);
  assert(sends == 3);
  /* Skip dependent frames, then accept a new key at the same picture index. */
  sends = 0;
  result = QLINQ_SEND_SENT;
  uint8_t byte = 1;
  vt_video frame = {.format = VT_PIXFMT_H264,
                    .width = manifest.width,
                    .height = manifest.height,
                    .captured_ns = now_ns,
                    .encoded = &byte,
                    .encoded_size = 1};
  assert(queue_video(&host, &frame, 5) && !sends);
  frame.keyframe = true;
  assert(queue_video(&host, &frame, 5) && sends == 1 && sequence == 11);
  assert(sent_group == (VT_NET_VIDEO_FRAMED | 5));
  assert(sent_priority == (VT_NET_PRIO_HIGH | VT_NET_VIDEO_FIRST));
  vt_stream_sample parsed = {0};
  assert(vt_stream_sample_decode(
      &(qlinq_record_t){.data = sent_bytes, .size = sent_size}, 5,
      base.tracks[0].binding, &parsed));
  assert(parsed.sequence == 11 && parsed.keyframe && !parsed.slice_more &&
         parsed.has_frame_index && parsed.size == 1 && parsed.data[0] == 1);
  free(host.passthrough_buf);
  vt_outputs_net_close(outputs);
  puts("passthrough pacing: ok");
}
