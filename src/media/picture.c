#include "media/picture.h"
#include "ipc/codec.h"

#include <stdlib.h>
#include <string.h>

static size_t picture_size(const vt_video *src) {
  if (!src->width || !src->height || src->width > VT_VIDEO_MAX_WIDTH ||
      src->height > VT_VIDEO_MAX_HEIGHT ||
      src->width > VT_VIDEO_MAX_PIXELS / src->height ||
      src->echo_count > VT_MAX_ENDPOINTS) {
    return 0;
  }
  switch (src->format) {
  case VT_PIXFMT_RGB565: {
    size_t row = src->width * sizeof(*src->pixels);
    return src->pixels && src->pitch_bytes >= row ? row * src->height : 0;
  }
  case VT_PIXFMT_YUV420P: {
    size_t bytes;
    return vt_video_yuv420p_valid(src, &bytes) ? bytes : 0;
  }
  case VT_PIXFMT_H264:
  case VT_PIXFMT_HEVC:
    return src->encoded && src->encoded_size <= VT_VIDEO_ENCODED_MAX
               ? src->encoded_size
               : 0;
  }
  return 0;
}

bool vt_picture_copy(vt_picture *dst, const vt_video *src) {
  size_t need = picture_size(src);
  if (!need) {
    return false;
  }
  if (need > dst->cap) {
    uint8_t *grown = realloc(dst->bytes, need);
    if (!grown) {
      return false;
    }
    dst->bytes = grown;
    dst->cap = need;
  }
  vt_video *frame = &dst->frame;
  *frame = *src;
  frame->pixels = NULL;
  frame->encoded = NULL;
  memset(frame->planes, 0, sizeof(frame->planes));
  memset(frame->plane_pitch, 0, sizeof(frame->plane_pitch));
  if (src->format == VT_PIXFMT_YUV420P) {
    vt_video_yuv420p_pack(src, dst->bytes);
    vt_video_bind_yuv420p(frame, dst->bytes);
  } else if (src->format == VT_PIXFMT_RGB565) {
    size_t row = src->width * sizeof(*src->pixels);
    if (src->pitch_bytes == row) {
      memcpy(dst->bytes, src->pixels, need);
    } else {
      const uint8_t *pixels = (const uint8_t *)src->pixels;
      for (size_t y = 0; y < src->height; y++) {
        memcpy(dst->bytes + y * row, pixels + y * src->pitch_bytes, row);
      }
    }
    frame->pixels = (const uint16_t *)dst->bytes;
    frame->pitch_bytes = row;
  } else {
    memcpy(dst->bytes, src->encoded, need);
    frame->encoded = dst->bytes;
  }
  return true;
}
