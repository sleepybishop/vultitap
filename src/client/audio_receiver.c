#include "client/audio_receiver.h"
#include "ipc/record.h"

#include <stdlib.h>
#include <string.h>

void vt_audio_receiver_reset(vt_audio_receiver *rx) {
  if (!rx) {
    return;
  }
  vt_opus_close(&rx->opus_decoder);
  rx->opus_frame_samples = 0;
  rx->have_sample = false;
  rx->next_sample = 0;
  rx->last_sequence = 0;
  rx->reorder_count = 0;
}

void vt_audio_receiver_close(vt_audio_receiver *rx) {
  if (!rx) {
    return;
  }
  vt_audio_receiver_reset(rx);
  free(rx->reorder);
  rx->reorder = NULL;
}

static bool play_opus_packet(vt_audio_receiver *rx, int16_t *pcm,
                             size_t pcm_frames, uint64_t first,
                             uint64_t sequence, uint64_t pts_ns,
                             uint32_t audio_rate, bool protected_audio,
                             const uint8_t *opus_bytes, size_t opus_len,
                             size_t wire_bytes, vt_audio_deliver_fn deliver,
                             void *opaque) {
  if (!opus_bytes || !opus_len || opus_len > VT_OPUS_PACKET_MAX ||
      audio_rate < 8000 || audio_rate > 192000 || !pcm || !pcm_frames) {
    return false;
  }
  if (sequence && rx->last_sequence && sequence <= rx->last_sequence) {
    return true;
  }
  uint64_t missing = 0;
  if (rx->have_sample && first < rx->next_sample) {
    bool newer_seq =
        sequence && rx->last_sequence && sequence > rx->last_sequence;
    if (!newer_seq && rx->next_sample - first <= audio_rate) {
      return true;
    }
    /* advancing sequence or large backward jump indicates a seek or loop */
    vt_opus_close(&rx->opus_decoder);
    rx->opus_frame_samples = 0;
    rx->have_sample = false;
  }
  if (rx->have_sample) {
    missing = first - rx->next_sample;
  }
  size_t step =
      rx->opus_frame_samples ? rx->opus_frame_samples : (size_t)VT_OPUS_SAMPLES;
  if (step > pcm_frames) {
    step = pcm_frames;
  }
  if (missing > 3 * step || missing % step) {
    vt_opus_close(&rx->opus_decoder);
    rx->opus_frame_samples = 0;
  }
  if (missing && missing <= 3 * step && missing % step == 0) {
    for (uint64_t skipped = 0; skipped < missing; skipped += step) {
      if (vt_opus_decode(&rx->opus_decoder, NULL, 0, pcm, step) != step) {
        return false;
      }
      uint64_t ahead_samples = missing - skipped;
      uint64_t ahead_ns =
          (ahead_samples / audio_rate) * UINT64_C(1000000000) +
          (ahead_samples % audio_rate) * UINT64_C(1000000000) / audio_rate;
      vt_audio plc = {.samples = pcm,
                      .frame_count = step,
                      .first_sample = rx->next_sample + skipped,
                      .pts_ns = pts_ns >= ahead_ns ? pts_ns - ahead_ns : 0};
      if (deliver && !deliver(opaque, &plc, audio_rate, true, protected_audio,
                              true, 0, 0)) {
        return false;
      }
    }
  }
  size_t decoded =
      vt_opus_decode(&rx->opus_decoder, opus_bytes, opus_len, pcm, pcm_frames);
  if (!decoded) {
    return true;
  }
  rx->opus_frame_samples = decoded;
  vt_audio block = {.samples = pcm,
                    .frame_count = decoded,
                    .first_sample = first,
                    .pts_ns = pts_ns};
  rx->have_sample = true;
  rx->next_sample = block.first_sample + block.frame_count;
  if (sequence > rx->last_sequence) {
    rx->last_sequence = sequence;
  }
  if (deliver && !deliver(opaque, &block, audio_rate, true, protected_audio,
                          false, missing, wire_bytes)) {
    return false;
  }
  return true;
}

static bool play_pcm_sample(vt_audio_receiver *rx, int16_t *pcm,
                            size_t pcm_frames, uint32_t audio_rate,
                            const vt_stream_sample *sample, size_t wire_bytes,
                            vt_audio_deliver_fn deliver, void *opaque) {
  if (!audio_rate || audio_rate > 192000 || !pcm || !pcm_frames) {
    return false;
  }
  size_t max_frames =
      pcm_frames < VT_AUDIO_FRAMES ? pcm_frames : VT_AUDIO_FRAMES;
  vt_audio block = {0};
  if (!vt_audio_v1_decode_pcm(sample, pcm, max_frames, &block)) {
    return true;
  }
  block.pts_ns = sample->pts_ns;
  uint64_t missing = 0;
  if (rx->have_sample && block.first_sample > rx->next_sample) {
    missing = block.first_sample - rx->next_sample;
  }
  rx->have_sample = true;
  rx->next_sample = block.first_sample + block.frame_count;
  if (deliver && !deliver(opaque, &block, audio_rate, false, false, false,
                          missing, wire_bytes)) {
    return false;
  }
  return true;
}

static bool flush_protected_opus(vt_audio_receiver *rx, int16_t *pcm,
                                 size_t pcm_frames, vt_audio_deliver_fn deliver,
                                 void *opaque) {
  for (size_t i = 0; i < rx->reorder_count; i++) {
    vt_audio_pending *p = &rx->reorder[i];
    if (!play_opus_packet(rx, pcm, pcm_frames, p->first_sample, p->sequence,
                          p->pts_ns, p->sample_rate, p->protected_audio,
                          p->bytes, p->length, p->wire_bytes, deliver,
                          opaque)) {
      rx->reorder_count = 0;
      return false;
    }
  }
  rx->reorder_count = 0;
  return true;
}

static bool queue_protected_opus(vt_audio_receiver *rx, int16_t *pcm,
                                 size_t pcm_frames, uint64_t first,
                                 uint64_t sequence, uint64_t pts_ns,
                                 uint32_t audio_rate, const uint8_t *opus_bytes,
                                 size_t opus_len, size_t wire_bytes,
                                 bool has_deadline, uint64_t playout_expires_ns,
                                 vt_audio_deliver_fn deliver, void *opaque) {
  if (!opus_bytes || !opus_len || opus_len > VT_OPUS_PACKET_MAX ||
      audio_rate < 8000 || audio_rate > 192000) {
    return false;
  }
  if (sequence && rx->last_sequence && sequence <= rx->last_sequence) {
    return true;
  }
  if (!rx->reorder) {
    rx->reorder = calloc(VT_CLIENT_PROTECTED_AUDIO_QUEUE, sizeof(*rx->reorder));
    if (!rx->reorder) {
      return play_opus_packet(rx, pcm, pcm_frames, first, sequence, pts_ns,
                              audio_rate, true, opus_bytes, opus_len,
                              wire_bytes, deliver, opaque);
    }
  }
  bool rewound_queue =
      rx->reorder_count > 0 &&
      first < rx->reorder[rx->reorder_count - 1].first_sample && sequence &&
      rx->reorder[rx->reorder_count - 1].sequence &&
      sequence > rx->reorder[rx->reorder_count - 1].sequence;
  if (rewound_queue) {
    if (!flush_protected_opus(rx, pcm, pcm_frames, deliver, opaque)) {
      return false;
    }
    vt_opus_close(&rx->opus_decoder);
    rx->opus_frame_samples = 0;
    rx->have_sample = false;
  } else if (rx->have_sample && first < rx->next_sample) {
    bool newer_seq =
        sequence && rx->last_sequence && sequence > rx->last_sequence;
    if (!newer_seq && rx->next_sample - first <= audio_rate) {
      return true;
    }
    /* advancing sequence or large backward jump indicates a seek or loop */
    if (!flush_protected_opus(rx, pcm, pcm_frames, deliver, opaque)) {
      return false;
    }
    vt_opus_close(&rx->opus_decoder);
    rx->opus_frame_samples = 0;
    rx->have_sample = false;
  }
  size_t count = rx->reorder_count;
  size_t at = 0;
  while (at < count && rx->reorder[at].first_sample < first) {
    at++;
  }
  if (at < count && rx->reorder[at].first_sample == first) {
    return true;
  }
  if (count == VT_CLIENT_PROTECTED_AUDIO_QUEUE) {
    if (at == 0) {
      return play_opus_packet(rx, pcm, pcm_frames, first, sequence, pts_ns,
                              audio_rate, true, opus_bytes, opus_len,
                              wire_bytes, deliver, opaque);
    }
    vt_audio_pending *oldest = &rx->reorder[0];
    if (!play_opus_packet(rx, pcm, pcm_frames, oldest->first_sample,
                          oldest->sequence, oldest->pts_ns, oldest->sample_rate,
                          oldest->protected_audio, oldest->bytes,
                          oldest->length, oldest->wire_bytes, deliver,
                          opaque)) {
      return false;
    }
    count--;
    memmove(oldest, oldest + 1, count * sizeof(*oldest));
    rx->reorder_count = count;
    at--;
  }
  memmove(&rx->reorder[at + 1], &rx->reorder[at],
          (count - at) * sizeof(rx->reorder[0]));
  vt_audio_pending *packet = &rx->reorder[at];
  packet->first_sample = first;
  packet->sequence = sequence;
  packet->pts_ns = pts_ns;
  packet->received_at = vt_ipc_now();
  packet->has_deadline = has_deadline;
  packet->playout_expires_ns = playout_expires_ns;
  packet->sample_rate = audio_rate;
  packet->protected_audio = true;
  packet->wire_bytes = wire_bytes;
  packet->length = opus_len;
  memcpy(packet->bytes, opus_bytes, opus_len);
  rx->reorder_count = count + 1;
  return true;
}

bool vt_audio_receiver_receive(vt_audio_receiver *rx, int16_t *pcm,
                               size_t pcm_frames, const vt_stream_offer *offer,
                               uint32_t fallback_rate, bool protected_audio,
                               const vt_stream_sample *sample,
                               size_t wire_bytes, bool has_deadline,
                               uint64_t playout_expires_ns,
                               vt_audio_deliver_fn deliver, void *opaque) {
  if (!rx || !offer || !sample) {
    return true;
  }
  bool opus = !strcmp(offer->codec, "opus");
  uint32_t audio_rate = offer->sample_rate
                            ? offer->sample_rate
                            : (opus ? VT_OPUS_RATE : fallback_rate);
  if (opus) {
    uint64_t first = 0;
    const uint8_t *pkt = NULL;
    size_t pkt_len = 0;
    if (!vt_audio_v1_decode_opus(sample, &first, &pkt, &pkt_len)) {
      return true;
    }
    if (protected_audio) {
      return queue_protected_opus(rx, pcm, pcm_frames, first, sample->sequence,
                                  sample->pts_ns, audio_rate, pkt, pkt_len,
                                  wire_bytes, has_deadline, playout_expires_ns,
                                  deliver, opaque);
    }
    return play_opus_packet(rx, pcm, pcm_frames, first, sample->sequence,
                            sample->pts_ns, audio_rate, false, pkt, pkt_len,
                            wire_bytes, deliver, opaque);
  }
  return play_pcm_sample(rx, pcm, pcm_frames, audio_rate, sample, wire_bytes,
                         deliver, opaque);
}

bool vt_audio_receiver_pump(vt_audio_receiver *rx, int16_t *pcm,
                            size_t pcm_frames, uint64_t now_ns,
                            vt_audio_deliver_fn deliver, void *opaque) {
  if (!rx || !rx->reorder || !rx->reorder_count) {
    return true;
  }
  const uint64_t hold_ns =
      VT_CLIENT_PROTECTED_AUDIO_WAIT_MS * UINT64_C(1000000);
  while (rx->reorder_count) {
    vt_audio_pending *packet = &rx->reorder[0];
    bool in_order = rx->have_sample && packet->first_sample == rx->next_sample;
    bool expired = packet->has_deadline && now_ns >= packet->playout_expires_ns;
    bool waited =
        now_ns > packet->received_at && now_ns - packet->received_at >= hold_ns;
    if (!in_order && !expired && !waited &&
        rx->reorder_count < VT_CLIENT_PROTECTED_AUDIO_QUEUE) {
      break;
    }
    if (!play_opus_packet(rx, pcm, pcm_frames, packet->first_sample,
                          packet->sequence, packet->pts_ns, packet->sample_rate,
                          packet->protected_audio, packet->bytes,
                          packet->length, packet->wire_bytes, deliver,
                          opaque)) {
      return false;
    }
    rx->reorder_count--;
    memmove(packet, packet + 1, rx->reorder_count * sizeof(*packet));
  }
  return true;
}
