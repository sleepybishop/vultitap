/* exercise media ordering with the real runtime queue and decoder */
#include "../src/client/runtime.c"
#include <assert.h>
#include <unistd.h>

static size_t key_record(uint8_t *bytes, uint64_t index) {
  uint16_t pixels[16 * 16] = {0};
  vt_video frame = {.width = 16,
                    .height = 16,
                    .pitch_bytes = 32,
                    .index = index,
                    .pixels = pixels};
  vt_predictive *encoder = NULL;
  bool key = false;
  size_t n =
      vt_predictive_encode(&encoder, VT_VIDEO_H264, &frame, 60, 250, true,
                           bytes + VT_IPC_HEADER + 29, 65536, &key);
  assert(n && key);
  vt_predictive_close(&encoder);
  memset(bytes, 0, VT_IPC_HEADER + 29);
  vt_put16(bytes + 6, VT_NET_H264_KIND);
  vt_put32(bytes + VT_IPC_HEADER, 16);
  vt_put32(bytes + VT_IPC_HEADER + 4, 16);
  vt_put64(bytes + VT_IPC_HEADER + 8, index);
  bytes[VT_IPC_HEADER + 28] = 1;
  return VT_IPC_HEADER + 29 + n;
}

static size_t raw_record(uint8_t *bytes, size_t cap, uint64_t index) {
  uint16_t pixels[16 * 16] = {0};
  vt_video frame = {.width = 16,
                    .height = 16,
                    .pitch_bytes = 32,
                    .index = index,
                    .pixels = pixels};
  vt_ipc_tx tx = {.bytes = bytes, .capacity = cap};
  assert(vt_ipc_encode_video(&tx, 1, 0, &frame));
  vt_put32(bytes, (uint32_t)(tx.length - VT_IPC_HEADER));
  vt_put16(bytes + 4, 1);
  vt_put16(bytes + 6, VT_IPC_VIDEO);
  return tx.length;
}

static void test_checkpoint_index_rewind(void) {
  /* raw video: newer wire sequence after a save-state load rewinds index */
  vt_client_runtime *rt = vt_client_create(NULL);
  assert(rt);
  rt->state.generation = 1;
  snprintf(rt->state.app_id, sizeof(rt->state.app_id), "test");
  rt->state.manifest.width = rt->state.manifest.height = 16;
  rt->have_video = true;
  rt->video_index = 1000;
  rt->video_record_sequence = 100;
  rt->priv->last_received_sequence = 100;

  uint8_t bytes[2048];
  size_t n = raw_record(bytes, sizeof(bytes), 10);
  qlinq_event_t e = {.content_type = QLINQ_CONTENT_VIDEO,
                     .record = {.sequence = 101, .data = bytes, .size = n}};
  assert(receive_media(rt, &e));
  uint64_t until = vt_ipc_now() + UINT64_C(2000000000);
  while (rt->video_index != 10) {
    assert(vt_ipc_now() < until);
    assert(present_decoded_video(rt));
    usleep(1000);
  }
  assert(rt->video_record_sequence == 101);

  /* stale pre-restore frame arriving late must not overwrite the restored one
   */
  n = raw_record(bytes, sizeof(bytes), 999);
  e.record.sequence = 99;
  e.record.size = n;
  assert(receive_media(rt, &e));
  assert(rt->video_index == 10 && rt->video_record_sequence == 101);

  /* protected audio reorder queue resyncs on backward jump (> 1 s) */
  rt->protected_audio = true;
  rt->priv->have_audio_sample = true;
  rt->priv->next_audio_sample = VT_OPUS_RATE * 10;
  uint8_t pkt[VT_IPC_HEADER + 16] = {0};
  vt_put16(pkt + 6, VT_NET_OPUS_KIND);
  vt_put64(pkt + VT_IPC_HEADER, VT_OPUS_RATE * 2);
  assert(queue_protected_audio(rt, pkt, sizeof(pkt), false, 0));
  assert(!rt->priv->have_audio_sample && rt->priv->audio_reorder_count == 1);

  vt_client_destroy(rt);
}

static void test_raw_codec_transition(void) {
  vt_client_runtime *rt = vt_client_create(NULL);
  assert(rt);
  rt->codec_mode = VT_VIDEO_H264;
  uint8_t bytes[4];
  vt_put16(bytes, 1);
  vt_put16(bytes + 2, 25);
  qlinq_record_t record = {.data = bytes, .size = sizeof(bytes)};
  assert(vt_net_advertises_raw_video(&record));
  assert(handle_control_record(rt, &record));
  assert(rt->codec_mode == VT_VIDEO_RAW);
  vt_client_destroy(rt);
}

int main(void) {
  test_raw_codec_transition();
  test_checkpoint_index_rewind();
  if (!vt_predictive_available(VT_VIDEO_H264))
    return 0;
  vt_client_runtime *rt = vt_client_create(NULL);
  assert(rt);
  rt->state.manifest.width = rt->state.manifest.height = 16;
  rt->codec_mode = VT_VIDEO_H264;
  rt->have_video = true;
  rt->video_index = 58;
  rt->priv->last_received_sequence = 63; /* newer delta arrived first */
  rt->priv->last_keyframe_sequence = 58;
  uint8_t bytes[70000];
  size_t n = key_record(bytes, 62);
  qlinq_event_t e = {.content_type = QLINQ_CONTENT_VIDEO,
                     .record = {.sequence = 62, .data = bytes, .size = n}};
  assert(receive_media(rt, &e));
  assert(rt->video_received == 1 && rt->priv->last_received_sequence == 63);
  uint64_t until = vt_ipc_now() + UINT64_C(2000000000);
  while (rt->video_index != 62) {
    assert(vt_ipc_now() < until);
    assert(present_decoded_video(rt));
    usleep(1000);
  }
  assert(receive_media(rt, &e)); /* duplicate repair */
  assert(rt->video_received == 1);
  e.record.sequence = 61;
  vt_put16(bytes + 6, VT_IPC_VIDEO); /* raw retains the sequence filter */
  assert(receive_media(rt, &e));
  assert(rt->video_received == 1);

  /* predictive recovery key with rewound frame index after checkpoint load */
  rt->video_index = 1000;
  rt->video_record_sequence = 100;
  rt->priv->last_received_sequence = 102; /* post-restore delta arrived first */
  rt->priv->last_keyframe_sequence = 90;
  n = key_record(bytes, 15);
  e = (qlinq_event_t){.content_type = QLINQ_CONTENT_VIDEO,
                      .record = {.sequence = 101, .data = bytes, .size = n}};
  assert(receive_media(rt, &e));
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
  late->state = rt->state;
  late->epoch = rt->priv->predictive_epoch;
  late->sequence = 100;
  late->bytes = bytes;
  late->length = key_record(late->bytes, 100);
  assert(!decode_predictive(rt, late, decoded));
  assert(rt->priv->predictive_last_decoded == 101);
  free(late);
  free(decoded);
  vt_client_destroy(rt);
  puts("Reordered recovery key presentation and duplicate filtering passed.");
}
