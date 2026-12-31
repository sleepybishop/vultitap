#define vt_send_nosigpipe scheduler_send
#include "ipc/helper.c"
#include "ipc/wire.c"
#undef vt_send_nosigpipe
#include <assert.h>

static int budget, sent, audio_after, native_after, declaration_after;
ssize_t scheduler_send(int fd, const void *buf, size_t len) {
  if (!budget) {
    errno = EAGAIN;
    return -1;
  }
  (void)fd;
  budget--;
  sent++;
  const uint8_t *p = buf;
  unsigned kind = vt_get16(p + 6);
  if (kind == VT_IPC_STREAMS_DECLARE)
    declaration_after = sent;
  if (kind == VT_IPC_AUDIO && !audio_after)
    audio_after = sent;
  if (kind == VT_IPC_STREAM_SAMPLE && vt_get32(p + VT_IPC_HEADER) == 1 &&
      !native_after)
    native_after = sent;
  return len;
}
int main(void) {
  {
    helper_ctx barrier = {0};
    budget = 0;
    /* a native record cannot pass its catalog, but unrelated ordered traffic
     * after that catalog is not a barrier */
    for (int i = 0; i < 8; i++)
      on_notice(&barrier, 1, VT_NOTICE_INFO, "queued");
    assert(on_stream_declare_catalog(
        &barrier, 1, &(vt_stream_catalog){.generation = 1, .revision = 1}));
    assert(on_stream_post_ex(&barrier, 1, 1, 1, 0, false, "b", 1) ==
           VT_STREAM_POST_OK);
    assert(next_latest(&barrier.output) == VT_IPC_MEDIA_SLOTS);
    on_notice(&barrier, 1, VT_NOTICE_INFO, "queued");
    budget = 20;
    assert(vt_ipc_flush(VT_IPC_MEDIA_FD, &barrier.output) == 1);
    assert(declaration_after == 9 && native_after == 10 && sent == 11);
    vt_ipc_queue_free(&barrier.output);
  }

  for (unsigned notice = 0; notice < 2; notice++) {
    helper_ctx h = {0};
    sent = budget = audio_after = native_after = 0;
    uint8_t data[] = {0, 0, 1, 0x65};
    vt_video v = {.width = 640,
                  .height = 360,
                  .index = 1,
                  .pts_ns = 1000,
                  .keyframe = true,
                  .format = VT_PIXFMT_H264,
                  .encoded = data,
                  .encoded_size = sizeof(data)};
    for (int i = 0; i < 8; i++) {
      if (notice)
        on_notice(&h, 1, VT_NOTICE_INFO, "note");
      else
        on_video(&h, 1, &v);
      v.index++;
      v.pts_ns += 33333333;
    }
    for (int i = 0; i < 100; i++) {
      budget = 1;
      assert(on_stream_post_ex(&h, 1, 1, i + 1, 0, false, "b", 1) ==
             VT_STREAM_POST_OK);
      if (notice)
        on_notice(&h, 1, VT_NOTICE_INFO, "note");
      else
        on_video(&h, 1, &v);
      v.index++;
      v.pts_ns += 33333333;
    }
    assert(native_after > 0 && native_after <= 10);
    assert(!h.failed);
    vt_ipc_queue_free(&h.output);
  }

  {
    helper_ctx slices = {0};
    budget = 0;
    uint8_t data[] = {0, 0, 1, 0x65};
    vt_video v = {.width = 640,
                  .height = 360,
                  .format = VT_PIXFMT_H264,
                  .encoded = data,
                  .encoded_size = sizeof(data),
                  .keyframe = true};
    for (unsigned i = 1; i <= VT_IPC_ORDERED_SLOTS - 2; i++) {
      v.index = i;
      on_video(&slices, 1, &v);
    }
    v.index++;
    v.slice_more = true;
    on_video(&slices, 1, &v);
    assert(!slices.h264_drop_until_key);
    on_video(&slices, 1, &v);
    assert(slices.h264_drop_until_key);
    budget = 100;
    assert(vt_ipc_flush(VT_IPC_MEDIA_FD, &slices.output) == 1);
    int before = sent;
    v.slice_more = false;
    on_video(&slices, 1, &v);
    v.keyframe = false;
    v.index++;
    on_video(&slices, 1, &v);
    assert(slices.h264_drop_until_key && sent == before);
    v.keyframe = true;
    v.index++;
    on_video(&slices, 1, &v);
    assert(!slices.h264_drop_until_key && sent == before + 1);
    vt_ipc_queue_free(&slices.output);
  }
  sent = budget = audio_after = native_after = 0;
  helper_ctx h = {.slot_ordered = {true}};
  int16_t pcm[960] = {0};
  vt_audio a = {.samples = pcm, .frame_count = 480};
  for (int i = 0; i < 64; i++)
    assert(on_stream_post_ex(&h, 1, 0, i + 1, 0, false, "a", 1) ==
           VT_STREAM_POST_OK);
  on_audio(&h, 1, &a);
  assert(on_stream_post_ex(&h, 1, 1, 1, 0, false, "b", 1) == VT_STREAM_POST_OK);
  assert(!h.failed);
  budget = 1000;
  assert(vt_ipc_flush(VT_IPC_MEDIA_FD, &h.output) == 1);
  assert(audio_after > 0 && audio_after <= 18);
  assert(native_after > 0 && native_after <= 18);
  printf("backlog of 64 ordered records: %d sent, audio at %d, native latest "
         "at %d\n",
         sent, audio_after, native_after);
  vt_ipc_queue_free(&h.output);
  h = (helper_ctx){.slot_ordered = {true}};
  sent = budget = audio_after = native_after = 0;
  for (int i = 0; i < 8; i++) {
    on_audio(&h, 1, &a);
    a.first_sample += 480;
  }
  for (unsigned i = 0; i < 100; i++) {
    budget = 1;
    assert(on_stream_post_ex(&h, 1, 1, i + 1, 0, false, "b", 1) ==
           VT_STREAM_POST_OK);
    on_audio(&h, 1, &a);
    a.first_sample += 480;
  }
  assert(native_after > 0 && native_after <= 2);
  assert(h.output.dropped[3] <= 50);
  printf("100 writes with pending audio: %d sent, audio at %d, native latest "
         "at %d, dropped native %lu\n",
         sent, audio_after, native_after, (unsigned long)h.output.dropped[3]);
  vt_ipc_queue_free(&h.output);

  h = (helper_ctx){0};
  sent = budget = audio_after = native_after = 0;
  for (int i = 0; i < 15; i++) {
    on_audio(&h, 1, &a);
    a.first_sample += 480;
  }
  unsigned char data[] = {0, 0, 1, 0x65};
  vt_video v = {.width = 640,
                .height = 360,
                .encoded = data,
                .encoded_size = 4,
                .format = VT_PIXFMT_H264,
                .index = 1,
                .keyframe = true,
                .pts_ns = 1000};
  on_video(&h, 1, &v);
  v.index++;
  v.pts_ns += 33333333;
  v.keyframe = false;
  data[3] = 0x41;
  on_video(&h, 1, &v);
  assert(!h.failed);
  /* neither video nor notices should consume the catalog reserve */
  for (unsigned i = 0; i < VT_IPC_ORDERED_SLOTS + 2; i++) {
    v.index++;
    v.pts_ns += 33333333;
    on_video(&h, 1, &v);
  }
  on_notice(&h, 1, VT_NOTICE_INFO, "pending");
  on_notice(&h, 1, VT_NOTICE_INFO, "still pending");
  assert(h.output.ordered_count <= VT_IPC_ORDERED_SLOTS - 2);
  printf("before declaration: %lu ordered records\n",
         (unsigned long)h.output.ordered_count);
  bool ok = on_stream_declare_catalog(
      &h, 1, &(vt_stream_catalog){.generation = 1, .revision = 2});
  assert(ok && !h.failed);
  printf("declaration success=%d h.failed=%d\n", (int)ok, (int)h.failed);
  vt_ipc_queue_free(&h.output);
}
