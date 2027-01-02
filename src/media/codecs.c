#define _POSIX_C_SOURCE 200809L

#include "media/codecs.h"

bool vt_predictive_dimensions_supported(vt_video_codec mode, uint32_t width,
                                        uint32_t height) {
  return mode != VT_VIDEO_RAW && width >= 16 && height >= 16 &&
         width <= VT_VIDEO_MAX_WIDTH && height <= VT_VIDEO_MAX_HEIGHT &&
         width <= VT_VIDEO_MAX_PIXELS / height && !(width % 2 || height % 2);
}

#ifdef VT_WITH_CODECS
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#include <opus.h>

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum {
  VT_V4L2_MAX_BUFS = 8,
  VT_V4L2_DEC_OUT_BUFS = 4,
  VT_V4L2_DEC_MAX_BUFS = 24,
  VT_V4L2_MAX_PLANES = 2,
  VT_V4L2_POLL_MS = 60,
  VT_V4L2_INIT_POLL_MS = 150,
  VT_V4L2_HEADER_CAP = 512,
};

typedef struct {
  void *ptr[VT_V4L2_MAX_PLANES];
  size_t len[VT_V4L2_MAX_PLANES];
  bool queued;
} vt_v4l2_buf;

typedef struct {
  int fd;
  uint32_t width;
  uint32_t height;
  uint32_t coded_width;
  uint32_t coded_height;
  uint32_t out_pixfmt;
  uint32_t out_num_planes;
  uint32_t y_stride;
  uint32_t uv_stride;
  size_t uv_offset;
  uint32_t out_sizeimage[VT_V4L2_MAX_PLANES];
  unsigned fps;
  unsigned bitrate_kbps;
  uint32_t out_count;
  uint32_t cap_count;
  vt_v4l2_buf out_bufs[VT_V4L2_MAX_BUFS];
  vt_v4l2_buf cap_bufs[VT_V4L2_MAX_BUFS];
  bool out_streaming;
  bool cap_streaming;
  bool is_venus;
  uint8_t sps[VT_V4L2_HEADER_CAP / 2];
  size_t sps_len;
  uint8_t pps[VT_V4L2_HEADER_CAP / 2];
  size_t pps_len;
} vt_v4l2_enc;

typedef enum {
  VT_HW_PREF_AUTO = 0,
  VT_HW_PREF_V4L2,
  VT_HW_PREF_VAAPI,
  VT_HW_PREF_SOFTWARE,
} vt_hw_pref;

static vt_hw_pref parse_hw_pref(const char *env) {
  if (!env || !*env || strcmp(env, "auto") == 0) {
    return VT_HW_PREF_AUTO;
  }
  if (strcmp(env, "v4l2") == 0 || strcmp(env, "hw") == 0) {
    return VT_HW_PREF_V4L2;
  }
  if (strcmp(env, "software") == 0 || strcmp(env, "sw") == 0 ||
      strcmp(env, "ffmpeg") == 0 || strcmp(env, "libx264") == 0) {
    return VT_HW_PREF_SOFTWARE;
  }
  return VT_HW_PREF_AUTO;
}

static vt_hw_pref video_encoder_pref(void) {
  const char *env = getenv("VULTITAP_VIDEO_ENCODER");
  if (env && !strcmp(env, "vaapi"))
    return VT_HW_PREF_VAAPI;
  return parse_hw_pref(env);
}

static vt_hw_pref video_decoder_pref(void) {
  return parse_hw_pref(getenv("VULTITAP_VIDEO_DECODER"));
}

static int v4l2_xioctl(int fd, unsigned long req, void *arg) {
  int rc;
  do {
    rc = ioctl(fd, req, arg);
  } while (rc < 0 && errno == EINTR);
  return rc;
}

static int64_t v4l2_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool v4l2_set_ctrl(int fd, uint32_t id, int32_t value) {
  struct v4l2_control ctrl;
  memset(&ctrl, 0, sizeof(ctrl));
  ctrl.id = id;
  ctrl.value = value;
  return v4l2_xioctl(fd, VIDIOC_S_CTRL, &ctrl) == 0;
}

static bool v4l2_get_ctrl(int fd, uint32_t id, int32_t *out) {
  struct v4l2_control ctrl;
  memset(&ctrl, 0, sizeof(ctrl));
  ctrl.id = id;
  if (v4l2_xioctl(fd, VIDIOC_G_CTRL, &ctrl) != 0) {
    return false;
  }
  *out = ctrl.value;
  return true;
}

static bool v4l2_has_format(int fd, enum v4l2_buf_type type, uint32_t fourcc) {
  struct v4l2_fmtdesc desc;
  for (uint32_t idx = 0;; idx++) {
    memset(&desc, 0, sizeof(desc));
    desc.index = idx;
    desc.type = type;
    if (v4l2_xioctl(fd, VIDIOC_ENUM_FMT, &desc) != 0) {
      return false;
    }
    if (desc.pixelformat == fourcc) {
      return true;
    }
  }
}

static bool v4l2_size_supported(int fd, uint32_t fourcc, uint32_t width,
                                uint32_t height) {
  struct v4l2_frmsizeenum fs;
  bool any = false;
  for (uint32_t idx = 0;; idx++) {
    memset(&fs, 0, sizeof(fs));
    fs.index = idx;
    fs.pixel_format = fourcc;
    if (v4l2_xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs) != 0) {
      return !any;
    }
    any = true;
    if (fs.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
      if (fs.discrete.width == width && fs.discrete.height == height) {
        return true;
      }
    } else if (fs.type == V4L2_FRMSIZE_TYPE_STEPWISE ||
               fs.type == V4L2_FRMSIZE_TYPE_CONTINUOUS) {
      uint32_t sw = fs.stepwise.step_width ? fs.stepwise.step_width : 1;
      uint32_t sh = fs.stepwise.step_height ? fs.stepwise.step_height : 1;
      if (width >= fs.stepwise.min_width && width <= fs.stepwise.max_width &&
          height >= fs.stepwise.min_height &&
          height <= fs.stepwise.max_height &&
          ((width - fs.stepwise.min_width) % sw) == 0 &&
          ((height - fs.stepwise.min_height) % sh) == 0) {
        return true;
      }
      return false;
    }
  }
}

static int v4l2_open_h264_device(uint32_t width, uint32_t height,
                                 uint32_t *out_pixfmt, char *path_out,
                                 size_t path_cap, char *driver_out,
                                 size_t driver_cap) {
  for (int dev = 0; dev < 64; dev++) {
    char path[32];
    snprintf(path, sizeof(path), "/dev/video%d", dev);
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
      continue;
    }
    struct v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (v4l2_xioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
      uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                          ? cap.device_caps
                          : cap.capabilities;
      if ((caps & V4L2_CAP_VIDEO_M2M_MPLANE) && (caps & V4L2_CAP_STREAMING) &&
          v4l2_has_format(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
                          V4L2_PIX_FMT_H264)) {
        uint32_t fmt = 0;
        if (v4l2_has_format(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
                            V4L2_PIX_FMT_NV12)) {
          fmt = V4L2_PIX_FMT_NV12;
        } else if (v4l2_has_format(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
                                   V4L2_PIX_FMT_NV12M)) {
          fmt = V4L2_PIX_FMT_NV12M;
        }
        if (fmt &&
            (!width || !height ||
             (v4l2_size_supported(fd, fmt, width, height) &&
              v4l2_size_supported(fd, V4L2_PIX_FMT_H264, width, height)))) {
          if (out_pixfmt) {
            *out_pixfmt = fmt;
          }
          if (path_out && path_cap) {
            snprintf(path_out, path_cap, "%s", path);
          }
          if (driver_out && driver_cap) {
            snprintf(driver_out, driver_cap, "%.31s", (const char *)cap.driver);
          }
          return fd;
        }
      }
    }
    close(fd);
  }
  return -1;
}

static bool v4l2_h264_encoder_available(void) {
  if (video_encoder_pref() == VT_HW_PREF_SOFTWARE) {
    return false;
  }
  static _Atomic int cached = -1;
  int v = atomic_load_explicit(&cached, memory_order_relaxed);
  if (v >= 0) {
    return v != 0;
  }
  int fd = v4l2_open_h264_device(0, 0, NULL, NULL, 0, NULL, 0);
  v = fd >= 0 ? 1 : 0;
  if (fd >= 0) {
    close(fd);
  }
  atomic_store_explicit(&cached, v, memory_order_relaxed);
  return v != 0;
}

static int32_t v4l2_pick_h264_level(uint32_t width, uint32_t height,
                                    unsigned fps) {
  uint64_t mbs = (uint64_t)((width + 15u) / 16u) * ((height + 15u) / 16u);
  uint64_t mbps = mbs * fps;
  if (mbs <= 3600u && mbps <= 108000u) {
    return V4L2_MPEG_VIDEO_H264_LEVEL_3_1;
  }
  if (mbs <= 8192u && mbps <= 245760u) {
    return V4L2_MPEG_VIDEO_H264_LEVEL_4_0;
  }
  if (mbs <= 8704u && mbps <= 522240u) {
    return V4L2_MPEG_VIDEO_H264_LEVEL_4_2;
  }
  return V4L2_MPEG_VIDEO_H264_LEVEL_5_1;
}

static void v4l2_unmap_bufs(vt_v4l2_buf *bufs, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    for (uint32_t pl = 0; pl < VT_V4L2_MAX_PLANES; pl++) {
      if (bufs[i].ptr[pl] && bufs[i].len[pl]) {
        munmap(bufs[i].ptr[pl], bufs[i].len[pl]);
      }
      bufs[i].ptr[pl] = NULL;
      bufs[i].len[pl] = 0;
    }
    bufs[i].queued = false;
  }
}

static void v4l2_reqbufs_release(int fd, enum v4l2_buf_type type) {
  struct v4l2_requestbuffers req;
  memset(&req, 0, sizeof(req));
  req.count = 0;
  req.type = type;
  req.memory = V4L2_MEMORY_MMAP;
  (void)v4l2_xioctl(fd, VIDIOC_REQBUFS, &req);
}

static void v4l2_encoder_close(vt_v4l2_enc **slot) {
  if (!slot || !*slot) {
    return;
  }
  vt_v4l2_enc *enc = *slot;
  if (enc->fd >= 0) {
    if (enc->out_streaming) {
      enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
      (void)v4l2_xioctl(enc->fd, VIDIOC_STREAMOFF, &t);
      enc->out_streaming = false;
    }
    if (enc->cap_streaming) {
      enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
      (void)v4l2_xioctl(enc->fd, VIDIOC_STREAMOFF, &t);
      enc->cap_streaming = false;
    }
  }
  uint32_t out_count = enc->out_count;
  uint32_t cap_count = enc->cap_count;
  v4l2_unmap_bufs(enc->out_bufs, out_count);
  v4l2_unmap_bufs(enc->cap_bufs, cap_count);
  enc->out_count = 0;
  enc->cap_count = 0;
  if (enc->fd >= 0) {
    if (out_count) {
      v4l2_reqbufs_release(enc->fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
    }
    if (cap_count) {
      v4l2_reqbufs_release(enc->fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
    }
    close(enc->fd);
  }
  free(enc);
  *slot = NULL;
}

static void v4l2_apply_qp(int fd, uint32_t width, uint32_t height, unsigned fps,
                          unsigned bitrate_kbps) {
  uint64_t pps = (uint64_t)width * height * (fps ? fps : 1u);
  uint64_t bpp_milli =
      pps ? ((uint64_t)bitrate_kbps * UINT64_C(1000000)) / pps : 0;
  int32_t i_qp, p_qp, min_qp, max_qp;
  if (bpp_milli >= 250u) {
    i_qp = 12;
    p_qp = 14;
    min_qp = 1;
    max_qp = 20;
  } else if (bpp_milli >= 80u) {
    i_qp = 16;
    p_qp = 18;
    min_qp = 6;
    max_qp = 28;
  } else if (bpp_milli >= 40u) {
    i_qp = 18;
    p_qp = 20;
    min_qp = 10;
    max_qp = 32;
  } else {
    i_qp = 24;
    p_qp = 26;
    min_qp = 14;
    max_qp = 42;
  }
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP, i_qp);
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP, p_qp);
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_MIN_QP, min_qp);
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_MAX_QP, max_qp);
#ifdef V4L2_CID_MPEG_VIDEO_H264_I_FRAME_MIN_QP
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_I_FRAME_MIN_QP, min_qp);
#endif
#ifdef V4L2_CID_MPEG_VIDEO_H264_I_FRAME_MAX_QP
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_I_FRAME_MAX_QP, max_qp);
#endif
#ifdef V4L2_CID_MPEG_VIDEO_H264_P_FRAME_MIN_QP
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_P_FRAME_MIN_QP, min_qp);
#endif
#ifdef V4L2_CID_MPEG_VIDEO_H264_P_FRAME_MAX_QP
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_P_FRAME_MAX_QP, max_qp);
#endif
}

static bool v4l2_apply_bitrate(int fd, uint32_t width, uint32_t height,
                               unsigned fps, unsigned bitrate_kbps,
                               bool streaming, bool is_venus) {
  int64_t bps = (int64_t)bitrate_kbps * 1000;
  if (bps > INT32_MAX) {
    bps = INT32_MAX;
  }
  int64_t peak = bps * 6 / 5;
  if (peak > INT32_MAX) {
    peak = INT32_MAX;
  }
  bool ok = v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_BITRATE, (int32_t)bps);
#ifdef V4L2_CID_MPEG_VIDEO_BITRATE_PEAK
  if (!streaming || !is_venus) {
    (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_BITRATE_PEAK, (int32_t)peak);
  }
#else
  (void)peak;
  (void)is_venus;
#endif
  /* only update session QP parameters before STREAMON */
  if (!streaming) {
    v4l2_apply_qp(fd, width, height, fps, bitrate_kbps);
  }
  return ok;
}

static void v4l2_configure_gop(const vt_v4l2_enc *enc) {
  size_t pixels = (size_t)enc->width * enc->height;
  int32_t gop = (!enc->is_venus && pixels > 640u * 360u)
                    ? (int32_t)(enc->fps * 4u)
                    : (int32_t)enc->fps;
  (void)v4l2_set_ctrl(enc->fd, V4L2_CID_MPEG_VIDEO_B_FRAMES, 0);
  /* some drivers (including bcm2835) alias H264_I_PERIOD to GOP_SIZE */
  (void)v4l2_set_ctrl(enc->fd, V4L2_CID_MPEG_VIDEO_GOP_SIZE, gop < 1 ? 1 : gop);
#ifdef V4L2_CID_MPEG_VIDEO_H264_I_PERIOD
  if (enc->is_venus) {
    /* venus defaults idr_period=0; request true IDR (NAL 5) on every GOP */
    (void)v4l2_set_ctrl(enc->fd, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, 1);
  }
#endif
}

static vt_v4l2_enc *v4l2_encoder_open(unsigned width, unsigned height,
                                      unsigned fps, unsigned bitrate_kbps) {
  uint32_t out_pixfmt = 0;
  char path[32] = {0};
  char driver[32] = {0};
  int fd = v4l2_open_h264_device(width, height, &out_pixfmt, path, sizeof(path),
                                 driver, sizeof(driver));
  if (fd < 0) {
    return NULL;
  }
  vt_v4l2_enc *enc = calloc(1, sizeof(*enc));
  if (!enc) {
    close(fd);
    return NULL;
  }
  enc->fd = fd;
  enc->width = width;
  enc->height = height;
  enc->out_pixfmt = out_pixfmt;
  enc->fps = fps;
  enc->bitrate_kbps = bitrate_kbps;
  enc->is_venus = strncmp(driver, "qcom-venus", 10) == 0;

  size_t pixels = (size_t)width * height;
  uint32_t cap_size = (uint32_t)(pixels > 512u * 1024u ? pixels : 512u * 1024u);
  if (cap_size > 4u * 1024u * 1024u) {
    cap_size = 4u * 1024u * 1024u;
  }
  struct v4l2_format cap_fmt;
  memset(&cap_fmt, 0, sizeof(cap_fmt));
  cap_fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
  cap_fmt.fmt.pix_mp.width = width;
  cap_fmt.fmt.pix_mp.height = height;
  cap_fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
  cap_fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
  cap_fmt.fmt.pix_mp.num_planes = 1;
  cap_fmt.fmt.pix_mp.plane_fmt[0].sizeimage = cap_size;
  if (v4l2_xioctl(fd, VIDIOC_S_FMT, &cap_fmt) != 0 ||
      cap_fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_H264) {
    goto fail;
  }

  struct v4l2_format out_fmt;
  memset(&out_fmt, 0, sizeof(out_fmt));
  out_fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
  out_fmt.fmt.pix_mp.width = width;
  out_fmt.fmt.pix_mp.height = height;
  out_fmt.fmt.pix_mp.pixelformat = out_pixfmt;
  out_fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
  out_fmt.fmt.pix_mp.colorspace = pixels >= 1280u * 720u
                                      ? V4L2_COLORSPACE_REC709
                                      : V4L2_COLORSPACE_SMPTE170M;
  out_fmt.fmt.pix_mp.ycbcr_enc =
      pixels >= 1280u * 720u ? V4L2_YCBCR_ENC_709 : V4L2_YCBCR_ENC_601;
  out_fmt.fmt.pix_mp.quantization = V4L2_QUANTIZATION_LIM_RANGE;
  out_fmt.fmt.pix_mp.num_planes = out_pixfmt == V4L2_PIX_FMT_NV12M ? 2 : 1;
  if (v4l2_xioctl(fd, VIDIOC_S_FMT, &out_fmt) != 0 ||
      out_fmt.fmt.pix_mp.pixelformat != out_pixfmt ||
      out_fmt.fmt.pix_mp.width < width || out_fmt.fmt.pix_mp.height < height) {
    goto fail;
  }
  uint32_t expected_planes = out_pixfmt == V4L2_PIX_FMT_NV12M ? 2 : 1;
  if (out_fmt.fmt.pix_mp.num_planes != expected_planes) {
    goto fail;
  }
  enc->coded_width = out_fmt.fmt.pix_mp.width;
  enc->coded_height = out_fmt.fmt.pix_mp.height;
  enc->out_num_planes = expected_planes;
  enc->y_stride = out_fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
  if (enc->y_stride < width) {
    enc->y_stride = enc->coded_width;
  }
  enc->out_sizeimage[0] = out_fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
  if (expected_planes == 1) {
    enc->uv_stride = enc->y_stride;
    enc->uv_offset = (size_t)enc->y_stride * enc->coded_height;
    size_t min_bytes =
        enc->uv_offset + (size_t)enc->uv_stride * (enc->coded_height / 2u);
    if (enc->out_sizeimage[0] < min_bytes) {
      goto fail;
    }
  } else {
    enc->uv_stride = out_fmt.fmt.pix_mp.plane_fmt[1].bytesperline;
    if (enc->uv_stride < width) {
      enc->uv_stride = enc->coded_width;
    }
    enc->out_sizeimage[1] = out_fmt.fmt.pix_mp.plane_fmt[1].sizeimage;
    if (enc->out_sizeimage[0] < (size_t)enc->y_stride * enc->coded_height ||
        enc->out_sizeimage[1] <
            (size_t)enc->uv_stride * (enc->coded_height / 2u)) {
      goto fail;
    }
  }

  /* set exact visible crop when driver aligns coded buffer dimensions */
  struct v4l2_selection sel;
  memset(&sel, 0, sizeof(sel));
  sel.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
  sel.target = V4L2_SEL_TGT_CROP;
  sel.r.left = 0;
  sel.r.top = 0;
  sel.r.width = width;
  sel.r.height = height;
  bool sel_ok = v4l2_xioctl(fd, VIDIOC_S_SELECTION, &sel) == 0 &&
                sel.r.width == width && sel.r.height == height;
  if ((enc->coded_width != width || enc->coded_height != height) && !sel_ok) {
    goto fail;
  }

  struct v4l2_streamparm parm;
  memset(&parm, 0, sizeof(parm));
  parm.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
  parm.parm.output.timeperframe.numerator = 1;
  parm.parm.output.timeperframe.denominator = fps;
  (void)v4l2_xioctl(fd, VIDIOC_S_PARM, &parm);

  v4l2_configure_gop(enc);
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_HEADER_MODE,
                      V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME);
#ifdef V4L2_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER, 1);
#endif
  if (!v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_PROFILE,
                     V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE)) {
    (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_PROFILE,
                        V4L2_MPEG_VIDEO_H264_PROFILE_BASELINE);
  }
#ifdef V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE,
                      V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CAVLC);
#endif
#ifdef V4L2_CID_MPEG_VIDEO_H264_8X8_TRANSFORM
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_8X8_TRANSFORM, 0);
#endif
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_LEVEL,
                      v4l2_pick_h264_level(width, height, fps));
#ifdef V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_MODE
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_MODE,
                      V4L2_MPEG_VIDEO_H264_LOOP_FILTER_MODE_ENABLED);
#endif
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_BITRATE_MODE,
                      V4L2_MPEG_VIDEO_BITRATE_MODE_VBR);
#ifdef V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE
  (void)v4l2_set_ctrl(fd, V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE, 1);
#endif
  (void)v4l2_apply_bitrate(fd, width, height, fps, bitrate_kbps, false,
                           enc->is_venus);

  int32_t min_out = 4;
  (void)v4l2_get_ctrl(fd, V4L2_CID_MIN_BUFFERS_FOR_OUTPUT, &min_out);
  uint32_t want_out = min_out > 4 ? (uint32_t)min_out : 4u;
  if (want_out > VT_V4L2_MAX_BUFS) {
    want_out = VT_V4L2_MAX_BUFS;
  }

  struct v4l2_requestbuffers req;
  memset(&req, 0, sizeof(req));
  req.count = want_out;
  req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
  req.memory = V4L2_MEMORY_MMAP;
  if (v4l2_xioctl(fd, VIDIOC_REQBUFS, &req) != 0 || req.count == 0) {
    goto fail;
  }
  enc->out_count = req.count > VT_V4L2_MAX_BUFS ? VT_V4L2_MAX_BUFS : req.count;

  for (uint32_t i = 0; i < enc->out_count; i++) {
    struct v4l2_plane planes[VT_V4L2_MAX_PLANES];
    struct v4l2_buffer buf;
    memset(planes, 0, sizeof(planes));
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = i;
    buf.m.planes = planes;
    buf.length = enc->out_num_planes;
    if (v4l2_xioctl(fd, VIDIOC_QUERYBUF, &buf) != 0) {
      goto fail;
    }
    for (uint32_t pl = 0; pl < enc->out_num_planes; pl++) {
      void *mem = mmap(NULL, planes[pl].length, PROT_READ | PROT_WRITE,
                       MAP_SHARED, fd, (off_t)planes[pl].m.mem_offset);
      if (mem == MAP_FAILED) {
        goto fail;
      }
      enc->out_bufs[i].ptr[pl] = mem;
      enc->out_bufs[i].len[pl] = planes[pl].length;
    }
    /* initialize padding rows and columns to neutral black NV12 */
    if (enc->out_num_planes == 1) {
      uint8_t *base = enc->out_bufs[i].ptr[0];
      memset(base, 16, enc->uv_offset);
      memset(base + enc->uv_offset, 128,
             enc->out_bufs[i].len[0] - enc->uv_offset);
    } else {
      memset(enc->out_bufs[i].ptr[0], 16, enc->out_bufs[i].len[0]);
      memset(enc->out_bufs[i].ptr[1], 128, enc->out_bufs[i].len[1]);
    }
  }

  memset(&req, 0, sizeof(req));
  req.count = 4;
  req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
  req.memory = V4L2_MEMORY_MMAP;
  if (v4l2_xioctl(fd, VIDIOC_REQBUFS, &req) != 0 || req.count == 0) {
    goto fail;
  }
  enc->cap_count = req.count > VT_V4L2_MAX_BUFS ? VT_V4L2_MAX_BUFS : req.count;

  for (uint32_t i = 0; i < enc->cap_count; i++) {
    struct v4l2_plane plane;
    struct v4l2_buffer buf;
    memset(&plane, 0, sizeof(plane));
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = i;
    buf.m.planes = &plane;
    buf.length = 1;
    if (v4l2_xioctl(fd, VIDIOC_QUERYBUF, &buf) != 0) {
      goto fail;
    }
    void *mem = mmap(NULL, plane.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                     (off_t)plane.m.mem_offset);
    if (mem == MAP_FAILED) {
      goto fail;
    }
    enc->cap_bufs[i].ptr[0] = mem;
    enc->cap_bufs[i].len[0] = plane.length;

    memset(&plane, 0, sizeof(plane));
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = i;
    buf.m.planes = &plane;
    buf.length = 1;
    if (v4l2_xioctl(fd, VIDIOC_QBUF, &buf) != 0) {
      goto fail;
    }
    enc->cap_bufs[i].queued = true;
  }

  enum v4l2_buf_type cap_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
  enum v4l2_buf_type out_type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
  if (v4l2_xioctl(fd, VIDIOC_STREAMON, &cap_type) != 0) {
    goto fail;
  }
  enc->cap_streaming = true;
  if (v4l2_xioctl(fd, VIDIOC_STREAMON, &out_type) != 0) {
    goto fail;
  }
  enc->out_streaming = true;

  fprintf(stderr, "H.264 hardware encoder: %s (%s) %ux%u\n", path, driver,
          width, height);
  return enc;

fail:
  v4l2_encoder_close(&enc);
  return NULL;
}

static size_t find_annexb_start(const uint8_t *data, size_t size, size_t from,
                                size_t *prefix_len) {
  for (size_t i = from; i + 3 < size; i++) {
    if (data[i] == 0 && data[i + 1] == 0) {
      if (data[i + 2] == 1) {
        *prefix_len = 3;
        return i;
      }
      if (i + 4 < size && data[i + 2] == 0 && data[i + 3] == 1) {
        *prefix_len = 4;
        return i;
      }
    }
  }
  return size;
}

static void v4l2_inspect_h264(vt_v4l2_enc *enc, const uint8_t *data,
                              size_t size, bool *has_sps, bool *has_pps,
                              bool *has_idr, bool *has_vcl) {
  *has_sps = false;
  *has_pps = false;
  *has_idr = false;
  *has_vcl = false;
  size_t prefix = 0;
  size_t pos = find_annexb_start(data, size, 0, &prefix);
  while (pos < size) {
    size_t nal_start = pos + prefix;
    size_t next_prefix = 0;
    size_t next_pos = find_annexb_start(data, size, nal_start, &next_prefix);
    if (nal_start < next_pos) {
      uint8_t nal_type = data[nal_start] & 0x1fu;
      size_t nal_total = next_pos - pos;
      if (nal_type == 7) {
        *has_sps = true;
        if (nal_total <= sizeof(enc->sps)) {
          memcpy(enc->sps, data + pos, nal_total);
          enc->sps_len = nal_total;
        } else {
          enc->sps_len = 0;
        }
      } else if (nal_type == 8) {
        *has_pps = true;
        if (nal_total <= sizeof(enc->pps)) {
          memcpy(enc->pps, data + pos, nal_total);
          enc->pps_len = nal_total;
        } else {
          enc->pps_len = 0;
        }
      } else if (nal_type == 5) {
        *has_idr = true;
        *has_vcl = true;
      } else if (nal_type >= 1 && nal_type <= 4) {
        *has_vcl = true;
      }
    }
    pos = next_pos;
    prefix = next_prefix;
  }
}

static void v4l2_reclaim_output(vt_v4l2_enc *enc) {
  for (;;) {
    struct v4l2_plane planes[VT_V4L2_MAX_PLANES];
    struct v4l2_buffer buf;
    memset(planes, 0, sizeof(planes));
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.m.planes = planes;
    buf.length = enc->out_num_planes;
    if (v4l2_xioctl(enc->fd, VIDIOC_DQBUF, &buf) != 0) {
      return;
    }
    if (buf.index < enc->out_count) {
      enc->out_bufs[buf.index].queued = false;
    }
  }
}

static bool copy_nv12(const vt_video *frame, struct SwsContext **scale,
                      uint8_t *dst_y, uint32_t y_stride, uint8_t *dst_uv,
                      uint32_t uv_stride) {
  if (frame->format == VT_PIXFMT_YUV420P) {
    uint32_t cw = frame->width / 2u;
    uint32_t ch = frame->height / 2u;
    for (uint32_t y = 0; y < frame->height; y++) {
      memcpy(dst_y + (size_t)y * y_stride,
             frame->planes[0] + (size_t)y * frame->plane_pitch[0],
             frame->width);
    }
    uint8_t uv_row[VT_VIDEO_MAX_WIDTH];
    for (uint32_t y = 0; y < ch; y++) {
      uint8_t *duv = dst_uv + (size_t)y * uv_stride;
      const uint8_t *su = frame->planes[1] + (size_t)y * frame->plane_pitch[1];
      const uint8_t *sv = frame->planes[2] + (size_t)y * frame->plane_pitch[2];
      for (uint32_t x = 0; x < cw; x++) {
        uv_row[2u * x] = su[x];
        uv_row[2u * x + 1u] = sv[x];
      }
      memcpy(duv, uv_row, frame->width);
    }
  } else {
    int sws_flags = SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND;
    struct SwsContext *prev = *scale;
    *scale = sws_getCachedContext(*scale, (int)frame->width, (int)frame->height,
                                  AV_PIX_FMT_RGB565, (int)frame->width,
                                  (int)frame->height, AV_PIX_FMT_NV12,
                                  sws_flags, NULL, NULL, NULL);
    if (*scale && *scale != prev) {
      int cs = (size_t)frame->width * frame->height >= 1280u * 720u
                   ? SWS_CS_ITU709
                   : SWS_CS_ITU601;
      const int *coeffs = sws_getCoefficients(cs);
      (void)sws_setColorspaceDetails(*scale, coeffs, 1, coeffs, 0, 0, 1 << 16,
                                     1 << 16);
    }
    const uint8_t *source[4] = {(const uint8_t *)frame->pixels};
    int src_stride[4] = {(int)frame->pitch_bytes};
    uint8_t *target[4] = {dst_y, dst_uv, NULL, NULL};
    int dst_stride[4] = {(int)y_stride, (int)uv_stride, 0, 0};
    if (!*scale || sws_scale(*scale, source, src_stride, 0, (int)frame->height,
                             target, dst_stride) != (int)frame->height) {
      return false;
    }
  }
  return true;
}

static size_t v4l2_encoder_encode(vt_v4l2_enc *enc, struct SwsContext **scale,
                                  int64_t *pts, const vt_video *frame,
                                  unsigned bitrate_kbps, bool force_key,
                                  uint8_t *bytes, size_t capacity, bool *key) {
  if (enc->bitrate_kbps != bitrate_kbps) {
    if (v4l2_apply_bitrate(enc->fd, enc->width, enc->height, enc->fps,
                           bitrate_kbps, true, enc->is_venus)) {
      enc->bitrate_kbps = bitrate_kbps;
    }
  }
  v4l2_reclaim_output(enc);

  uint32_t out_idx = enc->out_count;
  for (uint32_t i = 0; i < enc->out_count; i++) {
    if (!enc->out_bufs[i].queued) {
      out_idx = i;
      break;
    }
  }
  if (out_idx == enc->out_count) {
    return 0;
  }

  uint8_t *dst_y = enc->out_bufs[out_idx].ptr[0];
  uint8_t *dst_uv = enc->out_num_planes == 2
                        ? (uint8_t *)enc->out_bufs[out_idx].ptr[1]
                        : dst_y + enc->uv_offset;
  if (!copy_nv12(frame, scale, dst_y, enc->y_stride, dst_uv, enc->uv_stride))
    return 0;

  /* qcom-venus 4.2.x firmware can reset the SoC on mid-stream sync-frame
   * requests; rely on its 1-second GOP cadence instead */
  if (force_key && !enc->is_venus) {
    (void)v4l2_set_ctrl(enc->fd, V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 1);
  }

  struct v4l2_plane out_planes[VT_V4L2_MAX_PLANES];
  struct v4l2_buffer out_buf;
  memset(out_planes, 0, sizeof(out_planes));
  memset(&out_buf, 0, sizeof(out_buf));
  out_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
  out_buf.memory = V4L2_MEMORY_MMAP;
  out_buf.index = out_idx;
  out_buf.m.planes = out_planes;
  out_buf.length = enc->out_num_planes;
  int64_t frame_num = (*pts)++;
  int64_t ts = ((frame_num + 1) * INT64_C(1000000)) /
               (int64_t)(enc->fps ? enc->fps : 1u);
  time_t expect_sec = (time_t)(ts / 1000000);
  suseconds_t expect_usec = (suseconds_t)(ts % 1000000);
  out_buf.timestamp.tv_sec = expect_sec;
  out_buf.timestamp.tv_usec = expect_usec;
  for (uint32_t pl = 0; pl < enc->out_num_planes; pl++) {
    out_planes[pl].bytesused = enc->out_sizeimage[pl];
  }
  if (v4l2_xioctl(enc->fd, VIDIOC_QBUF, &out_buf) != 0) {
    return 0;
  }
  enc->out_bufs[out_idx].queued = true;

  /* wait for the next encoded access unit, accumulating split SPS/PPS
   * buffers without dropping completed VCL frames from the DPB chain */
  int64_t deadline = v4l2_now_ms() + VT_V4L2_POLL_MS;
  for (unsigned attempt = 0; attempt < 8; attempt++) {
    int64_t rem = deadline - v4l2_now_ms();
    if (rem <= 0) {
      break;
    }
    struct pollfd pfd = {.fd = enc->fd, .events = POLLIN};
    int prc;
    do {
      prc = poll(&pfd, 1, (int)rem);
    } while (prc < 0 && errno == EINTR);
    if (prc <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) ||
        !(pfd.revents & POLLIN)) {
      break;
    }

    struct v4l2_plane cap_plane;
    struct v4l2_buffer cap_buf;
    memset(&cap_plane, 0, sizeof(cap_plane));
    memset(&cap_buf, 0, sizeof(cap_buf));
    cap_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    cap_buf.memory = V4L2_MEMORY_MMAP;
    cap_buf.m.planes = &cap_plane;
    cap_buf.length = 1;
    if (v4l2_xioctl(enc->fd, VIDIOC_DQBUF, &cap_buf) != 0) {
      if (errno == EAGAIN) {
        continue;
      }
      break;
    }
    if (cap_buf.index >= enc->cap_count) {
      break;
    }

    uint32_t cap_idx = cap_buf.index;
    size_t offset = cap_plane.data_offset;
    size_t used = cap_plane.bytesused;
    size_t pkt_len = used > offset && used <= enc->cap_bufs[cap_idx].len[0]
                         ? used - offset
                         : 0;
    const uint8_t *pkt_data =
        (const uint8_t *)enc->cap_bufs[cap_idx].ptr[0] + offset;
    bool has_sps = false;
    bool has_pps = false;
    bool has_idr = false;
    bool has_vcl = false;
    if (pkt_len) {
      v4l2_inspect_h264(enc, pkt_data, pkt_len, &has_sps, &has_pps, &has_idr,
                        &has_vcl);
    }
    /* qcom-venus sets V4L2_BUF_FLAG_KEYFRAME on non-IDR I-slices (NAL 1),
     * which libopenh264 cannot use as a random-access entry point */
    bool is_key =
        enc->is_venus
            ? has_idr
            : (((cap_buf.flags & V4L2_BUF_FLAG_KEYFRAME) != 0) || has_idr);
    bool cap_has_ts =
        cap_buf.timestamp.tv_sec > 0 || cap_buf.timestamp.tv_usec > 0;
    bool stale_vcl = has_vcl && cap_has_ts &&
                     (cap_buf.timestamp.tv_sec != expect_sec ||
                      cap_buf.timestamp.tv_usec != expect_usec);
    size_t out_len = 0;
    if (pkt_len && has_vcl && !stale_vcl) {
      /* always keep SPS ahead of PPS when prepending cached parameter sets */
      size_t pre_sps = (is_key && (!has_sps || !has_pps)) ? enc->sps_len : 0;
      size_t pre_pps = (is_key && !has_pps) ? enc->pps_len : 0;
      if (pre_sps + pre_pps + pkt_len <= capacity) {
        size_t pos = 0;
        if (pre_sps) {
          memcpy(bytes + pos, enc->sps, pre_sps);
          pos += pre_sps;
        }
        if (pre_pps) {
          memcpy(bytes + pos, enc->pps, pre_pps);
          pos += pre_pps;
        }
        memcpy(bytes + pos, pkt_data, pkt_len);
        out_len = pos + pkt_len;
        *key = is_key;
      }
    }

    memset(&cap_plane, 0, sizeof(cap_plane));
    memset(&cap_buf, 0, sizeof(cap_buf));
    cap_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    cap_buf.memory = V4L2_MEMORY_MMAP;
    cap_buf.index = cap_idx;
    cap_buf.m.planes = &cap_plane;
    cap_buf.length = 1;
    (void)v4l2_xioctl(enc->fd, VIDIOC_QBUF, &cap_buf);
    v4l2_reclaim_output(enc);

    if (has_vcl && !stale_vcl) {
      return out_len;
    }
  }
  v4l2_reclaim_output(enc);
  return 0;
}

typedef struct {
  int fd;
  uint32_t width;
  uint32_t height;
  uint32_t coded_width;
  uint32_t coded_height;
  uint32_t crop_left;
  uint32_t crop_top;
  uint32_t vis_width;
  uint32_t vis_height;
  uint32_t cap_pixfmt;
  uint32_t cap_num_planes;
  uint32_t y_stride;
  uint32_t uv_stride;
  size_t uv_offset;
  uint32_t colorspace;
  uint32_t quantization;
  uint32_t out_count;
  uint32_t cap_count;
  vt_v4l2_buf out_bufs[VT_V4L2_DEC_OUT_BUFS];
  vt_v4l2_buf cap_bufs[VT_V4L2_DEC_MAX_BUFS];
  bool out_streaming;
  bool cap_streaming;
  bool got_first_frame;
  unsigned buffered_frames;
  int64_t frame_num;
} vt_v4l2_dec;

static uint32_t v4l2_mode_to_fourcc(vt_video_codec mode) {
  if (mode == VT_VIDEO_H264) {
    return V4L2_PIX_FMT_H264;
  }
#ifdef V4L2_PIX_FMT_HEVC
  if (mode == VT_VIDEO_HEVC) {
    return V4L2_PIX_FMT_HEVC;
  }
#endif
  return 0;
}

static int v4l2_open_decoder_device(uint32_t coded_fourcc, uint32_t width,
                                    uint32_t height, uint32_t *cap_pixfmt,
                                    char *path_out, size_t path_cap,
                                    char *driver_out, size_t driver_cap) {
  if (!coded_fourcc) {
    return -1;
  }
  for (int dev = 0; dev < 64; dev++) {
    char path[32];
    snprintf(path, sizeof(path), "/dev/video%d", dev);
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
      continue;
    }
    struct v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (v4l2_xioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
      uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                          ? cap.device_caps
                          : cap.capabilities;
      if ((caps & V4L2_CAP_VIDEO_M2M_MPLANE) && (caps & V4L2_CAP_STREAMING) &&
          v4l2_has_format(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
                          coded_fourcc)) {
        uint32_t fmt = 0;
        if (v4l2_has_format(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
                            V4L2_PIX_FMT_NV12)) {
          fmt = V4L2_PIX_FMT_NV12;
        } else if (v4l2_has_format(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
                                   V4L2_PIX_FMT_NV12M)) {
          fmt = V4L2_PIX_FMT_NV12M;
        }
        if (fmt && (!width || !height ||
                    v4l2_size_supported(fd, coded_fourcc, width, height))) {
          if (cap_pixfmt) {
            *cap_pixfmt = fmt;
          }
          if (path_out && path_cap) {
            snprintf(path_out, path_cap, "%s", path);
          }
          if (driver_out && driver_cap) {
            snprintf(driver_out, driver_cap, "%.31s", (const char *)cap.driver);
          }
          return fd;
        }
      }
    }
    close(fd);
  }
  return -1;
}

static bool v4l2_decoder_available(vt_video_codec mode) {
  if (video_decoder_pref() == VT_HW_PREF_SOFTWARE) {
    return false;
  }
  uint32_t fourcc = v4l2_mode_to_fourcc(mode);
  if (!fourcc) {
    return false;
  }
  static _Atomic int cached_h264 = -1;
  static _Atomic int cached_hevc = -1;
  _Atomic int *slot = mode == VT_VIDEO_HEVC ? &cached_hevc : &cached_h264;
  int v = atomic_load_explicit(slot, memory_order_relaxed);
  if (v >= 0) {
    return v != 0;
  }
  int fd = v4l2_open_decoder_device(fourcc, 0, 0, NULL, NULL, 0, NULL, 0);
  v = fd >= 0 ? 1 : 0;
  if (fd >= 0) {
    close(fd);
  }
  atomic_store_explicit(slot, v, memory_order_relaxed);
  return v != 0;
}

static void v4l2_decoder_teardown_capture(vt_v4l2_dec *dec) {
  if (dec->fd >= 0 && dec->cap_streaming) {
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    (void)v4l2_xioctl(dec->fd, VIDIOC_STREAMOFF, &t);
    dec->cap_streaming = false;
  }
  uint32_t cap_count = dec->cap_count;
  v4l2_unmap_bufs(dec->cap_bufs, cap_count);
  dec->cap_count = 0;
  if (dec->fd >= 0 && cap_count) {
    v4l2_reqbufs_release(dec->fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
  }
}

static void v4l2_decoder_close(vt_v4l2_dec **slot) {
  if (!slot || !*slot) {
    return;
  }
  vt_v4l2_dec *dec = *slot;
  /* stop bitstream output before releasing capture buffers */
  if (dec->fd >= 0 && dec->out_streaming) {
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    (void)v4l2_xioctl(dec->fd, VIDIOC_STREAMOFF, &t);
    dec->out_streaming = false;
  }
  v4l2_decoder_teardown_capture(dec);
  uint32_t out_count = dec->out_count;
  v4l2_unmap_bufs(dec->out_bufs, out_count);
  dec->out_count = 0;
  if (dec->fd >= 0) {
    if (out_count) {
      v4l2_reqbufs_release(dec->fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
    }
    close(dec->fd);
  }
  free(dec);
  *slot = NULL;
}

static vt_v4l2_dec *v4l2_decoder_open(vt_video_codec mode, unsigned width,
                                      unsigned height) {
  uint32_t fourcc = v4l2_mode_to_fourcc(mode);
  if (!fourcc) {
    return NULL;
  }
  uint32_t cap_pixfmt = 0;
  char path[32] = {0};
  char driver[32] = {0};
  int fd = v4l2_open_decoder_device(fourcc, width, height, &cap_pixfmt, path,
                                    sizeof(path), driver, sizeof(driver));
  if (fd < 0) {
    return NULL;
  }
  vt_v4l2_dec *dec = calloc(1, sizeof(*dec));
  if (!dec) {
    close(fd);
    return NULL;
  }
  dec->fd = fd;
  dec->width = width;
  dec->height = height;
  dec->cap_pixfmt = cap_pixfmt;

  struct v4l2_event_subscription sub;
  memset(&sub, 0, sizeof(sub));
  sub.type = V4L2_EVENT_SOURCE_CHANGE;
  if (v4l2_xioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &sub) != 0) {
    goto fail;
  }

  size_t pixels = (size_t)width * height;
  uint32_t out_size = (uint32_t)(pixels > 512u * 1024u ? pixels : 512u * 1024u);
  if (out_size > 4u * 1024u * 1024u) {
    out_size = 4u * 1024u * 1024u;
  }
  struct v4l2_format out_fmt;
  memset(&out_fmt, 0, sizeof(out_fmt));
  out_fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
  out_fmt.fmt.pix_mp.width = width;
  out_fmt.fmt.pix_mp.height = height;
  out_fmt.fmt.pix_mp.pixelformat = fourcc;
  out_fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
  out_fmt.fmt.pix_mp.num_planes = 1;
  out_fmt.fmt.pix_mp.plane_fmt[0].sizeimage = out_size;
  if (v4l2_xioctl(fd, VIDIOC_S_FMT, &out_fmt) != 0 ||
      out_fmt.fmt.pix_mp.pixelformat != fourcc) {
    goto fail;
  }

  struct v4l2_requestbuffers req;
  memset(&req, 0, sizeof(req));
  req.count = VT_V4L2_DEC_OUT_BUFS;
  req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
  req.memory = V4L2_MEMORY_MMAP;
  if (v4l2_xioctl(fd, VIDIOC_REQBUFS, &req) != 0 || req.count == 0) {
    goto fail;
  }
  dec->out_count =
      req.count > VT_V4L2_DEC_OUT_BUFS ? VT_V4L2_DEC_OUT_BUFS : req.count;

  for (uint32_t i = 0; i < dec->out_count; i++) {
    struct v4l2_plane plane;
    struct v4l2_buffer buf;
    memset(&plane, 0, sizeof(plane));
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = i;
    buf.m.planes = &plane;
    buf.length = 1;
    if (v4l2_xioctl(fd, VIDIOC_QUERYBUF, &buf) != 0) {
      goto fail;
    }
    void *mem = mmap(NULL, plane.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                     (off_t)plane.m.mem_offset);
    if (mem == MAP_FAILED) {
      goto fail;
    }
    dec->out_bufs[i].ptr[0] = mem;
    dec->out_bufs[i].len[0] = plane.length;
  }

  enum v4l2_buf_type out_type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
  if (v4l2_xioctl(fd, VIDIOC_STREAMON, &out_type) != 0) {
    goto fail;
  }
  dec->out_streaming = true;

  fprintf(stderr, "%s hardware decoder: %s (%s) %ux%u\n",
          mode == VT_VIDEO_HEVC ? "HEVC" : "H.264", path, driver, width,
          height);
  return dec;

fail:
  v4l2_decoder_close(&dec);
  return NULL;
}

static bool v4l2_decoder_setup_capture(vt_v4l2_dec *dec) {
  v4l2_decoder_teardown_capture(dec);

  struct v4l2_format cap_fmt;
  memset(&cap_fmt, 0, sizeof(cap_fmt));
  cap_fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
  if (v4l2_xioctl(dec->fd, VIDIOC_G_FMT, &cap_fmt) != 0) {
    return false;
  }
  if (cap_fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12 &&
      cap_fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12M) {
    cap_fmt.fmt.pix_mp.pixelformat = dec->cap_pixfmt;
    cap_fmt.fmt.pix_mp.num_planes =
        dec->cap_pixfmt == V4L2_PIX_FMT_NV12M ? 2 : 1;
    if (v4l2_xioctl(dec->fd, VIDIOC_S_FMT, &cap_fmt) != 0 ||
        (cap_fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12 &&
         cap_fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12M)) {
      return false;
    }
  }
  dec->cap_pixfmt = cap_fmt.fmt.pix_mp.pixelformat;
  uint32_t planes = dec->cap_pixfmt == V4L2_PIX_FMT_NV12M ? 2 : 1;
  if (cap_fmt.fmt.pix_mp.num_planes != planes || !cap_fmt.fmt.pix_mp.width ||
      !cap_fmt.fmt.pix_mp.height) {
    return false;
  }
  dec->cap_num_planes = planes;
  dec->coded_width = cap_fmt.fmt.pix_mp.width;
  dec->coded_height = cap_fmt.fmt.pix_mp.height;
  dec->colorspace = cap_fmt.fmt.pix_mp.colorspace;
  dec->quantization = cap_fmt.fmt.pix_mp.quantization;
  dec->y_stride = cap_fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
  if (dec->y_stride < dec->coded_width) {
    dec->y_stride = dec->coded_width;
  }
  if (planes == 1) {
    dec->uv_stride = dec->y_stride;
    dec->uv_offset = (size_t)dec->y_stride * dec->coded_height;
  } else {
    dec->uv_stride = cap_fmt.fmt.pix_mp.plane_fmt[1].bytesperline;
    if (dec->uv_stride < dec->coded_width) {
      dec->uv_stride = dec->coded_width;
    }
    dec->uv_offset = 0;
  }

  /* query visible compose crop rectangle */
  struct v4l2_selection sel;
  memset(&sel, 0, sizeof(sel));
  sel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  sel.target = V4L2_SEL_TGT_COMPOSE;
  if (v4l2_xioctl(dec->fd, VIDIOC_G_SELECTION, &sel) == 0 && sel.r.left >= 0 &&
      sel.r.top >= 0 && sel.r.width > 0 && sel.r.height > 0 &&
      (uint32_t)sel.r.left + sel.r.width <= dec->coded_width &&
      (uint32_t)sel.r.top + sel.r.height <= dec->coded_height) {
    dec->crop_left = (uint32_t)sel.r.left;
    dec->crop_top = (uint32_t)sel.r.top;
    dec->vis_width = sel.r.width;
    dec->vis_height = sel.r.height;
  } else {
    dec->crop_left = 0;
    dec->crop_top = 0;
    dec->vis_width = dec->coded_width;
    dec->vis_height = dec->coded_height;
  }

  int32_t min_cap = 4;
  (void)v4l2_get_ctrl(dec->fd, V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, &min_cap);
  uint32_t want_cap = min_cap > 0 ? (uint32_t)min_cap + 2u : 6u;
  if (want_cap < 6u) {
    want_cap = 6u;
  }
  if (want_cap > VT_V4L2_DEC_MAX_BUFS) {
    want_cap = VT_V4L2_DEC_MAX_BUFS;
  }

  struct v4l2_requestbuffers req;
  memset(&req, 0, sizeof(req));
  req.count = want_cap;
  req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
  req.memory = V4L2_MEMORY_MMAP;
  if (v4l2_xioctl(dec->fd, VIDIOC_REQBUFS, &req) != 0 || req.count == 0) {
    return false;
  }
  dec->cap_count =
      req.count > VT_V4L2_DEC_MAX_BUFS ? VT_V4L2_DEC_MAX_BUFS : req.count;

  for (uint32_t i = 0; i < dec->cap_count; i++) {
    struct v4l2_plane cap_planes[VT_V4L2_MAX_PLANES];
    struct v4l2_buffer buf;
    memset(cap_planes, 0, sizeof(cap_planes));
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = i;
    buf.m.planes = cap_planes;
    buf.length = dec->cap_num_planes;
    if (v4l2_xioctl(dec->fd, VIDIOC_QUERYBUF, &buf) != 0) {
      v4l2_decoder_teardown_capture(dec);
      return false;
    }
    for (uint32_t pl = 0; pl < dec->cap_num_planes; pl++) {
      void *mem = mmap(NULL, cap_planes[pl].length, PROT_READ | PROT_WRITE,
                       MAP_SHARED, dec->fd, (off_t)cap_planes[pl].m.mem_offset);
      if (mem == MAP_FAILED) {
        v4l2_decoder_teardown_capture(dec);
        return false;
      }
      dec->cap_bufs[i].ptr[pl] = mem;
      dec->cap_bufs[i].len[pl] = cap_planes[pl].length;
    }

    memset(cap_planes, 0, sizeof(cap_planes));
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = i;
    buf.m.planes = cap_planes;
    buf.length = dec->cap_num_planes;
    if (v4l2_xioctl(dec->fd, VIDIOC_QBUF, &buf) != 0) {
      v4l2_decoder_teardown_capture(dec);
      return false;
    }
    dec->cap_bufs[i].queued = true;
  }

  enum v4l2_buf_type cap_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
  if (v4l2_xioctl(dec->fd, VIDIOC_STREAMON, &cap_type) != 0) {
    v4l2_decoder_teardown_capture(dec);
    return false;
  }
  dec->cap_streaming = true;
  return true;
}

static bool v4l2_decoder_drain_events(vt_v4l2_dec *dec, bool *reconfigured) {
  if (reconfigured) {
    *reconfigured = false;
  }
  for (;;) {
    struct v4l2_event ev;
    memset(&ev, 0, sizeof(ev));
    if (v4l2_xioctl(dec->fd, VIDIOC_DQEVENT, &ev) != 0) {
      return true;
    }
    if (ev.type == V4L2_EVENT_SOURCE_CHANGE &&
        (ev.u.src_change.changes & V4L2_EVENT_SRC_CH_RESOLUTION)) {
      if (!v4l2_decoder_setup_capture(dec)) {
        return false;
      }
      if (reconfigured) {
        *reconfigured = true;
      }
    }
  }
}

static bool v4l2_decoder_flush(vt_v4l2_dec *dec) {
  if (!dec || dec->fd < 0) {
    return false;
  }
  enum v4l2_buf_type out_type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
  if (dec->out_streaming) {
    if (v4l2_xioctl(dec->fd, VIDIOC_STREAMOFF, &out_type) != 0) {
      return false;
    }
    dec->out_streaming = false;
  }
  for (uint32_t i = 0; i < dec->out_count; i++) {
    dec->out_bufs[i].queued = false;
  }
  if (dec->cap_streaming) {
    enum v4l2_buf_type cap_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (v4l2_xioctl(dec->fd, VIDIOC_STREAMOFF, &cap_type) != 0) {
      return false;
    }
    dec->cap_streaming = false;
    for (uint32_t i = 0; i < dec->cap_count; i++) {
      struct v4l2_plane cap_planes[VT_V4L2_MAX_PLANES];
      struct v4l2_buffer buf;
      memset(cap_planes, 0, sizeof(cap_planes));
      memset(&buf, 0, sizeof(buf));
      buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
      buf.memory = V4L2_MEMORY_MMAP;
      buf.index = i;
      buf.m.planes = cap_planes;
      buf.length = dec->cap_num_planes;
      if (v4l2_xioctl(dec->fd, VIDIOC_QBUF, &buf) != 0) {
        return false;
      }
      dec->cap_bufs[i].queued = true;
    }
    if (v4l2_xioctl(dec->fd, VIDIOC_STREAMON, &cap_type) != 0) {
      return false;
    }
    dec->cap_streaming = true;
  }
  if (v4l2_xioctl(dec->fd, VIDIOC_STREAMON, &out_type) != 0) {
    return false;
  }
  dec->out_streaming = true;
  dec->buffered_frames = 0;
  return true;
}

static void v4l2_dec_reclaim_output(vt_v4l2_dec *dec) {
  for (;;) {
    struct v4l2_plane plane;
    struct v4l2_buffer buf;
    memset(&plane, 0, sizeof(plane));
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.m.planes = &plane;
    buf.length = 1;
    if (v4l2_xioctl(dec->fd, VIDIOC_DQBUF, &buf) != 0) {
      return;
    }
    if (buf.index < dec->out_count) {
      dec->out_bufs[buf.index].queued = false;
    }
  }
}

static void nv12_to_i420(uint8_t *dst_y, uint8_t *dst_u, uint8_t *dst_v,
                         const uint8_t *src_y, uint32_t y_stride,
                         const uint8_t *src_uv, uint32_t uv_stride,
                         uint32_t width, uint32_t height) {
  for (uint32_t y = 0; y < height; y++) {
    memcpy(dst_y + (size_t)y * width, src_y + (size_t)y * y_stride, width);
  }
  uint32_t cw = width / 2u;
  uint32_t ch = height / 2u;
  /* burst-copy each row from uncached V4L2 DMA memory before de-interleaving */
  uint8_t uv_row[VT_VIDEO_MAX_WIDTH];
  for (uint32_t y = 0; y < ch; y++) {
    memcpy(uv_row, src_uv + (size_t)y * uv_stride, width);
    uint8_t *du = dst_u + (size_t)y * cw;
    uint8_t *dv = dst_v + (size_t)y * cw;
    for (uint32_t x = 0; x < cw; x++) {
      du[x] = uv_row[2u * x];
      dv[x] = uv_row[2u * x + 1u];
    }
  }
}

static int v4l2_colorspace_to_sws(uint32_t cs, uint32_t width,
                                  uint32_t height) {
  if (cs == V4L2_COLORSPACE_REC709) {
    return SWS_CS_ITU709;
  }
  if (cs == V4L2_COLORSPACE_SMPTE170M || cs == V4L2_COLORSPACE_470_SYSTEM_BG) {
    return SWS_CS_ITU601;
  }
  return (size_t)width * height >= 1280u * 720u ? SWS_CS_ITU709 : SWS_CS_ITU601;
}

static vt_decode_result
v4l2_decoder_decode(vt_v4l2_dec *dec, struct SwsContext **scale, int *sws_cs,
                    int *sws_range, uint32_t width, uint32_t height,
                    const uint8_t *bytes, size_t size, uint64_t frame_id,
                    uint64_t *out_frame_id, uint8_t *out_yuv,
                    uint16_t *out_rgb565) {
  v4l2_dec_reclaim_output(dec);
  uint32_t out_idx = dec->out_count;
  for (uint32_t i = 0; i < dec->out_count; i++) {
    if (!dec->out_bufs[i].queued) {
      out_idx = i;
      break;
    }
  }
  if (out_idx == dec->out_count) {
    struct pollfd pfd = {
        .fd = dec->fd,
        .events = POLLOUT | POLLPRI,
    };
    int prc;
    do {
      prc = poll(&pfd, 1, 50);
    } while (prc < 0 && errno == EINTR);
    if (prc > 0 && (pfd.revents & POLLPRI) &&
        !v4l2_decoder_drain_events(dec, NULL)) {
      return VT_DECODE_ERROR;
    }
    v4l2_dec_reclaim_output(dec);
    for (uint32_t i = 0; i < dec->out_count; i++) {
      if (!dec->out_bufs[i].queued) {
        out_idx = i;
        break;
      }
    }
    if (out_idx == dec->out_count) {
      return VT_DECODE_ERROR;
    }
  }
  if (size > dec->out_bufs[out_idx].len[0]) {
    return VT_DECODE_ERROR;
  }

  memcpy(dec->out_bufs[out_idx].ptr[0], bytes, size);
  struct v4l2_plane out_plane;
  struct v4l2_buffer out_buf;
  memset(&out_plane, 0, sizeof(out_plane));
  memset(&out_buf, 0, sizeof(out_buf));
  out_plane.bytesused = (uint32_t)size;
  out_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
  out_buf.memory = V4L2_MEMORY_MMAP;
  out_buf.index = out_idx;
  out_buf.m.planes = &out_plane;
  out_buf.length = 1;
  uint64_t tag = frame_id ? frame_id : (uint64_t)(++dec->frame_num);
  out_buf.timestamp.tv_sec = (time_t)(tag / 1000000u);
  out_buf.timestamp.tv_usec = (suseconds_t)(tag % 1000000u);
  if (v4l2_xioctl(dec->fd, VIDIOC_QBUF, &out_buf) != 0) {
    return VT_DECODE_ERROR;
  }
  dec->out_bufs[out_idx].queued = true;

  int64_t deadline =
      v4l2_now_ms() +
      (dec->cap_streaming ? VT_V4L2_POLL_MS : VT_V4L2_INIT_POLL_MS);
  for (;;) {
    int64_t rem = deadline - v4l2_now_ms();
    if (rem <= 0) {
      break;
    }
    struct pollfd pfd = {
        .fd = dec->fd,
        .events = (short)(POLLPRI | (dec->cap_streaming ? POLLIN : 0)),
    };
    int prc;
    do {
      prc = poll(&pfd, 1, (int)rem);
    } while (prc < 0 && errno == EINTR);
    if (prc <= 0) {
      break;
    }
    if (pfd.revents & POLLPRI) {
      bool reconfigured = false;
      if (!v4l2_decoder_drain_events(dec, &reconfigured)) {
        v4l2_dec_reclaim_output(dec);
        return VT_DECODE_ERROR;
      }
      if (reconfigured || !(pfd.revents & POLLIN)) {
        continue;
      }
    }
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
      v4l2_dec_reclaim_output(dec);
      return VT_DECODE_ERROR;
    }
    if (!dec->cap_streaming || !(pfd.revents & POLLIN)) {
      continue;
    }

    struct v4l2_plane cap_planes[VT_V4L2_MAX_PLANES];
    struct v4l2_buffer cap_buf;
    memset(cap_planes, 0, sizeof(cap_planes));
    memset(&cap_buf, 0, sizeof(cap_buf));
    cap_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    cap_buf.memory = V4L2_MEMORY_MMAP;
    cap_buf.m.planes = cap_planes;
    cap_buf.length = dec->cap_num_planes;
    if (v4l2_xioctl(dec->fd, VIDIOC_DQBUF, &cap_buf) != 0) {
      if (errno == EAGAIN) {
        continue;
      }
      if (errno == EPIPE) {
        bool reconfigured = false;
        if (!v4l2_decoder_drain_events(dec, &reconfigured)) {
          v4l2_dec_reclaim_output(dec);
          return VT_DECODE_ERROR;
        }
        if (!reconfigured) {
          /* capture drained before SOURCE_CHANGE; wait on POLLPRI only */
          v4l2_decoder_teardown_capture(dec);
        }
        continue;
      }
      v4l2_dec_reclaim_output(dec);
      return VT_DECODE_ERROR;
    }
    if (cap_buf.index >= dec->cap_count) {
      v4l2_dec_reclaim_output(dec);
      return VT_DECODE_ERROR;
    }
    uint32_t cap_idx = cap_buf.index;
    uint64_t decoded_id =
        (cap_buf.timestamp.tv_sec > 0 || cap_buf.timestamp.tv_usec > 0)
            ? (uint64_t)cap_buf.timestamp.tv_sec * 1000000u +
                  (uint64_t)cap_buf.timestamp.tv_usec
            : 0;
    bool empty_last =
        (cap_buf.flags & V4L2_BUF_FLAG_LAST) && cap_planes[0].bytesused == 0;
    if (empty_last) {
      bool reconfigured = false;
      if (!v4l2_decoder_drain_events(dec, &reconfigured)) {
        v4l2_dec_reclaim_output(dec);
        return VT_DECODE_ERROR;
      }
      if (!reconfigured) {
        v4l2_decoder_teardown_capture(dec);
      }
      v4l2_dec_reclaim_output(dec);
      continue;
    }
    bool ok = false;
    bool size_ok = dec->vis_width >= width && dec->vis_height >= height &&
                   dec->vis_width <= ((width + 15u) & ~15u) &&
                   dec->vis_height <= ((height + 15u) & ~15u);
    if (!empty_last && !(cap_buf.flags & V4L2_BUF_FLAG_ERROR) &&
        cap_planes[0].bytesused > 0 && size_ok) {
      size_t y_off = cap_planes[0].data_offset +
                     (size_t)dec->crop_top * dec->y_stride + dec->crop_left;
      size_t y_end = y_off + (size_t)(height - 1u) * dec->y_stride + width;
      size_t uv_plane_idx = dec->cap_num_planes == 2 ? 1u : 0u;
      size_t uv_off = cap_planes[uv_plane_idx].data_offset + dec->uv_offset +
                      (size_t)(dec->crop_top / 2u) * dec->uv_stride +
                      (dec->crop_left & ~1u);
      size_t uv_end =
          uv_off + (size_t)(height / 2u - 1u) * dec->uv_stride + width;
      if (y_end <= dec->cap_bufs[cap_idx].len[0] &&
          uv_end <= dec->cap_bufs[cap_idx].len[uv_plane_idx]) {
        const uint8_t *src_y =
            (const uint8_t *)dec->cap_bufs[cap_idx].ptr[0] + y_off;
        const uint8_t *src_uv =
            (const uint8_t *)dec->cap_bufs[cap_idx].ptr[uv_plane_idx] + uv_off;
        if (out_yuv) {
          size_t y_size = (size_t)width * height;
          size_t uv_size = (size_t)(width / 2u) * (height / 2u);
          nv12_to_i420(out_yuv, out_yuv + y_size, out_yuv + y_size + uv_size,
                       src_y, dec->y_stride, src_uv, dec->uv_stride, width,
                       height);
          ok = true;
        } else if (out_rgb565) {
          struct SwsContext *prev = *scale;
          *scale = sws_getCachedContext(
              *scale, (int)width, (int)height, AV_PIX_FMT_NV12, (int)width,
              (int)height, AV_PIX_FMT_RGB565, SWS_BILINEAR | SWS_ACCURATE_RND,
              NULL, NULL, NULL);
          int want_cs = v4l2_colorspace_to_sws(dec->colorspace, width, height);
          int want_range =
              dec->quantization == V4L2_QUANTIZATION_FULL_RANGE ? 1 : 0;
          if (*scale && (*scale != prev || *sws_cs != want_cs ||
                         *sws_range != want_range)) {
            const int *coeffs = sws_getCoefficients(want_cs);
            (void)sws_setColorspaceDetails(*scale, coeffs, want_range, coeffs,
                                           1, 0, 1 << 16, 1 << 16);
            *sws_cs = want_cs;
            *sws_range = want_range;
          }
          const uint8_t *src[4] = {src_y, src_uv, NULL, NULL};
          int src_stride[4] = {(int)dec->y_stride, (int)dec->uv_stride, 0, 0};
          uint8_t *dst[4] = {(uint8_t *)out_rgb565, NULL, NULL, NULL};
          int dst_stride[4] = {(int)(width * 2u), 0, 0, 0};
          ok = *scale && sws_scale(*scale, src, src_stride, 0, (int)height, dst,
                                   dst_stride) == (int)height;
        }
      }
    }

    memset(cap_planes, 0, sizeof(cap_planes));
    memset(&cap_buf, 0, sizeof(cap_buf));
    cap_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    cap_buf.memory = V4L2_MEMORY_MMAP;
    cap_buf.index = cap_idx;
    cap_buf.m.planes = cap_planes;
    cap_buf.length = dec->cap_num_planes;
    (void)v4l2_xioctl(dec->fd, VIDIOC_QBUF, &cap_buf);
    v4l2_dec_reclaim_output(dec);

    if (ok) {
      if (out_frame_id) {
        *out_frame_id = decoded_id;
      }
      dec->got_first_frame = true;
      dec->buffered_frames = 0;
      return VT_DECODE_OK;
    }
    return VT_DECODE_ERROR;
  }

  v4l2_dec_reclaim_output(dec);
  if (dec->cap_streaming && dec->buffered_frames < 4u) {
    dec->buffered_frames++;
    return VT_DECODE_BUFFERED;
  }
  return VT_DECODE_ERROR;
}
#endif

struct vt_predictive {
  AVCodecContext *context;
  AVFrame *frame;
  AVPacket *packet;
  struct SwsContext *scale;
  int sws_cs;
  int sws_range;
  int64_t pts;
  vt_video_codec mode;
#if defined(__linux__)
  AVFrame *va_surface;
  vt_v4l2_enc *v4l2;
  vt_v4l2_dec *v4l2_dec;
#endif
};

static int av_colorspace_to_sws(enum AVColorSpace spc, uint32_t width,
                                uint32_t height) {
  if (spc == AVCOL_SPC_BT709) {
    return SWS_CS_ITU709;
  }
  if (spc == AVCOL_SPC_BT470BG || spc == AVCOL_SPC_SMPTE170M) {
    return SWS_CS_ITU601;
  }
  return (size_t)width * height >= 1280u * 720u ? SWS_CS_ITU709 : SWS_CS_ITU601;
}

static const AVCodec *video_decoder(vt_video_codec mode) {
  if (mode == VT_VIDEO_HEVC) {
    return avcodec_find_decoder(AV_CODEC_ID_HEVC);
  }
  if (mode != VT_VIDEO_H264) {
    return NULL;
  }
  const AVCodec *native = avcodec_find_decoder_by_name("h264");
  return native ? native : avcodec_find_decoder_by_name("libopenh264");
}

static const AVCodec *video_encoder(vt_video_codec mode) {
  if (mode != VT_VIDEO_H264) {
    return NULL;
  }
  const AVCodec *x264 = avcodec_find_encoder_by_name("libx264");
  return x264 ? x264 : avcodec_find_encoder_by_name("libopenh264");
}

#if defined(__linux__)
static bool vaapi_h264_available(void);
#endif

bool vt_predictive_available(vt_video_codec mode) {
  if (!vt_predictive_can_decode(mode)) {
    return false;
  }
#if defined(__linux__)
  if (video_encoder_pref() == VT_HW_PREF_VAAPI)
    return mode == VT_VIDEO_H264 && vaapi_h264_available();
  if (video_encoder_pref() == VT_HW_PREF_V4L2) {
    return mode == VT_VIDEO_H264 && v4l2_h264_encoder_available();
  }
#endif
  if (video_encoder(mode)) {
    return true;
  }
#if defined(__linux__)
  if (mode == VT_VIDEO_H264 && v4l2_h264_encoder_available()) {
    return true;
  }
#endif
  return false;
}

bool vt_predictive_can_decode(vt_video_codec mode) {
#if defined(__linux__)
  if (video_decoder_pref() == VT_HW_PREF_V4L2) {
    return v4l2_decoder_available(mode);
  }
#endif
  if (video_decoder(mode) != NULL) {
    return true;
  }
#if defined(__linux__)
  return v4l2_decoder_available(mode);
#else
  return false;
#endif
}

bool vt_opus_available(void) { return true; }

void vt_predictive_close(vt_predictive **slot) {
  if (!slot) {
    return;
  }
  vt_predictive *codec = *slot;
  if (codec) {
#if defined(__linux__)
    av_frame_free(&codec->va_surface);
    v4l2_encoder_close(&codec->v4l2);
    v4l2_decoder_close(&codec->v4l2_dec);
#endif
    sws_freeContext(codec->scale);
    av_packet_free(&codec->packet);
    av_frame_free(&codec->frame);
    avcodec_free_context(&codec->context);
    free(codec);
    *slot = NULL;
  }
}

#if defined(__linux__)
static const char *vaapi_device(void) {
  const char *path = getenv("VULTITAP_VAAPI_DEVICE");
  return path && *path ? path : "/dev/dri/renderD128";
}

static bool vaapi_init(vt_predictive *codec) {
  AVCodecContext *ctx = codec->context;
  AVBufferRef *device = NULL;
  if (av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI, vaapi_device(),
                             NULL, 0) < 0)
    return false;
  ctx->hw_frames_ctx = av_hwframe_ctx_alloc(device);
  av_buffer_unref(&device);
  if (!ctx->hw_frames_ctx)
    return false;
  AVHWFramesContext *frames = (AVHWFramesContext *)ctx->hw_frames_ctx->data;
  frames->format = AV_PIX_FMT_VAAPI;
  frames->sw_format = AV_PIX_FMT_NV12;
  frames->width = ctx->width;
  frames->height = ctx->height;
  frames->initial_pool_size = 4;
  ctx->pix_fmt = frames->format;
  /* Keep recovery frames within a short rate-control window, allowing
   * at least two nominal frames at low refresh rates. */
  int64_t two_frames = 2 * ctx->bit_rate / ctx->framerate.num;
  ctx->rc_buffer_size =
      (int)(two_frames > ctx->bit_rate / 10 ? two_frames : ctx->bit_rate / 10);
  codec->va_surface = av_frame_alloc();
  /* Keep a single in-flight frame and use the same low-delay H.264 profile
   * as our software encoders so OpenH264 clients can join on any IDR. */
  return codec->va_surface && av_hwframe_ctx_init(ctx->hw_frames_ctx) >= 0 &&
         av_opt_set(ctx->priv_data, "profile", "constrained_baseline", 0) >=
             0 &&
         av_opt_set(ctx->priv_data, "coder", "cavlc", 0) >= 0 &&
         av_opt_set_int(ctx->priv_data, "async_depth", 1, 0) >= 0;
}
#endif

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
  codec->sws_cs = -1;
  codec->sws_range = -1;
  codec->context = avcodec_alloc_context3(implementation);
  codec->frame = av_frame_alloc();
  codec->packet = av_packet_alloc();
  AVCodecContext *ctx = codec->context;
  if (!ctx || !codec->frame || !codec->packet) {
    goto fail;
  }
  size_t pixels = (size_t)width * height;
  if (pixels >= 640u * 360u) {
    ctx->thread_type = FF_THREAD_SLICE;
    ctx->thread_count = pixels >= 1280u * 720u ? 4 : 2;
  } else {
    ctx->thread_count = 1;
  }
  ctx->max_pixels = VT_VIDEO_MAX_PIXELS;
  if (fps) {
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->width = (int)width;
    ctx->height = (int)height;
    ctx->pix_fmt = AV_PIX_FMT_YUV420P;
    ctx->colorspace =
        pixels >= 1280u * 720u ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
    ctx->color_primaries =
        pixels >= 1280u * 720u ? AVCOL_PRI_BT709 : AVCOL_PRI_SMPTE170M;
    ctx->color_trc =
        pixels >= 1280u * 720u ? AVCOL_TRC_BT709 : AVCOL_TRC_SMPTE170M;
    ctx->color_range = AVCOL_RANGE_MPEG;
    ctx->time_base = (AVRational){1, (int)fps};
    ctx->framerate = (AVRational){(int)fps, 1};
    ctx->bit_rate = bitrate_kbps * INT64_C(1000);
    ctx->rc_max_rate = ctx->bit_rate * 6 / 5;
    ctx->gop_size =
        pixels > 640u * 360u ? (int)(fps * 4u) : (int)((fps + 3u) / 4u);
    if (ctx->gop_size < 1) {
      ctx->gop_size = 1;
    }
    ctx->max_b_frames = 0;
    if (strcmp(implementation->name, "libx264") == 0) {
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
          av_opt_set(ctx->priv_data, "profile", "baseline", 0) < 0 ||
          av_opt_set(ctx->priv_data, "x264-params",
                     "repeat-headers=1:scenecut=0", 0) < 0 ||
          av_opt_set_int(ctx->priv_data, "forced-idr", 1, 0) < 0) {
        goto fail;
      }
#if defined(__linux__)
    } else if (strcmp(implementation->name, "h264_vaapi") == 0) {
      if (!vaapi_init(codec))
        goto fail;
#endif
    } else {
      if (av_opt_set(ctx->priv_data, "profile", "constrained_baseline", 0) <
              0 ||
          av_opt_set(ctx->priv_data, "rc_mode", "bitrate", 0) < 0 ||
          av_opt_set_int(ctx->priv_data, "allow_skip_frames", 1, 0) < 0) {
        goto fail;
      }
    }
    codec->frame->format = ctx->hw_frames_ctx ? AV_PIX_FMT_NV12 : ctx->pix_fmt;
    codec->frame->width = ctx->width;
    codec->frame->height = ctx->height;
    if (av_frame_get_buffer(codec->frame, 0) < 0) {
      goto fail;
    }
  } else {
    ctx->err_recognition = AV_EF_EXPLODE;
  }
  if (avcodec_open2(ctx, implementation, NULL) == 0) {
    return codec;
  }
fail:
  vt_predictive_close(&codec);
  return NULL;
}

#if defined(__linux__)
/* A registered FFmpeg encoder alone does not guarantee a usable driver.
 * Probe once, since stream negotiation may check availability every frame. */
static bool vaapi_h264_available(void) {
  static _Atomic int cached = -1;
  int available = atomic_load_explicit(&cached, memory_order_relaxed);
  if (available < 0) {
    vt_predictive *probe =
        open_video_codec(avcodec_find_encoder_by_name("h264_vaapi"),
                         VT_VIDEO_H264, 640, 360, 30, 1500);
    available = probe != NULL;
    vt_predictive_close(&probe);
    if (!available)
      fprintf(stderr, "VA-API H.264 encoding unavailable on %s\n",
              vaapi_device());
    atomic_store_explicit(&cached, available, memory_order_relaxed);
  }
  return available != 0;
}
#endif

static vt_predictive *open_video_encoder(vt_video_codec mode, unsigned width,
                                         unsigned height, unsigned fps,
                                         unsigned bitrate_kbps) {
#if defined(__linux__)
  vt_hw_pref pref = video_encoder_pref();
  if (pref == VT_HW_PREF_VAAPI) {
    if (mode != VT_VIDEO_H264 || !vaapi_h264_available())
      return NULL;
    vt_predictive *codec =
        open_video_codec(avcodec_find_encoder_by_name("h264_vaapi"), mode,
                         width, height, fps, bitrate_kbps);
    if (codec)
      fprintf(stderr, "H.264 encoder h264_vaapi on %s (%ux%u at %u fps)\n",
              vaapi_device(), width, height, fps);
    return codec;
  }
  if (mode == VT_VIDEO_H264 && pref != VT_HW_PREF_SOFTWARE) {
    vt_v4l2_enc *v4l2 = v4l2_encoder_open(width, height, fps, bitrate_kbps);
    if (v4l2) {
      vt_predictive *codec = calloc(1, sizeof(*codec));
      if (!codec) {
        v4l2_encoder_close(&v4l2);
        return NULL;
      }
      codec->mode = mode;
      codec->v4l2 = v4l2;
      return codec;
    }
    if (pref == VT_HW_PREF_V4L2) {
      return NULL;
    }
  }
#endif
  return open_video_codec(video_encoder(mode), mode, width, height, fps,
                          bitrate_kbps);
}

static AVFrame *prepare_encode_frame(vt_predictive *codec,
                                     const vt_video *frame) {
  if (av_frame_make_writable(codec->frame) < 0) {
    return NULL;
  }
  AVFrame *picture = codec->frame;
#if defined(__linux__)
  if (codec->va_surface) {
    AVFrame *surface = codec->va_surface;
    av_frame_unref(surface);
    if (!copy_nv12(frame, &codec->scale, picture->data[0], picture->linesize[0],
                   picture->data[1], picture->linesize[1]) ||
        av_hwframe_get_buffer(codec->context->hw_frames_ctx, surface, 0) < 0 ||
        av_hwframe_transfer_data(surface, picture, 0) < 0)
      return NULL;
    return surface;
  }
#endif
  if (frame->format == VT_PIXFMT_YUV420P) {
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
  } else {
    int sws_flags = SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND;
    struct SwsContext *prev = codec->scale;
    codec->scale = sws_getCachedContext(
        codec->scale, (int)frame->width, (int)frame->height, AV_PIX_FMT_RGB565,
        (int)frame->width, (int)frame->height, codec->context->pix_fmt,
        sws_flags, NULL, NULL, NULL);
    if (codec->scale && codec->scale != prev) {
      int cs = (size_t)frame->width * frame->height >= 1280u * 720u
                   ? SWS_CS_ITU709
                   : SWS_CS_ITU601;
      const int *coeffs = sws_getCoefficients(cs);
      (void)sws_setColorspaceDetails(codec->scale, coeffs, 1, coeffs, 0, 0,
                                     1 << 16, 1 << 16);
    }
    const uint8_t *source[4] = {(const uint8_t *)frame->pixels};
    int stride[4] = {(int)frame->pitch_bytes};
    if (!codec->scale ||
        sws_scale(codec->scale, source, stride, 0, (int)frame->height,
                  picture->data, picture->linesize) != (int)frame->height) {
      return NULL;
    }
  }
  return picture;
}

size_t vt_predictive_encode_ex(vt_predictive **slot, vt_video_codec mode,
                               const vt_video *frame, unsigned fps,
                               unsigned bitrate_kbps, bool force_key,
                               uint8_t *bytes, size_t capacity, bool *key,
                               bool *accepted_without_packet) {
  if (accepted_without_packet)
    *accepted_without_packet = false;
  if (!slot || !frame || !bytes || !key || !fps ||
      fps > (unsigned)INT_MAX - 3 ||
      !vt_predictive_dimensions_supported(mode, frame->width, frame->height) ||
      !bitrate_kbps || bitrate_kbps > 100000) {
    return 0;
  }
  bool is_yuv = frame->format == VT_PIXFMT_YUV420P;
  if (is_yuv) {
    if (!frame->planes[0] || !frame->planes[1] || !frame->planes[2] ||
        frame->plane_pitch[0] < frame->width ||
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
  if (*slot) {
#if defined(__linux__)
    if ((*slot)->v4l2) {
      /* qcom-venus ignores mid-stream FORCE_KEY_FRAME and may emit non-IDR
       * I-slices after frame 0; reopen cleanly when a fresh IDR is required */
      bool venus_reopen = force_key && (*slot)->v4l2->is_venus &&
                          (*slot)->pts >= (int64_t)(fps > 2u ? fps / 2u : 1u);
      if (venus_reopen || (*slot)->v4l2->width != frame->width ||
          (*slot)->v4l2->height != frame->height || (*slot)->v4l2->fps != fps ||
          (*slot)->mode != mode) {
        vt_predictive_close(slot);
      }
    } else
#endif
        if (!(*slot)->context || (*slot)->context->width != (int)frame->width ||
            (*slot)->context->height != (int)frame->height ||
            (*slot)->context->framerate.num != (int)fps ||
            (*slot)->mode != mode ||
            (*slot)->context->bit_rate != bitrate_kbps * INT64_C(1000)) {
      vt_predictive_close(slot);
    }
  }
  if (!*slot) {
    *slot = open_video_encoder(mode, frame->width, frame->height, fps,
                               bitrate_kbps);
  }
  vt_predictive *codec = *slot;
  if (!codec) {
    return 0;
  }
#if defined(__linux__)
  if (codec->v4l2) {
    size_t got =
        v4l2_encoder_encode(codec->v4l2, &codec->scale, &codec->pts, frame,
                            bitrate_kbps, force_key, bytes, capacity, key);
    if (!got) {
      /* reset the hardware encoder after a timeout or stale-capture failure
       * so a late output cannot shift metadata on subsequent frames */
      vt_predictive_close(slot);
    }
    return got;
  }
#endif
  AVFrame *picture = prepare_encode_frame(codec, frame);
  if (!picture)
    return 0;
  picture->pts = codec->pts++;
  picture->pict_type = force_key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
  if (avcodec_send_frame(codec->context, picture) < 0) {
    if (codec->context->hw_frames_ctx)
      vt_predictive_close(slot);
    return 0;
  }
  int received = avcodec_receive_packet(codec->context, codec->packet);
#if defined(__linux__)
  if (codec->va_surface &&
      (received < 0 || codec->packet->pts != picture->pts)) {
    /* Dropping delayed output avoids labeling it with the next input's ID. */
    vt_predictive_close(slot);
    return 0;
  }
#endif
  if (received < 0) {
    if (accepted_without_packet && received == AVERROR(EAGAIN) &&
        codec->context->codec &&
        strcmp(codec->context->codec->name, "libopenh264") == 0)
      *accepted_without_packet = true;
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

static vt_predictive *open_video_decoder(vt_video_codec mode, unsigned width,
                                         unsigned height) {
#if defined(__linux__)
  vt_hw_pref pref = video_decoder_pref();
  if (pref != VT_HW_PREF_SOFTWARE &&
      (pref == VT_HW_PREF_V4L2 || (width >= 96u && height >= 64u))) {
    vt_v4l2_dec *v4l2_dec = v4l2_decoder_open(mode, width, height);
    if (v4l2_dec) {
      vt_predictive *codec = calloc(1, sizeof(*codec));
      if (!codec) {
        v4l2_decoder_close(&v4l2_dec);
        return NULL;
      }
      codec->mode = mode;
      codec->sws_cs = -1;
      codec->sws_range = -1;
      codec->v4l2_dec = v4l2_dec;
      return codec;
    }
    if (pref == VT_HW_PREF_V4L2) {
      return NULL;
    }
  }
#endif
  return open_video_codec(video_decoder(mode), mode, width, height, 0, 0);
}

static vt_decode_result
prepare_video_decoder(vt_predictive **slot, vt_video_codec mode, uint32_t width,
                      uint32_t height, const uint8_t *bytes, size_t size) {
  if (!slot || (mode != VT_VIDEO_H264 && mode != VT_VIDEO_HEVC) || !bytes ||
      !size || size > INT_MAX ||
      !vt_predictive_dimensions_supported(mode, width, height)) {
    return VT_DECODE_ERROR;
  }
  if (*slot) {
    bool mismatch = (*slot)->mode != mode;
#if defined(__linux__)
    if ((*slot)->v4l2_dec && ((*slot)->v4l2_dec->width != width ||
                              (*slot)->v4l2_dec->height != height)) {
      mismatch = true;
    }
#endif
    if (mismatch) {
      vt_predictive_close(slot);
    }
  }
  if (!*slot) {
    *slot = open_video_decoder(mode, width, height);
  }
  return *slot ? VT_DECODE_OK : VT_DECODE_ERROR;
}

static vt_decode_result
decode_video_frame(vt_predictive *codec, uint32_t width, uint32_t height,
                   const uint8_t *bytes, size_t size, uint64_t frame_id,
                   uint64_t *out_frame_id, AVFrame **frame_out) {
  if (!codec || !codec->context ||
      av_new_packet(codec->packet, (int)size) < 0) {
    return VT_DECODE_ERROR;
  }
  memcpy(codec->packet->data, bytes, size);
  codec->packet->pts = frame_id ? (int64_t)frame_id : AV_NOPTS_VALUE;
  codec->packet->dts = codec->packet->pts;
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
    av_frame_unref(picture);
    avcodec_flush_buffers(codec->context);
    return VT_DECODE_ERROR;
  }
  if (out_frame_id) {
    *out_frame_id = (picture->pts != AV_NOPTS_VALUE && picture->pts > 0)
                        ? (uint64_t)picture->pts
                        : 0;
  }
  *frame_out = picture;
  return VT_DECODE_OK;
}

static void drain_video_frames(vt_predictive *codec, AVFrame *picture) {
  av_frame_unref(picture);
  /* drain any trailing frames from multi-frame access units */
  while (avcodec_receive_frame(codec->context, picture) == 0) {
    av_frame_unref(picture);
  }
}

vt_decode_result vt_predictive_decode_ex(vt_predictive **slot,
                                         vt_video_codec mode, uint32_t width,
                                         uint32_t height, const uint8_t *bytes,
                                         size_t size, uint64_t frame_id,
                                         uint64_t *out_frame_id,
                                         uint16_t *pixels) {
  if (!pixels || prepare_video_decoder(slot, mode, width, height, bytes,
                                       size) != VT_DECODE_OK) {
    return VT_DECODE_ERROR;
  }
  vt_predictive *codec = *slot;
#if defined(__linux__)
  if (codec->v4l2_dec) {
    vt_decode_result res = v4l2_decoder_decode(
        codec->v4l2_dec, &codec->scale, &codec->sws_cs, &codec->sws_range,
        width, height, bytes, size, frame_id, out_frame_id, NULL, pixels);
    if (res == VT_DECODE_ERROR && !v4l2_decoder_flush(codec->v4l2_dec)) {
      vt_predictive_close(slot);
    }
    return res;
  }
#endif
  AVFrame *picture = NULL;
  vt_decode_result res = decode_video_frame(codec, width, height, bytes, size,
                                            frame_id, out_frame_id, &picture);
  if (res != VT_DECODE_OK) {
    return res;
  }
  struct SwsContext *prev = codec->scale;
  codec->scale = sws_getCachedContext(
      codec->scale, picture->width, picture->height, picture->format,
      picture->width, picture->height, AV_PIX_FMT_RGB565,
      SWS_BILINEAR | SWS_ACCURATE_RND, NULL, NULL, NULL);
  int want_cs = av_colorspace_to_sws(picture->colorspace, width, height);
  int want_range = (picture->color_range == AVCOL_RANGE_JPEG ||
                    picture->format == AV_PIX_FMT_YUVJ420P)
                       ? 1
                       : 0;
  if (codec->scale && (codec->scale != prev || codec->sws_cs != want_cs ||
                       codec->sws_range != want_range)) {
    const int *coeffs = sws_getCoefficients(want_cs);
    (void)sws_setColorspaceDetails(codec->scale, coeffs, want_range, coeffs, 1,
                                   0, 1 << 16, 1 << 16);
    codec->sws_cs = want_cs;
    codec->sws_range = want_range;
  }
  uint8_t *target[4] = {(uint8_t *)pixels};
  int stride[4] = {(int)(width * 2)};
  bool decoded = codec->scale &&
                 sws_scale(codec->scale, (const uint8_t *const *)picture->data,
                           picture->linesize, 0, (int)height, target,
                           stride) == (int)height;
  drain_video_frames(codec, picture);
  return decoded ? VT_DECODE_OK : VT_DECODE_ERROR;
}

static void copy_plane(uint8_t *dst, const uint8_t *src, int src_stride,
                       uint32_t width, uint32_t height) {
  for (uint32_t y = 0; y < height; y++) {
    memcpy(dst + (size_t)y * width, src + (ptrdiff_t)y * src_stride, width);
  }
}

vt_decode_result vt_predictive_decode_yuv_ex(
    vt_predictive **slot, vt_video_codec mode, uint32_t width, uint32_t height,
    const uint8_t *bytes, size_t size, uint64_t frame_id,
    uint64_t *out_frame_id, uint8_t *yuv, size_t yuv_cap) {
  if (!yuv) {
    return VT_DECODE_ERROR;
  }
  size_t y_size = (size_t)width * height;
  size_t uv_size = (size_t)(width / 2) * (height / 2);
  if (yuv_cap < y_size + 2 * uv_size ||
      prepare_video_decoder(slot, mode, width, height, bytes, size) !=
          VT_DECODE_OK) {
    return VT_DECODE_ERROR;
  }
  vt_predictive *codec = *slot;
#if defined(__linux__)
  if (codec->v4l2_dec) {
    vt_decode_result res = v4l2_decoder_decode(
        codec->v4l2_dec, &codec->scale, &codec->sws_cs, &codec->sws_range,
        width, height, bytes, size, frame_id, out_frame_id, yuv, NULL);
    if (res == VT_DECODE_ERROR && !v4l2_decoder_flush(codec->v4l2_dec)) {
      vt_predictive_close(slot);
    }
    return res;
  }
#endif
  AVFrame *picture = NULL;
  vt_decode_result res = decode_video_frame(codec, width, height, bytes, size,
                                            frame_id, out_frame_id, &picture);
  if (res != VT_DECODE_OK) {
    return res;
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
  drain_video_frames(codec, picture);
  return decoded ? VT_DECODE_OK : VT_DECODE_ERROR;
}

struct vt_opus {
  OpusEncoder *encoder;
  OpusDecoder *decoder;
  SwrContext *resample;
  uint64_t next_input, next_output;
  uint64_t base_output, base_pts_ns;
  uint64_t input_origin;
  bool has_pts;
  int drift_direction;
  unsigned rate;
  size_t pending;
  int16_t samples[VT_OPUS_SAMPLES * 2];
};

static uint64_t opus_samples_to_ns(uint64_t samples) {
  return (samples / VT_OPUS_RATE) * UINT64_C(1000000000) +
         (samples % VT_OPUS_RATE) * UINT64_C(1000000000) / VT_OPUS_RATE;
}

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

static vt_opus *open_opus_encoder(unsigned rate, uint64_t first_sample,
                                  uint64_t pts_ns) {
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
  codec->input_origin = first_sample;
  codec->next_output = (first_sample / rate) * VT_OPUS_RATE +
                       (first_sample % rate) * VT_OPUS_RATE / rate;
  codec->base_output = codec->next_output;
  codec->base_pts_ns = pts_ns;
  codec->has_pts = pts_ns != 0 || first_sample == 0;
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
  if (*slot && (audio->pts_ns != 0 || audio->first_sample == 0)) {
    vt_opus *previous = *slot;
    uint64_t elapsed = audio->first_sample - previous->input_origin;
    uint64_t predicted = previous->base_pts_ns +
                         (elapsed / rate) * UINT64_C(1000000000) +
                         (elapsed % rate) * UINT64_C(1000000000) / rate;
    uint64_t delta = audio->pts_ns > predicted ? audio->pts_ns - predicted
                                               : predicted - audio->pts_ns;
    int direction = delta <= UINT64_C(40000000) ? 0
                    : audio->pts_ns > predicted ? 1
                                                : -1;
    /* two consecutive offsets distinguish a shifted capture timeline from
     * ordinary jitter; 40 ms leaves room in the 120 Hz video queue */
    if (!previous->has_pts || delta > UINT64_C(100000000) ||
        (direction && previous->drift_direction == direction)) {
      /* partial packets and resampler delay belong to the old timeline */
      vt_opus_close(slot);
    } else {
      previous->drift_direction = direction;
    }
  }
  if (!*slot) {
    *slot = open_opus_encoder(rate, audio->first_sample, audio->pts_ns);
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
    uint64_t pts_ns =
        codec->has_pts
            ? codec->base_pts_ns +
                  opus_samples_to_ns(codec->next_output - codec->base_output)
            : opus_samples_to_ns(codec->next_output);
    if (size <= 0 ||
        !send(context, codec->next_output, pts_ns, bytes, (size_t)size)) {
      return false;
    }
    codec->next_output += VT_OPUS_SAMPLES;
  }
}

size_t vt_opus_decode(vt_opus **slot, const uint8_t *bytes, size_t length,
                      int16_t *pcm, size_t max_frames) {
  if (!slot || !pcm || !max_frames || max_frames > VT_OPUS_MAX_FRAMES ||
      length > VT_OPUS_PACKET_MAX || (!bytes && length != 0)) {
    return 0;
  }
  if (*slot && !(*slot)->decoder) {
    vt_opus_close(slot);
  }
  if (!*slot) {
    vt_opus *codec = calloc(1, sizeof(*codec));
    if (!codec) {
      return 0;
    }
    codec->decoder = opus_decoder_create(VT_OPUS_RATE, 2, NULL);
    if (!codec->decoder) {
      free(codec);
      return 0;
    }
    *slot = codec;
  }
  int decoded = opus_decode((*slot)->decoder, bytes, (opus_int32)length, pcm,
                            (int)max_frames, 0);
  return decoded > 0 ? (size_t)decoded : 0;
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

bool vt_opus_available(void) { return false; }

void vt_predictive_close(vt_predictive **codec) { (void)codec; }

size_t vt_predictive_encode_ex(vt_predictive **codec, vt_video_codec mode,
                               const vt_video *frame, unsigned fps,
                               unsigned bitrate_kbps, bool force_key,
                               uint8_t *bytes, size_t capacity, bool *key,
                               bool *accepted_without_packet) {
  if (accepted_without_packet)
    *accepted_without_packet = false;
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
                                         size_t size, uint64_t frame_id,
                                         uint64_t *out_frame_id,
                                         uint16_t *pixels) {
  (void)codec;
  (void)mode;
  (void)width;
  (void)height;
  (void)bytes;
  (void)size;
  (void)frame_id;
  (void)out_frame_id;
  (void)pixels;
  return VT_DECODE_ERROR;
}

vt_decode_result vt_predictive_decode_yuv_ex(
    vt_predictive **codec, vt_video_codec mode, uint32_t width, uint32_t height,
    const uint8_t *bytes, size_t size, uint64_t frame_id,
    uint64_t *out_frame_id, uint8_t *yuv, size_t yuv_cap) {
  (void)codec;
  (void)mode;
  (void)width;
  (void)height;
  (void)bytes;
  (void)size;
  (void)frame_id;
  (void)out_frame_id;
  (void)yuv;
  (void)yuv_cap;
  return VT_DECODE_ERROR;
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

size_t vt_opus_decode(vt_opus **codec, const uint8_t *bytes, size_t length,
                      int16_t *pcm, size_t max_frames) {
  (void)codec;
  (void)bytes;
  (void)length;
  (void)pcm;
  (void)max_frames;
  return 0;
}
#endif

size_t vt_predictive_encode(vt_predictive **codec, vt_video_codec mode,
                            const vt_video *frame, unsigned fps,
                            unsigned bitrate_kbps, bool force_key,
                            uint8_t *bytes, size_t capacity, bool *key) {
  return vt_predictive_encode_ex(codec, mode, frame, fps, bitrate_kbps,
                                 force_key, bytes, capacity, key, NULL);
}
