#ifndef VULTITAP_PAD_LATCH_H
#define VULTITAP_PAD_LATCH_H

#include "fabric/qlinq_session.h"

typedef struct {
  uint16_t pressed, repeat;
  uint64_t release_at[16];
} vt_pad_latch;

static inline uint16_t vt_pad_latch_mask(const vt_pad_latch *latch,
                                         uint16_t held, uint64_t now) {
  uint16_t mask = held | latch->pressed | latch->repeat;
  for (unsigned i = 0; i < 16; i++) {
    if (now < latch->release_at[i]) {
      mask |= (uint16_t)(1u << i);
    }
  }
  return mask;
}

static inline void vt_pad_latch_sent(vt_pad_latch *latch,
                                     uint16_t newly_pressed, uint64_t now,
                                     bool heartbeat) {
  uint16_t sampled = newly_pressed;
  if (heartbeat) {
    sampled |= latch->repeat;
    latch->repeat = 0;
  }
  for (unsigned i = 0; i < 16; i++) {
    if (sampled & (1u << i)) {
      latch->release_at[i] = now + VT_NET_INPUT_INTERVAL_NS;
    }
  }
  /* repeat on a later heartbeat even if servicing is delayed or blocked */
  latch->repeat |= newly_pressed;
  latch->pressed = 0;
}

#endif
