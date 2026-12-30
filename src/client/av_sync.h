#ifndef VULTITAP_CLIENT_AV_SYNC_H
#define VULTITAP_CLIENT_AV_SYNC_H

#include "client/runtime.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  VT_AV_SYNC_SLOTS = 8,
  VT_AV_SYNC_MAX_PLAYOUT_MS = 2000,
};

typedef struct {
  uint64_t pushed;
  uint64_t presented;
  uint64_t dropped_late;
  uint64_t dropped_overflow;
  size_t queue_depth;
  double av_offset_ms; /* positive: video ahead of clock, negative: late */
} vt_av_sync_stats;

typedef struct vt_av_sync vt_av_sync;

vt_av_sync *vt_av_sync_create(uint32_t playout_delay_ms);
void vt_av_sync_destroy(vt_av_sync *sync);
void vt_av_sync_reset(vt_av_sync *sync);
uint32_t vt_av_sync_delay_ms(const vt_av_sync *sync);

/* Copy a decoded picture and its optional timing. A generation change flushes
 * the queue. When a delay exceeds the available slots, retain the next frame
 * due and thin out closely spaced frames behind it. */
bool vt_av_sync_push(vt_av_sync *sync, uint64_t generation,
                     const vt_video *frame,
                     const vt_client_video_timing *timing, uint64_t now_ns);

/* return the newest due frame for the current media clock; borrowed until next
 * push, pop, reset, or destroy. when audio_clock_valid is true, audio_clock_ns
 * is the media timeline position currently exiting the audio device */
const vt_video *vt_av_sync_pop_due(vt_av_sync *sync, uint64_t now_ns,
                                   bool audio_clock_valid,
                                   uint64_t audio_clock_ns,
                                   vt_client_video_timing *timing);

/* monotonic deadline for the next queued frame, or 0 if empty */
uint64_t vt_av_sync_next_wake_ns(const vt_av_sync *sync, uint64_t now_ns,
                                 bool audio_clock_valid,
                                 uint64_t audio_clock_ns);

vt_av_sync_stats vt_av_sync_get_stats(const vt_av_sync *sync);

#endif
