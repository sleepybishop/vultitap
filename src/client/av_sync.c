#include "client/av_sync.h"

#include "media/picture.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  vt_picture picture;
  vt_client_video_timing timing;
} video_slot;

struct vt_av_sync {
  uint64_t playout_delay_ns;
  uint64_t generation;
  bool anchored;
  bool have_last_pts;
  uint64_t last_pts_ns;
  uint64_t anchor_pts_ns;
  uint64_t anchor_now_ns;
  video_slot slots[VT_AV_SYNC_SLOTS];
  video_slot *queue[VT_AV_SYNC_SLOTS];
  size_t count;
  vt_av_sync_stats stats;
};

static uint64_t clamp_delay_ns(uint32_t ms) {
  if (ms > VT_AV_SYNC_MAX_PLAYOUT_MS) {
    ms = VT_AV_SYNC_MAX_PLAYOUT_MS;
  }
  return (uint64_t)ms * UINT64_C(1000000);
}

vt_av_sync *vt_av_sync_create(uint32_t playout_delay_ms) {
  vt_av_sync *sync = calloc(1, sizeof(*sync));
  if (!sync) {
    return NULL;
  }
  sync->playout_delay_ns = clamp_delay_ns(playout_delay_ms);
  for (size_t i = 0; i < VT_AV_SYNC_SLOTS; i++) {
    sync->queue[i] = &sync->slots[i];
  }
  return sync;
}

void vt_av_sync_destroy(vt_av_sync *sync) {
  if (!sync) {
    return;
  }
  for (size_t i = 0; i < VT_AV_SYNC_SLOTS; i++) {
    free(sync->slots[i].picture.bytes);
  }
  free(sync);
}

void vt_av_sync_reset(vt_av_sync *sync) {
  if (!sync) {
    return;
  }
  sync->count = 0;
  sync->anchored = false;
  sync->have_last_pts = false;
  sync->last_pts_ns = 0;
  sync->anchor_pts_ns = 0;
  sync->anchor_now_ns = 0;
  sync->stats.queue_depth = 0;
  sync->stats.av_offset_ms = 0.0;
}

uint32_t vt_av_sync_delay_ms(const vt_av_sync *sync) {
  return sync ? (uint32_t)(sync->playout_delay_ns / UINT64_C(1000000)) : 0;
}

/* Active slots stay in display order, with reusable slots after them. */
static void retire(vt_av_sync *sync, size_t index) {
  video_slot *slot = sync->queue[index];
  sync->count--;
  memmove(&sync->queue[index], &sync->queue[index + 1],
          (sync->count - index) * sizeof(slot));
  sync->queue[sync->count] = slot;
}

static size_t overflow_slot(const vt_av_sync *sync) {
  if (!sync->playout_delay_ns) {
    return 0;
  }
  /* Evicting the head on every push can keep its deadline forever in the
   * future. Preserve it and drop the frame closest to its predecessor. */
  uint64_t closest = UINT64_MAX;
  size_t drop = 1;
  for (size_t i = 1; i < sync->count; i++) {
    uint64_t prev = sync->queue[i - 1]->picture.frame.pts_ns;
    uint64_t pts = sync->queue[i]->picture.frame.pts_ns;
    uint64_t gap = pts > prev ? pts - prev : 0;
    if (gap < closest) {
      closest = gap;
      drop = i;
    }
  }
  return drop;
}

bool vt_av_sync_push(vt_av_sync *sync, uint64_t generation,
                     const vt_video *frame,
                     const vt_client_video_timing *timing, uint64_t now_ns) {
  if (!sync || !frame ||
      (frame->format != VT_PIXFMT_RGB565 &&
       frame->format != VT_PIXFMT_YUV420P)) {
    return false;
  }
  bool reset = sync->generation != generation;
  if (!reset && sync->have_last_pts) {
    uint64_t last = sync->last_pts_ns;
    reset = frame->pts_ns < last ? last - frame->pts_ns > UINT64_C(250000000)
                                 : frame->pts_ns - last > UINT64_C(2000000000);
  }
  /* Commit a reset or eviction only after the new frame is safely copied. */
  size_t idx = reset                             ? 0
               : sync->count == VT_AV_SYNC_SLOTS ? overflow_slot(sync)
                                                 : sync->count;
  video_slot *slot = sync->queue[idx];
  if (!vt_picture_copy(&slot->picture, frame)) {
    return false;
  }
  slot->timing = timing ? *timing : (vt_client_video_timing){0};
  if (reset) {
    vt_av_sync_reset(sync);
    sync->generation = generation;
  } else if (sync->count == VT_AV_SYNC_SLOTS) {
    retire(sync, idx);
    sync->stats.dropped_overflow++;
  }
  sync->count++;
  sync->have_last_pts = true;
  sync->last_pts_ns = frame->pts_ns;
  sync->stats.pushed++;
  sync->stats.queue_depth = sync->count;
  if (!sync->anchored) {
    sync->anchored = true;
    sync->anchor_pts_ns = frame->pts_ns;
    sync->anchor_now_ns = now_ns + sync->playout_delay_ns;
  }
  return true;
}

static bool media_clock(const vt_av_sync *sync, uint64_t now_ns,
                        bool audio_clock_valid, uint64_t audio_clock_ns,
                        uint64_t *clock_ns) {
  if (audio_clock_valid) {
    *clock_ns = audio_clock_ns;
    return true;
  }
  if (!sync->anchored || now_ns < sync->anchor_now_ns) {
    return false;
  }
  *clock_ns = sync->anchor_pts_ns + (now_ns - sync->anchor_now_ns);
  return true;
}

const vt_video *vt_av_sync_pop_due(vt_av_sync *sync, uint64_t now_ns,
                                   bool audio_clock_valid,
                                   uint64_t audio_clock_ns,
                                   vt_client_video_timing *timing) {
  if (!sync || !sync->count) {
    return NULL;
  }
  uint64_t clk = 0;
  if (!media_clock(sync, now_ns, audio_clock_valid, audio_clock_ns, &clk)) {
    return NULL;
  }
  /* re-anchor local clock if audio jumped far ahead of queued video */
  if (audio_clock_valid) {
    sync->anchored = true;
    sync->anchor_pts_ns = clk;
    sync->anchor_now_ns = now_ns;
  }
  size_t due = 0;
  while (due < sync->count && sync->queue[due]->picture.frame.pts_ns <= clk) {
    due++;
  }
  if (!due) {
    return NULL;
  }
  /* skip any stale intermediate frames and present the newest due frame */
  video_slot *slot = sync->queue[due - 1];
  if (timing) {
    *timing = slot->timing;
  }
  for (size_t i = 0; i < due; i++) {
    retire(sync, 0);
  }
  sync->stats.dropped_late += due - 1;
  sync->stats.presented++;
  sync->stats.queue_depth = sync->count;
  sync->stats.av_offset_ms =
      -(double)(clk - slot->picture.frame.pts_ns) / 1000000.0;
  return &slot->picture.frame;
}

uint64_t vt_av_sync_next_wake_ns(const vt_av_sync *sync, uint64_t now_ns,
                                 bool audio_clock_valid,
                                 uint64_t audio_clock_ns) {
  if (!sync || !sync->count) {
    return 0;
  }
  uint64_t next_pts = sync->queue[0]->picture.frame.pts_ns;
  uint64_t clk = 0;
  if (!media_clock(sync, now_ns, audio_clock_valid, audio_clock_ns, &clk)) {
    if (!sync->anchored) {
      return now_ns;
    }
    uint64_t base = sync->anchor_now_ns;
    if (next_pts > sync->anchor_pts_ns) {
      return base + (next_pts - sync->anchor_pts_ns);
    }
    return base;
  }
  if (next_pts <= clk) {
    return now_ns;
  }
  return now_ns + (next_pts - clk);
}

vt_av_sync_stats vt_av_sync_get_stats(const vt_av_sync *sync) {
  return sync ? sync->stats : (vt_av_sync_stats){0};
}
