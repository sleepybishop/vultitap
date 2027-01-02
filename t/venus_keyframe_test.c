#define _POSIX_C_SOURCE 200809L

#if !defined(__linux__) || !defined(VT_WITH_CODECS)
#include <stdio.h>
int main(void) {
  puts("V4L2 disabled");
  return 0;
}
#else
#define ioctl fixture_ioctl
#define poll fixture_poll
#include "fabric/qlinq_session.c"
#define avcodec_send_frame fixture_send_frame
#define avcodec_receive_packet fixture_receive_packet
#include "media/codecs.c"
#undef avcodec_send_frame
#undef avcodec_receive_packet
#undef ioctl
#undef poll
#include <assert.h>
#include <stdarg.h>
static vt_net_host host;
static vt_predictive pred;
static vt_v4l2_enc venc;
static encoded_video *frame;
static bool pending;
static int32_t gop, i_period;
static int send_result, receive_result;
int fixture_send_frame(AVCodecContext *c, const AVFrame *f) {
  (void)c;
  (void)f;
  return send_result;
}
int fixture_receive_packet(AVCodecContext *c, AVPacket *p) {
  (void)c;
  (void)p;
  return receive_result;
}
int fixture_ioctl(int fd, unsigned long req, ...) {
  va_list ap;
  va_start(ap, req);
  void *arg = va_arg(ap, void *);
  va_end(ap);
  struct v4l2_buffer *buf = arg;
  assert(fd == 42);
  if (req == VIDIOC_S_CTRL) {
    const struct v4l2_control *ctrl = arg;
    if (ctrl->id == V4L2_CID_MPEG_VIDEO_GOP_SIZE) {
      gop = ctrl->value;
    } else if (ctrl->id == V4L2_CID_MPEG_VIDEO_B_FRAMES) {
      assert(ctrl->value == 0);
    } else {
#ifdef V4L2_CID_MPEG_VIDEO_H264_I_PERIOD
      assert(ctrl->id == V4L2_CID_MPEG_VIDEO_H264_I_PERIOD &&
             ctrl->value == 1 && venc.is_venus);
      i_period = ctrl->value;
#else
      assert(0);
#endif
    }
    return 0;
  }
  if (req == VIDIOC_QBUF) {
    if (buf->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
      pending = true;
    return 0;
  }
  if (req == VIDIOC_DQBUF) {
    buf->index = 0;
    if (buf->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
      if (!pending) {
        errno = EAGAIN;
        return -1;
      }
      pending = false;
    } else {
      /* a driver key flag alone does not establish an IDR */
      buf->flags = V4L2_BUF_FLAG_KEYFRAME;
      buf->m.planes[0].bytesused = 6;
    }
    return 0;
  }
  assert(0);
  return -1;
}
int fixture_poll(struct pollfd *fds, nfds_t n, int timeout) {
  (void)n;
  (void)timeout;
  fds[0].revents = POLLIN;
  return 1;
}
int main(void) {
  venc = (vt_v4l2_enc){.fd = 42, .width = 1280, .height = 720, .fps = 60};
  v4l2_configure_gop(&venc);
  assert(gop == 240 && i_period == 0);
  venc.is_venus = true;
  v4l2_configure_gop(&venc);
#ifdef V4L2_CID_MPEG_VIDEO_H264_I_PERIOD
  assert(gop == 60 && i_period == 1);
#else
  assert(gop == 60);
#endif
  uint8_t yuv[16 * 16 * 3 / 2] = {0};
  uint8_t packet[] = {0, 0, 0, 1, 0x41, 0xa0};
  vt_video f = {.width = 16,
                .height = 16,
                .format = VT_PIXFMT_YUV420P,
                .planes = {yuv, yuv + 256, yuv + 320},
                .plane_pitch = {16, 8, 8}};
  video_job job = {.generation = 1,
                   .predictive_binding = 2,
                   .fps = 60,
                   .bitrate_kbps = 1000,
                   .predictive_catalog_width = 16,
                   .predictive_catalog_height = 16,
                   .codec_mode = VT_VIDEO_H264,
                   .picture.frame = f};
  uint8_t out[16 * 16 * 3 / 2];
  venc = (vt_v4l2_enc){.fd = 42,
                       .width = 16,
                       .height = 16,
                       .fps = 60,
                       .bitrate_kbps = 1000,
                       .is_venus = true,
                       .out_num_planes = 1,
                       .out_count = 1,
                       .cap_count = 1,
                       .uv_offset = 256,
                       .y_stride = 16,
                       .uv_stride = 16};
  venc.out_bufs[0].ptr[0] = out;
  venc.cap_bufs[0].ptr[0] = packet;
  venc.cap_bufs[0].len[0] = sizeof packet;
  pred.mode = VT_VIDEO_H264;
  pred.v4l2 = &venc;
  pred.pts = 6;
  host.predictive_encoder = &pred;
  host.predictive_fps = 60;
  host.predictive_generation = 1;
  host.last_predictive_key = 1000000000ULL;
  atomic_store(&host.force_key, true);
  frame = calloc(1, sizeof *frame);
  assert(frame);
  unsigned nkey = 0;
  for (int i = 6; i < 26; i++) {
    bool emit_idr = i == 25;
    packet[4] = emit_idr ? 0x65 : 0x41;
    frame->encode_start_ns = 1000000000ULL + i * 1000000000ULL / 60;
    job.picture.frame.index = i;
    assert(encode_predictive(&host, &job, frame));
    nkey += frame->keyframe;
    assert(atomic_load(&host.force_key) == !emit_idr);
  }
  assert(nkey == 1);
  /* Accepted OpenH264 skips do not break the prediction chain or consume a
   * pending IDR request. Send errors and other encoders remain failures. */
  static const AVCodec openh264 = {.name = "libopenh264"};
  static const AVCodec other = {.name = "other"};
  pred.v4l2 = NULL;
  pred.context = avcodec_alloc_context3(NULL);
  assert(pred.context);
  pred.context->codec = &openh264;
  pred.context->width = pred.context->height = 16;
  pred.context->framerate.num = 60;
  pred.context->bit_rate = 1000000;
  pred.frame = av_frame_alloc();
  pred.packet = av_packet_alloc();
  assert(pred.frame && pred.packet);
  pred.frame->format = AV_PIX_FMT_YUV420P;
  pred.frame->width = pred.frame->height = 16;
  assert(av_frame_get_buffer(pred.frame, 32) == 0);
  host.video_budget_ns = UINT64_MAX / 2;
  job.predictive = true;
  host.last_predictive_key = 0;
  receive_result = AVERROR(EAGAIN);
  atomic_store(&host.force_key, false);
  assert(encode_video(&host, &job, frame));
  assert(!frame->predictive_size && !atomic_load(&host.force_key));
  atomic_store(&host.force_key, true);
  assert(encode_video(&host, &job, frame));
  assert(!frame->predictive_size && atomic_load(&host.force_key));
  atomic_store(&host.force_key, false);
  send_result = AVERROR(EAGAIN);
  assert(encode_video(&host, &job, frame));
  assert(atomic_load(&host.force_key));
  send_result = 0;
  atomic_store(&host.force_key, false);
  pred.context->codec = &other;
  assert(encode_video(&host, &job, frame));
  assert(atomic_load(&host.force_key));
  pred.context->codec = NULL;
  avcodec_free_context(&pred.context);
  av_frame_free(&pred.frame);
  av_packet_free(&pred.packet);
  free(frame);
}
#endif
