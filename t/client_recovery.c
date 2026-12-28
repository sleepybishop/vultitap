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

int main(void) {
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
  /* decoder progress may overtake receive-side admission of a late key */
  video_record *late = calloc(1, sizeof(*late));
  decoded_video *decoded = calloc(1, sizeof(*decoded));
  assert(late && decoded);
  late->state = rt->state;
  late->epoch = rt->priv->predictive_epoch;
  late->sequence = 61;
  late->length = key_record(late->bytes, 61);
  assert(!decode_predictive(rt, late, decoded));
  assert(rt->priv->predictive_last_decoded == 62);
  free(late);
  free(decoded);
  vt_client_destroy(rt);
  puts("Reordered recovery key presentation and duplicate filtering passed.");
}
