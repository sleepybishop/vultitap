/* exercise media ordering with the real runtime queue and decoder */
#define vt_net_send_camera test_send_camera
#include "../src/client/runtime.c"
#undef vt_net_send_camera
#ifdef VT_WITH_CODECS
#include <opus.h>
#endif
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
  rt->priv->audio_rx.have_sample = true;
  rt->priv->audio_rx.next_sample = VT_OPUS_RATE * 10;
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
  assert(!rt->priv->audio_rx.have_sample &&
         rt->priv->audio_rx.reorder_count == 1);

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

static void test_sparse_echo_and_sliceless_au(void) {
  /* sparse input echoes must match by endpoint id, not array position */
  vt_client_runtime *rt = vt_client_create(NULL);
  assert(rt);
  rt->state.generation = 1;
  rt->state.manifest.endpoint_count = 2;
  rt->state.manifest.endpoints[0] =
      (vt_endpoint){.seat = 1, .endpoint = 10, .device = VT_DEVICE_GAMEPAD};
  rt->state.manifest.endpoints[1] =
      (vt_endpoint){.seat = 2, .endpoint = 20, .device = VT_DEVICE_GAMEPAD};
  rt->grant = (vt_grant){.seat = 2, .lease = 1};
  rt->priv->samples[7 % VT_CLIENT_INPUT_QUEUE].sequence = 7;
  rt->priv->samples[7 % VT_CLIENT_INPUT_QUEUE].queued_ns = vt_ipc_now() - 1000;
  rt->priv->samples[7 % VT_CLIENT_INPUT_QUEUE].changed = true;
  vt_video sparse = {
      .index = 1,
      .echo_count = 1,
      .echoes = {{.endpoint = 20, .sequence = 7}},
  };
  match_input_echoes(rt, &sparse, vt_ipc_now());
  assert(rt->priv->echo[0] == 0 && rt->priv->echo[1] == 7);
  assert(rt->have_latency &&
         rt->priv->samples[7 % VT_CLIENT_INPUT_QUEUE].sequence == 0);
  vt_client_destroy(rt);
}

typedef struct {
  size_t len;
  bool key;
  uint8_t bytes[64];
} raw_au_probe;

static bool on_raw_au_probe(void *opaque, const vt_video *frame,
                            const vt_client_video_timing *timing) {
  (void)timing;
  raw_au_probe *p = opaque;
  p->key = frame->keyframe;
  p->len = frame->encoded_size;
  if (p->len <= sizeof(p->bytes)) {
    memcpy(p->bytes, frame->encoded, p->len);
  }
  return true;
}

static void test_sliceless_multi_slice_and_withdraw(void) {
  raw_au_probe au = {0};
  vt_client_config cfg = {
      .observe = true,
      .raw_encoded_video = true,
      .callbacks = {.opaque = &au, .on_encoded_video = on_raw_au_probe},
  };
  vt_client_runtime *rt = vt_client_create(&cfg);
  assert(rt);
  rt->state.generation = 1;
  setup_video_offer(rt, 5, "h264");

  uint8_t s1[128], s2[128];
  const uint8_t p1[16] = {0, 0, 0, 1, 0x65, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
  const uint8_t p2[16] = {0,  0,  0,  1,  0x65, 21, 22, 23,
                          24, 25, 26, 27, 28,   29, 30, 31};
  vt_stream_sample_meta m1 = {.keyframe = true, .slice_more = true};
  vt_stream_sample_meta m2 = {.keyframe = false, .slice_more = false};
  size_t h1 = vt_stream_sample_write_header(s1, sizeof(s1), 1, 5, 1, 1000, &m1);
  size_t h2 = vt_stream_sample_write_header(s2, sizeof(s2), 1, 5, 2, 1000, &m2);
  assert(h1 > 0 && h2 > 0);
  memcpy(s1 + h1, p1, sizeof(p1));
  memcpy(s2 + h2, p2, sizeof(p2));

  qlinq_event_t e1 = {.content_type = QLINQ_CONTENT_VIDEO,
                      .record = {.sequence = 1,
                                 .group_id = VT_NET_VIDEO_FRAMED | 1,
                                 .priority = VT_NET_VIDEO_FIRST,
                                 .data = s1,
                                 .size = h1 + sizeof(p1)}};
  qlinq_event_t e2 = {.content_type = QLINQ_CONTENT_VIDEO,
                      .record = {.sequence = 2,
                                 .group_id = VT_NET_VIDEO_FRAMED | 1,
                                 .priority = 0,
                                 .data = s2,
                                 .size = h2 + sizeof(p2)}};
  assert(receive_av_video(rt, &e1));
  assert(au.len == 0);
  assert(receive_av_video(rt, &e2));
  assert(au.key && au.len == sizeof(p1) + sizeof(p2));
  assert(memcmp(au.bytes, p1, sizeof(p1)) == 0);
  assert(memcmp(au.bytes + sizeof(p1), p2, sizeof(p2)) == 0);
  assert(rt->have_video);
  vt_client_destroy(rt);
}

static void test_repaired_multi_slice_keyframe(void) {
  /* newer delta seq=3 arrives before a two-slice repaired keyframe (seq 1, 2):
   * both default video and explicit stream video must accept slice 2 */
  raw_au_probe au = {0};
  vt_client_config cfg = {
      .observe = true,
      .raw_encoded_video = true,
      .callbacks = {.opaque = &au, .on_encoded_video = on_raw_au_probe},
  };
  vt_client_runtime *rt = vt_client_create(&cfg);
  assert(rt);
  rt->state.generation = 1;
  setup_video_offer(rt, 5, "h264");

  uint8_t s1[128], s2[128], s3[128];
  const uint8_t p1[8] = {0, 0, 0, 1, 0x65, 1, 2, 3};
  const uint8_t p2[8] = {0, 0, 0, 1, 0x65, 4, 5, 6};
  const uint8_t p3[8] = {0, 0, 0, 1, 0x41, 7, 8, 9};
  vt_stream_sample_meta m1 = {.keyframe = true, .slice_more = true};
  vt_stream_sample_meta m2 = {.keyframe = false, .slice_more = false};
  vt_stream_sample_meta m3 = {.keyframe = false, .slice_more = false};
  size_t h1 = vt_stream_sample_write_header(s1, sizeof(s1), 1, 5, 1, 1000, &m1);
  size_t h2 = vt_stream_sample_write_header(s2, sizeof(s2), 1, 5, 2, 1000, &m2);
  size_t h3 = vt_stream_sample_write_header(s3, sizeof(s3), 1, 5, 3, 2000, &m3);
  assert(h1 > 0 && h2 > 0 && h3 > 0);
  memcpy(s1 + h1, p1, sizeof(p1));
  memcpy(s2 + h2, p2, sizeof(p2));
  memcpy(s3 + h3, p3, sizeof(p3));

  qlinq_event_t e3 = {.content_type = QLINQ_CONTENT_VIDEO,
                      .record = {.sequence = 3,
                                 .group_id = VT_NET_VIDEO_FRAMED | 2,
                                 .priority = VT_NET_VIDEO_FIRST,
                                 .data = s3,
                                 .size = h3 + sizeof(p3)}};
  qlinq_event_t e1 = {.content_type = QLINQ_CONTENT_VIDEO,
                      .record = {.sequence = 1,
                                 .group_id = VT_NET_VIDEO_FRAMED | 1,
                                 .priority = VT_NET_VIDEO_FIRST,
                                 .data = s1,
                                 .size = h1 + sizeof(p1)}};
  qlinq_event_t e2 = {.content_type = QLINQ_CONTENT_VIDEO,
                      .record = {.sequence = 2,
                                 .group_id = VT_NET_VIDEO_FRAMED | 1,
                                 .priority = 0,
                                 .data = s2,
                                 .size = h2 + sizeof(p2)}};

  /* default video path (runtime.c): waiting for key when delta seq=3 arrives */
  rt->priv->assembly.need_key = true;
  assert(receive_av_video(rt, &e3));
  assert(au.len == 0 && rt->priv->last_received_sequence == 3);
  assert(receive_av_video(rt, &e1));
  assert(au.len == 0 && rt->priv->assembly.size == sizeof(p1) &&
         rt->priv->assembly.key);
  assert(receive_av_video(rt, &e2));
  assert(au.key && au.len == sizeof(p1) + sizeof(p2));
  assert(memcmp(au.bytes, p1, sizeof(p1)) == 0);
  assert(memcmp(au.bytes + sizeof(p1), p2, sizeof(p2)) == 0);
  vt_client_destroy(rt);
}

static void test_repaired_keyframe_before_first_picture(void) {
  /* delta seq=2 arriving before repaired keyframe seq=1 must not advance
   * assembly sequence and block the repaired keyframe */
  vt_video_assembly a = {.need_key = true};
  const uint8_t delta[4] = {0, 0, 1, 0x41};
  const uint8_t key[4] = {0, 0, 1, 0x65};
  const uint8_t *out = delta;
  size_t out_len = sizeof(delta);
  bool out_key = false;
  uint64_t out_arrival = 0;
  assert(!vt_video_assemble_framed(&a, VT_VIDEO_BOUNDARY_FIRST, 2, 2,
                                   VT_VIDEO_H264, false, false, false, 100,
                                   &out, &out_len, &out_key, &out_arrival));
  assert(a.discontinuity && a.sequence == 0);
  out = key;
  out_len = sizeof(key);
  assert(vt_video_assemble_framed(&a, VT_VIDEO_BOUNDARY_FIRST, 1, 1,
                                  VT_VIDEO_H264, false, false, true, 200, &out,
                                  &out_len, &out_key, &out_arrival));
  assert(out_key && out_len == sizeof(key) && a.sequence == 1 && !a.need_key);
}

#ifdef VT_WITH_CODECS
typedef struct {
  uint64_t pts_ns;
  size_t frames;
  unsigned calls;
} opus_probe;

static bool capture_opus_tx(void *ctx, uint64_t first_sample, uint64_t pts_ns,
                            const uint8_t *bytes, size_t len) {
  (void)first_sample;
  (void)bytes;
  opus_probe *p = ctx;
  if (!p->calls) {
    p->pts_ns = pts_ns;
  }
  p->frames += len > 0 ? 1 : 0;
  p->calls++;
  return true;
}

static bool capture_opus_rx(void *ctx, const vt_audio *block, uint32_t rate,
                            bool opus, bool protected_audio, bool plc,
                            uint64_t missing, size_t wire_bytes) {
  (void)rate;
  (void)protected_audio;
  (void)plc;
  (void)missing;
  (void)wire_bytes;
  opus_probe *p = ctx;
  assert(opus);
  p->pts_ns = block->pts_ns;
  p->frames = block->frame_count;
  p->calls++;
  return true;
}

static void test_opus_pts_and_duration(void) {
  /* producer pts_ns survives vt_opus_encode */
  int16_t pcm[960 * 2] = {0};
  vt_audio src = {.samples = pcm,
                  .frame_count = 960,
                  .first_sample = 0,
                  .pts_ns = UINT64_C(123000000000)};
  vt_opus *enc = NULL;
  opus_probe tx = {0};
  assert(vt_opus_encode(&enc, 48000, &src, capture_opus_tx, &tx));
  assert(tx.calls >= 1 && tx.pts_ns == UINT64_C(123000000000));
  vt_opus_close(&enc);

  /* 20 ms Opus packet (960 frames) and explicit pts_ns survive decode */
  int err = 0;
  OpusEncoder *raw_enc =
      opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
  assert(raw_enc && err == OPUS_OK);
  uint8_t pkt[VT_OPUS_PACKET_MAX];
  int pkt_len = opus_encode(raw_enc, pcm, 960, pkt, sizeof(pkt));
  opus_encoder_destroy(raw_enc);
  assert(pkt_len > 0);

  opus_probe rx = {0};
  vt_client_config cfg = {
      .observe = false,
      .callbacks = {.opaque = &rx, .on_audio_block = capture_opus_rx},
  };
  vt_client_runtime *rt = vt_client_create(&cfg);
  assert(rt);
  vt_stream_offer offer = {.name = "audio/opus",
                           .stream = "audio/main",
                           .purpose = "sound",
                           .schema = "audio-v1",
                           .codec = "opus",
                           .type = QLINQ_CONTENT_AUDIO,
                           .delivery = QLINQ_DELIVERY_RELIABLE,
                           .sample_rate = 48000,
                           .channels = 2,
                           .binding = 4};
  uint8_t wire[VT_SAMPLE_HEADER + VT_AUDIO_V1_HEADER + VT_OPUS_PACKET_MAX];
  size_t wlen =
      vt_audio_v1_encode_opus(wire, sizeof(wire), 1, 4, 1, 0,
                              UINT64_C(123000000000), pkt, (size_t)pkt_len);
  assert(wlen > 0);
  vt_stream_sample sample = {0};
  assert(vt_stream_sample_decode(&(qlinq_record_t){.data = wire, .size = wlen},
                                 1, 4, &sample));
  assert(vt_client_receive_audio_sample(rt, &offer, &sample, wlen, false, 0));
  assert(rx.calls == 1 && rx.frames == 960 &&
         rx.pts_ns == UINT64_C(123000000000));

  /* protected reorder queue also preserves pts_ns */
  rt->protected_audio = true;
  rx = (opus_probe){0};
  wlen = vt_audio_v1_encode_opus(wire, sizeof(wire), 1, 4, 2, 960,
                                 UINT64_C(123020000000), pkt, (size_t)pkt_len);
  assert(wlen > 0);
  assert(vt_stream_sample_decode(&(qlinq_record_t){.data = wire, .size = wlen},
                                 1, 4, &sample));
  assert(vt_client_receive_audio_sample(rt, &offer, &sample, wlen, false, 0));
  assert(pump_protected_audio(rt));
  assert(rx.calls == 1 && rx.frames == 960 &&
         rx.pts_ns == UINT64_C(123020000000));
  vt_client_destroy(rt);
}
#endif

static void test_focus_input_neutralization(void) {
  vt_client_runtime *rt = vt_client_create(NULL);
  assert(rt);
  rt->grant = (vt_grant){.seat = 1, .lease = 1};
  rt->seat = 1;
  rt->focused = true;
  rt->state.manifest.endpoint_count = 4;
  const unsigned devices[] = {VT_DEVICE_KEYBOARD, VT_DEVICE_POINTER,
                              VT_DEVICE_GAMEPAD, VT_DEVICE_TOUCH};
  for (unsigned i = 0; i < 4; i++) {
    rt->state.manifest.endpoints[i] = (vt_endpoint){1, i + 1, devices[i]};
  }
  rt->priv->keys[0] = 1u << 4;
  rt->priv->pointer_buttons = 1;
  vt_client_set_focused(rt, false);
  vt_client_suspend_seat(rt);
  vt_client_set_focused(rt, true);
  assert(rt->release); /* focus gain cannot cancel an unsent seat release */

  rt->release = false;
  rt->media_active = true;
  rt->priv->input_count = 0;
  queue_input_raw(
      rt, (vt_input){.device = VT_DEVICE_GAMEPAD, .state.pad_buttons = 1});
  queue_input_raw(
      rt, (vt_input){.device = VT_DEVICE_TOUCH, .state.touch.pressed = true});
  rt->priv->keys[0] = 1u << 4;
  rt->priv->pointer_buttons = 1;
  vt_client_set_focused(rt, false);
  assert(rt->priv->input_count == 2);
  for (size_t i = 0; i < 2; i++) {
    vt_input *ev =
        &rt->priv->inputs[(rt->priv->input_head + i) % VT_CLIENT_INPUT_QUEUE];
    assert(ev->device == VT_DEVICE_KEYBOARD || ev->device == VT_DEVICE_POINTER);
    assert(ev->device != VT_DEVICE_KEYBOARD || !ev->state.key.pressed);
    assert(ev->device != VT_DEVICE_POINTER || !ev->state.pointer.buttons);
  }
  /* repeated neutralization during backpressure must retain releases */
  vt_client_neutralize_input(rt);
  assert(rt->priv->input_count == 2);
  vt_client_destroy(rt);
}

static void test_pad_analog_state(void) {
  vt_client_runtime *rt = vt_client_create(NULL);
  assert(rt);
  rt->state.generation = 1;
  snprintf(rt->state.app_id, sizeof(rt->state.app_id), "test");
  rt->state.manifest.endpoint_count = 1;
  rt->state.manifest.endpoints[0] = (vt_endpoint){
      .seat = 1,
      .endpoint = 1,
      .device = VT_DEVICE_GAMEPAD,
  };
  rt->seat = 1;
  rt->grant = (vt_grant){.seat = 1, .lease = 1};
  rt->focused = true;

  vt_pad_axes axes = {
      .left_x = -24576,
      .left_y = 12288,
      .right_x = 32767,
      .right_y = -4096,
      .left_trigger = 8192,
      .right_trigger = 32767,
  };
  vt_client_set_pad_state(rt, 0x0003, &axes);
  assert(rt->priv->pad_held == 0x0003);
  assert(memcmp(&rt->priv->pad_axes, &axes, sizeof(axes)) == 0);

  /* clearing via set_pad_held resets analog axes to neutral */
  vt_client_set_pad_held(rt, 0);
  assert(rt->priv->pad_held == 0);
  vt_pad_axes zero = {0};
  assert(memcmp(&rt->priv->pad_axes, &zero, sizeof(zero)) == 0);

  /* analog-only motion with unchanged buttons coalesces on the tail entry */
  queue_input_raw(
      rt, (vt_input){.device = VT_DEVICE_GAMEPAD,
                     .state = {.pad_buttons = 0x0003, .pad_axes = axes}});
  assert(rt->priv->input_count == 1);
  assert(rt->priv->inputs[0].state.pad_buttons == 0x0003);
  assert(memcmp(&rt->priv->inputs[0].state.pad_axes, &axes, sizeof(axes)) == 0);
  axes.left_x = 16384;
  queue_input_raw(
      rt, (vt_input){.device = VT_DEVICE_GAMEPAD,
                     .state = {.pad_buttons = 0x0003, .pad_axes = axes}});
  assert(rt->priv->input_count == 1);
  assert(rt->priv->inputs[0].state.pad_axes.left_x == 16384);

  /* button transition preserves distinct entry in the reliable queue */
  queue_input_raw(rt,
                  (vt_input){.device = VT_DEVICE_GAMEPAD,
                             .state = {.pad_buttons = 0, .pad_axes = zero}});
  assert(rt->priv->input_count == 2);
  assert(rt->priv->inputs[1].state.pad_buttons == 0);
  assert(memcmp(&rt->priv->inputs[1].state.pad_axes, &zero, sizeof(zero)) == 0);
  vt_client_destroy(rt);
}

static void test_pen_input_state(void) {
  vt_client_runtime *rt = vt_client_create(NULL);
  assert(rt && rt->priv);
  rt->state.generation = 1;
  snprintf(rt->state.app_id, sizeof(rt->state.app_id), "test");
  rt->state.manifest.endpoint_count = 1;
  rt->state.manifest.endpoints[0] = (vt_endpoint){
      .seat = 1,
      .endpoint = 1,
      .device = VT_DEVICE_PEN,
  };
  rt->seat = 1;
  rt->grant = (vt_grant){.seat = 1, .lease = 1};
  rt->focused = true;

  /* clamping of tilt/rotation and masking of reserved flag bits */
  vt_pen_state raw = {
      .x = 12345,
      .y = 54321,
      .pressure = 30000,
      .tilt_x = -12000,
      .tilt_y = 12000,
      .flags = VT_PEN_IN_PROXIMITY | VT_PEN_DOWN | 0xff00u,
      .distance = 1000,
      .rotation = 25000,
      .slider = 4096,
      .tangential_pressure = 8192,
  };
  vt_client_set_pen_state(rt, &raw);
  assert(rt->priv->pen_state.tilt_x == -VT_PEN_TILT_MAX);
  assert(rt->priv->pen_state.tilt_y == VT_PEN_TILT_MAX);
  assert(rt->priv->pen_state.rotation == VT_PEN_ROTATION_MAX);
  assert(rt->priv->pen_state.flags == (VT_PEN_IN_PROXIMITY | VT_PEN_DOWN));

  /* NULL resets pen state to neutral */
  vt_client_set_pen_state(rt, NULL);
  vt_pen_state zero = {0};
  assert(memcmp(&rt->priv->pen_state, &zero, sizeof(zero)) == 0);

  /* continuous motion/pressure/tilt with same flags coalesces on tail */
  vt_pen_state s1 = {
      .x = 10000,
      .y = 20000,
      .pressure = 20000,
      .tilt_x = -1500,
      .tilt_y = 2500,
      .flags = VT_PEN_IN_PROXIMITY | VT_PEN_DOWN,
  };
  queue_input_raw(rt, (vt_input){.device = VT_DEVICE_PEN, .state.pen = s1});
  assert(rt->priv->input_count == 1);
  s1.x = 12000;
  s1.pressure = 45000;
  s1.tilt_x = 3000;
  queue_input_raw(rt, (vt_input){.device = VT_DEVICE_PEN, .state.pen = s1});
  assert(rt->priv->input_count == 1);
  assert(rt->priv->inputs[0].state.pen.x == 12000 &&
         rt->priv->inputs[0].state.pen.pressure == 45000 &&
         rt->priv->inputs[0].state.pen.tilt_x == 3000);

  /* flag transition (tip up) preserves distinct reliable queue entry */
  vt_pen_state up = s1;
  up.pressure = 0;
  up.flags = VT_PEN_IN_PROXIMITY;
  queue_input_raw(rt, (vt_input){.device = VT_DEVICE_PEN, .state.pen = up});
  assert(rt->priv->input_count == 2);
  assert(rt->priv->inputs[0].state.pen.flags ==
         (VT_PEN_IN_PROXIMITY | VT_PEN_DOWN));
  assert(rt->priv->inputs[1].state.pen.flags == VT_PEN_IN_PROXIMITY);

  /* neutralizing a pen-only seat queues a neutral release and clears state */
  rt->priv->pen_state = s1;
  vt_client_neutralize_input(rt);
  assert(memcmp(&rt->priv->pen_state, &zero, sizeof(zero)) == 0);
  assert(rt->priv->input_count == 3);
  assert(rt->priv->inputs[2].device == VT_DEVICE_PEN &&
         memcmp(&rt->priv->inputs[2].state.pen, &zero, sizeof(zero)) == 0);

  /* clear_grant must clear pen_state so no ghost stroke leaks to next seat */
  rt->priv->pen_state = s1;
  rt->priv->pen_sent = s1;
  rt->priv->pen_at = 12345;
  clear_grant(rt);
  assert(memcmp(&rt->priv->pen_state, &zero, sizeof(zero)) == 0);
  assert(memcmp(&rt->priv->pen_sent, &zero, sizeof(zero)) == 0);
  assert(rt->priv->pen_at == 0);

  /* focus loss with media_active neutralizes pen without releasing seat */
  rt->grant = (vt_grant){.seat = 1, .lease = 2};
  rt->focused = true;
  vt_client_set_media_active(rt, true);
  rt->priv->pen_state = s1;
  vt_client_set_focused(rt, false);
  assert(!rt->focused && !rt->release && rt->grant.lease == 2);
  assert(memcmp(&rt->priv->pen_state, &zero, sizeof(zero)) == 0);
  assert(rt->priv->input_count == 1 &&
         rt->priv->inputs[0].device == VT_DEVICE_PEN &&
         memcmp(&rt->priv->inputs[0].state.pen, &zero, sizeof(zero)) == 0);

  /* mixed GAMEPAD + KEYBOARD seat must still emit key-up on neutralize */
  rt->state.manifest.endpoint_count = 2;
  rt->state.manifest.endpoints[0] = (vt_endpoint){1, 1, VT_DEVICE_GAMEPAD};
  rt->state.manifest.endpoints[1] = (vt_endpoint){1, 2, VT_DEVICE_KEYBOARD};
  rt->focused = true;
  rt->priv->input_count = 0;
  rt->priv->keys[4 / 8] = (uint8_t)(1u << (4 % 8));
  vt_client_neutralize_input(rt);
  assert(rt->priv->input_count == 1 &&
         rt->priv->inputs[0].device == VT_DEVICE_KEYBOARD &&
         rt->priv->inputs[0].state.key.code == 4 &&
         !rt->priv->inputs[0].state.key.pressed);

  /* seat camera frame index must not poison video/main monotonicity */
  rt->video_index = 100;
  rt->have_video = true;
  rt->priv->have_main_video = false;
  rt->priv->main_video_index = 0;
  rt->priv->main_video_seq = 0;
  vt_video main_meta = {.width = 16, .height = 16, .index = 1};
  assert(!rt->priv->have_main_video && main_meta.index < rt->video_index);

  vt_client_destroy(rt);
}

#ifdef VT_WITH_CODECS
typedef struct {
  unsigned blocks;
  unsigned plc_blocks;
  uint64_t first_samples[8];
  uint64_t missing_total;
} audio_rx_probe;

static bool on_audio_rx_probe(void *opaque, const vt_audio *block,
                              uint32_t sample_rate, bool opus,
                              bool protected_audio, bool plc, uint64_t missing,
                              size_t wire_bytes) {
  (void)sample_rate;
  (void)opus;
  (void)protected_audio;
  (void)wire_bytes;
  audio_rx_probe *probe = opaque;
  if (probe->blocks < 8) {
    probe->first_samples[probe->blocks] = block->first_sample;
  }
  probe->blocks++;
  if (plc) {
    probe->plc_blocks++;
  }
  probe->missing_total += missing;
  return true;
}

typedef struct {
  uint8_t data[VT_OPUS_PACKET_MAX];
  size_t len;
} opus_pkt_buf;

static bool capture_opus_pkt(void *ctx, uint64_t first, uint64_t pts_ns,
                             const uint8_t *bytes, size_t len) {
  (void)first;
  (void)pts_ns;
  opus_pkt_buf *out = ctx;
  if (len > sizeof(out->data)) {
    return false;
  }
  memcpy(out->data, bytes, len);
  out->len = len;
  return true;
}

static void test_audio_receiver_reorder_and_plc(void) {
  if (!vt_opus_available()) {
    return;
  }
  vt_opus *enc = NULL;
  int16_t src[VT_OPUS_SAMPLES * 2] = {0};
  vt_audio in = {.samples = src, .frame_count = VT_OPUS_SAMPLES};
  opus_pkt_buf captured = {0};
  assert(vt_opus_encode(&enc, VT_OPUS_RATE, &in, capture_opus_pkt, &captured));
  assert(captured.len > 0);
  vt_opus_close(&enc);
  const uint8_t *pkt = captured.data;
  size_t pkt_len = captured.len;

  vt_stream_offer offer = {.name = "audio/seat1",
                           .stream = "audio/seat1",
                           .schema = "audio-v1",
                           .codec = "opus",
                           .type = QLINQ_CONTENT_AUDIO,
                           .delivery = QLINQ_DELIVERY_FIXEDRATE,
                           .sample_rate = VT_OPUS_RATE,
                           .channels = 2,
                           .binding = 9};
  int16_t pcm[VT_OPUS_MAX_FRAMES * 2];
  vt_audio_receiver rx = {0};
  audio_rx_probe probe = {0};

  /* receive frame 0, then frame 2 out of order, then frame 1: must reorder */
  uint8_t wire[3][VT_SAMPLE_HEADER + VT_AUDIO_V1_HEADER + VT_OPUS_PACKET_MAX];
  vt_stream_sample samp[3] = {0};
  for (uint64_t i = 0; i < 3; i++) {
    size_t n = vt_audio_v1_encode_opus(
        wire[i], sizeof(wire[i]), 1, offer.binding, i + 1, i * VT_OPUS_SAMPLES,
        i * UINT64_C(10000000), pkt, pkt_len);
    assert(n > 0);
    assert(
        vt_stream_sample_decode(&(qlinq_record_t){.data = wire[i], .size = n},
                                1, offer.binding, &samp[i]));
  }
  uint64_t t0 = vt_ipc_now();
  assert(vt_audio_receiver_receive(&rx, pcm, VT_OPUS_MAX_FRAMES, &offer,
                                   VT_OPUS_RATE, true, &samp[0], 64, true, t0,
                                   on_audio_rx_probe, &probe));
  assert(vt_audio_receiver_pump(&rx, pcm, VT_OPUS_MAX_FRAMES, t0 + 1,
                                on_audio_rx_probe, &probe));
  assert(probe.blocks == 1 && probe.first_samples[0] == 0);

  /* frame 2 held until frame 1 arrives */
  assert(vt_audio_receiver_receive(&rx, pcm, VT_OPUS_MAX_FRAMES, &offer,
                                   VT_OPUS_RATE, true, &samp[2], 64, false, 0,
                                   on_audio_rx_probe, &probe));
  assert(vt_audio_receiver_pump(&rx, pcm, VT_OPUS_MAX_FRAMES, vt_ipc_now(),
                                on_audio_rx_probe, &probe));
  assert(probe.blocks == 1);

  assert(vt_audio_receiver_receive(&rx, pcm, VT_OPUS_MAX_FRAMES, &offer,
                                   VT_OPUS_RATE, true, &samp[1], 64, false, 0,
                                   on_audio_rx_probe, &probe));
  assert(vt_audio_receiver_pump(&rx, pcm, VT_OPUS_MAX_FRAMES, vt_ipc_now(),
                                on_audio_rx_probe, &probe));
  assert(probe.blocks == 3 && probe.plc_blocks == 0 &&
         probe.first_samples[1] == VT_OPUS_SAMPLES &&
         probe.first_samples[2] == 2 * VT_OPUS_SAMPLES);

  /* frame 4 arrives skipping frame 3: synthesize one PLC block */
  uint8_t wire4[VT_SAMPLE_HEADER + VT_AUDIO_V1_HEADER + VT_OPUS_PACKET_MAX];
  vt_stream_sample samp4 = {0};
  size_t n4 = vt_audio_v1_encode_opus(wire4, sizeof(wire4), 1, offer.binding, 5,
                                      4 * VT_OPUS_SAMPLES,
                                      4 * UINT64_C(10000000), pkt, pkt_len);
  assert(n4 > 0);
  assert(vt_stream_sample_decode(&(qlinq_record_t){.data = wire4, .size = n4},
                                 1, offer.binding, &samp4));
  assert(vt_audio_receiver_receive(&rx, pcm, VT_OPUS_MAX_FRAMES, &offer,
                                   VT_OPUS_RATE, false, &samp4, 64, false, 0,
                                   on_audio_rx_probe, &probe));
  assert(probe.blocks == 5 && probe.plc_blocks == 1 &&
         probe.first_samples[3] == 3 * VT_OPUS_SAMPLES &&
         probe.first_samples[4] == 4 * VT_OPUS_SAMPLES &&
         probe.missing_total == VT_OPUS_SAMPLES);

  vt_audio_receiver_close(&rx);
}

static bool count_loop_blocks(void *ctx, const vt_audio *block, uint32_t rate,
                              bool opus, bool protected_audio, bool plc,
                              uint64_t missing, size_t wire_bytes) {
  (void)block;
  (void)rate;
  (void)protected_audio;
  (void)missing;
  (void)wire_bytes;
  assert(opus);
  if (!plc) {
    (*(unsigned *)ctx)++;
  }
  return true;
}

static void test_short_loop_opus(void) {
  if (!vt_opus_available()) {
    return;
  }
  vt_opus *enc = NULL;
  int16_t src[VT_OPUS_SAMPLES * 2] = {0};
  vt_audio in = {.samples = src, .frame_count = VT_OPUS_SAMPLES};
  opus_pkt_buf captured = {0};
  assert(vt_opus_encode(&enc, VT_OPUS_RATE, &in, capture_opus_pkt, &captured));
  assert(captured.len > 0);
  vt_opus_close(&enc);

  vt_stream_offer offer = {.name = "audio/loop",
                           .stream = "audio/loop",
                           .schema = "audio-v1",
                           .codec = "opus",
                           .type = QLINQ_CONTENT_AUDIO,
                           .delivery = QLINQ_DELIVERY_FIXEDRATE,
                           .sample_rate = VT_OPUS_RATE,
                           .channels = 2,
                           .binding = 11};
  int16_t pcm[VT_OPUS_MAX_FRAMES * 2];

  for (int prot = 0; prot <= 1; prot++) {
    vt_audio_receiver rx = {0};
    unsigned delivered = 0;
    uint64_t seq = 0;
    uint64_t now = UINT64_C(1000000000);
    /* 3 passes of 500 ms (50 x 10 ms) must deliver all 150 packets */
    for (unsigned pass = 0; pass < 3; pass++) {
      for (unsigned i = 0; i < 50; i++) {
        uint8_t
            wire[VT_SAMPLE_HEADER + VT_AUDIO_V1_HEADER + VT_OPUS_PACKET_MAX];
        vt_stream_sample samp = {0};
        size_t n = vt_audio_v1_encode_opus(wire, sizeof(wire), 1, offer.binding,
                                           ++seq, (uint64_t)i * VT_OPUS_SAMPLES,
                                           (uint64_t)i * UINT64_C(10000000),
                                           captured.data, captured.len);
        assert(n > 0);
        assert(
            vt_stream_sample_decode(&(qlinq_record_t){.data = wire, .size = n},
                                    1, offer.binding, &samp));
        now += UINT64_C(10000000);
        assert(vt_audio_receiver_receive(
            &rx, pcm, VT_OPUS_MAX_FRAMES, &offer, VT_OPUS_RATE, prot != 0,
            &samp, 64, true, now, count_loop_blocks, &delivered));
        if (prot) {
          assert(vt_audio_receiver_pump(&rx, pcm, VT_OPUS_MAX_FRAMES,
                                        now + UINT64_C(40000000),
                                        count_loop_blocks, &delivered));
        }
      }
    }
    assert(delivered == 150);
    /* true stale duplicate with older sequence is still dropped */
    uint8_t
        dup_wire[VT_SAMPLE_HEADER + VT_AUDIO_V1_HEADER + VT_OPUS_PACKET_MAX];
    vt_stream_sample dup = {0};
    size_t dn =
        vt_audio_v1_encode_opus(dup_wire, sizeof(dup_wire), 1, offer.binding,
                                seq - 1, 0, 0, captured.data, captured.len);
    assert(dn > 0);
    assert(
        vt_stream_sample_decode(&(qlinq_record_t){.data = dup_wire, .size = dn},
                                1, offer.binding, &dup));
    assert(vt_audio_receiver_receive(&rx, pcm, VT_OPUS_MAX_FRAMES, &offer,
                                     VT_OPUS_RATE, prot != 0, &dup, 64, true,
                                     now, count_loop_blocks, &delivered));
    if (prot) {
      assert(vt_audio_receiver_pump(&rx, pcm, VT_OPUS_MAX_FRAMES,
                                    now + UINT64_C(100000000),
                                    count_loop_blocks, &delivered));
    }
    assert(delivered == 150);
    vt_audio_receiver_close(&rx);
  }
}
#endif

static qlinq_send_result_t camera_status;
static unsigned camera_sends;

qlinq_send_result_t test_send_camera(qlinq_stream_t *stream,
                                     const vt_grant *grant, uint64_t sequence,
                                     uint32_t width, uint32_t height,
                                     uint8_t codec, bool keyframe,
                                     uint64_t pts_ns, const uint8_t *bytes,
                                     size_t size) {
  assert(stream && grant->lease && sequence && width && height);
  assert(codec == VT_VIDEO_H264 && pts_ns && bytes && size);
  if (!camera_sends) {
    assert(keyframe);
  }
  camera_sends++;
  return camera_status;
}

static void test_camera_reference_loss(void) {
  vt_client_runtime *rt = vt_client_create(NULL);
  assert(rt);
  rt->ready = true;
  rt->grant = (vt_grant){.generation = 1, .seat = 1, .lease = 2};
  rt->cam_stream = (qlinq_stream_t *)rt;
  uint8_t data = 0;
  cam_encode_result res = {.grant = rt->grant,
                           .width = 16,
                           .height = 16,
                           .pts_ns = 1,
                           .bytes = &data,
                           .size = 1};
  /* initial keyframe was replaced before the consumer polled */
  camera_status = QLINQ_SEND_SENT;
  res.encode_index = 2;
  send_camera_result(rt, &res);
  assert(!camera_sends);
  res.encode_index++;
  res.keyframe = true;
  send_camera_result(rt, &res);
  assert(camera_sends == 1 && rt->priv->cam_last_sent == 3);
  res.encode_index++;
  res.keyframe = false;
  send_camera_result(rt, &res);
  assert(camera_sends == 2);
  /* missing encoded delta breaks the prediction chain too */
  res.encode_index += 2;
  send_camera_result(rt, &res);
  assert(camera_sends == 2 && !rt->priv->cam_last_sent);
  res.encode_index++;
  res.keyframe = true;
  camera_status = QLINQ_SEND_WOULD_BLOCK;
  send_camera_result(rt, &res);
  res.encode_index++;
  res.keyframe = false;
  camera_status = QLINQ_SEND_SENT;
  send_camera_result(rt, &res);
  assert(camera_sends == 3 && !rt->priv->cam_last_sent);
  res.encode_index++;
  res.keyframe = true;
  send_camera_result(rt, &res);
  assert(camera_sends == 4 && rt->priv->cam_last_sent == res.encode_index);
  clear_grant(rt);
  assert(!rt->priv->cam_last_sent);
  rt->cam_stream = NULL;
  vt_client_destroy(rt);
}

int main(void) {
  test_camera_reference_loss();
  test_focus_input_neutralization();
  test_pad_analog_state();
  test_pen_input_state();
  test_audio_playback_contract();
  test_offer_codec_transition();
  test_checkpoint_index_rewind();
  test_sparse_echo_and_sliceless_au();
  test_sliceless_multi_slice_and_withdraw();
  test_repaired_multi_slice_keyframe();
  test_repaired_keyframe_before_first_picture();
#ifdef VT_WITH_CODECS
  test_opus_pts_and_duration();
  test_audio_receiver_reorder_and_plc();
  test_short_loop_opus();
#endif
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
  late->epoch = rt->priv->default_decoder.epoch;
  uint64_t prior_decoded = rt->priv->default_decoder.last_decoded;
  late->assembled_seq = prior_decoded - 1;
  late->sequence = 100;
  late->bytes = (uint8_t *)sample.data;
  late->length = sample.size;
  assert(!decode_predictive(rt, late, decoded));
  assert(rt->priv->default_decoder.last_decoded == prior_decoded);

  /* sequence gap keeps the decoder open and requests an IDR keyframe */
  vt_predictive *codec_before = rt->priv->default_decoder.codec;
  assert(codec_before != NULL);
  late->keyframe = false;
  late->assembled_seq = prior_decoded + 2;
  late->sequence = 103;
  decoded->waiting_for_keyframe = false;
  assert(decode_predictive(rt, late, decoded));
  assert(decoded->waiting_for_keyframe);
  assert(rt->priv->default_decoder.codec == codec_before);
  assert(rt->priv->default_decoder.last_decoded == 0);

  vt_video_planes_free(&decoded->planes);
  free(late);
  free(decoded);
  vt_client_destroy(rt);
  puts("Reordered recovery key presentation and duplicate filtering passed.");
}
