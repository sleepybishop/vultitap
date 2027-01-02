#ifndef VULTITAP_CODECS_H
#define VULTITAP_CODECS_H

#include "apps/app.h"

enum {
  VT_OPUS_RATE = 48000,
  VT_OPUS_SAMPLES = 480,
  VT_OPUS_MAX_FRAMES = 2880,
  VT_OPUS_PACKET_MAX = 1275
};

typedef struct vt_predictive vt_predictive;
typedef struct vt_opus vt_opus;

typedef enum { VT_VIDEO_RAW, VT_VIDEO_H264, VT_VIDEO_HEVC } vt_video_codec;

bool vt_predictive_available(vt_video_codec mode);
bool vt_predictive_can_decode(vt_video_codec mode);
bool vt_opus_available(void);
bool vt_predictive_dimensions_supported(vt_video_codec mode, uint32_t width,
                                        uint32_t height);
void vt_predictive_close(vt_predictive **codec);
size_t vt_predictive_encode(vt_predictive **codec, vt_video_codec mode,
                            const vt_video *frame, unsigned fps,
                            unsigned bitrate_kbps, bool force_key,
                            uint8_t *bytes, size_t capacity, bool *key);
/* On zero output, accepted_without_packet signals an OpenH264 skip.
 * A pending forced key request still needs retrying. */
size_t vt_predictive_encode_ex(vt_predictive **codec, vt_video_codec mode,
                               const vt_video *frame, unsigned fps,
                               unsigned bitrate_kbps, bool force_key,
                               uint8_t *bytes, size_t capacity, bool *key,
                               bool *accepted_without_packet);
typedef enum {
  VT_DECODE_ERROR = 0,
  VT_DECODE_OK = 1,
  VT_DECODE_BUFFERED = 2,
} vt_decode_result;

vt_decode_result vt_predictive_decode_ex(vt_predictive **codec,
                                         vt_video_codec mode, uint32_t width,
                                         uint32_t height, const uint8_t *bytes,
                                         size_t size, uint64_t frame_id,
                                         uint64_t *out_frame_id,
                                         uint16_t *pixels);
/* decode directly into tightly packed I420 (w*h*3/2 bytes) without sws_scale */
vt_decode_result vt_predictive_decode_yuv_ex(
    vt_predictive **codec, vt_video_codec mode, uint32_t width, uint32_t height,
    const uint8_t *bytes, size_t size, uint64_t frame_id,
    uint64_t *out_frame_id, uint8_t *yuv, size_t yuv_cap);

typedef bool (*vt_opus_packet)(void *context, uint64_t first_sample,
                               uint64_t pts_ns, const uint8_t *bytes,
                               size_t length);
void vt_opus_close(vt_opus **codec);
bool vt_opus_encode(vt_opus **codec, unsigned rate, const vt_audio *audio,
                    vt_opus_packet send, void *context);
size_t vt_opus_decode(vt_opus **codec, const uint8_t *bytes, size_t length,
                      int16_t *pcm, size_t max_frames);

#endif
