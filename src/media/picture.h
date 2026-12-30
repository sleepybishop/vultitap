#ifndef VULTITAP_MEDIA_PICTURE_H
#define VULTITAP_MEDIA_PICTURE_H

#include "apps/app.h"

/* One owned frame. Zero-initialize the slot and free bytes on retirement. */
typedef struct {
  vt_video frame;
  uint8_t *bytes;
  size_t cap;
} vt_picture;

/* Copy borrowed frame data. Failure leaves the previous picture intact. */
bool vt_picture_copy(vt_picture *dst, const vt_video *src);

#endif
