#include "client/av_sync.h"
#include "client/video_assembly.h"
#include <assert.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void die(const char *msg) {
  fprintf(stderr, "av_sync_test failed: %s\n", msg);
  exit(1);
}

static void test_video_only_schedule(void) {
  vt_av_sync *sync = vt_av_sync_create(100);
  if (!sync || vt_av_sync_delay_ms(sync) != 100) {
    die("create");
  }
  uint16_t px1[16 * 16];
  uint16_t px2[16 * 16];
  uint16_t px3[16 * 16];
  for (int i = 0; i < 256; i++) {
    px1[i] = 0x1111;
    px2[i] = 0x2222;
    px3[i] = 0x3333;
  }
  uint64_t t0 = UINT64_C(1000000000);
  vt_video f1 = {.pixels = px1,
                 .width = 16,
                 .height = 16,
                 .pitch_bytes = 32,
                 .index = 1,
                 .pts_ns = 0};
  vt_video f2 = {.pixels = px2,
                 .width = 16,
                 .height = 16,
                 .pitch_bytes = 32,
                 .index = 2,
                 .pts_ns = UINT64_C(33333333)};
  vt_video f3 = {.pixels = px3,
                 .width = 16,
                 .height = 16,
                 .pitch_bytes = 32,
                 .index = 3,
                 .pts_ns = UINT64_C(66666666)};
  if (!vt_av_sync_push(sync, 1, &f1, NULL, t0) ||
      !vt_av_sync_push(sync, 1, &f2, NULL, t0 + UINT64_C(10000000)) ||
      !vt_av_sync_push(sync, 1, &f3, NULL, t0 + UINT64_C(20000000))) {
    die("push");
  }
  /* before playout delay elapses, nothing is due */
  if (vt_av_sync_pop_due(sync, t0 + UINT64_C(50000000), false, 0, NULL) !=
      NULL) {
    die("early frame popped");
  }
  uint64_t wake =
      vt_av_sync_next_wake_ns(sync, t0 + UINT64_C(50000000), false, 0);
  if (wake != t0 + UINT64_C(100000000)) {
    die("wake time mismatch");
  }
  /* at t0 + 100ms, frame 1 is due */
  const vt_video *out =
      vt_av_sync_pop_due(sync, t0 + UINT64_C(100000000), false, 0, NULL);
  if (!out || out->index != 1 || out->pixels[0] != 0x1111) {
    die("frame 1 pop");
  }
  /* jump ahead to t0 + 170ms: frame 2 is skipped, frame 3 is presented */
  out = vt_av_sync_pop_due(sync, t0 + UINT64_C(170000000), false, 0, NULL);
  if (!out || out->index != 3 || out->pixels[0] != 0x3333) {
    die("frame 3 skip-late pop");
  }
  vt_av_sync_stats st = vt_av_sync_get_stats(sync);
  if (st.presented != 2 || st.dropped_late != 1 || st.queue_depth != 0) {
    die("stats mismatch");
  }
  vt_av_sync_destroy(sync);
}

static void test_long_delay(void) {
  vt_av_sync *sync = vt_av_sync_create(2000);
  uint16_t pixel;
  vt_video frame = {
      .pixels = &pixel, .width = 1, .height = 1, .pitch_bytes = 2};
  /* At 50 Hz, the requested delay spans 100 frames in an eight-slot queue. */
  for (unsigned i = 0; i <= 300; i++) {
    pixel = i;
    frame.index = i;
    frame.pts_ns = i * UINT64_C(20000000);
    vt_client_video_timing timing = {.frame = i, .sequence = 3 * i + 1};
    if (!vt_av_sync_push(sync, 1, &frame, &timing, frame.pts_ns)) {
      die("long delay push");
    }
    const vt_video *out =
        vt_av_sync_pop_due(sync, frame.pts_ns, false, 0, &timing);
    if (i == 100 && (!out || out->index != 0)) {
      die("first delayed frame starved");
    }
    if (out &&
        (out->index + 100 != i || out->pixels[0] != out->index ||
         timing.frame != out->index || timing.sequence != out->index * 3 + 1)) {
      die("wrong delayed frame, deadline or trace metadata");
    }
  }
  vt_av_sync_stats stats = vt_av_sync_get_stats(sync);
  if (stats.presented < VT_AV_SYNC_SLOTS || !stats.dropped_overflow ||
      stats.pushed !=
          stats.presented + stats.dropped_overflow + stats.queue_depth) {
    die("long delay stalled or lost frames");
  }
  vt_av_sync_destroy(sync);
}

static void test_audio_clock_and_yuv_and_gen_flush(void) {
  vt_av_sync *sync = vt_av_sync_create(120);
  if (!sync) {
    die("create yuv");
  }
  uint8_t y_plane[32 * 16];
  uint8_t u_plane[16 * 8];
  uint8_t v_plane[16 * 8];
  memset(y_plane, 0xaa, sizeof(y_plane));
  memset(u_plane, 0x55, sizeof(u_plane));
  memset(v_plane, 0x77, sizeof(v_plane));
  vt_video yuv = {
      .width = 32,
      .height = 16,
      .index = 10,
      .pts_ns = UINT64_C(500000000),
      .format = VT_PIXFMT_YUV420P,
      .planes = {y_plane, u_plane, v_plane},
      .plane_pitch = {32, 16, 16},
  };
  if (!vt_av_sync_push(sync, 2, &yuv, NULL, UINT64_C(2000000000))) {
    die("push yuv");
  }
  /* audio clock at 450ms: hold frame */
  if (vt_av_sync_pop_due(sync, UINT64_C(2050000000), true, UINT64_C(450000000),
                         NULL) != NULL) {
    die("audio clock early pop");
  }
  /* audio clock at 510ms: present frame and verify planes copied */
  const vt_video *out = vt_av_sync_pop_due(sync, UINT64_C(2110000000), true,
                                           UINT64_C(510000000), NULL);
  if (!out || out->format != VT_PIXFMT_YUV420P || out->index != 10 ||
      out->planes[0][0] != 0xaa || out->planes[1][0] != 0x55 ||
      out->planes[2][0] != 0x77) {
    die("yuv plane copy");
  }
  /* generation change flushes stale queued frame */
  if (!vt_av_sync_push(sync, 2, &yuv, NULL, UINT64_C(2200000000))) {
    die("push stale");
  }
  yuv.index = 1;
  yuv.pts_ns = UINT64_C(10000000);
  if (!vt_av_sync_push(sync, 3, &yuv, NULL, UINT64_C(2250000000))) {
    die("push new gen");
  }
  vt_av_sync_stats st = vt_av_sync_get_stats(sync);
  if (st.queue_depth != 1) {
    die("generation flush");
  }
  vt_av_sync_destroy(sync);

  /* empty-queue forward PTS jump must re-anchor instead of stalling */
  vt_av_sync *jump = vt_av_sync_create(100);
  uint16_t px[4] = {1, 2, 3, 4};
  vt_video jf = {.pixels = px,
                 .width = 2,
                 .height = 2,
                 .pitch_bytes = 4,
                 .index = 1,
                 .pts_ns = UINT64_C(100000000)};
  if (!vt_av_sync_push(jump, 1, &jf, NULL, UINT64_C(1000000000))) {
    die("jump push 1");
  }
  if (!vt_av_sync_pop_due(jump, UINT64_C(1100000000), false, 0, NULL)) {
    die("jump pop 1");
  }
  /* queue is now empty; advance PTS by 60 seconds */
  jf.index = 2;
  jf.pts_ns = UINT64_C(60100000000);
  if (!vt_av_sync_push(jump, 1, &jf, NULL, UINT64_C(1200000000))) {
    die("jump push 2");
  }
  uint64_t next_wake =
      vt_av_sync_next_wake_ns(jump, UINT64_C(1200000000), false, 0);
  if (next_wake != UINT64_C(1300000000)) {
    die("empty-queue PTS jump did not re-anchor");
  }
  vt_av_sync_destroy(jump);
}

static void test_full_queue(void) {
  vt_av_sync *sync = vt_av_sync_create(0);
  uint16_t padded[] = {1, 2, 0, 3, 4, 0};
  vt_video frame = {
      .pixels = padded, .width = 2, .height = 2, .pitch_bytes = 6};
  for (size_t i = 0; i < VT_AV_SYNC_SLOTS; i++) {
    frame.pts_ns = i;
    if (!vt_av_sync_push(sync, 1, &frame, NULL, 0)) {
      die("fill queue");
    }
  }
  frame.pixels = NULL;
  if (vt_av_sync_push(sync, 1, &frame, NULL, 0) ||
      vt_av_sync_get_stats(sync).dropped_overflow != 0) {
    die("invalid frame displaced a valid frame");
  }
  const vt_video *out = vt_av_sync_pop_due(sync, 0, false, 0, NULL);
  if (!out || out->pts_ns != 0 || out->pitch_bytes != 4 ||
      out->pixels[2] != 3) {
    die("oldest frame lost or padding copied");
  }
  frame.pixels = padded;
  for (size_t i = VT_AV_SYNC_SLOTS; i <= VT_AV_SYNC_SLOTS + 1; i++) {
    frame.pts_ns = i;
    if (!vt_av_sync_push(sync, 1, &frame, NULL, 0)) {
      die("wrap queue");
    }
  }
  out = vt_av_sync_pop_due(sync, 2, false, 0, NULL);
  if (!out || out->pts_ns != 2 ||
      vt_av_sync_get_stats(sync).dropped_overflow != 1) {
    die("overflow must replace only the oldest frame");
  }
  vt_av_sync_destroy(sync);
}

static void test_video_assembly(void) {
  vt_video_assembly a = {0};
  const uint8_t data[] = {1, 2};
  const uint8_t *bytes = data;
  size_t n = sizeof(data);
  bool key = false;
  uint64_t arrival = 0;
  assert(!vt_video_assemble(&a, 1, 1, 1, false, true, true, 100, &bytes, &n,
                            &key, &arrival));
  bytes = data;
  n = sizeof(data);
  assert(vt_video_assemble(&a, 1, 2, 1, false, false, true, 200, &bytes, &n,
                           &key, &arrival));
  assert(n == 4 && key && arrival == 100);
  bytes = data;
  n = sizeof(data);
  assert(!vt_video_assemble(&a, 2, 3, 1, false, true, true, 300, &bytes, &n,
                            &key, &arrival));
  bytes = data;
  n = sizeof(data);
  assert(!vt_video_assemble(&a, 2, 5, 1, true, false, true, 500, &bytes, &n,
                            &key, &arrival));
  bytes = data;
  n = sizeof(data);
  assert(!vt_video_assemble(&a, 2, 6, 1, false, false, true, 600, &bytes, &n,
                            &key, &arrival));
  bytes = data;
  n = sizeof(data);
  assert(!vt_video_assemble(&a, 3, 7, 1, false, false, false, 700, &bytes, &n,
                            &key, &arrival));
  bytes = data;
  n = sizeof(data);
  assert(vt_video_assemble(&a, 4, 8, 1, false, false, true, 800, &bytes, &n,
                           &key, &arrival));
  assert(n == 2 && key && arrival == 800);
  assert(bytes == data && a.recovered);
  bytes = data;
  n = sizeof(data);
  assert(vt_video_assemble(&a, 4, 9, 1, false, false, true, 900, &bytes, &n,
                           &key, &arrival));
  assert(!a.discontinuity);
  /* A replay of the same transport object is still suppressed. */
  assert(!vt_video_assemble(&a, 4, 9, 1, false, false, true, 900, &bytes, &n,
                            &key, &arrival));
  /* Tagged suffixes cannot masquerade as complete keyframes at first sight. */
  vt_video_assembly framed = {0};
  bytes = data;
  n = sizeof(data);
  assert(!vt_video_assemble_framed(&framed, VT_VIDEO_BOUNDARY_CONTINUATION, 7,
                                   11, 1, false, false, true, 1000, &bytes, &n,
                                   &key, &arrival));
  bytes = data;
  n = sizeof(data);
  assert(vt_video_assemble_framed(&framed, VT_VIDEO_BOUNDARY_FIRST, 7, 12, 1,
                                  true, false, true, 1100, &bytes, &n, &key,
                                  &arrival));
  assert(key && framed.recovered);
  bytes = data;
  n = sizeof(data);
  assert(!vt_video_assemble_framed(&framed, VT_VIDEO_BOUNDARY_FIRST, 8, 13, 1,
                                   false, true, true, 1200, &bytes, &n, &key,
                                   &arrival));
  bytes = data;
  n = sizeof(data);
  assert(!vt_video_assemble_framed(&framed, VT_VIDEO_BOUNDARY_FIRST, 7, 12, 1,
                                   false, false, true, 1250, &bytes, &n, &key,
                                   &arrival));
  assert(framed.size == sizeof(data));
  assert(vt_video_assemble_framed(&framed, VT_VIDEO_BOUNDARY_CONTINUATION, 8,
                                  14, 1, false, false, true, 1300, &bytes, &n,
                                  &key, &arrival));
  assert(n == 4 && arrival == 1200);
  free(framed.bytes);
  free(a.bytes);
}

int main(void) {
  test_video_assembly();
  test_video_only_schedule();
  test_long_delay();
  test_audio_clock_and_yuv_and_gen_flush();
  test_full_queue();
  return 0;
}
