#include "client/av_sync.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  vt_video frame;
  uint8_t *buf;
  size_t cap;
  bool occupied;
} av_slot;

struct vt_av_sync {
  uint64_t playout_delay_ns;
  uint64_t generation;
  bool anchored;
  uint64_t anchor_pts_ns;
  uint64_t anchor_now_ns;
  av_slot slots[VT_AV_SYNC_SLOTS];
  av_slot borrowed;
  size_t head;
  size_t count;
  vt_av_sync_stats stats;
};

static size_t frame_bytes(const vt_video *frame) {
  if (!frame || !frame->width || !frame->height ||
      frame->width > VT_VIDEO_MAX_WIDTH ||
      frame->height > VT_VIDEO_MAX_HEIGHT ||
      frame->width > VT_VIDEO_MAX_PIXELS / frame->height) {
    return 0;
  }
  size_t pixels = (size_t)frame->width * frame->height;
  if (frame->format == VT_PIXFMT_YUV420P) {
    if ((frame->width & 1u) || (frame->height & 1u)) {
      return 0;
    }
    size_t uv = (size_t)(frame->width / 2) * (frame->height / 2);
    return pixels + 2 * uv;
  }
  return pixels * sizeof(uint16_t);
}

static bool copy_into_slot(av_slot *slot, const vt_video *frame) {
  size_t need = frame_bytes(frame);
  if (!need) {
    return false;
  }
  if (need > slot->cap) {
    uint8_t *grown = realloc(slot->buf, need);
    if (!grown) {
      return false;
    }
    slot->buf = grown;
    slot->cap = need;
  }
  slot->frame = *frame;
  if (frame->format == VT_PIXFMT_YUV420P) {
    if (!frame->planes[0] || !frame->planes[1] || !frame->planes[2] ||
        frame->plane_pitch[0] < frame->width ||
        frame->plane_pitch[1] < frame->width / 2 ||
        frame->plane_pitch[2] < frame->width / 2) {
      return false;
    }
    uint32_t w = frame->width;
    uint32_t h = frame->height;
    uint32_t cw = w / 2;
    uint32_t ch = h / 2;
    uint8_t *dst_y = slot->buf;
    uint8_t *dst_u = dst_y + (size_t)w * h;
    uint8_t *dst_v = dst_u + (size_t)cw * ch;
    for (uint32_t y = 0; y < h; y++) {
      memcpy(dst_y + (size_t)y * w,
             frame->planes[0] + y * frame->plane_pitch[0], w);
    }
    for (uint32_t y = 0; y < ch; y++) {
      memcpy(dst_u + (size_t)y * cw,
             frame->planes[1] + y * frame->plane_pitch[1], cw);
      memcpy(dst_v + (size_t)y * cw,
             frame->planes[2] + y * frame->plane_pitch[2], cw);
    }
    slot->frame.pixels = NULL;
    slot->frame.planes[0] = dst_y;
    slot->frame.planes[1] = dst_u;
    slot->frame.planes[2] = dst_v;
    slot->frame.plane_pitch[0] = w;
    slot->frame.plane_pitch[1] = cw;
    slot->frame.plane_pitch[2] = cw;
  } else {
    if (!frame->pixels || frame->pitch_bytes < (size_t)frame->width * 2u) {
      return false;
    }
    size_t row_bytes = (size_t)frame->width * 2u;
    const uint8_t *src = (const uint8_t *)frame->pixels;
    for (uint32_t y = 0; y < frame->height; y++) {
      memcpy(slot->buf + y * row_bytes, src + y * frame->pitch_bytes,
             row_bytes);
    }
    slot->frame.pixels = (const uint16_t *)slot->buf;
    slot->frame.pitch_bytes = row_bytes;
    slot->frame.planes[0] = slot->frame.planes[1] = slot->frame.planes[2] =
        NULL;
    slot->frame.plane_pitch[0] = slot->frame.plane_pitch[1] =
        slot->frame.plane_pitch[2] = 0;
  }
  slot->occupied = true;
  return true;
}

static void swap_slots(av_slot *a, av_slot *b) {
  av_slot tmp = *a;
  *a = *b;
  *b = tmp;
}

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
  return sync;
}

void vt_av_sync_destroy(vt_av_sync *sync) {
  if (!sync) {
    return;
  }
  for (size_t i = 0; i < VT_AV_SYNC_SLOTS; i++) {
    free(sync->slots[i].buf);
  }
  free(sync->borrowed.buf);
  free(sync);
}

void vt_av_sync_reset(vt_av_sync *sync) {
  if (!sync) {
    return;
  }
  for (size_t i = 0; i < VT_AV_SYNC_SLOTS; i++) {
    sync->slots[i].occupied = false;
  }
  sync->borrowed.occupied = false;
  sync->head = 0;
  sync->count = 0;
  sync->anchored = false;
  sync->anchor_pts_ns = 0;
  sync->anchor_now_ns = 0;
  sync->stats.queue_depth = 0;
  sync->stats.av_offset_ms = 0.0;
}

void vt_av_sync_set_delay(vt_av_sync *sync, uint32_t playout_delay_ms) {
  if (!sync) {
    return;
  }
  sync->playout_delay_ns = clamp_delay_ns(playout_delay_ms);
}

uint32_t vt_av_sync_delay_ms(const vt_av_sync *sync) {
  return sync ? (uint32_t)(sync->playout_delay_ns / UINT64_C(1000000)) : 0;
}

bool vt_av_sync_push(vt_av_sync *sync, uint64_t generation,
                     const vt_video *frame, uint64_t now_ns) {
  if (!sync || !frame) {
    return false;
  }
  if (sync->generation != generation) {
    vt_av_sync_reset(sync);
    sync->generation = generation;
  }
  /* handle backward seek or timeline discontinuity inside one generation */
  if (sync->count > 0) {
    size_t tail = (sync->head + sync->count - 1) % VT_AV_SYNC_SLOTS;
    uint64_t last_pts = sync->slots[tail].frame.pts_ns;
    if (frame->pts_ns + UINT64_C(250000000) < last_pts ||
        frame->pts_ns > last_pts + UINT64_C(2000000000)) {
      vt_av_sync_reset(sync);
    }
  }
  if (sync->count == VT_AV_SYNC_SLOTS) {
    sync->slots[sync->head].occupied = false;
    sync->head = (sync->head + 1) % VT_AV_SYNC_SLOTS;
    sync->count--;
    sync->stats.dropped_overflow++;
  }
  size_t idx = (sync->head + sync->count) % VT_AV_SYNC_SLOTS;
  if (!copy_into_slot(&sync->slots[idx], frame)) {
    return false;
  }
  sync->count++;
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
                                   uint64_t audio_clock_ns) {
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
  for (size_t i = 0; i < sync->count; i++) {
    size_t idx = (sync->head + i) % VT_AV_SYNC_SLOTS;
    if (sync->slots[idx].frame.pts_ns <= clk) {
      due = i + 1;
    } else {
      break;
    }
  }
  if (!due) {
    return NULL;
  }
  /* skip any stale intermediate frames and present the newest due frame */
  if (due > 1) {
    for (size_t i = 0; i + 1 < due; i++) {
      sync->slots[(sync->head + i) % VT_AV_SYNC_SLOTS].occupied = false;
    }
    sync->head = (sync->head + due - 1) % VT_AV_SYNC_SLOTS;
    sync->count -= due - 1;
    sync->stats.dropped_late += due - 1;
  }
  av_slot *chosen = &sync->slots[sync->head];
  swap_slots(&sync->borrowed, chosen);
  chosen->occupied = false;
  sync->head = (sync->head + 1) % VT_AV_SYNC_SLOTS;
  sync->count--;
  sync->stats.presented++;
  sync->stats.queue_depth = sync->count;
  int64_t diff_ns = (int64_t)sync->borrowed.frame.pts_ns - (int64_t)clk;
  sync->stats.av_offset_ms = (double)diff_ns / 1000000.0;
  return &sync->borrowed.frame;
}

uint64_t vt_av_sync_next_wake_ns(const vt_av_sync *sync, uint64_t now_ns,
                                 bool audio_clock_valid,
                                 uint64_t audio_clock_ns) {
  if (!sync || !sync->count) {
    return 0;
  }
  uint64_t next_pts = sync->slots[sync->head].frame.pts_ns;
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
