#define poll probe_poll
#define recv probe_recv
#include "ipc/helper.c"
#include "ipc/wire.c"
#include <assert.h>
#undef recv
#undef poll
static helper_ctx *live;
int probe_poll(struct pollfd *fds, nfds_t nfds, int timeout) {
  (void)fds;
  (void)nfds;
  (void)timeout;
  live->closed = true;
  return 0;
}
static size_t nsamples, captured, offset;
static uint8_t messages[16384];
ssize_t probe_recv(int fd, void *dest, size_t len, int flags) {
  (void)flags;
  if (fd != VT_IPC_MEDIA_FD || offset >= captured) {
    errno = EAGAIN;
    return -1;
  }
  if (len > captured - offset)
    len = captured - offset;
  memcpy(dest, messages + offset, len);
  offset += len;
  return len;
}
static bool app_media(vt_app *app, uint64_t lease,
                      const vt_media_input *input) {
  (void)app;
  (void)lease;
  nsamples++;
  assert(input->data.video.pts_ns == (nsamples <= 2 ? nsamples : nsamples + 1));
  return nsamples != 2;
}
int main(void) {
  vt_app_ops_v1 ops = {.media = app_media};
  helper_ctx h = {.generation = 1,
                  .running = true,
                  .ops = &ops,
                  .manifest = {.camera = true,
                               .multi_media = true,
                               .endpoints = {{1, 1, VT_DEVICE_GAMEPAD}},
                               .endpoint_count = 1}};
  vt_ipc_tx tx = {0};
  for (int i = 1; i <= 5; i++) {
    bool key = i == 1 || i == 4;
    uint8_t data[] = {0, 0, 1, key ? 0x65 : 0x41};
    vt_video v = {.width = 640,
                  .height = 360,
                  .index = i,
                  .pts_ns = i,
                  .keyframe = key,
                  .format = VT_PIXFMT_H264,
                  .encoded = data,
                  .encoded_size = 4};
    assert(vt_ipc_encode_camera_h264(&tx, 1, 11, 1, &v));
    memcpy(messages + captured, tx.bytes, tx.length);
    captured += tx.length;
  }
  h.manual_clock = true;
  live = &h;
  int status = run_loop(&h);
  assert(status == 0 && nsamples == 4);
  free(tx.bytes);
  vt_ipc_rx_free(&h.media);
}
