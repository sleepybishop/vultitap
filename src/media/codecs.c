#include "media/codecs.h"

bool vt_predictive_dimensions_supported(vt_video_codec mode, uint32_t width,
                                        uint32_t height) {
  /* leave room in the media record for a worst-case deflated BGR0 frame;
   * H.264 decoded pictures can scale up to 4K while staying inside 1 MiB AUs */
  unsigned max_pixels =
      mode == VT_VIDEO_ZMBV ? VT_VIDEO_PIXELS / 3 : VT_VIDEO_MAX_PIXELS;
  return mode != VT_VIDEO_RAW && width >= 16 && height >= 16 &&
         width <= VT_VIDEO_MAX_WIDTH && height <= VT_VIDEO_MAX_HEIGHT &&
         width <= max_pixels / height && !(width % 2 || height % 2);
}

#ifdef VT_WITH_CODECS
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#include <opus.h>

#include <limits.h>
#include <stdlib.h>
#include <string.h>

struct vt_predictive {
  AVCodecContext *context;
  AVFrame *frame;
  AVPacket *packet;
  struct SwsContext *scale;
  int64_t pts;
  vt_video_codec mode;
};

static const AVCodec *video_decoder(vt_video_codec mode) {
  if (mode == VT_VIDEO_ZMBV) {
    return avcodec_find_decoder(AV_CODEC_ID_ZMBV);
  }
  if (mode == VT_VIDEO_HEVC) {
    return avcodec_find_decoder(AV_CODEC_ID_HEVC);
  }
  if (mode != VT_VIDEO_H264 && mode != VT_VIDEO_H264_444) {
    return NULL;
  }
  const AVCodec *native = avcodec_find_decoder_by_name("h264");
  return native || mode == VT_VIDEO_H264_444
             ? native
             : avcodec_find_decoder_by_name("libopenh264");
}

static const AVCodec *video_encoder(vt_video_codec mode) {
  if (mode == VT_VIDEO_ZMBV) {
    return avcodec_find_encoder(AV_CODEC_ID_ZMBV);
  }
  if (mode == VT_VIDEO_H264_444) {
    return avcodec_find_encoder_by_name("libx264");
  }
  if (mode != VT_VIDEO_H264) {
    return NULL;
  }
  const AVCodec *x264 = avcodec_find_encoder_by_name("libx264");
  return x264 ? x264 : avcodec_find_encoder_by_name("libopenh264");
}

bool vt_predictive_available(vt_video_codec mode) {
  return video_encoder(mode) && video_decoder(mode);
}

bool vt_predictive_can_decode(vt_video_codec mode) {
  return video_decoder(mode) != NULL;
}

void vt_predictive_close(vt_predictive **slot) {
  if (!slot) {
    return;
  }
  vt_predictive *codec = *slot;
  if (codec) {
    sws_freeContext(codec->scale);
    av_packet_free(&codec->packet);
    av_frame_free(&codec->frame);
    avcodec_free_context(&codec->context);
    free(codec);
    *slot = NULL;
  }
}

static vt_predictive *open_video_codec(const AVCodec *implementation,
                                       vt_video_codec mode, unsigned width,
                                       unsigned height, unsigned fps,
                                       unsigned bitrate_kbps) {
  if (!implementation || !width || !height || width > VT_VIDEO_MAX_WIDTH ||
      height > VT_VIDEO_MAX_HEIGHT || width > VT_VIDEO_MAX_PIXELS / height) {
    return NULL;
  }
  vt_predictive *codec = calloc(1, sizeof(*codec));
  if (!codec) {
    return NULL;
  }
  codec->mode = mode;
  codec->context = avcodec_alloc_context3(implementation);
  codec->frame = av_frame_alloc();
  codec->packet = av_packet_alloc();
  AVCodecContext *ctx = codec->context;
  if (!ctx || !codec->frame || !codec->packet) {
    goto fail;
  }
  size_t pixels = (size_t)width * height;
  if (mode != VT_VIDEO_ZMBV && pixels >= 640u * 360u) {
    ctx->thread_type = FF_THREAD_SLICE;
    ctx->thread_count = pixels >= 1920u * 1080u ? 4 : 2;
  } else {
    ctx->thread_count = 1;
  }
  ctx->max_pixels = VT_VIDEO_MAX_PIXELS;
  if (fps) {
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    bool zmbv = mode == VT_VIDEO_ZMBV;
    bool yuv444 = mode == VT_VIDEO_H264_444;
    ctx->width = (int)width;
    ctx->height = (int)height;
    ctx->pix_fmt = zmbv     ? AV_PIX_FMT_BGR0
                   : yuv444 ? AV_PIX_FMT_YUV444P
                            : AV_PIX_FMT_YUV420P;
    ctx->time_base = (AVRational){1, (int)fps};
    ctx->framerate = (AVRational){(int)fps, 1};
    ctx->bit_rate = bitrate_kbps * INT64_C(1000);
    ctx->rc_max_rate = yuv444 ? ctx->bit_rate : ctx->bit_rate * 6 / 5;
    ctx->gop_size =
        pixels > 640u * 360u ? (int)(fps * 4u) : (int)((fps + 3u) / 4u);
    if (ctx->gop_size < 1) {
      ctx->gop_size = 1;
    }
    ctx->max_b_frames = 0;
    if (zmbv) {
      ctx->me_range = 1;
      ctx->compression_level = 3;
    } else if (strcmp(implementation->name, "libx264") == 0) {
      /* tighten VBV to ~2-4 frames for HD+ interactive gaming to cap IDR bursts
       */
      int64_t vbv = pixels > 640u * 360u ? (ctx->bit_rate * 2) / (int64_t)fps
                                         : ctx->bit_rate / 5;
      if (vbv < ctx->bit_rate / 15) {
        vbv = ctx->bit_rate / 15;
      }
      ctx->rc_buffer_size = (int)vbv;
      if (av_opt_set(ctx->priv_data, "preset", "ultrafast", 0) < 0 ||
          av_opt_set(ctx->priv_data, "tune", "zerolatency", 0) < 0 ||
          av_opt_set(ctx->priv_data, "profile", yuv444 ? "high444" : "baseline",
                     0) < 0 ||
          av_opt_set(ctx->priv_data, "x264-params",
                     "repeat-headers=1:scenecut=0", 0) < 0 ||
          av_opt_set_int(ctx->priv_data, "forced-idr", 1, 0) < 0) {
        goto fail;
      }
    } else {
      if (av_opt_set(ctx->priv_data, "profile", "constrained_baseline", 0) <
              0 ||
          av_opt_set_int(ctx->priv_data, "allow_skip_frames", 0, 0) < 0) {
        goto fail;
      }
    }
    codec->frame->format = ctx->pix_fmt;
    codec->frame->width = ctx->width;
    codec->frame->height = ctx->height;
    if (av_frame_get_buffer(codec->frame, 0) < 0) {
      goto fail;
    }
  } else {
    if (mode == VT_VIDEO_ZMBV) {
      ctx->width = (int)width;
      ctx->height = (int)height;
    }
    ctx->err_recognition = AV_EF_EXPLODE;
  }
  if (avcodec_open2(ctx, implementation, NULL) == 0) {
    return codec;
  }
fail:
  vt_predictive_close(&codec);
  return NULL;
}

size_t vt_predictive_encode(vt_predictive **slot, vt_video_codec mode,
                            const vt_video *frame, unsigned fps,
                            unsigned bitrate_kbps, bool force_key,
                            uint8_t *bytes, size_t capacity, bool *key) {
  if (!slot || !frame || !bytes || !key || !fps ||
      fps > (unsigned)INT_MAX - 3 ||
      !vt_predictive_dimensions_supported(mode, frame->width, frame->height) ||
      (mode != VT_VIDEO_ZMBV && (!bitrate_kbps || bitrate_kbps > 100000))) {
    return 0;
  }
  bool is_yuv = frame->format == VT_PIXFMT_YUV420P;
  if (is_yuv) {
    if (mode == VT_VIDEO_ZMBV || !frame->planes[0] || !frame->planes[1] ||
        !frame->planes[2] || frame->plane_pitch[0] < frame->width ||
        frame->plane_pitch[1] < frame->width / 2 ||
        frame->plane_pitch[2] < frame->width / 2 ||
        frame->plane_pitch[0] > (size_t)INT_MAX ||
        frame->plane_pitch[1] > (size_t)INT_MAX ||
        frame->plane_pitch[2] > (size_t)INT_MAX) {
      return 0;
    }
  } else if (frame->format != VT_PIXFMT_RGB565 || !frame->pixels ||
             frame->pitch_bytes < 2 * (size_t)frame->width ||
             (frame->pitch_bytes & 1u) != 0 ||
             frame->pitch_bytes > (size_t)INT_MAX) {
    return 0;
  }
  if (*slot &&
      ((*slot)->context->width != (int)frame->width ||
       (*slot)->context->height != (int)frame->height ||
       (*slot)->context->framerate.num != (int)fps || (*slot)->mode != mode ||
       (mode == VT_VIDEO_ZMBV
            ? force_key
            : (*slot)->context->bit_rate != bitrate_kbps * INT64_C(1000)))) {
    vt_predictive_close(slot);
  }
  if (!*slot) {
    *slot = open_video_codec(video_encoder(mode), mode, frame->width,
                             frame->height, fps, bitrate_kbps);
  }
  vt_predictive *codec = *slot;
  if (!codec || av_frame_make_writable(codec->frame) < 0) {
    return 0;
  }
  AVFrame *picture = codec->frame;
  if (mode == VT_VIDEO_ZMBV) {
    for (uint32_t y = 0; y < frame->height; y++) {
      const uint16_t *row = frame->pixels + y * (frame->pitch_bytes / 2);
      uint8_t *out = picture->data[0] + (ptrdiff_t)y * picture->linesize[0];
      for (uint32_t x = 0; x < frame->width; x++, out += 4) {
        out[0] = (uint8_t)((row[x] & 31u) << 3);
        out[1] = (uint8_t)(((row[x] >> 5) & 63u) << 2);
        out[2] = (uint8_t)((row[x] >> 11) << 3);
        out[3] = 0;
      }
    }
  } else if (is_yuv && codec->context->pix_fmt == AV_PIX_FMT_YUV420P) {
    /* direct planar YUV420P handoff without CPU color conversion */
    uint32_t cw = frame->width / 2;
    uint32_t ch = frame->height / 2;
    for (uint32_t y = 0; y < frame->height; y++) {
      memcpy(picture->data[0] + (ptrdiff_t)y * picture->linesize[0],
             frame->planes[0] + (size_t)y * frame->plane_pitch[0],
             frame->width);
    }
    for (uint32_t y = 0; y < ch; y++) {
      memcpy(picture->data[1] + (ptrdiff_t)y * picture->linesize[1],
             frame->planes[1] + (size_t)y * frame->plane_pitch[1], cw);
      memcpy(picture->data[2] + (ptrdiff_t)y * picture->linesize[2],
             frame->planes[2] + (size_t)y * frame->plane_pitch[2], cw);
    }
  } else if (is_yuv) {
    codec->scale = sws_getCachedContext(
        codec->scale, (int)frame->width, (int)frame->height, AV_PIX_FMT_YUV420P,
        (int)frame->width, (int)frame->height, codec->context->pix_fmt,
        SWS_BILINEAR, NULL, NULL, NULL);
    const uint8_t *source[4] = {frame->planes[0], frame->planes[1],
                                frame->planes[2], NULL};
    int stride[4] = {(int)frame->plane_pitch[0], (int)frame->plane_pitch[1],
                     (int)frame->plane_pitch[2], 0};
    if (!codec->scale ||
        sws_scale(codec->scale, source, stride, 0, (int)frame->height,
                  picture->data, picture->linesize) != (int)frame->height) {
      return 0;
    }
  } else {
    codec->scale = sws_getCachedContext(
        codec->scale, (int)frame->width, (int)frame->height, AV_PIX_FMT_RGB565,
        (int)frame->width, (int)frame->height, codec->context->pix_fmt,
        SWS_BILINEAR, NULL, NULL, NULL);
    const uint8_t *source[4] = {(const uint8_t *)frame->pixels};
    int stride[4] = {(int)frame->pitch_bytes};
    if (!codec->scale ||
        sws_scale(codec->scale, source, stride, 0, (int)frame->height,
                  picture->data, picture->linesize) != (int)frame->height) {
      return 0;
    }
  }
  picture->pts = codec->pts++;
  picture->pict_type = force_key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
  if (avcodec_send_frame(codec->context, picture) < 0 ||
      avcodec_receive_packet(codec->context, codec->packet) < 0) {
    return 0;
  }
  size_t size = codec->packet->size > 0 ? (size_t)codec->packet->size : 0;
  if (size && size <= capacity) {
    memcpy(bytes, codec->packet->data, size);
    *key = (codec->packet->flags & AV_PKT_FLAG_KEY) != 0;
  } else {
    size = 0;
  }
  av_packet_unref(codec->packet);
  return size;
}

vt_decode_result vt_predictive_decode_ex(vt_predictive **slot,
                                         vt_video_codec mode, uint32_t width,
                                         uint32_t height, const uint8_t *bytes,
                                         size_t size, uint16_t *pixels) {
  if (!slot || !bytes || !pixels || !size || size > INT_MAX ||
      !vt_predictive_dimensions_supported(mode, width, height)) {
    return VT_DECODE_ERROR;
  }
  if (*slot &&
      ((*slot)->mode != mode ||
       (mode == VT_VIDEO_ZMBV && ((*slot)->context->width != (int)width ||
                                  (*slot)->context->height != (int)height)))) {
    vt_predictive_close(slot);
  }
  if (!*slot) {
    *slot = open_video_codec(video_decoder(mode), mode, width, height, 0, 0);
  }
  vt_predictive *codec = *slot;
  if (!codec || av_new_packet(codec->packet, (int)size) < 0) {
    return VT_DECODE_ERROR;
  }
  memcpy(codec->packet->data, bytes, size);
  int result = avcodec_send_packet(codec->context, codec->packet);
  av_packet_unref(codec->packet);
  if (result < 0) {
    avcodec_flush_buffers(codec->context);
    return VT_DECODE_ERROR;
  }
  AVFrame *picture = codec->frame;
  int recv = avcodec_receive_frame(codec->context, picture);
  if (recv == AVERROR(EAGAIN)) {
    return VT_DECODE_BUFFERED;
  }
  if (recv < 0 || picture->width != (int)width ||
      picture->height != (int)height ||
      (picture->flags & AV_FRAME_FLAG_CORRUPT)) {
    avcodec_flush_buffers(codec->context);
    return VT_DECODE_ERROR;
  }
  bool decoded = false;
  if (mode == VT_VIDEO_ZMBV) {
    if (picture->format == AV_PIX_FMT_BGR0) {
      for (uint32_t y = 0; y < height; y++) {
        const uint8_t *row =
            picture->data[0] + (ptrdiff_t)y * picture->linesize[0];
        for (uint32_t x = 0; x < width; x++, row += 4) {
          pixels[y * width + x] = (uint16_t)(((unsigned)(row[2] >> 3) << 11) |
                                             ((unsigned)(row[1] >> 2) << 5) |
                                             (unsigned)(row[0] >> 3));
        }
      }
      decoded = true;
    }
  } else {
    codec->scale = sws_getCachedContext(
        codec->scale, picture->width, picture->height, picture->format,
        picture->width, picture->height, AV_PIX_FMT_RGB565,
        SWS_BILINEAR | SWS_ACCURATE_RND, NULL, NULL, NULL);
    uint8_t *target[4] = {(uint8_t *)pixels};
    int stride[4] = {(int)(width * 2)};
    decoded = codec->scale &&
              sws_scale(codec->scale, (const uint8_t *const *)picture->data,
                        picture->linesize, 0, (int)height, target,
                        stride) == (int)height;
  }
  /* drain any trailing frames from multi-frame access units */
  while (avcodec_receive_frame(codec->context, picture) == 0) {
    av_frame_unref(picture);
  }
  return decoded ? VT_DECODE_OK : VT_DECODE_ERROR;
}

bool vt_predictive_decode(vt_predictive **slot, vt_video_codec mode,
                          uint32_t width, uint32_t height, const uint8_t *bytes,
                          size_t size, uint16_t *pixels) {
  return vt_predictive_decode_ex(slot, mode, width, height, bytes, size,
                                 pixels) == VT_DECODE_OK;
}

static void copy_plane(uint8_t *dst, const uint8_t *src, int src_stride,
                       uint32_t width, uint32_t height) {
  for (uint32_t y = 0; y < height; y++) {
    memcpy(dst + (size_t)y * width, src + (ptrdiff_t)y * src_stride, width);
  }
}

vt_decode_result vt_predictive_decode_yuv_ex(vt_predictive **slot,
                                             vt_video_codec mode,
                                             uint32_t width, uint32_t height,
                                             const uint8_t *bytes, size_t size,
                                             uint8_t *yuv, size_t yuv_cap) {
  if (!slot || (mode != VT_VIDEO_H264 && mode != VT_VIDEO_HEVC) || !bytes ||
      !yuv || !size || size > INT_MAX ||
      !vt_predictive_dimensions_supported(mode, width, height)) {
    return VT_DECODE_ERROR;
  }
  size_t y_size = (size_t)width * height;
  size_t uv_size = (size_t)(width / 2) * (height / 2);
  if (yuv_cap < y_size + 2 * uv_size) {
    return VT_DECODE_ERROR;
  }
  if (*slot && (*slot)->mode != mode) {
    vt_predictive_close(slot);
  }
  if (!*slot) {
    *slot = open_video_codec(video_decoder(mode), mode, width, height, 0, 0);
  }
  vt_predictive *codec = *slot;
  if (!codec || av_new_packet(codec->packet, (int)size) < 0) {
    return VT_DECODE_ERROR;
  }
  memcpy(codec->packet->data, bytes, size);
  int result = avcodec_send_packet(codec->context, codec->packet);
  av_packet_unref(codec->packet);
  if (result < 0) {
    avcodec_flush_buffers(codec->context);
    return VT_DECODE_ERROR;
  }
  AVFrame *picture = codec->frame;
  int recv = avcodec_receive_frame(codec->context, picture);
  if (recv == AVERROR(EAGAIN)) {
    return VT_DECODE_BUFFERED;
  }
  if (recv < 0 || picture->width != (int)width ||
      picture->height != (int)height ||
      (picture->flags & AV_FRAME_FLAG_CORRUPT)) {
    avcodec_flush_buffers(codec->context);
    return VT_DECODE_ERROR;
  }
  uint8_t *dst_y = yuv;
  uint8_t *dst_u = dst_y + y_size;
  uint8_t *dst_v = dst_u + uv_size;
  bool decoded = false;
  if (picture->format == AV_PIX_FMT_YUV420P ||
      picture->format == AV_PIX_FMT_YUVJ420P) {
    copy_plane(dst_y, picture->data[0], picture->linesize[0], width, height);
    copy_plane(dst_u, picture->data[1], picture->linesize[1], width / 2,
               height / 2);
    copy_plane(dst_v, picture->data[2], picture->linesize[2], width / 2,
               height / 2);
    decoded = true;
  } else {
    codec->scale = sws_getCachedContext(
        codec->scale, picture->width, picture->height, picture->format,
        picture->width, picture->height, AV_PIX_FMT_YUV420P,
        SWS_BILINEAR | SWS_ACCURATE_RND, NULL, NULL, NULL);
    uint8_t *target[4] = {dst_y, dst_u, dst_v, NULL};
    int stride[4] = {(int)width, (int)(width / 2), (int)(width / 2), 0};
    decoded = codec->scale &&
              sws_scale(codec->scale, (const uint8_t *const *)picture->data,
                        picture->linesize, 0, (int)height, target,
                        stride) == (int)height;
  }
  while (avcodec_receive_frame(codec->context, picture) == 0) {
    av_frame_unref(picture);
  }
  return decoded ? VT_DECODE_OK : VT_DECODE_ERROR;
}

bool vt_predictive_decode_yuv(vt_predictive **slot, vt_video_codec mode,
                              uint32_t width, uint32_t height,
                              const uint8_t *bytes, size_t size, uint8_t *yuv,
                              size_t yuv_cap) {
  return vt_predictive_decode_yuv_ex(slot, mode, width, height, bytes, size,
                                     yuv, yuv_cap) == VT_DECODE_OK;
}

struct vt_opus {
  OpusEncoder *encoder;
  OpusDecoder *decoder;
  SwrContext *resample;
  uint64_t next_input, next_output;
  unsigned rate;
  size_t pending;
  int16_t samples[VT_OPUS_SAMPLES * 2];
};

void vt_opus_close(vt_opus **slot) {
  if (!slot) {
    return;
  }
  vt_opus *codec = *slot;
  if (codec) {
    if (codec->encoder) {
      opus_encoder_destroy(codec->encoder);
    }
    if (codec->decoder) {
      opus_decoder_destroy(codec->decoder);
    }
    swr_free(&codec->resample);
    free(codec);
    *slot = NULL;
  }
}

static vt_opus *open_opus_encoder(unsigned rate, uint64_t first_sample) {
  if (rate < 8000 || rate > 192000) {
    return NULL;
  }
  vt_opus *codec = calloc(1, sizeof(*codec));
  if (!codec) {
    return NULL;
  }
  AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
  codec->encoder = opus_encoder_create(
      VT_OPUS_RATE, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, NULL);
  if (!codec->encoder ||
      opus_encoder_ctl(codec->encoder, OPUS_SET_BITRATE(64000)) != OPUS_OK ||
      opus_encoder_ctl(codec->encoder, OPUS_SET_COMPLEXITY(4)) != OPUS_OK ||
      opus_encoder_ctl(codec->encoder, OPUS_SET_VBR_CONSTRAINT(1)) != OPUS_OK ||
      swr_alloc_set_opts2(&codec->resample, &stereo, AV_SAMPLE_FMT_S16,
                          VT_OPUS_RATE, &stereo, AV_SAMPLE_FMT_S16, (int)rate,
                          0, NULL) < 0 ||
      swr_init(codec->resample) < 0) {
    vt_opus_close(&codec);
    return NULL;
  }
  codec->rate = rate;
  codec->next_output = (first_sample / rate) * VT_OPUS_RATE +
                       (first_sample % rate) * VT_OPUS_RATE / rate;
  return codec;
}

bool vt_opus_encode(vt_opus **slot, unsigned rate, const vt_audio *audio,
                    vt_opus_packet send, void *context) {
  if (!slot || !audio || !audio->samples || !send ||
      audio->frame_count > (size_t)INT_MAX) {
    return false;
  }
  if (*slot && (!(*slot)->encoder || (*slot)->rate != rate ||
                (*slot)->next_input != audio->first_sample)) {
    vt_opus_close(slot);
  }
  if (!*slot) {
    *slot = open_opus_encoder(rate, audio->first_sample);
  }
  vt_opus *codec = *slot;
  if (!codec) {
    return false;
  }
  codec->next_input = audio->first_sample + audio->frame_count;
  const uint8_t *source[] = {(const uint8_t *)audio->samples};
  int input_count = (int)audio->frame_count;
  for (;;) {
    int capacity = VT_OPUS_SAMPLES - (int)codec->pending;
    uint8_t *target[] = {(uint8_t *)(codec->samples + codec->pending * 2)};
    /* a non-NULL input with zero samples drains available output without
     * flushing the filter */
    int count =
        swr_convert(codec->resample, target, capacity, source, input_count);
    if (count < 0) {
      codec->pending = 0;
      return false;
    }
    input_count = 0;
    codec->pending += (size_t)count;
    if (codec->pending < VT_OPUS_SAMPLES) {
      return true;
    }
    uint8_t bytes[VT_OPUS_PACKET_MAX];
    int size = opus_encode(codec->encoder, codec->samples, VT_OPUS_SAMPLES,
                           bytes, sizeof(bytes));
    codec->pending = 0;
    if (size <= 0 || !send(context, codec->next_output, bytes, (size_t)size)) {
      return false;
    }
    codec->next_output += VT_OPUS_SAMPLES;
  }
}

bool vt_opus_decode(vt_opus **slot, const uint8_t *bytes, size_t length,
                    int16_t *pcm) {
  if (!slot || !pcm || length > VT_OPUS_PACKET_MAX || (!bytes && length != 0)) {
    return false;
  }
  if (*slot && !(*slot)->decoder) {
    vt_opus_close(slot);
  }
  if (!*slot) {
    vt_opus *codec = calloc(1, sizeof(*codec));
    if (!codec) {
      return false;
    }
    codec->decoder = opus_decoder_create(VT_OPUS_RATE, 2, NULL);
    if (!codec->decoder) {
      free(codec);
      return false;
    }
    *slot = codec;
  }
  return opus_decode((*slot)->decoder, bytes, (opus_int32)length, pcm,
                     VT_OPUS_SAMPLES, 0) == VT_OPUS_SAMPLES;
}
#else
bool vt_predictive_available(vt_video_codec mode) {
  (void)mode;
  return false;
}

bool vt_predictive_can_decode(vt_video_codec mode) {
  (void)mode;
  return false;
}

void vt_predictive_close(vt_predictive **codec) { (void)codec; }

size_t vt_predictive_encode(vt_predictive **codec, vt_video_codec mode,
                            const vt_video *frame, unsigned fps,
                            unsigned bitrate_kbps, bool force_key,
                            uint8_t *bytes, size_t capacity, bool *key) {
  (void)codec;
  (void)frame;
  (void)fps;
  (void)mode;
  (void)bitrate_kbps;
  (void)force_key;
  (void)bytes;
  (void)capacity;
  (void)key;
  return 0;
}

vt_decode_result vt_predictive_decode_ex(vt_predictive **codec,
                                         vt_video_codec mode, uint32_t width,
                                         uint32_t height, const uint8_t *bytes,
                                         size_t size, uint16_t *pixels) {
  (void)codec;
  (void)mode;
  (void)width;
  (void)height;
  (void)bytes;
  (void)size;
  (void)pixels;
  return VT_DECODE_ERROR;
}

bool vt_predictive_decode(vt_predictive **codec, vt_video_codec mode,
                          uint32_t width, uint32_t height, const uint8_t *bytes,
                          size_t size, uint16_t *pixels) {
  return vt_predictive_decode_ex(codec, mode, width, height, bytes, size,
                                 pixels) == VT_DECODE_OK;
}

vt_decode_result vt_predictive_decode_yuv_ex(vt_predictive **codec,
                                             vt_video_codec mode,
                                             uint32_t width, uint32_t height,
                                             const uint8_t *bytes, size_t size,
                                             uint8_t *yuv, size_t yuv_cap) {
  (void)codec;
  (void)mode;
  (void)width;
  (void)height;
  (void)bytes;
  (void)size;
  (void)yuv;
  (void)yuv_cap;
  return VT_DECODE_ERROR;
}

bool vt_predictive_decode_yuv(vt_predictive **codec, vt_video_codec mode,
                              uint32_t width, uint32_t height,
                              const uint8_t *bytes, size_t size, uint8_t *yuv,
                              size_t yuv_cap) {
  return vt_predictive_decode_yuv_ex(codec, mode, width, height, bytes, size,
                                     yuv, yuv_cap) == VT_DECODE_OK;
}

void vt_opus_close(vt_opus **codec) { (void)codec; }

bool vt_opus_encode(vt_opus **codec, unsigned rate, const vt_audio *audio,
                    vt_opus_packet send, void *context) {
  (void)codec;
  (void)rate;
  (void)audio;
  (void)send;
  (void)context;
  return false;
}

bool vt_opus_decode(vt_opus **codec, const uint8_t *bytes, size_t length,
                    int16_t *pcm) {
  (void)codec;
  (void)bytes;
  (void)length;
  (void)pcm;
  return false;
}
#endif
