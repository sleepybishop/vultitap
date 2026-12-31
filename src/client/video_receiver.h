#ifndef VULTITAP_CLIENT_VIDEO_RECEIVER_H
#define VULTITAP_CLIENT_VIDEO_RECEIVER_H

#include "apps/app.h"
#include "client/video_assembly.h"
#include "fabric/discovery.h"
#include "media/codecs.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { VT_VIDEO_DECODER_PENDING = 16 };

typedef struct {
  uint64_t sequence;
  uint64_t delivery_sequence;
  uint64_t arrival_ns;
  size_t payload_bytes;
  bool keyframe;
} vt_video_decode_meta;

typedef struct {
  uint64_t id;
  vt_video frame;
  vt_video_decode_meta timing;
} vt_video_pending_meta;

typedef struct {
  vt_predictive *codec;
  uint64_t binding;
  uint64_t epoch;
  uint64_t last_decoded;
  uint32_t width;
  uint32_t height;
  uint64_t next_frame_id;
  vt_video_pending_meta pending[VT_VIDEO_DECODER_PENDING];
  size_t pending_count;
} vt_video_decoder;

typedef struct {
  uint16_t *pixels;
  size_t pixels_cap;
  uint8_t *yuv;
  size_t yuv_cap;
} vt_video_planes;

typedef enum {
  VT_VIDEO_DECODE_OK = 0,
  VT_VIDEO_DECODE_BUFFERED = 1,
  VT_VIDEO_DECODE_NEED_KEY = 2,
  VT_VIDEO_DECODE_DROP = 3
} vt_video_decode_status;

vt_video_codec vt_video_codec_from_name(const char *codec);
void vt_video_decoder_close(vt_video_decoder *dec);
void vt_video_planes_free(vt_video_planes *planes);

bool vt_video_assemble_sample(vt_video_assembly *assembly, uint64_t group_id,
                              uint32_t priority, vt_video_codec mode,
                              bool seq_gap, bool need_initial_key,
                              const vt_stream_sample *sample,
                              uint64_t arrival_ns, uint64_t *out_frame_index,
                              const uint8_t **out_bytes, size_t *out_size,
                              bool *out_keyframe, uint64_t *out_arrival_ns);

vt_video_decode_status vt_video_decoder_decode_predictive(
    vt_video_decoder *dec, vt_video_codec mode, bool prefer_yuv420p,
    uint64_t epoch, uint64_t step_seq, bool keyframe, const uint8_t *bytes,
    size_t length, const vt_video *meta, const vt_video_decode_meta *in_timing,
    vt_video_planes *planes, vt_video *out_frame,
    vt_video_decode_meta *out_timing);

bool vt_video_decoder_decode_raw(bool compact, bool raw_fallback,
                                 const uint8_t *bytes, size_t length,
                                 const vt_video *meta, uint8_t *scratch,
                                 vt_video_planes *planes, vt_video *out_frame);

#endif
