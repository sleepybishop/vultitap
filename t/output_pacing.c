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
static struct qlinq_stream streams[2] = {{0}, {1}};
static unsigned calls[2];
static uint64_t sequences[2], budgets[2];
static qlinq_send_result_t results[2];
qlinq_stream_t *qlinq_publish(qlinq_endpoint_t *ep,
                              const qlinq_stream_config_t *cfg) {
  (void)ep;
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
  vt_outputs_net_clear(n);
  assert(vt_outputs_net_retry_at(n) == UINT64_MAX);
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
int main(void) {
  pacing();
  deadlines();
  anchors();
  puts("output pacing and anchors: ok");
}
