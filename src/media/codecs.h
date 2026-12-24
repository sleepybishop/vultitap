#ifndef VULTITAP_CODECS_H
#define VULTITAP_CODECS_H

#include "apps/app.h"

enum { VT_OPUS_RATE = 48000, VT_OPUS_SAMPLES = 480, VT_OPUS_PACKET_MAX = 1275 };

typedef struct vt_h264 vt_h264;
typedef struct vt_opus vt_opus;

bool vt_h264_available(void);
bool vt_h264_can_decode(void);
bool vt_h264_dimensions_supported(uint32_t width, uint32_t height);
void vt_h264_close(vt_h264 **codec);
size_t vt_h264_encode(vt_h264 **codec, const vt_video *frame, unsigned fps, bool force_key,
                      uint8_t *bytes, size_t capacity, bool *key);
bool vt_h264_decode(vt_h264 **codec, uint32_t width, uint32_t height,
                    const uint8_t *bytes, size_t size, uint16_t *pixels);

typedef bool (*vt_opus_packet)(void *context, uint64_t first_sample,
                               const uint8_t *bytes, size_t length);
void vt_opus_close(vt_opus **codec);
bool vt_opus_encode(vt_opus **codec, unsigned rate, const vt_audio *audio,
                    vt_opus_packet send, void *context);
bool vt_opus_decode(vt_opus **codec, const uint8_t *bytes, size_t length, int16_t *pcm);

#endif
