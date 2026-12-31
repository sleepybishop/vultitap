#define _POSIX_C_SOURCE 200809L

#include "client/media_capture.h"

#include <SDL3/SDL.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef VT_WITH_CODECS
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#endif

#if defined(__linux__) && defined(VT_WITH_PIPEWIRE)
#include <pipewire/pipewire.h>
#include <pthread.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#endif

struct vt_media_capture {
  SDL_Camera *camera;
  SDL_CameraSpec cam_spec;
  bool cam_subsys_init;
  bool cam_sdl_paused;
  _Atomic bool cam_paused;
  _Atomic unsigned cam_fps;
  uint32_t cam_req_w;
  uint32_t cam_req_h;
  unsigned cam_req_fps;
  char cam_req_driver[32];
  uint32_t yuv_w;
  uint32_t yuv_h;
  uint8_t *i420;
  size_t i420_cap;
  uint64_t cam_frame_idx;
#ifdef VT_WITH_CODECS
  AVCodecContext *mjpeg_ctx;
  AVFrame *mjpeg_frame;
  AVPacket *mjpeg_pkt;
  struct SwsContext *sws;
  int sws_src_fmt;
  int sws_src_w;
  int sws_src_h;
  int sws_src_range;
#endif
  SDL_AudioStream *mic_stream;
  uint32_t mic_rate;
  bool mic_paused;
#if defined(__linux__) && defined(VT_WITH_PIPEWIRE)
  struct pw_thread_loop *pw_loop;
  struct pw_context *pw_ctx;
  struct pw_core *pw_core;
  struct pw_stream *pw_stream;
  struct spa_hook pw_stream_listener;
  bool pw_active;
  bool pw_streaming;
  bool pw_format_ready;
  bool pw_failed;
  bool pw_is_mjpg;
  enum spa_video_format pw_raw_fmt;
  uint32_t pw_w;
  uint32_t pw_h;
  unsigned pw_want_fps;
  pthread_mutex_t pw_lock;
  bool pw_lock_init;
  uint8_t *pw_work;
  size_t pw_work_cap;
  uint8_t *pw_staging;
  size_t pw_staging_cap;
  uint32_t pw_staging_w;
  uint32_t pw_staging_h;
  uint64_t pw_staging_pts_ns;
  bool pw_frame_ready;
#endif
};

static bool is_supported_raw_fmt(SDL_PixelFormat fmt) {
  switch (fmt) {
  case SDL_PIXELFORMAT_IYUV:
  case SDL_PIXELFORMAT_NV12:
  case SDL_PIXELFORMAT_NV21:
  case SDL_PIXELFORMAT_YUY2:
  case SDL_PIXELFORMAT_UYVY:
  case SDL_PIXELFORMAT_RGBA32:
  case SDL_PIXELFORMAT_BGRA32:
  case SDL_PIXELFORMAT_ARGB32:
  case SDL_PIXELFORMAT_ABGR32:
  case SDL_PIXELFORMAT_XRGB8888:
  case SDL_PIXELFORMAT_XBGR8888:
  case SDL_PIXELFORMAT_RGBX8888:
  case SDL_PIXELFORMAT_BGRX8888:
  case SDL_PIXELFORMAT_RGB24:
  case SDL_PIXELFORMAT_BGR24:
    return true;
  default:
    return false;
  }
}

#ifdef VT_WITH_CODECS
static enum AVPixelFormat sdl_to_av_pixfmt(SDL_PixelFormat fmt) {
  switch (fmt) {
  case SDL_PIXELFORMAT_IYUV:
    return AV_PIX_FMT_YUV420P;
  case SDL_PIXELFORMAT_NV12:
    return AV_PIX_FMT_NV12;
  case SDL_PIXELFORMAT_NV21:
    return AV_PIX_FMT_NV21;
  case SDL_PIXELFORMAT_YUY2:
    return AV_PIX_FMT_YUYV422;
  case SDL_PIXELFORMAT_UYVY:
    return AV_PIX_FMT_UYVY422;
  case SDL_PIXELFORMAT_RGBA32:
    return AV_PIX_FMT_RGBA;
  case SDL_PIXELFORMAT_BGRA32:
    return AV_PIX_FMT_BGRA;
  case SDL_PIXELFORMAT_ARGB32:
    return AV_PIX_FMT_ARGB;
  case SDL_PIXELFORMAT_ABGR32:
    return AV_PIX_FMT_ABGR;
  case SDL_PIXELFORMAT_XRGB8888:
    return AV_PIX_FMT_BGR0;
  case SDL_PIXELFORMAT_XBGR8888:
    return AV_PIX_FMT_RGB0;
  case SDL_PIXELFORMAT_RGBX8888:
    return AV_PIX_FMT_0BGR;
  case SDL_PIXELFORMAT_BGRX8888:
    return AV_PIX_FMT_0RGB;
  case SDL_PIXELFORMAT_RGB24:
    return AV_PIX_FMT_RGB24;
  case SDL_PIXELFORMAT_BGR24:
    return AV_PIX_FMT_BGR24;
  default:
    return AV_PIX_FMT_NONE;
  }
}

static bool mjpeg_decoder_available(void) {
  return avcodec_find_decoder(AV_CODEC_ID_MJPEG) != NULL;
}

static bool ensure_mjpeg_decoder(vt_media_capture *cap) {
  if (cap->mjpeg_ctx) {
    return true;
  }
  const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
  if (!codec) {
    return false;
  }
  cap->mjpeg_ctx = avcodec_alloc_context3(codec);
  cap->mjpeg_frame = av_frame_alloc();
  cap->mjpeg_pkt = av_packet_alloc();
  if (!cap->mjpeg_ctx || !cap->mjpeg_frame || !cap->mjpeg_pkt) {
    av_packet_free(&cap->mjpeg_pkt);
    av_frame_free(&cap->mjpeg_frame);
    avcodec_free_context(&cap->mjpeg_ctx);
    return false;
  }
  cap->mjpeg_ctx->thread_count = 2;
  if (avcodec_open2(cap->mjpeg_ctx, codec, NULL) != 0) {
    av_packet_free(&cap->mjpeg_pkt);
    av_frame_free(&cap->mjpeg_frame);
    avcodec_free_context(&cap->mjpeg_ctx);
    return false;
  }
  return true;
}
#endif

static bool ensure_i420_target(uint8_t **buf, size_t *cap_bytes, uint32_t w,
                               uint32_t h) {
  size_t need = (size_t)w * h * 3u / 2u;
  if (need > *cap_bytes) {
    uint8_t *grown = realloc(*buf, need);
    if (!grown) {
      return false;
    }
    *buf = grown;
    *cap_bytes = need;
  }
  return true;
}

static void copy_i420_planes(uint8_t *dst, uint32_t w, uint32_t h,
                             const uint8_t *sy, size_t sy_stride,
                             const uint8_t *su, size_t su_stride,
                             const uint8_t *sv, size_t sv_stride) {
  size_t y_size = (size_t)w * h;
  size_t cw = w / 2u;
  size_t ch = h / 2u;
  size_t uv_size = cw * ch;
  uint8_t *dst_y = dst;
  uint8_t *dst_u = dst_y + y_size;
  uint8_t *dst_v = dst_u + uv_size;
  for (uint32_t y = 0; y < h; y++) {
    memcpy(dst_y + (size_t)y * w, sy + (size_t)y * sy_stride, w);
  }
  for (uint32_t y = 0; y < ch; y++) {
    memcpy(dst_u + (size_t)y * cw, su + (size_t)y * su_stride, cw);
    memcpy(dst_v + (size_t)y * cw, sv + (size_t)y * sv_stride, cw);
  }
}

static void copy_semiplanar_to_i420(uint8_t *dst, uint32_t w, uint32_t h,
                                    const uint8_t *sy, size_t sy_stride,
                                    const uint8_t *suv, size_t suv_stride,
                                    bool swap_uv) {
  size_t y_size = (size_t)w * h;
  size_t cw = w / 2u;
  size_t ch = h / 2u;
  size_t uv_size = cw * ch;
  uint8_t *dst_y = dst;
  uint8_t *dst_u = dst_y + y_size;
  uint8_t *dst_v = dst_u + uv_size;
  for (uint32_t y = 0; y < h; y++) {
    memcpy(dst_y + (size_t)y * w, sy + (size_t)y * sy_stride, w);
  }
  for (uint32_t y = 0; y < ch; y++) {
    const uint8_t *row = suv + (size_t)y * suv_stride;
    uint8_t *du = dst_u + (size_t)y * cw;
    uint8_t *dv = dst_v + (size_t)y * cw;
    for (size_t x = 0; x < cw; x++) {
      du[x] = row[2u * x + (swap_uv ? 1u : 0u)];
      dv[x] = row[2u * x + (swap_uv ? 0u : 1u)];
    }
  }
}

#ifdef VT_WITH_CODECS
static bool decode_mjpeg_to_i420(vt_media_capture *cap, const uint8_t *jpeg,
                                 size_t jpeg_size, uint8_t **dst_buf,
                                 size_t *dst_cap, uint32_t *out_w,
                                 uint32_t *out_h) {
  if (!jpeg || !jpeg_size || jpeg_size > (size_t)INT_MAX ||
      !ensure_mjpeg_decoder(cap) ||
      av_new_packet(cap->mjpeg_pkt, (int)jpeg_size) < 0) {
    return false;
  }
  memcpy(cap->mjpeg_pkt->data, jpeg, jpeg_size);
  int sres = avcodec_send_packet(cap->mjpeg_ctx, cap->mjpeg_pkt);
  av_packet_unref(cap->mjpeg_pkt);
  if (sres < 0 || avcodec_receive_frame(cap->mjpeg_ctx, cap->mjpeg_frame) < 0) {
    return false;
  }
  AVFrame *f = cap->mjpeg_frame;
  uint32_t dw = (uint32_t)f->width & ~1u;
  uint32_t dh = (uint32_t)f->height & ~1u;
  if (!dw || !dh || !ensure_i420_target(dst_buf, dst_cap, dw, dh)) {
    av_frame_unref(f);
    return false;
  }
  enum AVPixelFormat src_fmt = (enum AVPixelFormat)f->format;
  int src_range =
      (f->color_range == AVCOL_RANGE_JPEG || src_fmt == AV_PIX_FMT_YUVJ420P ||
       src_fmt == AV_PIX_FMT_YUVJ422P || src_fmt == AV_PIX_FMT_YUVJ444P)
          ? 1
          : 0;
  if (src_fmt == AV_PIX_FMT_YUVJ420P) {
    src_fmt = AV_PIX_FMT_YUV420P;
  } else if (src_fmt == AV_PIX_FMT_YUVJ422P) {
    src_fmt = AV_PIX_FMT_YUV422P;
  } else if (src_fmt == AV_PIX_FMT_YUVJ444P) {
    src_fmt = AV_PIX_FMT_YUV444P;
  }
  struct SwsContext *prev = cap->sws;
  cap->sws = sws_getCachedContext(
      cap->sws, f->width, f->height, src_fmt, (int)dw, (int)dh,
      AV_PIX_FMT_YUV420P, SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND,
      NULL, NULL, NULL);
  if (cap->sws && (cap->sws != prev || cap->sws_src_fmt != (int)src_fmt ||
                   cap->sws_src_w != f->width || cap->sws_src_h != f->height ||
                   cap->sws_src_range != src_range)) {
    int dst_cs =
        (size_t)dw * dh >= 1280u * 720u ? SWS_CS_ITU709 : SWS_CS_ITU601;
    const int *src_coeffs = sws_getCoefficients(SWS_CS_ITU601);
    const int *dst_coeffs = sws_getCoefficients(dst_cs);
    (void)sws_setColorspaceDetails(cap->sws, src_coeffs, src_range, dst_coeffs,
                                   0, 0, 1 << 16, 1 << 16);
    cap->sws_src_fmt = (int)src_fmt;
    cap->sws_src_w = f->width;
    cap->sws_src_h = f->height;
    cap->sws_src_range = src_range;
  }
  size_t y_size = (size_t)dw * dh;
  size_t uv_size = (size_t)(dw / 2u) * (dh / 2u);
  uint8_t *dst[4] = {*dst_buf, *dst_buf + y_size, *dst_buf + y_size + uv_size,
                     NULL};
  int dst_stride[4] = {(int)dw, (int)(dw / 2u), (int)(dw / 2u), 0};
  bool ok = cap->sws &&
            sws_scale(cap->sws, (const uint8_t *const *)f->data, f->linesize, 0,
                      f->height, dst, dst_stride) == (int)dh;
  av_frame_unref(f);
  if (ok) {
    *out_w = dw;
    *out_h = dh;
  }
  return ok;
}

static bool sws_packed_to_i420(vt_media_capture *cap,
                               enum AVPixelFormat src_fmt, const uint8_t *data,
                               int pitch, uint32_t w, uint32_t h,
                               uint8_t *dst_i420) {
  if (src_fmt == AV_PIX_FMT_NONE || !data || pitch <= 0) {
    return false;
  }
  int src_range =
      (src_fmt == AV_PIX_FMT_YUYV422 || src_fmt == AV_PIX_FMT_UYVY422) ? 0 : 1;
  struct SwsContext *prev = cap->sws;
  cap->sws = sws_getCachedContext(
      cap->sws, (int)w, (int)h, src_fmt, (int)w, (int)h, AV_PIX_FMT_YUV420P,
      SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND, NULL, NULL, NULL);
  if (cap->sws && (cap->sws != prev || cap->sws_src_fmt != (int)src_fmt ||
                   cap->sws_src_w != (int)w || cap->sws_src_h != (int)h ||
                   cap->sws_src_range != src_range)) {
    int cs = (size_t)w * h >= 1280u * 720u ? SWS_CS_ITU709 : SWS_CS_ITU601;
    const int *coeffs = sws_getCoefficients(cs);
    (void)sws_setColorspaceDetails(cap->sws, coeffs, src_range, coeffs, 0, 0,
                                   1 << 16, 1 << 16);
    cap->sws_src_fmt = (int)src_fmt;
    cap->sws_src_w = (int)w;
    cap->sws_src_h = (int)h;
    cap->sws_src_range = src_range;
  }
  size_t y_size = (size_t)w * h;
  size_t cw = w / 2u;
  size_t uv_size = cw * (h / 2u);
  const uint8_t *src[4] = {data, NULL, NULL, NULL};
  int src_stride[4] = {pitch, 0, 0, 0};
  uint8_t *dst[4] = {dst_i420, dst_i420 + y_size, dst_i420 + y_size + uv_size,
                     NULL};
  int dst_stride[4] = {(int)w, (int)cw, (int)cw, 0};
  return cap->sws && sws_scale(cap->sws, src, src_stride, 0, (int)h, dst,
                               dst_stride) == (int)h;
}
#endif

#if defined(__linux__) && defined(VT_WITH_PIPEWIRE)
static bool pw_inited = false;

static void close_pipewire_camera(vt_media_capture *cap) {
  if (!cap->pw_loop) {
    return;
  }
  pw_thread_loop_lock(cap->pw_loop);
  if (cap->pw_stream) {
    spa_hook_remove(&cap->pw_stream_listener);
    pw_stream_disconnect(cap->pw_stream);
    pw_stream_destroy(cap->pw_stream);
    cap->pw_stream = NULL;
  }
  if (cap->pw_core) {
    pw_core_disconnect(cap->pw_core);
    cap->pw_core = NULL;
  }
  if (cap->pw_ctx) {
    pw_context_destroy(cap->pw_ctx);
    cap->pw_ctx = NULL;
  }
  pw_thread_loop_unlock(cap->pw_loop);
  pw_thread_loop_stop(cap->pw_loop);
  pw_thread_loop_destroy(cap->pw_loop);
  cap->pw_loop = NULL;
  cap->pw_active = false;
  cap->pw_streaming = false;
  cap->pw_format_ready = false;
  cap->pw_failed = false;
  cap->pw_is_mjpg = false;
  cap->pw_raw_fmt = SPA_VIDEO_FORMAT_UNKNOWN;
  cap->pw_w = cap->pw_h = 0;
  free(cap->pw_work);
  cap->pw_work = NULL;
  cap->pw_work_cap = 0;
  free(cap->pw_staging);
  cap->pw_staging = NULL;
  cap->pw_staging_cap = 0;
  cap->pw_staging_w = cap->pw_staging_h = 0;
  cap->pw_staging_pts_ns = 0;
  cap->pw_frame_ready = false;
}

#ifdef VT_WITH_CODECS
static enum AVPixelFormat spa_to_av_pixfmt(enum spa_video_format fmt,
                                           size_t *out_bpp) {
  switch (fmt) {
  case SPA_VIDEO_FORMAT_YUY2:
    *out_bpp = 2;
    return AV_PIX_FMT_YUYV422;
  case SPA_VIDEO_FORMAT_UYVY:
    *out_bpp = 2;
    return AV_PIX_FMT_UYVY422;
  case SPA_VIDEO_FORMAT_RGBA:
    *out_bpp = 4;
    return AV_PIX_FMT_RGBA;
  case SPA_VIDEO_FORMAT_BGRA:
    *out_bpp = 4;
    return AV_PIX_FMT_BGRA;
  case SPA_VIDEO_FORMAT_RGBx:
    *out_bpp = 4;
    return AV_PIX_FMT_RGB0;
  case SPA_VIDEO_FORMAT_BGRx:
    *out_bpp = 4;
    return AV_PIX_FMT_BGR0;
  case SPA_VIDEO_FORMAT_ARGB:
    *out_bpp = 4;
    return AV_PIX_FMT_ARGB;
  case SPA_VIDEO_FORMAT_ABGR:
    *out_bpp = 4;
    return AV_PIX_FMT_ABGR;
  case SPA_VIDEO_FORMAT_xRGB:
    *out_bpp = 4;
    return AV_PIX_FMT_0RGB;
  case SPA_VIDEO_FORMAT_xBGR:
    *out_bpp = 4;
    return AV_PIX_FMT_0BGR;
  case SPA_VIDEO_FORMAT_RGB:
    *out_bpp = 3;
    return AV_PIX_FMT_RGB24;
  case SPA_VIDEO_FORMAT_BGR:
    *out_bpp = 3;
    return AV_PIX_FMT_BGR24;
  default:
    *out_bpp = 0;
    return AV_PIX_FMT_NONE;
  }
}
#endif

static const char *spa_video_fmt_name(enum spa_video_format fmt) {
  switch (fmt) {
  case SPA_VIDEO_FORMAT_I420:
    return "I420";
  case SPA_VIDEO_FORMAT_NV12:
    return "NV12";
  case SPA_VIDEO_FORMAT_NV21:
    return "NV21";
  case SPA_VIDEO_FORMAT_YUY2:
    return "YUY2";
  case SPA_VIDEO_FORMAT_UYVY:
    return "UYVY";
  case SPA_VIDEO_FORMAT_RGBA:
    return "RGBA";
  case SPA_VIDEO_FORMAT_BGRA:
    return "BGRA";
  case SPA_VIDEO_FORMAT_RGBx:
    return "RGBx";
  case SPA_VIDEO_FORMAT_BGRx:
    return "BGRx";
  case SPA_VIDEO_FORMAT_ARGB:
    return "ARGB";
  case SPA_VIDEO_FORMAT_ABGR:
    return "ABGR";
  case SPA_VIDEO_FORMAT_xRGB:
    return "xRGB";
  case SPA_VIDEO_FORMAT_xBGR:
    return "xBGR";
  case SPA_VIDEO_FORMAT_RGB:
    return "RGB";
  case SPA_VIDEO_FORMAT_BGR:
    return "BGR";
  default:
    return "unknown";
  }
}

typedef struct {
  struct pw_thread_loop *loop;
  int sync_seq;
  bool sync_done;
  bool has_video_source;
} pw_probe_state;

static void on_pw_registry_global(void *data, uint32_t id, uint32_t permissions,
                                  const char *type, uint32_t version,
                                  const struct spa_dict *props) {
  (void)id;
  (void)permissions;
  (void)version;
  pw_probe_state *st = data;
  if (!type || strcmp(type, PW_TYPE_INTERFACE_Node) != 0 || !props) {
    return;
  }
  const char *media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
  if (media_class && strncmp(media_class, "Video/Source", 12) == 0) {
    st->has_video_source = true;
  }
}

static const struct pw_registry_events pw_probe_registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = on_pw_registry_global,
};

static void on_pw_core_done(void *data, uint32_t id, int seq) {
  pw_probe_state *st = data;
  if (id == PW_ID_CORE && seq == st->sync_seq) {
    st->sync_done = true;
    pw_thread_loop_signal(st->loop, false);
  }
}

static const struct pw_core_events pw_probe_core_events = {
    PW_VERSION_CORE_EVENTS,
    .done = on_pw_core_done,
};

static void on_pw_state_changed(void *userdata, enum pw_stream_state old,
                                enum pw_stream_state state, const char *error) {
  (void)old;
  (void)error;
  vt_media_capture *cap = userdata;
  if (state == PW_STREAM_STATE_STREAMING) {
    cap->pw_streaming = true;
    pw_thread_loop_signal(cap->pw_loop, false);
  } else if (state == PW_STREAM_STATE_ERROR) {
    cap->pw_streaming = false;
    cap->pw_failed = true;
    pw_thread_loop_signal(cap->pw_loop, false);
  } else if (state == PW_STREAM_STATE_UNCONNECTED) {
    cap->pw_streaming = false;
  }
}

static void on_pw_param_changed(void *userdata, uint32_t id,
                                const struct spa_pod *param) {
  vt_media_capture *cap = userdata;
  if (id != SPA_PARAM_Format) {
    return;
  }
  if (!param) {
    cap->pw_format_ready = false;
    return;
  }
  uint32_t media_type = 0, media_subtype = 0;
  if (spa_format_parse(param, &media_type, &media_subtype) < 0 ||
      media_type != SPA_MEDIA_TYPE_video) {
    return;
  }
  uint32_t w = 0, h = 0;
  struct spa_fraction fr = {0, 0};
  if (media_subtype == SPA_MEDIA_SUBTYPE_raw) {
    struct spa_video_info_raw raw = {0};
    if (spa_format_video_raw_parse(param, &raw) < 0) {
      return;
    }
    cap->pw_is_mjpg = false;
    cap->pw_raw_fmt = raw.format;
    w = raw.size.width;
    h = raw.size.height;
    fr = raw.framerate;
  } else if (media_subtype == SPA_MEDIA_SUBTYPE_mjpg) {
    struct spa_video_info_mjpg mjpg = {0};
    if (spa_format_video_mjpg_parse(param, &mjpg) < 0) {
      return;
    }
    cap->pw_is_mjpg = true;
    cap->pw_raw_fmt = SPA_VIDEO_FORMAT_UNKNOWN;
    w = mjpg.size.width;
    h = mjpg.size.height;
    fr = mjpg.framerate;
  } else {
    return;
  }
  if (w < 2u || h < 2u || w > VT_VIDEO_MAX_WIDTH || h > VT_VIDEO_MAX_HEIGHT) {
    return;
  }
  cap->pw_w = w & ~1u;
  cap->pw_h = h & ~1u;
  unsigned fps = fr.denom > 0 ? (unsigned)((fr.num + fr.denom / 2u) / fr.denom)
                              : cap->pw_want_fps;
  if (fps < 15u || fps > 60u) {
    fps = cap->pw_want_fps ? cap->pw_want_fps : 30u;
  }
  cap->cam_fps = fps;

  uint8_t buf_pod[256];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf_pod, sizeof(buf_pod));
  const struct spa_pod *buf_params[1];
  buf_params[0] = spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
      SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
      SPA_PARAM_BUFFERS_dataType,
      SPA_POD_CHOICE_FLAGS_Int((1u << SPA_DATA_MemPtr) |
                               (1u << SPA_DATA_MemFd)));
  pw_stream_update_params(cap->pw_stream, buf_params, 1);

  cap->pw_format_ready = true;
  pw_thread_loop_signal(cap->pw_loop, false);
}

static bool spa_plane_bounds(const struct spa_data *d, const uint8_t **out_ptr,
                             size_t *out_size) {
  if (!d || !d->data || !d->chunk || !d->chunk->size ||
      (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) ||
      d->chunk->offset > d->maxsize ||
      d->chunk->size > d->maxsize - d->chunk->offset) {
    return false;
  }
  *out_ptr = (const uint8_t *)d->data + d->chunk->offset;
  *out_size = d->chunk->size;
  return true;
}

static bool convert_pw_buffer(vt_media_capture *cap, struct spa_buffer *buf,
                              uint32_t *out_w, uint32_t *out_h) {
  if (!buf || !buf->n_datas) {
    return false;
  }
  const uint8_t *p0 = NULL;
  size_t s0 = 0;
  if (!spa_plane_bounds(&buf->datas[0], &p0, &s0)) {
    return false;
  }
  struct spa_data *d0 = &buf->datas[0];
  uint32_t w = cap->pw_w;
  uint32_t h = cap->pw_h;
  if (w < 2u || h < 2u) {
    return false;
  }
#ifdef VT_WITH_CODECS
  if (cap->pw_is_mjpg) {
    return decode_mjpeg_to_i420(cap, p0, s0, &cap->pw_work, &cap->pw_work_cap,
                                out_w, out_h);
  }
#else
  if (cap->pw_is_mjpg) {
    return false;
  }
#endif
  if (!ensure_i420_target(&cap->pw_work, &cap->pw_work_cap, w, h)) {
    return false;
  }
  if (cap->pw_raw_fmt == SPA_VIDEO_FORMAT_I420) {
    if (buf->n_datas >= 3) {
      const uint8_t *p1 = NULL, *p2 = NULL;
      size_t s1 = 0, s2 = 0;
      if (!spa_plane_bounds(&buf->datas[1], &p1, &s1) ||
          !spa_plane_bounds(&buf->datas[2], &p2, &s2)) {
        return false;
      }
      size_t st0 =
          d0->chunk->stride > 0 ? (size_t)d0->chunk->stride : (size_t)w;
      size_t st1 = buf->datas[1].chunk->stride > 0
                       ? (size_t)buf->datas[1].chunk->stride
                       : (size_t)(w / 2u);
      size_t st2 = buf->datas[2].chunk->stride > 0
                       ? (size_t)buf->datas[2].chunk->stride
                       : (size_t)(w / 2u);
      if (st0 < w || st1 < w / 2u || st2 < w / 2u || st0 * h > s0 ||
          st1 * (h / 2u) > s1 || st2 * (h / 2u) > s2) {
        return false;
      }
      copy_i420_planes(cap->pw_work, w, h, p0, st0, p1, st1, p2, st2);
    } else {
      size_t st0 =
          d0->chunk->stride > 0 ? (size_t)d0->chunk->stride : (size_t)w;
      size_t st1 = st0 / 2u;
      if (st0 < w || st0 * h + 2u * st1 * (h / 2u) > s0) {
        return false;
      }
      const uint8_t *su = p0 + st0 * h;
      const uint8_t *sv = su + st1 * (h / 2u);
      copy_i420_planes(cap->pw_work, w, h, p0, st0, su, st1, sv, st1);
    }
    *out_w = w;
    *out_h = h;
    return true;
  }
  if (cap->pw_raw_fmt == SPA_VIDEO_FORMAT_NV12 ||
      cap->pw_raw_fmt == SPA_VIDEO_FORMAT_NV21) {
    bool swap_uv = cap->pw_raw_fmt == SPA_VIDEO_FORMAT_NV21;
    if (buf->n_datas >= 2) {
      const uint8_t *p1 = NULL;
      size_t s1 = 0;
      if (!spa_plane_bounds(&buf->datas[1], &p1, &s1)) {
        return false;
      }
      size_t st0 =
          d0->chunk->stride > 0 ? (size_t)d0->chunk->stride : (size_t)w;
      size_t st1 = buf->datas[1].chunk->stride > 0
                       ? (size_t)buf->datas[1].chunk->stride
                       : (size_t)w;
      if (st0 < w || st1 < w || st0 * h > s0 || st1 * (h / 2u) > s1) {
        return false;
      }
      copy_semiplanar_to_i420(cap->pw_work, w, h, p0, st0, p1, st1, swap_uv);
    } else {
      size_t st0 =
          d0->chunk->stride > 0 ? (size_t)d0->chunk->stride : (size_t)w;
      if (st0 < w || st0 * h + st0 * (h / 2u) > s0) {
        return false;
      }
      copy_semiplanar_to_i420(cap->pw_work, w, h, p0, st0, p0 + st0 * h, st0,
                              swap_uv);
    }
    *out_w = w;
    *out_h = h;
    return true;
  }
#ifdef VT_WITH_CODECS
  size_t bpp = 0;
  enum AVPixelFormat av_fmt = spa_to_av_pixfmt(cap->pw_raw_fmt, &bpp);
  if (av_fmt == AV_PIX_FMT_NONE || !bpp) {
    return false;
  }
  size_t stride =
      d0->chunk->stride > 0 ? (size_t)d0->chunk->stride : (size_t)w * bpp;
  if (stride < (size_t)w * bpp || stride * h > s0) {
    return false;
  }
  if (!sws_packed_to_i420(cap, av_fmt, p0, (int)stride, w, h, cap->pw_work)) {
    return false;
  }
  *out_w = w;
  *out_h = h;
  return true;
#else
  return false;
#endif
}

static void on_pw_process(void *userdata) {
  vt_media_capture *cap = userdata;
  if (!cap->pw_stream || !cap->pw_format_ready) {
    return;
  }
  /* drain to newest buffer to keep capture latency minimal */
  struct pw_buffer *latest = NULL;
  for (;;) {
    struct pw_buffer *next = pw_stream_dequeue_buffer(cap->pw_stream);
    if (!next) {
      break;
    }
    if (latest) {
      pw_stream_queue_buffer(cap->pw_stream, latest);
    }
    latest = next;
  }
  if (!latest) {
    return;
  }
  if (cap->cam_paused) {
    pw_stream_queue_buffer(cap->pw_stream, latest);
    return;
  }
  uint32_t out_w = 0, out_h = 0;
  bool ok = convert_pw_buffer(cap, latest->buffer, &out_w, &out_h);
  pw_stream_queue_buffer(cap->pw_stream, latest);
  if (!ok || cap->cam_paused) {
    return;
  }
  uint64_t pts_ns = (uint64_t)SDL_GetTicksNS();
  pthread_mutex_lock(&cap->pw_lock);
  uint8_t *tmp_buf = cap->pw_staging;
  size_t tmp_cap = cap->pw_staging_cap;
  cap->pw_staging = cap->pw_work;
  cap->pw_staging_cap = cap->pw_work_cap;
  cap->pw_work = tmp_buf;
  cap->pw_work_cap = tmp_cap;
  cap->pw_staging_w = out_w;
  cap->pw_staging_h = out_h;
  cap->pw_staging_pts_ns = pts_ns;
  cap->pw_frame_ready = true;
  pthread_mutex_unlock(&cap->pw_lock);
}

static const struct pw_stream_events pw_cam_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_pw_state_changed,
    .param_changed = on_pw_param_changed,
    .process = on_pw_process,
};

static bool try_open_pipewire(vt_media_capture *cap, uint32_t max_w,
                              uint32_t max_h, unsigned want_fps) {
  if (!cap->pw_lock_init) {
    return false;
  }
  if (!pw_inited) {
    pw_init(NULL, NULL);
    pw_inited = true;
  }
  cap->pw_loop = pw_thread_loop_new("vultitap-cam", NULL);
  if (!cap->pw_loop) {
    return false;
  }
  if (pw_thread_loop_start(cap->pw_loop) < 0) {
    pw_thread_loop_destroy(cap->pw_loop);
    cap->pw_loop = NULL;
    return false;
  }
  pw_thread_loop_lock(cap->pw_loop);
  cap->pw_ctx = pw_context_new(pw_thread_loop_get_loop(cap->pw_loop), NULL, 0);
  if (!cap->pw_ctx) {
    pw_thread_loop_unlock(cap->pw_loop);
    close_pipewire_camera(cap);
    return false;
  }
  cap->pw_core = pw_context_connect(cap->pw_ctx, NULL, 0);
  if (!cap->pw_core) {
    pw_thread_loop_unlock(cap->pw_loop);
    close_pipewire_camera(cap);
    return false;
  }

  /* probe registry quickly so we fall back without delay when no camera exists
   */
  struct pw_registry *reg =
      pw_core_get_registry(cap->pw_core, PW_VERSION_REGISTRY, 0);
  if (!reg) {
    pw_thread_loop_unlock(cap->pw_loop);
    close_pipewire_camera(cap);
    return false;
  }
  pw_probe_state probe = {.loop = cap->pw_loop};
  struct spa_hook reg_listener = {0};
  struct spa_hook core_listener = {0};
  pw_registry_add_listener(reg, &reg_listener, &pw_probe_registry_events,
                           &probe);
  pw_core_add_listener(cap->pw_core, &core_listener, &pw_probe_core_events,
                       &probe);
  probe.sync_seq = pw_core_sync(cap->pw_core, PW_ID_CORE, 0);
  struct timespec probe_until;
  pw_thread_loop_get_time(cap->pw_loop, &probe_until, 500 * SPA_NSEC_PER_MSEC);
  while (!probe.sync_done) {
    if (pw_thread_loop_timed_wait_full(cap->pw_loop, &probe_until) != 0) {
      break;
    }
  }
  spa_hook_remove(&reg_listener);
  spa_hook_remove(&core_listener);
  pw_proxy_destroy((struct pw_proxy *)reg);
  if (!probe.has_video_source) {
    pw_thread_loop_unlock(cap->pw_loop);
    close_pipewire_camera(cap);
    return false;
  }

  cap->pw_want_fps = want_fps ? want_fps : 30u;
  struct pw_properties *props =
      pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY,
                        "Capture", PW_KEY_MEDIA_ROLE, "Camera", NULL);
  cap->pw_stream = pw_stream_new(cap->pw_core, "vultitap-camera", props);
  if (!cap->pw_stream) {
    pw_thread_loop_unlock(cap->pw_loop);
    close_pipewire_camera(cap);
    return false;
  }
  pw_stream_add_listener(cap->pw_stream, &cap->pw_stream_listener,
                         &pw_cam_stream_events, cap);

  uint8_t pod_buf[1024];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
  const struct spa_pod *params[2];
  uint32_t n_params = 0;

  struct spa_rectangle def_size = SPA_RECTANGLE(max_w, max_h);
  struct spa_rectangle min_size = SPA_RECTANGLE(160, 120);
  struct spa_rectangle max_size = SPA_RECTANGLE(max_w, max_h);
  struct spa_fraction def_fps = SPA_FRACTION(cap->pw_want_fps, 1);
  struct spa_fraction min_fps = SPA_FRACTION(15, 1);
  struct spa_fraction max_fps = SPA_FRACTION(60, 1);

#ifdef VT_WITH_CODECS
  params[n_params++] = spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
      SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
      SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
      SPA_POD_CHOICE_ENUM_Id(
          16, SPA_VIDEO_FORMAT_I420, SPA_VIDEO_FORMAT_I420,
          SPA_VIDEO_FORMAT_NV12, SPA_VIDEO_FORMAT_NV21, SPA_VIDEO_FORMAT_YUY2,
          SPA_VIDEO_FORMAT_UYVY, SPA_VIDEO_FORMAT_RGBA, SPA_VIDEO_FORMAT_BGRA,
          SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_ARGB,
          SPA_VIDEO_FORMAT_ABGR, SPA_VIDEO_FORMAT_xRGB, SPA_VIDEO_FORMAT_xBGR,
          SPA_VIDEO_FORMAT_RGB, SPA_VIDEO_FORMAT_BGR),
      SPA_FORMAT_VIDEO_size,
      SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size),
      SPA_FORMAT_VIDEO_framerate,
      SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps));
  if (mjpeg_decoder_available()) {
    params[n_params++] = spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
        SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
        SPA_POD_Id(SPA_MEDIA_SUBTYPE_mjpg), SPA_FORMAT_VIDEO_size,
        SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size),
        SPA_FORMAT_VIDEO_framerate,
        SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps));
  }
#else
  params[n_params++] = spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
      SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
      SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
      SPA_POD_CHOICE_ENUM_Id(4, SPA_VIDEO_FORMAT_I420, SPA_VIDEO_FORMAT_I420,
                             SPA_VIDEO_FORMAT_NV12, SPA_VIDEO_FORMAT_NV21),
      SPA_FORMAT_VIDEO_size,
      SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size),
      SPA_FORMAT_VIDEO_framerate,
      SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps));
#endif

  int rc =
      pw_stream_connect(cap->pw_stream, PW_DIRECTION_INPUT, PW_ID_ANY,
                        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
                        params, n_params);
  if (rc < 0) {
    pw_thread_loop_unlock(cap->pw_loop);
    close_pipewire_camera(cap);
    return false;
  }

  struct timespec conn_until;
  pw_thread_loop_get_time(cap->pw_loop, &conn_until, 2000 * SPA_NSEC_PER_MSEC);
  while ((!cap->pw_streaming || !cap->pw_format_ready) && !cap->pw_failed) {
    if (pw_thread_loop_timed_wait_full(cap->pw_loop, &conn_until) != 0) {
      break;
    }
  }
  bool ok = cap->pw_streaming && cap->pw_format_ready && !cap->pw_failed;
  uint32_t w = cap->pw_w;
  uint32_t h = cap->pw_h;
  unsigned fps = cap->cam_fps;
  bool is_mjpg = cap->pw_is_mjpg;
  enum spa_video_format raw_fmt = cap->pw_raw_fmt;
  pw_thread_loop_unlock(cap->pw_loop);
  if (!ok) {
    close_pipewire_camera(cap);
    return false;
  }
  cap->pw_active = true;
  fprintf(stderr, "Camera (pipewire): %ux%u @ %ufps (%s)\n", w, h, fps,
          is_mjpg ? "MJPG" : spa_video_fmt_name(raw_fmt));
  return true;
}
#endif

vt_media_capture *vt_media_capture_create(void) {
  vt_media_capture *cap = calloc(1, sizeof(*cap));
  if (!cap) {
    return NULL;
  }
#if defined(__linux__) && defined(VT_WITH_PIPEWIRE)
  if (pthread_mutex_init(&cap->pw_lock, NULL) != 0) {
    free(cap);
    return NULL;
  }
  cap->pw_lock_init = true;
#endif
  return cap;
}

void vt_media_capture_close_camera(vt_media_capture *cap) {
  if (!cap) {
    return;
  }
#if defined(__linux__) && defined(VT_WITH_PIPEWIRE)
  close_pipewire_camera(cap);
#endif
  if (cap->camera) {
    SDL_CloseCamera(cap->camera);
    cap->camera = NULL;
  }
  if (cap->cam_subsys_init) {
    SDL_QuitSubSystem(SDL_INIT_CAMERA);
    cap->cam_subsys_init = false;
  }
#ifdef VT_WITH_CODECS
  if (cap->sws) {
    sws_freeContext(cap->sws);
    cap->sws = NULL;
  }
  av_packet_free(&cap->mjpeg_pkt);
  av_frame_free(&cap->mjpeg_frame);
  avcodec_free_context(&cap->mjpeg_ctx);
  cap->sws_src_fmt = -1;
  cap->sws_src_w = cap->sws_src_h = 0;
  cap->sws_src_range = -1;
#endif
  free(cap->i420);
  cap->i420 = NULL;
  cap->i420_cap = 0;
  cap->yuv_w = cap->yuv_h = 0;
  cap->cam_fps = 0;
  cap->cam_paused = false;
  cap->cam_sdl_paused = false;
  cap->cam_spec = (SDL_CameraSpec){0};
}

void vt_media_capture_close_mic(vt_media_capture *cap) {
  if (!cap) {
    return;
  }
  if (cap->mic_stream) {
    SDL_DestroyAudioStream(cap->mic_stream);
    cap->mic_stream = NULL;
  }
  cap->mic_rate = 0;
}

void vt_media_capture_destroy(vt_media_capture *cap) {
  if (!cap) {
    return;
  }
  vt_media_capture_close_camera(cap);
  vt_media_capture_close_mic(cap);
#if defined(__linux__) && defined(VT_WITH_PIPEWIRE)
  if (cap->pw_lock_init) {
    pthread_mutex_destroy(&cap->pw_lock);
    cap->pw_lock_init = false;
  }
#endif
  free(cap);
}

static bool pick_camera_spec(SDL_CameraID id, uint32_t max_w, uint32_t max_h,
                             unsigned want_fps, SDL_CameraSpec *out_spec) {
  int count = 0;
  SDL_CameraSpec **specs = SDL_GetCameraSupportedFormats(id, &count);
  if (!specs || count <= 0) {
    SDL_free(specs);
    return false;
  }
#ifdef VT_WITH_CODECS
  bool allow_mjpeg = mjpeg_decoder_available();
#else
  bool allow_mjpeg = false;
#endif
  int64_t best_score = -1;
  SDL_CameraSpec best = {0};
  for (int i = 0; i < count; i++) {
    const SDL_CameraSpec *s = specs[i];
    if (!s || s->width < 160 || s->height < 120 || (s->width & 1) ||
        (s->height & 1) || (uint32_t)s->width > max_w ||
        (uint32_t)s->height > max_h) {
      continue;
    }
    bool raw = is_supported_raw_fmt(s->format);
    bool mjpg = allow_mjpeg && s->format == SDL_PIXELFORMAT_MJPG;
    if (!raw && !mjpg) {
      continue;
    }
    double fps = s->framerate_denominator > 0
                     ? (double)s->framerate_numerator / s->framerate_denominator
                     : 0.0;
    if (fps > 0.0 && fps < 15.0) {
      continue;
    }
    int64_t pixels = (int64_t)s->width * s->height;
    /* prefer higher resolution up to cap, then >= target fps, then raw over
     * MJPG */
    int64_t score = pixels * 100;
    if (fps >= (double)want_fps * 0.85 || fps == 0.0) {
      score += 50000;
    }
    if (raw) {
      score += 20000;
    }
    if (s->format == SDL_PIXELFORMAT_IYUV ||
        s->format == SDL_PIXELFORMAT_NV12) {
      score += 5000;
    }
    if (score > best_score) {
      best_score = score;
      best = *s;
    }
  }
  SDL_free(specs);
  if (best_score < 0) {
    return false;
  }
  *out_spec = best;
  return true;
}

static bool try_open_camera_driver(vt_media_capture *cap, const char *driver,
                                   uint32_t max_w, uint32_t max_h,
                                   unsigned want_fps) {
  if (driver && *driver) {
    SDL_SetHintWithPriority(SDL_HINT_CAMERA_DRIVER, driver, SDL_HINT_OVERRIDE);
  } else {
    SDL_ResetHint(SDL_HINT_CAMERA_DRIVER);
  }
  if (!SDL_InitSubSystem(SDL_INIT_CAMERA)) {
    fprintf(stderr, "Camera init (%s) failed: %s\n",
            driver && *driver ? driver : "default", SDL_GetError());
    return false;
  }
  cap->cam_subsys_init = true;
  const char *drv = SDL_GetCurrentCameraDriver();
  bool is_pw = drv && strcmp(drv, "pipewire") == 0;
  int count = 0;
  SDL_CameraID *cams = SDL_GetCameras(&count);
  if (is_pw && (!cams || count <= 0)) {
    /* PipeWire camera hotplug populates asynchronously on a background thread
     */
    for (int wait_i = 0; wait_i < 10 && (!cams || count <= 0); wait_i++) {
      SDL_free(cams);
      cams = NULL;
      SDL_Delay(30);
      SDL_PumpEvents();
      cams = SDL_GetCameras(&count);
    }
  }
  if (!cams || count <= 0) {
    fprintf(stderr, "Camera (%s): no cameras enumerated (%s)\n",
            drv ? drv : "?", SDL_GetError());
    SDL_free(cams);
    SDL_QuitSubSystem(SDL_INIT_CAMERA);
    cap->cam_subsys_init = false;
    return false;
  }
  for (int i = 0; i < count; i++) {
    const char *name = SDL_GetCameraName(cams[i]);
    SDL_CameraSpec spec = {0};
    SDL_Camera *cam = NULL;
    if (pick_camera_spec(cams[i], max_w, max_h, want_fps, &spec)) {
      cam = SDL_OpenCamera(cams[i], &spec);
    } else if (is_pw) {
      /* PipeWire/libcamera often advertises size ranges rather than discrete
       * specs; negotiate a preferred spec or driver default directly */
      SDL_CameraSpec req = {
          .format = SDL_PIXELFORMAT_RGBA32,
          .width = (int)max_w,
          .height = (int)max_h,
          .framerate_numerator = (int)want_fps,
          .framerate_denominator = 1,
      };
      cam = SDL_OpenCamera(cams[i], &req);
      if (!cam) {
        cam = SDL_OpenCamera(cams[i], NULL);
      }
      if (cam) {
        (void)SDL_GetCameraFormat(cam, &spec);
      }
    }
    if (!cam) {
      int nfmt = 0;
      SDL_CameraSpec **fmts = SDL_GetCameraSupportedFormats(cams[i], &nfmt);
      fprintf(stderr, "Camera (%s): skipped '%s' (%d formats, err=%s)\n",
              drv ? drv : "?", name ? name : "camera", nfmt, SDL_GetError());
      SDL_free(fmts);
      continue;
    }
    unsigned fps = spec.framerate_denominator > 0
                       ? (unsigned)((spec.framerate_numerator +
                                     spec.framerate_denominator / 2) /
                                    spec.framerate_denominator)
                       : want_fps;
    if (fps < 15u || fps > 60u) {
      fps = want_fps;
    }
    cap->camera = cam;
    cap->cam_spec = spec;
    cap->cam_fps = fps;
    fprintf(stderr, "Camera (%s): %s %dx%d @ %ufps (%s)\n", drv ? drv : "?",
            name ? name : "camera", spec.width, spec.height, fps,
            SDL_GetPixelFormatName(spec.format));
    SDL_free(cams);
    return true;
  }
  SDL_free(cams);
  SDL_QuitSubSystem(SDL_INIT_CAMERA);
  cap->cam_subsys_init = false;
  return false;
}

bool vt_media_capture_open_camera(vt_media_capture *cap, uint32_t max_w,
                                  uint32_t max_h, unsigned want_fps) {
  if (!cap) {
    return false;
  }
  vt_media_capture_close_camera(cap);
  if (!max_w || !max_h) {
    max_w = 1280;
    max_h = 720;
  }
  if (!want_fps) {
    want_fps = 30;
  }
  cap->cam_req_w = max_w;
  cap->cam_req_h = max_h;
  cap->cam_req_fps = want_fps;
  cap->cam_req_driver[0] = '\0';
  const char *env_drv = getenv("SDL_CAMERA_DRIVER");
  if (env_drv && *env_drv) {
    snprintf(cap->cam_req_driver, sizeof(cap->cam_req_driver), "%s", env_drv);
    if (!try_open_camera_driver(cap, env_drv, max_w, max_h, want_fps)) {
      fprintf(stderr, "No usable camera found (driver=%s).\n", env_drv);
      return false;
    }
    return true;
  }
#if defined(__linux__) && defined(VT_WITH_PIPEWIRE)
  if (try_open_pipewire(cap, max_w, max_h, want_fps)) {
    return true;
  }
#endif
  if (try_open_camera_driver(cap, NULL, max_w, max_h, want_fps)) {
    return true;
  }
#if defined(__linux__) && !defined(VT_WITH_PIPEWIRE)
  snprintf(cap->cam_req_driver, sizeof(cap->cam_req_driver), "%s", "pipewire");
  if (try_open_camera_driver(cap, "pipewire", max_w, max_h, want_fps)) {
    return true;
  }
#endif
  fprintf(stderr, "No usable camera found.\n");
  return false;
}

bool vt_media_capture_camera_active(const vt_media_capture *cap) {
#if defined(__linux__) && defined(VT_WITH_PIPEWIRE)
  if (cap && cap->pw_active) {
    return true;
  }
#endif
  return cap && (cap->camera != NULL || cap->cam_sdl_paused);
}

unsigned vt_media_capture_camera_fps(const vt_media_capture *cap) {
  unsigned fps = cap ? cap->cam_fps : 0u;
  return fps ? fps : 30u;
}

void vt_media_capture_clear_camera(vt_media_capture *cap) {
  if (!cap) {
    return;
  }
#if defined(__linux__) && defined(VT_WITH_PIPEWIRE)
  if (cap->pw_active && cap->pw_lock_init) {
    pthread_mutex_lock(&cap->pw_lock);
    cap->pw_frame_ready = false;
    pthread_mutex_unlock(&cap->pw_lock);
  }
#endif
  if (cap->camera) {
    for (int i = 0; i < 8; i++) {
      Uint64 ts = 0;
      SDL_Surface *frame = SDL_AcquireCameraFrame(cap->camera, &ts);
      if (!frame) {
        break;
      }
      SDL_ReleaseCameraFrame(cap->camera, frame);
    }
  }
}

void vt_media_capture_set_camera_paused(vt_media_capture *cap, bool paused) {
  if (!cap) {
    return;
  }
#if defined(__linux__) && defined(VT_WITH_PIPEWIRE)
  if (cap->pw_active) {
    bool was_paused = cap->cam_paused;
    cap->cam_paused = paused;
    if (paused != was_paused && cap->pw_loop && cap->pw_stream) {
      pw_thread_loop_lock(cap->pw_loop);
      (void)pw_stream_set_active(cap->pw_stream, !paused);
      pw_thread_loop_unlock(cap->pw_loop);
    }
    vt_media_capture_clear_camera(cap);
    return;
  }
#endif
  if (paused) {
    cap->cam_paused = true;
    vt_media_capture_clear_camera(cap);
    if (cap->camera) {
      SDL_CloseCamera(cap->camera);
      cap->camera = NULL;
      if (cap->cam_subsys_init) {
        SDL_QuitSubSystem(SDL_INIT_CAMERA);
        cap->cam_subsys_init = false;
      }
      cap->cam_sdl_paused = true;
    }
  } else {
    if (cap->cam_sdl_paused && !cap->camera) {
      const char *drv = cap->cam_req_driver[0] ? cap->cam_req_driver : NULL;
      if (try_open_camera_driver(cap, drv, cap->cam_req_w, cap->cam_req_h,
                                 cap->cam_req_fps)) {
        cap->cam_sdl_paused = false;
      }
    }
    vt_media_capture_clear_camera(cap);
    cap->cam_paused = false;
  }
}

static bool convert_surface_to_i420(vt_media_capture *cap, SDL_Surface *surf) {
  uint32_t w = (uint32_t)surf->w & ~1u;
  uint32_t h = (uint32_t)surf->h & ~1u;
  if (!w || !h || !surf->pixels) {
    return false;
  }
#ifdef VT_WITH_CODECS
  if (surf->format == SDL_PIXELFORMAT_MJPG) {
    if (surf->pitch <= 0) {
      return false;
    }
    return decode_mjpeg_to_i420(cap, (const uint8_t *)surf->pixels,
                                (size_t)surf->pitch, &cap->i420, &cap->i420_cap,
                                &cap->yuv_w, &cap->yuv_h);
  }
#endif
  if (!ensure_i420_target(&cap->i420, &cap->i420_cap, w, h)) {
    return false;
  }
  cap->yuv_w = w;
  cap->yuv_h = h;
  if (surf->format == SDL_PIXELFORMAT_IYUV) {
    const uint8_t *sy = (const uint8_t *)surf->pixels;
    const uint8_t *su = sy + (size_t)surf->pitch * (size_t)surf->h;
    const uint8_t *sv = su + (size_t)(surf->pitch / 2) * (size_t)(surf->h / 2);
    copy_i420_planes(cap->i420, w, h, sy, (size_t)surf->pitch, su,
                     (size_t)(surf->pitch / 2), sv, (size_t)(surf->pitch / 2));
    return true;
  }
  if (surf->format == SDL_PIXELFORMAT_NV12 ||
      surf->format == SDL_PIXELFORMAT_NV21) {
    const uint8_t *sy = (const uint8_t *)surf->pixels;
    const uint8_t *suv = sy + (size_t)surf->pitch * (size_t)surf->h;
    copy_semiplanar_to_i420(cap->i420, w, h, sy, (size_t)surf->pitch, suv,
                            (size_t)surf->pitch,
                            surf->format == SDL_PIXELFORMAT_NV21);
    return true;
  }
#ifdef VT_WITH_CODECS
  return sws_packed_to_i420(cap, sdl_to_av_pixfmt(surf->format),
                            (const uint8_t *)surf->pixels, surf->pitch, w, h,
                            cap->i420);
#else
  return false;
#endif
}

bool vt_media_capture_poll_camera(vt_media_capture *cap, vt_video *out_yuv) {
  if (!cap || !out_yuv || cap->cam_paused) {
    return false;
  }
#if defined(__linux__) && defined(VT_WITH_PIPEWIRE)
  if (cap->pw_active) {
    pthread_mutex_lock(&cap->pw_lock);
    if (!cap->pw_frame_ready || !cap->pw_staging || !cap->pw_staging_w ||
        !cap->pw_staging_h) {
      pthread_mutex_unlock(&cap->pw_lock);
      return false;
    }
    uint8_t *tmp_buf = cap->i420;
    size_t tmp_cap = cap->i420_cap;
    cap->i420 = cap->pw_staging;
    cap->i420_cap = cap->pw_staging_cap;
    cap->pw_staging = tmp_buf;
    cap->pw_staging_cap = tmp_cap;
    cap->yuv_w = cap->pw_staging_w;
    cap->yuv_h = cap->pw_staging_h;
    uint64_t pts_ns = cap->pw_staging_pts_ns;
    cap->pw_frame_ready = false;
    pthread_mutex_unlock(&cap->pw_lock);

    size_t y_size = (size_t)cap->yuv_w * cap->yuv_h;
    size_t uv_size = (size_t)(cap->yuv_w / 2u) * (cap->yuv_h / 2u);
    *out_yuv = (vt_video){
        .width = cap->yuv_w,
        .height = cap->yuv_h,
        .index = ++cap->cam_frame_idx,
        .pts_ns = pts_ns,
        .format = VT_PIXFMT_YUV420P,
        .planes = {cap->i420, cap->i420 + y_size, cap->i420 + y_size + uv_size},
        .plane_pitch = {cap->yuv_w, cap->yuv_w / 2u, cap->yuv_w / 2u},
    };
    return true;
  }
#endif
  if (!cap->camera) {
    return false;
  }
  /* drain to newest queued frame to minimize capture latency */
  SDL_Surface *latest = NULL;
  Uint64 latest_ts = 0;
  for (int i = 0; i < 8; i++) {
    Uint64 ts = 0;
    SDL_Surface *next = SDL_AcquireCameraFrame(cap->camera, &ts);
    if (!next) {
      break;
    }
    if (latest) {
      SDL_ReleaseCameraFrame(cap->camera, latest);
    }
    latest = next;
    latest_ts = ts;
  }
  if (!latest) {
    return false;
  }
  bool ok = convert_surface_to_i420(cap, latest);
  SDL_ReleaseCameraFrame(cap->camera, latest);
  if (!ok) {
    return false;
  }
  size_t y_size = (size_t)cap->yuv_w * cap->yuv_h;
  size_t uv_size = (size_t)(cap->yuv_w / 2u) * (cap->yuv_h / 2u);
  *out_yuv = (vt_video){
      .width = cap->yuv_w,
      .height = cap->yuv_h,
      .index = ++cap->cam_frame_idx,
      .pts_ns = (uint64_t)latest_ts,
      .format = VT_PIXFMT_YUV420P,
      .planes = {cap->i420, cap->i420 + y_size, cap->i420 + y_size + uv_size},
      .plane_pitch = {cap->yuv_w, cap->yuv_w / 2u, cap->yuv_w / 2u},
  };
  return true;
}

bool vt_media_capture_open_mic(vt_media_capture *cap, uint32_t sample_rate) {
  if (!cap) {
    return false;
  }
  vt_media_capture_close_mic(cap);
  if (!sample_rate) {
    sample_rate = 48000u;
  }
  if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
    return false;
  }
  SDL_AudioSpec spec = {
      .format = SDL_AUDIO_S16,
      .channels = 1,
      .freq = (int)sample_rate,
  };
  cap->mic_stream = SDL_OpenAudioDeviceStream(
      SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &spec, NULL, NULL);
  if (!cap->mic_stream) {
    fprintf(stderr, "Could not open microphone: %s\n", SDL_GetError());
    return false;
  }
  cap->mic_rate = sample_rate;
  /* start paused; caller resumes once connected and seated */
  cap->mic_paused = true;
  fprintf(stderr, "Microphone capture ready (%u Hz mono)\n", sample_rate);
  return true;
}

bool vt_media_capture_mic_active(const vt_media_capture *cap) {
  return cap && cap->mic_stream != NULL;
}

uint32_t vt_media_capture_mic_rate(const vt_media_capture *cap) {
  return cap ? cap->mic_rate : 0u;
}

void vt_media_capture_clear_mic(vt_media_capture *cap) {
  if (!cap || !cap->mic_stream) {
    return;
  }
  SDL_ClearAudioStream(cap->mic_stream);
}

void vt_media_capture_set_mic_paused(vt_media_capture *cap, bool paused) {
  if (!cap || !cap->mic_stream) {
    return;
  }
  if (paused) {
    if (!cap->mic_paused) {
      (void)SDL_PauseAudioStreamDevice(cap->mic_stream);
      cap->mic_paused = true;
    }
    SDL_ClearAudioStream(cap->mic_stream);
  } else if (cap->mic_paused) {
    SDL_ClearAudioStream(cap->mic_stream);
    if (SDL_ResumeAudioStreamDevice(cap->mic_stream)) {
      cap->mic_paused = false;
    }
  }
}

size_t vt_media_capture_poll_mic(vt_media_capture *cap, int16_t *mono,
                                 size_t max_frames) {
  if (!cap || !cap->mic_stream || cap->mic_paused || !mono || !max_frames) {
    return 0;
  }
  int avail = SDL_GetAudioStreamAvailable(cap->mic_stream);
  if (avail < (int)sizeof(int16_t)) {
    return 0;
  }
  int want_bytes = (int)(max_frames * sizeof(int16_t));
  if (avail < want_bytes) {
    want_bytes = avail - (avail % (int)sizeof(int16_t));
  }
  int got = SDL_GetAudioStreamData(cap->mic_stream, mono, want_bytes);
  return got > 0 ? (size_t)got / sizeof(int16_t) : 0;
}
