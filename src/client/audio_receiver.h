#ifndef VULTITAP_CLIENT_AUDIO_RECEIVER_H
#define VULTITAP_CLIENT_AUDIO_RECEIVER_H

#include "client/runtime.h"
#include "fabric/discovery.h"
#include "media/codecs.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
  uint64_t first_sample;
  uint64_t sequence;
  uint64_t pts_ns;
  uint64_t received_at;
  uint64_t playout_expires_ns;
  uint32_t sample_rate;
  bool has_deadline;
  bool protected_audio;
  size_t wire_bytes;
  size_t length;
  uint8_t bytes[VT_OPUS_PACKET_MAX];
} vt_audio_pending;

typedef struct {
  vt_opus *opus_decoder;
  size_t opus_frame_samples;
  bool have_sample;
  uint64_t next_sample;
  uint64_t last_sequence;
  vt_audio_pending *reorder;
  size_t reorder_count;
} vt_audio_receiver;

typedef bool (*vt_audio_deliver_fn)(void *opaque, const vt_audio *block,
                                    uint32_t sample_rate, bool opus,
                                    bool protected_audio, bool plc,
                                    uint64_t missing, size_t wire_bytes);

void vt_audio_receiver_reset(vt_audio_receiver *rx);
void vt_audio_receiver_close(vt_audio_receiver *rx);

bool vt_audio_receiver_receive(vt_audio_receiver *rx, int16_t *pcm,
                               size_t pcm_frames, const vt_stream_offer *offer,
                               uint32_t fallback_rate, bool protected_audio,
                               const vt_stream_sample *sample,
                               size_t wire_bytes, bool has_deadline,
                               uint64_t playout_expires_ns,
                               vt_audio_deliver_fn deliver, void *opaque);

bool vt_audio_receiver_pump(vt_audio_receiver *rx, int16_t *pcm,
                            size_t pcm_frames, uint64_t now_ns,
                            vt_audio_deliver_fn deliver, void *opaque);

#endif
