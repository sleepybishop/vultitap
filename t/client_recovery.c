/* exercise media ordering with the real runtime queue and decoder */
#include "../src/client/runtime.c"
#include <assert.h>
#include <unistd.h>

static size_t key_record(uint8_t *bytes, size_t cap, uint64_t generation,
                         uint64_t binding, uint64_t sequence, uint64_t index) {
  uint16_t pixels[16 * 16] = {0};
  vt_video frame = {.width = 16,
                    .height = 16,
                    .pitch_bytes = 32,
                    .index = index,
                    .pixels = pixels};
  vt_stream_sample_meta meta = {
      .keyframe = true,
      .has_frame_index = true,
      .frame_index = index,
  };
  size_t hdr = vt_stream_sample_write_header(bytes, cap, generation, binding,
                                             sequence, 0, &meta);
  assert(hdr > 0);
  vt_predictive *encoder = NULL;
  bool key = false;
  size_t n = vt_predictive_encode(&encoder, VT_VIDEO_H264, &frame, 60, 250,
                                  true, bytes + hdr, cap - hdr, &key);
  assert(n && key);
  vt_predictive_close(&encoder);
  return hdr + n;
}

static size_t raw_record(uint8_t *bytes, size_t cap, uint64_t generation,
                         uint64_t binding, uint64_t sequence, uint64_t index) {
  vt_stream_sample_meta meta = {
      .has_frame_index = true,
      .frame_index = index,
  };
  size_t hdr = vt_stream_sample_write_header(bytes, cap, generation, binding,
                                             sequence, 0, &meta);
  size_t pix_bytes = 16 * 16 * 2;
  assert(hdr > 0 && hdr + pix_bytes <= cap);
  memset(bytes + hdr, 0, pix_bytes);
  return hdr + pix_bytes;
}

static void setup_video_offer(vt_client_runtime *rt, uint64_t binding,
                              const char *codec) {
  vt_stream_offer offer = {
      .name = "video/main",
      .stream = "video/main",
      .purpose = "display",
      .schema = "video-v1",
      .type = QLINQ_CONTENT_VIDEO,
      .delivery = QLINQ_DELIVERY_FIXEDRATE,
      .width = 16,
      .height = 16,
      .binding = binding,
  };
  snprintf(offer.codec, sizeof(offer.codec), "%s", codec);
  rt->priv->video_offer = offer;
  rt->priv->have_video_offer = true;
  rt->codec_mode = !strcmp(codec, "hevc")   ? VT_VIDEO_HEVC
                   : !strcmp(codec, "h264") ? VT_VIDEO_H264
                                            : VT_VIDEO_RAW;
  rt->compact_video = !strcmp(codec, "zstd");
}

static void test_checkpoint_index_rewind(void) {
  /* raw video: newer wire sequence after a save-state load rewinds index */
  vt_client_runtime *rt = vt_client_create(NULL);
  assert(rt);
  rt->state.generation = 1;
  snprintf(rt->state.app_id, sizeof(rt->state.app_id), "test");
  rt->state.manifest.width = rt->state.manifest.height = 16;
  setup_video_offer(rt, 1, "rgb565");
  rt->have_video = true;
  rt->video_index = 1000;
  rt->video_record_sequence = 100;
  rt->priv->last_received_sequence = 100;

  uint8_t bytes[2048];
  size_t n = raw_record(bytes, sizeof(bytes), 1, 1, 101, 10);
  qlinq_event_t e = {.content_type = QLINQ_CONTENT_VIDEO,
                     .record = {.sequence = 101, .data = bytes, .size = n}};
  assert(receive_av_video(rt, &e));
  uint64_t until = vt_ipc_now() + UINT64_C(2000000000);
  while (rt->video_index != 10) {
    assert(vt_ipc_now() < until);
    assert(present_decoded_video(rt));
    usleep(1000);
  }
  assert(rt->video_record_sequence == 101);

  /* stale pre-restore frame arriving late must not overwrite the restored one
   */
  n = raw_record(bytes, sizeof(bytes), 1, 1, 99, 999);
  e.record.sequence = 99;
  e.record.size = n;
  assert(receive_av_video(rt, &e));
  assert(rt->video_index == 10 && rt->video_record_sequence == 101);

  /* protected audio reorder queue resyncs on backward jump (> 1 s) */
  rt->protected_audio = true;
  rt->priv->have_audio_sample = true;
  rt->priv->next_audio_sample = VT_OPUS_RATE * 10;
  uint8_t opus_wire[VT_SAMPLE_HEADER + VT_AUDIO_V1_HEADER + 8] = {0};
  const uint8_t pkt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  size_t wn = vt_audio_v1_encode_opus(opus_wire, sizeof(opus_wire), 1, 2, 5,
                                      VT_OPUS_RATE * 2, 0, pkt, sizeof(pkt));
  assert(wn > 0);
  vt_stream_offer audio_offer = {.name = "audio/opus-protected",
                                 .stream = "audio/main",
                                 .purpose = "sound",
                                 .schema = "audio-v1",
                                 .codec = "opus",
                                 .type = QLINQ_CONTENT_AUDIO,
                                 .delivery = QLINQ_DELIVERY_FIXEDRATE,
                                 .sample_rate = VT_OPUS_RATE,
                                 .channels = 2,
                                 .binding = 2};
  rt->priv->audio_offer = audio_offer;
  rt->priv->have_audio_offer = true;
  qlinq_event_t ae = {.content_type = QLINQ_CONTENT_AUDIO,
                      .record = {.sequence = 5, .data = opus_wire, .size = wn}};
  assert(receive_av_audio(rt, &ae));
  assert(!rt->priv->have_audio_sample && rt->priv->audio_reorder_count == 1);

  vt_client_destroy(rt);
}

static void test_offer_codec_transition(void) {
  vt_client_runtime *rt = vt_client_create(NULL);
  assert(rt);
  rt->state.generation = 1;
  vt_stream_offer h264 = {.name = "video/h264",
                          .stream = "video/main",
                          .purpose = "display",
                          .schema = "video-v1",
                          .codec = "h264",
                          .type = QLINQ_CONTENT_VIDEO,
                          .delivery = QLINQ_DELIVERY_FIXEDRATE,
                          .width = 640,
                          .height = 360,
                          .binding = 2};
  vt_stream_offer raw = {.name = "video/main",
                         .stream = "video/main",
                         .purpose = "display",
                         .schema = "video-v1",
                         .codec = "rgb565",
                         .type = QLINQ_CONTENT_VIDEO,
                         .delivery = QLINQ_DELIVERY_FIXEDRATE,
                         .width = 16,
                         .height = 16,
                         .binding = 1};
  vt_client_on_video_offer_changed(rt, &h264, (qlinq_stream_t *)1);
  assert(rt->codec_mode == VT_VIDEO_H264 && !rt->compact_video);
  assert(!strcmp(vt_client_codec_label(rt), "H.264"));
  assert(!strcmp(vt_client_video_stream_name(rt), "video/h264"));
  rt->have_video = true;
  rt->video_record_sequence = rt->video_index = 10000;
  rt->priv->last_received_sequence = 10000;
  rt->priv->assembly.sequence = 10000;
  vt_client_on_video_offer_changed(rt, NULL, NULL);
  vt_client_on_video_offer_changed(rt, &h264, (qlinq_stream_t *)1);
  assert(rt->video_record_sequence == 10000);
  assert(rt->priv->assembly.sequence == 10000);
  vt_stream_offer replacement = h264;
  replacement.binding++;
  vt_client_on_video_offer_changed(rt, &replacement, (qlinq_stream_t *)1);
  assert(!rt->have_video && !rt->video_record_sequence && !rt->video_index);
  assert(!rt->priv->last_received_sequence && !rt->priv->assembly.sequence);
  vt_client_on_video_offer_changed(rt, &raw, (qlinq_stream_t *)2);
  assert(rt->codec_mode == VT_VIDEO_RAW && !rt->compact_video);
  assert(!strcmp(vt_client_codec_label(rt), "Raw"));
  assert(!strcmp(vt_client_video_stream_name(rt), "video/main"));
  uint8_t bytes[1024];
  size_t n =
      raw_record(bytes, sizeof(bytes), rt->state.generation, raw.binding, 1, 1);
  qlinq_event_t event = {.content_type = QLINQ_CONTENT_VIDEO,
                         .record = {.sequence = 1, .data = bytes, .size = n}};
  assert(receive_av_video(rt, &event));
  uint64_t deadline = vt_ipc_now() + UINT64_C(2000000000);
  while (!rt->have_video) {
    assert(vt_ipc_now() < deadline);
    assert(present_decoded_video(rt));
    usleep(1000);
  }
  assert(rt->video_index == 1 && rt->video_record_sequence == 1);

  /* reconnect after host restart on same generation/binding resets sequence */
  rt->invited = rt->joined = rt->ready = rt->have_state = true;
  rt->video_record_sequence = rt->video_index = 5000;
  rt->priv->last_received_sequence = 5000;
  qlinq_event_t disc = {.type = QLINQ_EVENT_PEER_DISCONNECTED};
  assert(receive(rt, &disc));
  assert(rt->reconnecting && rt->have_video);
  rt->state.generation = 1;
  vt_client_on_video_offer_changed(rt, &raw, (qlinq_stream_t *)2);
  assert(!rt->video_record_sequence && !rt->priv->last_received_sequence);
  assert(receive_av_video(rt, &event));
  deadline = vt_ipc_now() + UINT64_C(2000000000);
  while (rt->video_record_sequence != 1) {
    assert(vt_ipc_now() < deadline);
    assert(present_decoded_video(rt));
    usleep(1000);
  }
  vt_client_on_video_offer_changed(rt, NULL, NULL);
  vt_client_destroy(rt);
}

static void test_audio_playback_contract(void) {
  vt_stream_offer audio = {.type = QLINQ_CONTENT_AUDIO,
                           .schema = "audio-v1",
                           .codec = "pcm16",
                           .channels = 1,
                           .sample_rate = 48000};
  assert(!vt_streams_audio_playable(&audio, 48000));
  audio.channels = 2;
  assert(vt_streams_audio_playable(&audio, 48000));
  audio.sample_rate = 0;
  assert(vt_streams_audio_playable(&audio, 4000));
  assert(!vt_streams_audio_playable(&audio, 0));
  assert(!vt_streams_audio_playable(&audio, 200000));
  strcpy(audio.codec, "opus");
  audio.sample_rate = 32000;
  assert(!vt_streams_audio_playable(&audio, 48000));
  audio.sample_rate = 0;
  assert(vt_streams_audio_playable(&audio, 0) == vt_opus_available());
  audio.sample_rate = 48000;
  assert(vt_streams_audio_playable(&audio, 0) == vt_opus_available());
}

int main(void) {
  test_audio_playback_contract();
  test_offer_codec_transition();
  test_checkpoint_index_rewind();
  if (!vt_predictive_available(VT_VIDEO_H264)) {
    return 0;
  }
  vt_client_runtime *rt = vt_client_create(NULL);
  assert(rt);
  rt->state.generation = 1;
  rt->state.manifest.width = rt->state.manifest.height = 16;
  setup_video_offer(rt, 3, "h264");
  rt->have_video = true;
  rt->video_index = 58;
  rt->priv->last_received_sequence = 63; /* newer delta arrived first */
  vt_client_note_keyframe_state(rt, 3, 58, true, false);
  uint8_t bytes[70000];
  size_t n = key_record(bytes, sizeof(bytes), 1, 3, 62, 62);
  qlinq_event_t e = {.content_type = QLINQ_CONTENT_VIDEO,
                     .record = {.sequence = 62, .data = bytes, .size = n}};
  assert(receive_av_video(rt, &e));
  assert(rt->video_received == 1 && rt->priv->last_received_sequence == 63);
  uint64_t until = vt_ipc_now() + UINT64_C(2000000000);
  while (rt->video_index != 62) {
    assert(vt_ipc_now() < until);
    assert(present_decoded_video(rt));
    usleep(1000);
  }
  assert(receive_av_video(rt, &e)); /* duplicate repair */
  assert(rt->video_received == 1);
  /* wrong binding is ignored */
  n = raw_record(bytes, sizeof(bytes), 1, 99, 64, 64);
  e.record.sequence = 64;
  e.record.size = n;
  assert(receive_av_video(rt, &e));
  assert(rt->video_received == 1);

  /* predictive recovery key with rewound frame index after checkpoint load */
  rt->video_index = 1000;
  rt->video_record_sequence = 100;
  rt->priv->last_received_sequence = 102; /* post-restore delta arrived first */
  vt_client_note_keyframe_state(rt, 3, 90, true, false);
  n = key_record(bytes, sizeof(bytes), 1, 3, 101, 15);
  e = (qlinq_event_t){.content_type = QLINQ_CONTENT_VIDEO,
                      .record = {.sequence = 101, .data = bytes, .size = n}};
  assert(receive_av_video(rt, &e));
  until = vt_ipc_now() + UINT64_C(2000000000);
  while (rt->video_index != 15) {
    assert(vt_ipc_now() < until);
    assert(present_decoded_video(rt));
    usleep(1000);
  }
  assert(rt->video_record_sequence == 101);

  /* decoder progress may overtake receive-side admission of a late key */
  video_record *late = calloc(1, sizeof(*late));
  decoded_video *decoded = calloc(1, sizeof(*decoded));
  assert(late && decoded);
  vt_stream_sample sample = {0};
  n = key_record(bytes, sizeof(bytes), 1, 3, 100, 100);
  assert(vt_stream_sample_decode(&(qlinq_record_t){.data = bytes, .size = n}, 1,
                                 3, &sample));
  late->meta = (vt_video){.width = 16, .height = 16, .index = 100};
  late->binding = 3;
  late->codec_mode = VT_VIDEO_H264;
  late->keyframe = true;
  late->epoch = rt->priv->predictive_epoch;
  uint64_t prior_decoded = rt->priv->predictive_last_decoded;
  late->assembled_seq = prior_decoded - 1;
  late->sequence = 100;
  late->bytes = (uint8_t *)sample.data;
  late->length = sample.size;
  assert(!decode_predictive(rt, late, decoded));
  assert(rt->priv->predictive_last_decoded == prior_decoded);
  free(late);
  free(decoded);
  vt_client_destroy(rt);
  puts("Reordered recovery key presentation and duplicate filtering passed.");
}
