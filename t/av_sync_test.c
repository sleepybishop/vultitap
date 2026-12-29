#include "client/av_sync.h"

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
  if (!vt_av_sync_push(sync, 1, &f1, t0) ||
      !vt_av_sync_push(sync, 1, &f2, t0 + UINT64_C(10000000)) ||
      !vt_av_sync_push(sync, 1, &f3, t0 + UINT64_C(20000000))) {
    die("push");
  }
  /* before playout delay elapses, nothing is due */
  if (vt_av_sync_pop_due(sync, t0 + UINT64_C(50000000), false, 0) != NULL) {
    die("early frame popped");
  }
  uint64_t wake =
      vt_av_sync_next_wake_ns(sync, t0 + UINT64_C(50000000), false, 0);
  if (wake != t0 + UINT64_C(100000000)) {
    die("wake time mismatch");
  }
  /* at t0 + 100ms, frame 1 is due */
  const vt_video *out =
      vt_av_sync_pop_due(sync, t0 + UINT64_C(100000000), false, 0);
  if (!out || out->index != 1 || out->pixels[0] != 0x1111) {
    die("frame 1 pop");
  }
  /* jump ahead to t0 + 170ms: frame 2 is skipped, frame 3 is presented */
  out = vt_av_sync_pop_due(sync, t0 + UINT64_C(170000000), false, 0);
  if (!out || out->index != 3 || out->pixels[0] != 0x3333) {
    die("frame 3 skip-late pop");
  }
  vt_av_sync_stats st = vt_av_sync_get_stats(sync);
  if (st.presented != 2 || st.dropped_late != 1 || st.queue_depth != 0) {
    die("stats mismatch");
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
  if (!vt_av_sync_push(sync, 2, &yuv, UINT64_C(2000000000))) {
    die("push yuv");
  }
  /* audio clock at 450ms: hold frame */
  if (vt_av_sync_pop_due(sync, UINT64_C(2050000000), true,
                         UINT64_C(450000000)) != NULL) {
    die("audio clock early pop");
  }
  /* audio clock at 510ms: present frame and verify planes copied */
  const vt_video *out =
      vt_av_sync_pop_due(sync, UINT64_C(2110000000), true, UINT64_C(510000000));
  if (!out || out->format != VT_PIXFMT_YUV420P || out->index != 10 ||
      out->planes[0][0] != 0xaa || out->planes[1][0] != 0x55 ||
      out->planes[2][0] != 0x77) {
    die("yuv plane copy");
  }
  /* generation change flushes stale queued frame */
  if (!vt_av_sync_push(sync, 2, &yuv, UINT64_C(2200000000))) {
    die("push stale");
  }
  yuv.index = 1;
  yuv.pts_ns = UINT64_C(10000000);
  if (!vt_av_sync_push(sync, 3, &yuv, UINT64_C(2250000000))) {
    die("push new gen");
  }
  vt_av_sync_stats st = vt_av_sync_get_stats(sync);
  if (st.queue_depth != 1) {
    die("generation flush");
  }
  vt_av_sync_destroy(sync);
}

int main(void) {
  test_video_only_schedule();
  test_audio_clock_and_yuv_and_gen_flush();
  return 0;
}
