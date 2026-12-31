#define _POSIX_C_SOURCE 200809L

#include "client/media_capture.h"

#include <SDL3/SDL.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <fcntl.h>
#include <unistd.h>
#endif

#ifdef VT_WITH_CODECS
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#endif

struct vt_media_capture {
  SDL_Camera *camera;
  SDL_CameraSpec cam_spec;
  bool cam_subsys_init;
  unsigned cam_fps;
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
#if defined(__linux__)
  FILE *gst_pipe;
  uint8_t *gst_buf;
  size_t gst_frame_bytes;
  size_t gst_filled;
  uint32_t gst_w;
  uint32_t gst_h;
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
    return false;
  }
  cap->mjpeg_ctx->thread_count = 2;
  return avcodec_open2(cap->mjpeg_ctx, codec, NULL) == 0;
}
#endif

vt_media_capture *vt_media_capture_create(void) {
  return calloc(1, sizeof(vt_media_capture));
}

void vt_media_capture_close_camera(vt_media_capture *cap) {
  if (!cap) {
    return;
  }
  if (cap->camera) {
    SDL_CloseCamera(cap->camera);
    cap->camera = NULL;
  }
  if (cap->cam_subsys_init) {
    SDL_QuitSubSystem(SDL_INIT_CAMERA);
    cap->cam_subsys_init = false;
  }
#if defined(__linux__)
  if (cap->gst_pipe) {
    pclose(cap->gst_pipe);
    cap->gst_pipe = NULL;
  }
  free(cap->gst_buf);
  cap->gst_buf = NULL;
  cap->gst_frame_bytes = 0;
  cap->gst_filled = 0;
  cap->gst_w = cap->gst_h = 0;
#endif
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

#if defined(__linux__)
static bool try_open_libcamera_gst(vt_media_capture *cap, uint32_t max_w,
                                   uint32_t max_h, unsigned want_fps) {
  const char *gst = access("/usr/bin/gst-launch-1.0", X_OK) == 0
                        ? "/usr/bin/gst-launch-1.0"
                        : (access("/usr/sbin/gst-launch-1.0", X_OK) == 0
                               ? "/usr/sbin/gst-launch-1.0"
                               : NULL);
  if (!gst) {
    return false;
  }
  uint32_t w = max_w >= 1280u ? 1280u : 640u;
  uint32_t h = max_h >= 720u ? 720u : 360u;
  size_t frame_bytes = (size_t)w * h * 3u / 2u;
  uint8_t *buf = malloc(frame_bytes);
  if (!buf) {
    return false;
  }
  char cmd[320];
  snprintf(cmd, sizeof(cmd),
           "%s -q libcamerasrc ! video/x-raw,width=%u,height=%u,format=RGBA ! "
           "queue max-size-buffers=2 leaky=downstream ! "
           "videoconvert n-threads=4 ! video/x-raw,format=I420 ! "
           "fdsink fd=1 2>/dev/null",
           gst, w, h);
  FILE *fp = popen(cmd, "r");
  if (!fp) {
    free(buf);
    return false;
  }
  int fd = fileno(fp);
  int fl = fd >= 0 ? fcntl(fd, F_GETFL) : -1;
  if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
    pclose(fp);
    free(buf);
    return false;
  }
  cap->gst_pipe = fp;
  cap->gst_buf = buf;
  cap->gst_frame_bytes = frame_bytes;
  cap->gst_filled = 0;
  cap->gst_w = w;
  cap->gst_h = h;
  cap->cam_fps = want_fps ? want_fps : 30u;
  fprintf(stderr, "Camera (libcamerasrc): %ux%u @ %ufps (I420)\n", w, h,
          cap->cam_fps);
  return true;
}
#endif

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
  const char *env_drv = getenv("SDL_CAMERA_DRIVER");
  if (env_drv && *env_drv) {
    if (!try_open_camera_driver(cap, env_drv, max_w, max_h, want_fps)) {
      fprintf(stderr, "No usable camera found (driver=%s).\n", env_drv);
      return false;
    }
    return true;
  }
  if (try_open_camera_driver(cap, NULL, max_w, max_h, want_fps)) {
    return true;
  }
#if defined(__linux__)
  /* fallback to PipeWire then libcamerasrc for SoftISP sensors without UVC */
  if (try_open_camera_driver(cap, "pipewire", max_w, max_h, want_fps)) {
    return true;
  }
  if (try_open_libcamera_gst(cap, max_w, max_h, want_fps)) {
    return true;
  }
#endif
  fprintf(stderr, "No usable camera found.\n");
  return false;
}

bool vt_media_capture_camera_active(const vt_media_capture *cap) {
#if defined(__linux__)
  if (cap && cap->gst_pipe) {
    return true;
  }
#endif
  return cap && cap->camera != NULL;
}

unsigned vt_media_capture_camera_fps(const vt_media_capture *cap) {
  return cap && cap->cam_fps ? cap->cam_fps : 30u;
}

static bool ensure_i420_buf(vt_media_capture *cap, uint32_t w, uint32_t h) {
  size_t need = (size_t)w * h * 3u / 2u;
  if (need > cap->i420_cap) {
    uint8_t *grown = realloc(cap->i420, need);
    if (!grown) {
      return false;
    }
    cap->i420 = grown;
    cap->i420_cap = need;
  }
  cap->yuv_w = w;
  cap->yuv_h = h;
  return true;
}

static bool convert_surface_to_i420(vt_media_capture *cap, SDL_Surface *surf) {
  uint32_t w = (uint32_t)surf->w & ~1u;
  uint32_t h = (uint32_t)surf->h & ~1u;
  if (!w || !h || !surf->pixels) {
    return false;
  }
#ifdef VT_WITH_CODECS
  if (surf->format == SDL_PIXELFORMAT_MJPG) {
    if (surf->pitch <= 0 || !ensure_mjpeg_decoder(cap) ||
        av_new_packet(cap->mjpeg_pkt, surf->pitch) < 0) {
      return false;
    }
    memcpy(cap->mjpeg_pkt->data, surf->pixels, (size_t)surf->pitch);
    int sres = avcodec_send_packet(cap->mjpeg_ctx, cap->mjpeg_pkt);
    av_packet_unref(cap->mjpeg_pkt);
    if (sres < 0 ||
        avcodec_receive_frame(cap->mjpeg_ctx, cap->mjpeg_frame) < 0) {
      return false;
    }
    AVFrame *f = cap->mjpeg_frame;
    uint32_t dw = (uint32_t)f->width & ~1u;
    uint32_t dh = (uint32_t)f->height & ~1u;
    if (!dw || !dh || !ensure_i420_buf(cap, dw, dh)) {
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
        AV_PIX_FMT_YUV420P,
        SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND, NULL, NULL, NULL);
    if (cap->sws &&
        (cap->sws != prev || cap->sws_src_fmt != (int)src_fmt ||
         cap->sws_src_w != f->width || cap->sws_src_h != f->height ||
         cap->sws_src_range != src_range)) {
      int dst_cs =
          (size_t)dw * dh >= 1280u * 720u ? SWS_CS_ITU709 : SWS_CS_ITU601;
      const int *src_coeffs = sws_getCoefficients(SWS_CS_ITU601);
      const int *dst_coeffs = sws_getCoefficients(dst_cs);
      (void)sws_setColorspaceDetails(cap->sws, src_coeffs, src_range,
                                     dst_coeffs, 0, 0, 1 << 16, 1 << 16);
      cap->sws_src_fmt = (int)src_fmt;
      cap->sws_src_w = f->width;
      cap->sws_src_h = f->height;
      cap->sws_src_range = src_range;
    }
    size_t y_size = (size_t)dw * dh;
    size_t uv_size = (size_t)(dw / 2u) * (dh / 2u);
    uint8_t *dst[4] = {cap->i420, cap->i420 + y_size,
                       cap->i420 + y_size + uv_size, NULL};
    int dst_stride[4] = {(int)dw, (int)(dw / 2u), (int)(dw / 2u), 0};
    bool ok = cap->sws &&
              sws_scale(cap->sws, (const uint8_t *const *)f->data, f->linesize,
                        0, f->height, dst, dst_stride) == (int)dh;
    av_frame_unref(f);
    return ok;
  }
#endif
  if (!ensure_i420_buf(cap, w, h)) {
    return false;
  }
  size_t y_size = (size_t)w * h;
  size_t cw = w / 2u;
  size_t ch = h / 2u;
  size_t uv_size = cw * ch;
  uint8_t *dst_y = cap->i420;
  uint8_t *dst_u = dst_y + y_size;
  uint8_t *dst_v = dst_u + uv_size;
  if (surf->format == SDL_PIXELFORMAT_IYUV) {
    const uint8_t *sy = (const uint8_t *)surf->pixels;
    const uint8_t *su = sy + (size_t)surf->pitch * (size_t)surf->h;
    const uint8_t *sv = su + (size_t)(surf->pitch / 2) * (size_t)(surf->h / 2);
    for (uint32_t y = 0; y < h; y++) {
      memcpy(dst_y + (size_t)y * w, sy + (size_t)y * (size_t)surf->pitch, w);
    }
    for (uint32_t y = 0; y < ch; y++) {
      memcpy(dst_u + (size_t)y * cw, su + (size_t)y * (size_t)(surf->pitch / 2),
             cw);
      memcpy(dst_v + (size_t)y * cw, sv + (size_t)y * (size_t)(surf->pitch / 2),
             cw);
    }
    return true;
  }
  if (surf->format == SDL_PIXELFORMAT_NV12) {
    const uint8_t *sy = (const uint8_t *)surf->pixels;
    const uint8_t *suv = sy + (size_t)surf->pitch * (size_t)surf->h;
    for (uint32_t y = 0; y < h; y++) {
      memcpy(dst_y + (size_t)y * w, sy + (size_t)y * (size_t)surf->pitch, w);
    }
    for (uint32_t y = 0; y < ch; y++) {
      const uint8_t *row = suv + (size_t)y * (size_t)surf->pitch;
      uint8_t *du = dst_u + (size_t)y * cw;
      uint8_t *dv = dst_v + (size_t)y * cw;
      for (size_t x = 0; x < cw; x++) {
        du[x] = row[2u * x];
        dv[x] = row[2u * x + 1u];
      }
    }
    return true;
  }
#ifdef VT_WITH_CODECS
  enum AVPixelFormat src_fmt = sdl_to_av_pixfmt(surf->format);
  if (src_fmt == AV_PIX_FMT_NONE) {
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
  const uint8_t *src[4] = {(const uint8_t *)surf->pixels, NULL, NULL, NULL};
  int src_stride[4] = {surf->pitch, 0, 0, 0};
  uint8_t *dst[4] = {dst_y, dst_u, dst_v, NULL};
  int dst_stride[4] = {(int)w, (int)cw, (int)cw, 0};
  return cap->sws && sws_scale(cap->sws, src, src_stride, 0, (int)h, dst,
                               dst_stride) == (int)h;
#else
  return false;
#endif
}

bool vt_media_capture_poll_camera(vt_media_capture *cap, vt_video *out_yuv) {
  if (!cap || !out_yuv) {
    return false;
  }
#if defined(__linux__)
  if (cap->gst_pipe) {
    int fd = fileno(cap->gst_pipe);
    bool have_frame = false;
    for (int iter = 0; iter < 256; iter++) {
      size_t want = cap->gst_frame_bytes - cap->gst_filled;
      ssize_t got = read(fd, cap->gst_buf + cap->gst_filled, want);
      if (got > 0) {
        cap->gst_filled += (size_t)got;
        if (cap->gst_filled == cap->gst_frame_bytes) {
          cap->gst_filled = 0;
          have_frame = true;
          break;
        }
      } else if (got == 0) {
        vt_media_capture_close_camera(cap);
        break;
      } else if (errno == EINTR) {
        continue;
      } else {
        break;
      }
    }
    if (!have_frame) {
      return false;
    }
    size_t y_size = (size_t)cap->gst_w * cap->gst_h;
    size_t uv_size = (size_t)(cap->gst_w / 2u) * (cap->gst_h / 2u);
    *out_yuv = (vt_video){
        .width = cap->gst_w,
        .height = cap->gst_h,
        .index = ++cap->cam_frame_idx,
        .pts_ns = (uint64_t)SDL_GetTicksNS(),
        .format = VT_PIXFMT_YUV420P,
        .planes = {cap->gst_buf, cap->gst_buf + y_size,
                   cap->gst_buf + y_size + uv_size},
        .plane_pitch = {cap->gst_w, cap->gst_w / 2u, cap->gst_w / 2u},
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
