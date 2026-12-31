/* deterministic source/transport integration: no sockets and no wall clock */
#include "fabric/outputs.h"
#include "ipc/wire.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t now;
uint64_t vt_ipc_now(void) { return now; }
struct qlinq_stream {
  size_t slot;
};
static struct qlinq_stream streams[3] = {{0}, {1}, {2}};
static unsigned calls[3];
static uint64_t sequences[3], budgets[3];
static qlinq_send_result_t results[3];
static qlinq_send_result_t peer_results[8];
static uint64_t peer_seqs[8][256];
static uint32_t peer_flags[8][256];
static size_t peer_counts[8];
static vt_stream_source *replace_during_publish;
static vt_stream_offer replacement;
qlinq_stream_t *qlinq_publish(qlinq_endpoint_t *ep,
                              const qlinq_stream_config_t *cfg) {
  (void)ep;
  if (replace_during_publish) {
    assert(
        vt_stream_source_declare(replace_during_publish, 1, &replacement, 1));
    replace_during_publish = NULL;
    return NULL;
  }
  if (strstr(cfg->name, "events"))
    return &streams[2];
  return &streams[strstr(cfg->name, "bottom") != NULL];
}
void qlinq_stream_close(qlinq_stream_t *s) { (void)s; }
qlinq_send_result_t qlinq_stream_send(qlinq_stream_t *s,
                                      const qlinq_record_t *rec) {
  calls[s->slot]++;
  sequences[s->slot] = rec->sequence;
  budgets[s->slot] = rec->deadline_budget_us;
  return results[s->slot];
}
qlinq_send_result_t qlinq_stream_send_independent(qlinq_stream_t *s,
                                                  const qlinq_record_t *r) {
  return qlinq_stream_send(s, r);
}
qlinq_send_result_t qlinq_stream_send_peer(qlinq_stream_t *s, uint32_t peer_id,
                                           const qlinq_record_t *rec) {
  (void)s;
  assert(peer_id > 0 && peer_id < 8);
  qlinq_send_result_t r = peer_results[peer_id];
  if (r == QLINQ_SEND_SENT || r == QLINQ_SEND_BUFFERED) {
    size_t idx = peer_counts[peer_id];
    assert(idx < 256);
    peer_seqs[peer_id][idx] = vt_get64((const uint8_t *)rec->data + 24);
    peer_flags[peer_id][idx] = vt_get32((const uint8_t *)rec->data + 4);
    peer_counts[peer_id]++;
  }
  return r;
}
static const vt_stream_offer offers[2] = {{.name = "display/top",
                                           .stream = "display/top",
                                           .purpose = "display",
                                           .label = "Screen",
                                           .type = QLINQ_CONTENT_VIDEO,
                                           .delivery = QLINQ_DELIVERY_FIXEDRATE,
                                           .codec = "rgb565",
                                           .schema = "video-v1",
                                           .width = 1,
                                           .height = 1},
                                          {.name = "display/bottom",
                                           .stream = "display/bottom",
                                           .purpose = "display",
                                           .label = "Screen",
                                           .type = QLINQ_CONTENT_VIDEO,
                                           .delivery = QLINQ_DELIVERY_FIXEDRATE,
                                           .codec = "rgb565",
                                           .schema = "video-v1",
                                           .width = 1,
                                           .height = 1}};
static void post(vt_stream_source *s, size_t slot, uint64_t seq, uint64_t pts) {
  assert(vt_stream_source_post(s, 1, slot, seq, pts, true, "x", 1));
}
static void update(vt_outputs_net *n, vt_stream_source *s) {
  assert(vt_outputs_net_update(n, s, 1));
}
static void pacing(void) {
  memset(calls, 0, sizeof(calls));
  vt_stream_source *s = vt_stream_source_create();
  vt_outputs_net *n = vt_outputs_net_open(NULL);
  vt_stream_catalog base = {.generation = 1, .revision = 1};
  assert(vt_outputs_net_reset(n, &base));
  assert(vt_stream_source_declare(s, 1, offers, 2));
  now = 10000000;
  results[0] = results[1] = QLINQ_SEND_WOULD_BLOCK;
  post(s, 0, 1, 1);
  update(n, s);
  assert(calls[0] == 1 && vt_outputs_net_retry_at(n) == 11000000);
  now += 100000;
  post(s, 0, 2, 2);
  post(s, 1, 1, 1);
  update(n, s);
  assert(calls[0] == 1 && calls[1] == 1);
  assert(vt_outputs_net_retry_at(n) == 11000000);
  now = 10999999;
  update(n, s);
  assert(calls[0] == 1 && calls[1] == 1);
  now = 11000000;
  results[0] = QLINQ_SEND_PARTIAL;
  update(n, s);
  assert(calls[0] == 2 && sequences[0] == 2 && calls[1] == 1);
  assert(vt_outputs_net_retry_at(n) == 11100000);
  now = 11100000;
  results[1] = QLINQ_SEND_BUFFERED;
  update(n, s);
  update(n, s);
  assert(calls[0] == 2 && calls[1] == 2);
  assert(vt_outputs_net_retry_at(n) == UINT64_MAX);
  vt_stream_send_view view = vt_outputs_net_send_view(n);
  assert(view.catalog->count == 2);
  const vt_track_send_stats *top = &view.tracks[0], *bottom = &view.tracks[1];
  assert(top->blocked == 1 && top->replaced == 1 && top->partial == 1);
  assert(!top->sent && !top->expired && !top->failed);
  assert(bottom->blocked == 1 && bottom->sent == 1);
  assert(!bottom->replaced && !bottom->partial && !bottom->expired);

  /* samples doomed before cooldown end drop immediately while keeping cooldown
   */
  vt_outputs_net_set_video_policy(n, NULL, 300000);
  results[0] = QLINQ_SEND_WOULD_BLOCK;
  now = 20000000;
  post(s, 0, 3, 3);
  update(n, s);
  assert(calls[0] == 3 && vt_outputs_net_retry_at(n) == UINT64_MAX);
  now = 20400000;
  post(s, 0, 4, 4);
  update(n, s);
  assert(calls[0] == 3 && vt_outputs_net_retry_at(n) == UINT64_MAX);
  /* one blocked send and one local expiry during cooldown; both records
   * missed their deadline, only the first reached the transport */
  view = vt_outputs_net_send_view(n);
  assert(view.tracks[0].blocked == 2 && view.tracks[0].expired == 2);
  assert(view.tracks[1].blocked == 1 && !view.tracks[1].expired);
  /* replacement surviving past cooldown is retained for cooldown expiry */
  now = 20800000;
  post(s, 0, 5, 5);
  update(n, s);
  assert(calls[0] == 3 && vt_outputs_net_retry_at(n) == 21000000);
  /* redeclaration clears cooldown and pending state */
  assert(vt_stream_source_declare(s, 1, offers, 2));
  post(s, 0, 6, 6);
  update(n, s);
  assert(calls[0] == 4 && sequences[0] == 6);
  /* move the surviving track, then rebind its name to a different format */
  vt_stream_offer moved[] = {offers[1], offers[0]};
  assert(vt_stream_source_declare(s, 1, moved, 2));
  update(n, s);
  view = vt_outputs_net_send_view(n);
  assert(!strcmp(view.catalog->tracks[1].name, "display/top"));
  assert(view.tracks[1].blocked == 3 && view.tracks[1].partial == 1);
  assert(view.tracks[0].sent == 1 && !view.tracks[0].partial);
  moved[1].width = 2;
  assert(vt_stream_source_declare(s, 1, moved, 2));
  update(n, s);
  view = vt_outputs_net_send_view(n);
  assert(!view.tracks[1].blocked && !view.tracks[1].partial);
  assert(view.tracks[0].sent == 1);
  vt_outputs_net_clear(n);
  assert(vt_outputs_net_retry_at(n) == UINT64_MAX);
  assert(!vt_outputs_net_send_view(n).catalog->count);
  vt_outputs_net_close(n);
  vt_stream_source_destroy(s);
}
static void deadlines(void) {
  vt_stream_source *s = vt_stream_source_create();
  vt_outputs_net *n = vt_outputs_net_open(NULL);
  vt_stream_catalog base = {.generation = 1, .revision = 1};
  assert(vt_outputs_net_reset(n, &base));
  assert(vt_stream_source_declare(s, 1, offers, 2));
  vt_outputs_net_set_video_policy(n, NULL, 10000000);
  results[0] = results[1] = QLINQ_SEND_SENT;
  now = 40000000;
  post(s, 0, 1, UINT64_MAX);
  update(n, s);
  uint64_t top_expiry = now + budgets[0] * 1000;
  now += 80000;
  post(s, 1, 1, UINT64_MAX);
  update(n, s);
  assert(top_expiry == now + budgets[1] * 1000);
  assert(top_expiry == 50000000);
  vt_outputs_net_close(n);
  vt_stream_source_destroy(s);
}
static uint64_t take_capture(vt_stream_source *s, size_t slot) {
  vt_stream_sample_buf samples[VT_CATALOG_TRACKS];
  vt_stream_catalog catalog;
  bool changed;
  size_t count;
  assert(vt_stream_source_take(s, 1, 0, &changed, &catalog, samples, &count));
  uint64_t captured = samples[slot].captured_ns;
  for (size_t i = 0; i < count; i++)
    free(samples[i].bytes);
  return captured;
}
static void anchors(void) {
  vt_stream_source *s = vt_stream_source_create();
  vt_stream_source *other = vt_stream_source_create();
  assert(vt_stream_source_declare(s, 1, offers, 2));
  assert(vt_stream_source_declare(other, 1, offers, 2));
  now = 30000000;
  post(s, 0, 1, UINT64_MAX);
  assert(take_capture(s, 0) == now);
  now += 80000;
  post(s, 1, 1, UINT64_MAX);
  assert(take_capture(s, 1) == 30000000); /* split host updates */
  post(other, 1, 1, UINT64_MAX);
  assert(take_capture(other, 1) == now); /* unrelated producer */
  now += 80000;
  post(s, 1, 1, UINT64_MAX);
  assert(take_capture(s, 1) == 30000000); /* duplicate cannot extend */
  post(s, 1, 2, UINT64_MAX);
  assert(take_capture(s, 1) == now); /* sequence must match */
  post(s, 1, 1, UINT64_MAX - 1);
  assert(take_capture(s, 1) == now); /* timestamp must match */
  post(s, 0, 3, 0);
  take_capture(s, 0);
  now += 80000;
  post(s, 1, 3, 0);
  assert(take_capture(s, 1) == now); /* absent PTS */
  assert(vt_stream_source_declare(s, 1, offers, 2));
  post(s, 1, 1, UINT64_MAX);
  assert(take_capture(s, 1) == now); /* lifecycle reset */
  uint64_t first = now;
  for (size_t i = 1; i < VT_CATALOG_TRACKS; i++) {
    now += 1000;
    post(s, 0, i + 1, i);
  }
  post(s, 1, 1, UINT64_MAX);
  assert(take_capture(s, 1) == first); /* last key still in history */
  post(s, 0, VT_CATALOG_TRACKS + 1, VT_CATALOG_TRACKS);
  post(s, 1, 1, UINT64_MAX);
  assert(take_capture(s, 1) == now); /* oldest key evicted */
  vt_stream_offer cameras[2] = {offers[0], offers[1]};
  strcpy(cameras[0].purpose, "camera");
  strcpy(cameras[1].purpose, "camera");
  assert(vt_stream_source_declare(s, 1, cameras, 2));
  post(s, 0, 1, 1);
  take_capture(s, 0);
  now += 80000;
  post(s, 1, 1, 1);
  assert(take_capture(s, 1) == now);
  vt_stream_source_destroy(other);
  vt_stream_source_destroy(s);
}
static void ordered_contracts(void) {
  vt_stream_offer ord[1] = {{
      .name = "events/log",
      .stream = "events/main",
      .label = "Events",
      .purpose = "events",
      .schema = "events-v1",
      .type = QLINQ_CONTENT_DATA,
      .delivery = QLINQ_DELIVERY_RELIABLE,
      .queue_mode = VT_STREAM_QUEUE_ORDERED,
  }};
  vt_stream_source *s = vt_stream_source_create();
  assert(vt_stream_source_declare(s, 1, ord, 1));

  /* metadata edits and slot swaps preserve accepted records and watermarks */
  assert(vt_stream_source_post(s, 1, 0, 1, 0, false, "x", 1));
  vt_stream_catalog before, after;
  vt_stream_sample_buf latest[VT_CATALOG_TRACKS], moved[1];
  bool changed;
  size_t count;
  assert(vt_stream_source_take(s, 1, 0, &changed, &before, latest, &count));
  strcpy(ord[0].label, "Renamed");
  assert(vt_stream_source_declare(s, 1, ord, 1));
  assert(vt_stream_source_take_ordered_checked(s, 1, before.revision,
                                               before.tracks[0].binding, 0,
                                               moved, 1) == 0);
  vt_stream_offer swapped[2] = {ord[0], ord[0]};
  strcpy(swapped[0].name, "events/other");
  strcpy(swapped[0].stream, "events/other");
  assert(vt_stream_source_declare(s, 1, swapped, 2));
  assert(vt_stream_source_take(s, 1, 0, &changed, &after, latest, &count));
  assert(after.tracks[1].binding == before.tracks[0].binding);
  assert(vt_stream_source_take_ordered_checked(
             s, 1, after.revision, before.tracks[0].binding, 1, moved, 1) == 1);
  assert(vt_get64(moved[0].bytes + 24) == 1);
  free(moved[0].bytes);
  assert(vt_stream_source_post_ex(s, 1, 1, 1, 0, false, "x", 1) ==
         VT_STREAM_POST_ERROR);
  assert(vt_stream_source_declare(s, 1, NULL, 0));
  assert(vt_stream_source_declare(s, 1, ord, 1));
  assert(vt_stream_source_take(s, 1, 0, &changed, &after, latest, &count));
  assert(after.tracks[0].binding > before.tracks[0].binding);

  /* producer backpressure at VT_STREAM_ORDERED_QUEUE and strict ordering */
  for (uint64_t seq = 1; seq <= VT_STREAM_ORDERED_QUEUE; seq++) {
    assert(vt_stream_source_post_ex(s, 1, 0, seq, seq * 10, false, "ev", 2) ==
           VT_STREAM_POST_OK);
  }
  assert(vt_stream_source_post_ex(s, 1, 0, VT_STREAM_ORDERED_QUEUE + 1, 0,
                                  false, "ev", 2) == VT_STREAM_POST_FULL);
  /* duplicate or backward sequence rejected */
  assert(vt_stream_source_post_ex(s, 1, 0, VT_STREAM_ORDERED_QUEUE, 0, false,
                                  "ev", 2) == VT_STREAM_POST_ERROR);
  vt_stream_sample_buf popped[4];
  assert(vt_stream_source_take_ordered(s, 1, 0, popped, 1) == 1);
  assert(vt_get64(popped[0].bytes + 24) == 1);
  free(popped[0].bytes);
  assert(vt_stream_source_post_ex(s, 1, 0, VT_STREAM_ORDERED_QUEUE + 1, 0,
                                  false, "ev", 2) == VT_STREAM_POST_OK);

  /* drain remaining before wiring outputs_net */
  vt_stream_sample_buf drain[VT_STREAM_ORDERED_QUEUE];
  size_t drained =
      vt_stream_source_take_ordered(s, 1, 0, drain, VT_STREAM_ORDERED_QUEUE);
  assert(drained == VT_STREAM_ORDERED_QUEUE);
  for (size_t i = 0; i < drained; i++) {
    assert(vt_get64(drain[i].bytes + 24) == i + 2);
    free(drain[i].bytes);
  }

  /* multi-subscriber ordered delivery with stall recovery and overrun */
  memset(peer_counts, 0, sizeof(peer_counts));
  memset(peer_seqs, 0, sizeof(peer_seqs));
  memset(peer_flags, 0, sizeof(peer_flags));
  vt_outputs_net *n = vt_outputs_net_open(NULL);
  vt_stream_catalog base = {.generation = 1, .revision = 1};
  assert(vt_outputs_net_reset(n, &base));
  assert(vt_stream_source_declare(s, 1, ord, 1));
  now = 50000000;
  update(n, s);
  vt_outputs_net_subscriber(n, &streams[2], 1, true);
  vt_outputs_net_subscriber(n, &streams[2], 2, true);
  peer_results[1] = QLINQ_SEND_SENT;
  peer_results[2] = QLINQ_SEND_WOULD_BLOCK;

  /* transient stall on peer 2 within history window recovers without gap */
  uint64_t next_seq = 100;
  for (int i = 0; i < 5; i++) {
    assert(vt_stream_source_post_ex(s, 1, 0, ++next_seq, 0, false, "ok", 2) ==
           VT_STREAM_POST_OK);
  }
  update(n, s);
  assert(peer_counts[1] == 5 && peer_counts[2] == 0);
  vt_stream_send_view view = vt_outputs_net_send_view(n);
  assert(view.tracks[0].sent == 5 && view.tracks[0].blocked >= 1);
  assert(vt_outputs_net_retry_at(n) == now + 1000000);
  peer_results[2] = QLINQ_SEND_SENT;
  now += 1000000;
  update(n, s);
  assert(peer_counts[2] == 5);
  for (size_t i = 0; i < 5; i++) {
    assert(peer_seqs[1][i] == 101 + i && peer_flags[1][i] == 0);
    assert(peer_seqs[2][i] == 101 + i && peer_flags[2][i] == 0);
  }

  /* prolonged stall past history window overruns peer 2 without stalling 1 */
  peer_results[2] = QLINQ_SEND_WOULD_BLOCK;
  uint64_t first_missed = next_seq + 1;
  for (int i = 0; i < 138; i++) {
    assert(vt_stream_source_post_ex(s, 1, 0, ++next_seq, 0, false, "ok", 2) ==
           VT_STREAM_POST_OK);
    now += 10000;
    update(n, s);
  }
  assert(peer_counts[1] == 5 + 138);
  for (size_t i = 0; i < 138; i++) {
    assert(peer_seqs[1][5 + i] == first_missed + i &&
           peer_flags[1][5 + i] == 0);
  }
  assert(peer_counts[2] == 5);

  /* when peer 2 unblocks, it receives explicit overrun sentinel and stops */
  peer_results[2] = QLINQ_SEND_SENT;
  vt_outputs_net_writable(n, &streams[2]);
  update(n, s);
  assert(peer_counts[2] == 6);
  assert(peer_flags[2][5] == VT_SAMPLE_FLAG_OVERRUN);
  assert(peer_seqs[2][5] == first_missed);

  /* further records keep going to peer 1 while overrun peer 2 gets no more */
  assert(vt_stream_source_post_ex(s, 1, 0, ++next_seq, 0, false, "ok", 2) ==
         VT_STREAM_POST_OK);
  update(n, s);
  assert(peer_counts[1] == 5 + 139 && peer_counts[2] == 6);

  /* a failed record and failed marker retry without another producer post */
  vt_outputs_net_subscriber(n, &streams[2], 3, true);
  peer_results[3] = QLINQ_SEND_FAILED;
  assert(vt_stream_source_post(s, 1, 0, ++next_seq, 0, false, "x", 1));
  update(n, s);
  assert(vt_outputs_net_retry_at(n) > now &&
         vt_outputs_net_retry_at(n) != UINT64_MAX);
  now = vt_outputs_net_retry_at(n);
  update(n, s);
  assert(peer_counts[3] == 0);
  assert(vt_outputs_net_retry_at(n) > now &&
         vt_outputs_net_retry_at(n) != UINT64_MAX);
  peer_results[3] = QLINQ_SEND_SENT;
  now = vt_outputs_net_retry_at(n);
  update(n, s);
  assert(peer_counts[3] == 1 && peer_flags[3][0] == VT_SAMPLE_FLAG_OVERRUN);
  view = vt_outputs_net_send_view(n);
  assert(view.tracks[0].failed == 2);
  assert(view.tracks[0].sent ==
         peer_counts[1] + peer_counts[2] + peer_counts[3]);

  /* withdrawal clears ordered state cleanly */
  assert(vt_stream_source_declare(s, 1, NULL, 0));
  update(n, s);
  assert(vt_outputs_net_retry_at(n) == UINT64_MAX);

  /* rejected combined catalogs retire data so IPC can reach a replacement */
  base.count = 1;
  base.tracks[0] = offers[0];
  base.tracks[0].binding = 1;
  assert(vt_outputs_net_reset(n, &base));
  vt_stream_offer excess[VT_CATALOG_TRACKS];
  for (size_t i = 0; i < VT_CATALOG_TRACKS; i++) {
    excess[i] = ord[0];
    snprintf(excess[i].name, sizeof(excess[i].name), "events/%zu", i);
    snprintf(excess[i].stream, sizeof(excess[i].stream), "events/%zu", i);
  }
  assert(vt_stream_source_declare(s, 1, excess, VT_CATALOG_TRACKS));
  assert(vt_stream_source_take(s, 1, 0, &changed, &before, latest, &count));
  assert(vt_stream_source_post(s, 1, 0, 1, 0, false, "x", 1));
  update(n, s);
  assert(vt_outputs_net_catalog(n)->count == 1);
  assert(vt_stream_source_post_ex(s, 1, 0, 2, 0, false, "x", 1) ==
         VT_STREAM_POST_ERROR);
  assert(vt_stream_source_declare(s, 1, excess, 1));
  update(n, s);
  assert(vt_outputs_net_catalog(n)->count == 2);
  assert(vt_outputs_net_catalog(n)->tracks[1].binding >
         before.tracks[0].binding);

  /* A failed intermediate declaration must preserve a surviving publisher,
   * including a subscriber waiting to retry a record already accepted. */
  vt_outputs_net_subscriber(n, &streams[2], 4, true);
  peer_results[4] = QLINQ_SEND_WOULD_BLOCK;
  assert(vt_stream_source_post(s, 1, 0, 1, 0, false, "x", 1));
  update(n, s);
  uint64_t retry_at = vt_outputs_net_retry_at(n);
  assert(retry_at > now && retry_at != UINT64_MAX);
  before = *vt_outputs_net_catalog(n);
  replacement = excess[0];
  replace_during_publish = s;
  assert(vt_stream_source_declare(s, 1, excess, 2));
  update(n, s);
  assert(!replace_during_publish);
  assert(vt_outputs_net_catalog(n)->revision == before.revision);
  assert(vt_outputs_net_catalog(n)->count == before.count);
  peer_results[4] = QLINQ_SEND_SENT;
  now = retry_at;
  assert(vt_stream_source_post(s, 1, 0, 2, 0, false, "y", 1));
  update(n, s);
  assert(vt_outputs_net_catalog(n)->revision > before.revision);
  assert(vt_outputs_net_catalog(n)->tracks[1].binding ==
         before.tracks[1].binding);
  assert(peer_counts[4] == 2 && peer_seqs[4][0] == 1 && peer_seqs[4][1] == 2);
  assert(!peer_flags[4][0] && !peer_flags[4][1]);

  vt_outputs_net_close(n);
  vt_stream_source_destroy(s);
}

static void late_media_offer(void) {
  vt_outputs_net *n = vt_outputs_net_open(NULL);
  vt_stream_source *source = vt_stream_source_create();
  vt_stream_catalog base = {.generation = 1, .revision = 1, .count = 1};
  base.tracks[0] = offers[1];
  base.tracks[0].binding = 1;
  assert(vt_outputs_net_reset(n, &base));
  vt_stream_offer native[2] = {offers[0], offers[1]};
  strcpy(native[1].name, "display/other");
  strcpy(native[1].stream, "display/other");
  vt_input_offer input = {.name = "assist/target",
                          .label = "Target",
                          .purpose = "advisory",
                          .schema = "target-v1"};
  vt_command_offer command = {.name = "inspect",
                              .label = "Inspect",
                              .req_schema = "text-v1",
                              .resp_schema = "json-v1"};
  assert(vt_stream_source_declare_catalog(source, 1, native, 2, &input, 1,
                                          &command, 1));
  /* slot 1 has a pending sample when a base track is inserted at index 1 */
  results[0] = QLINQ_SEND_WOULD_BLOCK;
  post(source, 1, 18, 1);
  update(n, source);
  assert(vt_outputs_net_retry_at(n) != UINT64_MAX);
  vt_stream_catalog before = *vt_outputs_net_catalog(n);
  assert(before.tracks[1].binding > VT_CATALOG_TRACKS);
  vt_stream_offer added = offers[1];
  strcpy(added.name, "video/h264");
  strcpy(added.codec, "h264");
  assert(vt_outputs_net_add_media(n, source, &added));
  const vt_stream_catalog *after = vt_outputs_net_catalog(n);
  assert(after->revision > before.revision && after->count == 4);
  assert(after->tracks[0].binding == before.tracks[0].binding);
  uint64_t media = after->tracks[1].binding;
  /* old clients apply a single high-water mark across all binding types */
  assert(media > before.commands[0].binding);
  assert(after->tracks[2].binding == before.tracks[1].binding);
  assert(after->tracks[3].binding == before.tracks[2].binding);
  uint64_t revision = after->revision;
  now = vt_outputs_net_retry_at(n);
  results[0] = QLINQ_SEND_SENT;
  update(n, source);
  assert(sequences[0] == 18 && vt_outputs_net_retry_at(n) == UINT64_MAX);
  assert(after->revision ==
         revision); /* media revision is not source revision */
  assert(vt_stream_source_declare(source, 1, NULL, 0));
  update(n, source);
  assert(after->revision > revision && after->count == 2);
  assert(after->tracks[1].binding == media);
  qlinq_stream_config_t cfg = {.name = "video/h264",
                               .content_type = QLINQ_CONTENT_VIDEO};
  assert(vt_outputs_net_remove_media(n, &cfg));
  assert(after->count == 1 && !vt_outputs_net_media_binding(n, &cfg));
  /* a pending native revision must reach the client before a higher ID */
  assert(vt_stream_source_declare(source, 1, native, 1));
  assert(!vt_outputs_net_add_media(n, source, &added));
  update(n, source);
  uint64_t new_native = after->tracks[1].binding;
  assert(new_native > media);
  assert(vt_outputs_net_add_media(n, source, &added));
  assert(after->tracks[1].binding > new_native);
  assert(after->tracks[2].binding == new_native);
  assert(vt_outputs_net_remove_media(n, &cfg));
  assert(after->tracks[1].binding == new_native);
  assert(vt_outputs_net_binding_publisher(n, new_native) == &streams[0]);
  vt_stream_offer invalid = added;
  invalid.name[0] = 0;
  revision = after->revision;
  size_t size;
  const uint8_t *encoded = vt_outputs_net_bytes(n, &size);
  uint8_t *saved = malloc(size);
  assert(saved);
  memcpy(saved, encoded, size);
  assert(!vt_outputs_net_add_media(n, source, &invalid));
  assert(after->revision == revision && !memcmp(saved, encoded, size));
  free(saved);
  /* media may be discovered before the first native declaration, too */
  base.generation++;
  assert(vt_outputs_net_reset(n, &base));
  assert(vt_outputs_net_add_media(n, source, &added));
  media = after->tracks[1].binding;
  assert(vt_stream_source_declare(source, 2, native, 1));
  assert(vt_outputs_net_update(n, source, 2));
  assert(after->tracks[2].binding > media);
  vt_outputs_net_close(n);
  vt_stream_source_destroy(source);
}

int main(void) {
  late_media_offer();
  pacing();
  deadlines();
  anchors();
  ordered_contracts();
  puts("output pacing and anchors: ok");
}
