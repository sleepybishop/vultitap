#ifndef VULTITAP_IPC_CODEC_H
#define VULTITAP_IPC_CODEC_H

#include "fabric/discovery.h"
#include "ipc/record.h"
#include <string.h>

enum {
  VT_IPC_INPUT_SIZE = 32,
  VT_IPC_INPUT_MAX = 40,
};
void vt_ipc_encode_input(uint8_t bytes[32], const vt_input *);
bool vt_ipc_decode_input(const uint8_t bytes[32], vt_input *);
size_t vt_ipc_encode_input_ex(uint8_t bytes[VT_IPC_INPUT_MAX],
                              const vt_input *);
bool vt_ipc_decode_input_ex(const uint8_t *bytes, size_t len, vt_input *);
/* network session advertises common fields; local helper manifest always
 * includes additional app capabilities */
enum {
  VT_SESSION_MANIFEST_MAX = 24 + 12 * VT_MAX_ENDPOINTS,
  VT_IPC_MANIFEST_MAX = VT_SESSION_MANIFEST_MAX + 10 + VT_PROFILE_MAX - 1,
  VT_IPC_SHM_SLOTS = 3,
  VT_IPC_SHM_HEADER_BYTES = 64,
};
size_t vt_encode_session_manifest(uint8_t *, const vt_manifest *);
bool vt_decode_session_manifest(const uint8_t *, size_t length, vt_manifest *);
size_t vt_ipc_encode_manifest(uint8_t *, size_t capacity, const vt_manifest *);
size_t vt_ipc_encode_manifest_ex(uint8_t *, size_t capacity,
                                 const vt_manifest *, bool video_shm);
bool vt_ipc_decode_manifest(const uint8_t *, size_t length, vt_manifest *);
bool vt_ipc_decode_manifest_ex(const uint8_t *, size_t length, vt_manifest *,
                               bool *video_shm);

size_t vt_ipc_encode_open(uint8_t *, size_t capacity, const vt_config *);
typedef struct {
  uint32_t width, height;
  bool manual_clock;
  char app_id[64];
  char save_dir[512];
  char *config_text; /* owned by caller; NULL if empty */
} vt_ipc_open;
bool vt_ipc_decode_open(const uint8_t *, size_t length, vt_ipc_open *);

bool vt_ipc_encode_video(vt_ipc_tx *, uint64_t generation, uint64_t lease,
                         const vt_video *);

static inline bool vt_video_yuv420p_valid(const vt_video *v,
                                          size_t *out_bytes) {
  if (!v || !v->width || !v->height || (v->width & 1u) != 0 ||
      (v->height & 1u) != 0 || v->width > VT_VIDEO_MAX_WIDTH ||
      v->height > VT_VIDEO_MAX_HEIGHT ||
      v->width > VT_VIDEO_MAX_PIXELS / v->height || !v->planes[0] ||
      !v->planes[1] || !v->planes[2] || v->plane_pitch[0] < v->width ||
      v->plane_pitch[1] < v->width / 2 || v->plane_pitch[2] < v->width / 2) {
    return false;
  }
  if (out_bytes) {
    size_t y_size = (size_t)v->width * v->height;
    size_t uv_size = (size_t)(v->width / 2) * (v->height / 2);
    *out_bytes = y_size + 2 * uv_size;
  }
  return true;
}

static inline void vt_video_yuv420p_pack(const vt_video *src, uint8_t *dst) {
  size_t y_size = (size_t)src->width * src->height;
  size_t cw = src->width / 2;
  size_t ch = src->height / 2;
  size_t uv_size = cw * ch;
  uint8_t *dst_y = dst;
  uint8_t *dst_u = dst_y + y_size;
  uint8_t *dst_v = dst_u + uv_size;
  for (uint32_t row = 0; row < src->height; row++) {
    memcpy(dst_y + (size_t)row * src->width,
           src->planes[0] + (size_t)row * src->plane_pitch[0], src->width);
  }
  for (uint32_t row = 0; row < ch; row++) {
    memcpy(dst_u + (size_t)row * cw,
           src->planes[1] + (size_t)row * src->plane_pitch[1], cw);
    memcpy(dst_v + (size_t)row * cw,
           src->planes[2] + (size_t)row * src->plane_pitch[2], cw);
  }
}

static inline void vt_video_bind_yuv420p(vt_video *v, const uint8_t *buf) {
  size_t y_size = (size_t)v->width * v->height;
  size_t cw = v->width / 2;
  size_t uv_size = cw * (v->height / 2);
  v->format = VT_PIXFMT_YUV420P;
  v->pixels = NULL;
  v->planes[0] = buf;
  v->planes[1] = buf + y_size;
  v->planes[2] = buf + y_size + uv_size;
  v->plane_pitch[0] = v->width;
  v->plane_pitch[1] = (uint32_t)cw;
  v->plane_pitch[2] = (uint32_t)cw;
}
bool vt_ipc_encode_video_shm(vt_ipc_tx *, uint64_t generation, uint32_t slot,
                             const vt_video *);
bool vt_ipc_encode_audio(vt_ipc_tx *, uint64_t generation, uint64_t lease,
                         const vt_audio *);
bool vt_ipc_decode_video(const vt_ipc_rx *, const vt_manifest *, uint16_t *,
                         vt_video *);
bool vt_ipc_decode_video_ex(const vt_ipc_rx *, const vt_manifest *, uint16_t *,
                            size_t pixels_cap, vt_video *);
bool vt_ipc_decode_video_yuv(const vt_ipc_rx *, const vt_manifest *, uint8_t *,
                             size_t yuv_cap, vt_video *);
bool vt_ipc_decode_video_shm(const vt_ipc_rx *, const vt_manifest *,
                             uint32_t slot_count, uint32_t *slot, vt_video *);
bool vt_ipc_decode_video_h264(const vt_ipc_rx *, const vt_manifest *,
                              vt_video *);
bool vt_ipc_decode_audio(const vt_ipc_rx *, int16_t *, vt_audio *);

bool vt_ipc_encode_streams_declare(vt_ipc_tx *, uint64_t generation,
                                   const vt_stream_offer *, size_t count);
bool vt_ipc_encode_catalog_declare(vt_ipc_tx *, uint64_t generation,
                                   const vt_stream_catalog *);
bool vt_ipc_encode_stream_sample(vt_ipc_tx *, uint64_t generation,
                                 uint32_t slot, uint64_t sequence,
                                 uint64_t pts_ns, bool keyframe,
                                 const void *data, size_t size);
bool vt_ipc_decode_stream_sample(const vt_ipc_rx *, uint32_t *slot,
                                 uint64_t *sequence, uint64_t *pts_ns,
                                 bool *keyframe, const uint8_t **data,
                                 size_t *size);
bool vt_ipc_encode_notice(vt_ipc_tx *, uint64_t generation,
                          vt_notice_level level, const char *message);
bool vt_ipc_decode_notice(const vt_ipc_rx *, vt_notice_level *level,
                          char *message, size_t capacity);

#endif
