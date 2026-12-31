#ifndef VULTITAP_VIDEO_ASSEMBLY_H
#define VULTITAP_VIDEO_ASSEMBLY_H
#include "apps/app.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef enum {
  VT_VIDEO_BOUNDARY_LEGACY,
  VT_VIDEO_BOUNDARY_FIRST,
  VT_VIDEO_BOUNDARY_CONTINUATION
} vt_video_boundary;
typedef struct {
  uint8_t *bytes;
  size_t size, capacity;
  uint64_t index, sequence, arrival;
  unsigned codec;
  bool key, dropping, need_key, completed, discontinuity, recovered;
} vt_video_assembly;
/* derive a stable picture index when a sliced sample omits frame_index */
static inline uint64_t vt_video_assemble_index(const vt_video_assembly *a,
                                               vt_video_boundary boundary,
                                               bool has_frame_index,
                                               uint64_t frame_index,
                                               uint64_t sequence) {
  if (has_frame_index) {
    return frame_index;
  }
  if (a->size && boundary != VT_VIDEO_BOUNDARY_FIRST &&
      sequence == a->sequence + 1) {
    return a->index;
  }
  if (a->dropping && boundary == VT_VIDEO_BOUNDARY_CONTINUATION) {
    return a->index;
  }
  return sequence;
}
/* A gap may remove the beginning of an access unit; discard that index. */
static inline bool
vt_video_assemble_framed(vt_video_assembly *a, vt_video_boundary boundary,
                         uint64_t index, uint64_t sequence, unsigned codec,
                         bool gap, bool more, bool key, uint64_t arrival,
                         const uint8_t **bytes, size_t *size, bool *out_key,
                         uint64_t *out_arrival) {
  a->discontinuity = a->recovered = false;
  bool same = a->index == index && a->codec == codec;
  /* Repaired older fragments cannot interrupt a newer partial access unit. */
  if (a->sequence && sequence <= a->sequence)
    return false;
  bool first = boundary == VT_VIDEO_BOUNDARY_FIRST;
  if (boundary == VT_VIDEO_BOUNDARY_CONTINUATION && !a->size) {
    a->need_key = a->discontinuity = true;
    return false;
  }
  if (a->dropping && same && !first)
    return false;
  if (first && a->size) {
    a->size = 0;
    a->need_key = a->discontinuity = true;
  }
  if (a->dropping)
    a->dropping = false;
  /* a jump past a->sequence + 1 means a prediction reference was lost even if
   * a late keyframe repair filled an earlier sequence */
  bool seq_jump = a->sequence && sequence != a->sequence + 1;
  if (gap || seq_jump || (a->size && !same)) {
    a->size = 0;
    a->need_key = a->discontinuity = true;
    if ((gap || same) && !first) {
      a->dropping = true;
      a->index = index;
      a->codec = codec;
      return false;
    }
  }
  if (!a->size) {
    if (a->need_key && !key) {
      a->discontinuity = true;
      return false;
    }
    a->completed = false;
    a->index = index;
    a->codec = codec;
    a->key = key;
    a->arrival = arrival;
  }
  const size_t limit = (size_t)VT_VIDEO_ENCODED_MAX * 8u;
  if (*size > limit || a->size > limit - *size) {
    a->size = 0;
    a->dropping = a->need_key = a->discontinuity = true;
    return false;
  }
  if (!a->size && !more) {
    *out_key = key;
    *out_arrival = arrival;
    a->sequence = sequence;
    a->completed = true;
    a->recovered = a->need_key;
    a->need_key = false;
    return true;
  }
  size_t need = a->size + *size;
  if (need > a->capacity) {
    size_t capacity = a->capacity ? a->capacity : (size_t)VT_VIDEO_ENCODED_MAX;
    while (capacity < need)
      capacity = capacity > limit / 2 ? limit : capacity * 2;
    uint8_t *grown = realloc(a->bytes, capacity);
    if (!grown) {
      a->size = 0;
      a->dropping = a->need_key = a->discontinuity = true;
      return false;
    }
    a->bytes = grown;
    a->capacity = capacity;
  }
  memcpy(a->bytes + a->size, *bytes, *size);
  a->size = need;
  a->sequence = sequence;
  a->key |= key;
  if (more)
    return false;
  *bytes = a->bytes;
  *size = a->size;
  *out_key = a->key;
  *out_arrival = a->arrival;
  a->size = 0;
  a->completed = true;
  a->recovered = a->need_key;
  a->need_key = false;
  return true;
}
/* Untagged legacy senders cannot identify an absent first slice. */
static inline bool vt_video_assemble(vt_video_assembly *a, uint64_t index,
                                     uint64_t sequence, unsigned codec,
                                     bool gap, bool more, bool key,
                                     uint64_t arrival, const uint8_t **bytes,
                                     size_t *size, bool *out_key,
                                     uint64_t *out_arrival) {
  return vt_video_assemble_framed(a, VT_VIDEO_BOUNDARY_LEGACY, index, sequence,
                                  codec, gap, more, key, arrival, bytes, size,
                                  out_key, out_arrival);
}

#endif
