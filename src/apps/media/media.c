#define _POSIX_C_SOURCE 200809L

#include "apps/media/media.h"
#include "platform/platform.h"

#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool file_readable(const char *path) {
  return path && *path && access(path, R_OK) == 0;
}

enum {
  MEDIA_AUDIO_RATE = 48000,
  MEDIA_AUDIO_BLOCK = 480, /* 10 ms at 48 kHz */
  MEDIA_PCM_CAP = MEDIA_AUDIO_BLOCK * 32,
  MEDIA_PAUSE_REFRESH_NS = 500000000,
  MEDIA_SEEK_MAX_PACKETS = 800,
};

struct vt_app {
  vt_outputs outputs;
  vt_manifest manifest;

  AVFormatContext *fmt;
  AVCodecContext *vdec;
  AVCodecContext *adec;
  AVBSFContext *bsf;
  AVPacket *pkt;
  AVPacket *pending_pkt;
  AVFrame *vframe;
  AVFrame *aframe;
  struct SwsContext *sws;
  SwrContext *swr;

  int vstream;
  int astream;
  AVRational vtb;
  AVRational atb;
  bool passthrough;
  vt_video_format passthrough_format;

  /* active scaled destination rectangle inside letterboxed RGB565 frame */
  uint32_t dst_x, dst_y, dst_w, dst_h;
  uint16_t *pixels;
  uint16_t *pending_pixels;
  uint8_t *last_idr;
  size_t last_idr_size;
  size_t last_idr_cap;
  bool have_display;
  bool have_pending_video;
  uint64_t pending_video_pts_ns;

  /* bounded interleaved stereo PCM FIFO (48 kHz S16) */
  int16_t pcm[MEDIA_PCM_CAP * 2];
  size_t pcm_head;
  size_t pcm_count;
  uint64_t pcm_first_pts_ns;
  bool have_pcm_pts;

  /* shared monotonic timeline */
  bool started;
  bool paused;
  bool ended;
  bool eof_demux;
  bool loop;
  int64_t start_pts_ns;
  bool have_start_pts;
  uint64_t origin_now_ns;
  uint64_t pos_ns;
  uint64_t last_emit_now_ns;
  uint64_t frame_index;
  uint64_t audio_sample_index;
  uint64_t frame_period_ns;
  uint64_t audio_next_ns;
  bool have_audio_next;
  char title[64];
};

static bool config_get(const char *text, const char *key, char *out,
                       size_t cap) {
  if (!text || !key || !out || !cap) {
    return false;
  }
  size_t klen = strlen(key);
  const char *p = text;
  while (*p) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    while (len > 0 &&
           (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) {
      len--;
    }
    while (len > 0 && (*p == ' ' || *p == '\t')) {
      p++;
      len--;
    }
    if (len > klen && !strncmp(p, key, klen) && p[klen] == '=') {
      const char *val = p + klen + 1;
      size_t vlen = len - klen - 1;
      if (vlen >= cap) {
        return false;
      }
      memcpy(out, val, vlen);
      out[vlen] = '\0';
      return true;
    }
    p = nl ? nl + 1 : p + len;
  }
  return false;
}

static bool config_has_word(const char *text, const char *word) {
  if (!text || !word) {
    return false;
  }
  size_t wlen = strlen(word);
  const char *p = text;
  while (*p) {
    while (*p && isspace((unsigned char)*p)) {
      p++;
    }
    const char *start = p;
    while (*p && !isspace((unsigned char)*p)) {
      p++;
    }
    if ((size_t)(p - start) == wlen && !strncmp(start, word, wlen)) {
      return true;
    }
  }
  return false;
}

static bool parse_u64(const char *text, uint64_t *out) {
  if (!text || !*text || !isdigit((unsigned char)*text)) {
    return false;
  }
  char *end = NULL;
  unsigned long long v = strtoull(text, &end, 10);
  if (!end || *end != '\0') {
    return false;
  }
  *out = (uint64_t)v;
  return true;
}

static bool resolve_bundled_source(const char *rel, char *out, size_t cap) {
  char exe[512];
  if (!rel || !*rel || !vt_executable_path(exe, sizeof(exe))) {
    return false;
  }
  char *slash = strrchr(exe, '/');
  if (!slash) {
    return false;
  }
  *slash = '\0';
  /* handle <bundle>/bin/app -> <bundle>/<rel> */
  char *parent = strrchr(exe, '/');
  if (parent && !strcmp(parent + 1, "bin")) {
    *parent = '\0';
  }
  int n = snprintf(out, cap, "%s/%s", exe, rel);
  return n > 0 && (size_t)n < cap;
}

static void emit_notice(vt_app *app, vt_notice_level level, const char *msg) {
  if (app && app->outputs.notice && msg && *msg) {
    app->outputs.notice(app->outputs.context, app->outputs.generation, level,
                        msg);
  }
}

static int64_t pts_to_ns(int64_t pts, AVRational tb) {
  if (pts == AV_NOPTS_VALUE || tb.num <= 0 || tb.den <= 0) {
    return -1;
  }
  return av_rescale_q(pts, tb, (AVRational){1, 1000000000});
}

static uint64_t normalize_pts(vt_app *app, int64_t raw_ns) {
  if (raw_ns < 0) {
    return app->pos_ns;
  }
  if (!app->have_start_pts) {
    app->start_pts_ns = raw_ns;
    app->have_start_pts = true;
  }
  return raw_ns > app->start_pts_ns ? (uint64_t)(raw_ns - app->start_pts_ns)
                                    : 0;
}

static uint64_t ns_to_samples(uint64_t ns, uint32_t rate) {
  return (ns / UINT64_C(1000000000)) * rate +
         ((ns % UINT64_C(1000000000)) * rate) / UINT64_C(1000000000);
}

static uint64_t samples_to_ns(uint64_t samples, uint32_t rate) {
  return (samples / rate) * UINT64_C(1000000000) +
         ((samples % rate) * UINT64_C(1000000000)) / rate;
}

static bool convert_video_frame(vt_app *app, const AVFrame *src,
                                uint16_t *dst_buf) {
  if (!app->sws) {
    app->sws = sws_getContext(
        src->width, src->height, src->format, (int)app->dst_w, (int)app->dst_h,
        AV_PIX_FMT_RGB565, SWS_BILINEAR, NULL, NULL, NULL);
    if (!app->sws) {
      return false;
    }
  }
  uint32_t w = app->manifest.width;
  uint32_t h = app->manifest.height;
  if (app->dst_x || app->dst_y || app->dst_w != w || app->dst_h != h) {
    memset(dst_buf, 0, (size_t)w * h * sizeof(*dst_buf));
  }
  uint8_t *dst[4] = {(uint8_t *)(dst_buf + (size_t)app->dst_y * w + app->dst_x),
                     NULL, NULL, NULL};
  int dst_stride[4] = {(int)(w * sizeof(*dst_buf)), 0, 0, 0};
  return sws_scale(app->sws, (const uint8_t *const *)src->data, src->linesize,
                   0, src->height, dst, dst_stride) == (int)app->dst_h;
}

static void push_pcm_samples(vt_app *app, const int16_t *samples, size_t frames,
                             uint64_t pts_ns) {
  if (!frames) {
    return;
  }
  if (!app->have_pcm_pts && !app->pcm_count) {
    app->pcm_first_pts_ns = pts_ns;
    app->have_pcm_pts = true;
  }
  size_t space = MEDIA_PCM_CAP - app->pcm_count;
  if (frames > space) {
    size_t drop = frames - space;
    if (drop > app->pcm_count) {
      drop = app->pcm_count;
    }
    app->pcm_head = (app->pcm_head + drop) % MEDIA_PCM_CAP;
    app->pcm_count -= drop;
    app->pcm_first_pts_ns += samples_to_ns(drop, MEDIA_AUDIO_RATE);
    if (frames > MEDIA_PCM_CAP) {
      samples += (frames - MEDIA_PCM_CAP) * 2;
      frames = MEDIA_PCM_CAP;
    }
  }
  for (size_t i = 0; i < frames; i++) {
    size_t idx = (app->pcm_head + app->pcm_count) % MEDIA_PCM_CAP;
    app->pcm[idx * 2] = samples[i * 2];
    app->pcm[idx * 2 + 1] = samples[i * 2 + 1];
    app->pcm_count++;
  }
}

static bool decode_audio_frame(vt_app *app, const AVFrame *af,
                               uint64_t min_pts_ns) {
  if (!app->swr) {
    AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO;
    AVChannelLayout in_layout = af->ch_layout;
    if (in_layout.nb_channels <= 0) {
      av_channel_layout_default(&in_layout, 2);
    }
    if (swr_alloc_set_opts2(&app->swr, &out_layout, AV_SAMPLE_FMT_S16,
                            MEDIA_AUDIO_RATE, &in_layout, af->format,
                            af->sample_rate, 0, NULL) < 0 ||
        swr_init(app->swr) < 0) {
      return false;
    }
  }
  int64_t raw_ns = pts_to_ns(af->best_effort_timestamp, app->atb);
  uint64_t pts_ns = normalize_pts(app, raw_ns);
  int max_out = (int)av_rescale_rnd(
      swr_get_delay(app->swr, af->sample_rate) + af->nb_samples,
      MEDIA_AUDIO_RATE, af->sample_rate, AV_ROUND_UP);
  if (max_out <= 0) {
    return true;
  }
  int16_t stack_buf[2048 * 2];
  int16_t *out =
      max_out <= 2048 ? stack_buf : malloc((size_t)max_out * 2 * sizeof(*out));
  if (!out) {
    return false;
  }
  uint8_t *dst[1] = {(uint8_t *)out};
  int got = swr_convert(app->swr, dst, max_out,
                        (const uint8_t **)af->extended_data, af->nb_samples);
  if (got > 0) {
    uint64_t end_ns = pts_ns + samples_to_ns((uint64_t)got, MEDIA_AUDIO_RATE);
    if (end_ns > min_pts_ns) {
      size_t skip = 0;
      if (pts_ns < min_pts_ns) {
        skip = (size_t)ns_to_samples(min_pts_ns - pts_ns, MEDIA_AUDIO_RATE);
        if (skip > (size_t)got) {
          skip = (size_t)got;
        }
        pts_ns = min_pts_ns;
      }
      push_pcm_samples(app, out + skip * 2, (size_t)got - skip, pts_ns);
    }
  }
  if (out != stack_buf) {
    free(out);
  }
  return got >= 0;
}

static bool pump_decoders(vt_app *app, bool need_video, bool need_audio,
                          uint64_t min_pts_ns, bool require_keyframe,
                          unsigned max_packets) {
  unsigned packets = 0;
  while ((need_video && !app->have_pending_video) ||
         (need_audio && app->adec && app->pcm_count < MEDIA_AUDIO_BLOCK * 4)) {
    /* first drain any frames/packets already buffered */
    if (app->passthrough) {
      if (!app->have_pending_video &&
          av_bsf_receive_packet(app->bsf, app->pending_pkt) == 0) {
        int64_t raw_ns = pts_to_ns(app->pending_pkt->pts != AV_NOPTS_VALUE
                                       ? app->pending_pkt->pts
                                       : app->pending_pkt->dts,
                                   app->bsf->time_base_out);
        uint64_t pts_ns = normalize_pts(app, raw_ns);
        bool is_key = (app->pending_pkt->flags & AV_PKT_FLAG_KEY) != 0;
        if ((!require_keyframe || is_key) && (is_key || pts_ns >= min_pts_ns) &&
            app->pending_pkt->size > 0 &&
            (size_t)app->pending_pkt->size <= VT_VIDEO_ENCODED_MAX) {
          app->pending_video_pts_ns = pts_ns;
          app->have_pending_video = true;
        } else {
          av_packet_unref(app->pending_pkt);
        }
        continue;
      }
    } else if (!app->have_pending_video &&
               avcodec_receive_frame(app->vdec, app->vframe) == 0) {
      int64_t raw_ns = pts_to_ns(app->vframe->best_effort_timestamp, app->vtb);
      uint64_t pts_ns = normalize_pts(app, raw_ns);
      if (pts_ns >= min_pts_ns &&
          convert_video_frame(app, app->vframe, app->pending_pixels)) {
        app->pending_video_pts_ns = pts_ns;
        app->have_pending_video = true;
      }
      av_frame_unref(app->vframe);
      continue;
    }
    if (app->adec && app->pcm_count < MEDIA_AUDIO_BLOCK * 4 &&
        avcodec_receive_frame(app->adec, app->aframe) == 0) {
      (void)decode_audio_frame(app, app->aframe, min_pts_ns);
      av_frame_unref(app->aframe);
      continue;
    }
    if (app->eof_demux || packets >= max_packets) {
      break;
    }
    int r = av_read_frame(app->fmt, app->pkt);
    packets++;
    if (r < 0) {
      app->eof_demux = true;
      if (app->passthrough) {
        (void)av_bsf_send_packet(app->bsf, NULL);
      } else {
        avcodec_send_packet(app->vdec, NULL);
      }
      if (app->adec) {
        avcodec_send_packet(app->adec, NULL);
      }
      continue;
    }
    if (app->pkt->stream_index == app->vstream) {
      if (app->passthrough) {
        (void)av_bsf_send_packet(app->bsf, app->pkt);
      } else {
        (void)avcodec_send_packet(app->vdec, app->pkt);
      }
    } else if (app->adec && app->pkt->stream_index == app->astream) {
      (void)avcodec_send_packet(app->adec, app->pkt);
    }
    av_packet_unref(app->pkt);
  }
  return true;
}

static void emit_video_frame(vt_app *app, uint64_t pts_ns, uint64_t now) {
  if (!app->have_display || !app->outputs.video) {
    return;
  }
  if (app->passthrough) {
    if (!app->last_idr || !app->last_idr_size) {
      return;
    }
    vt_video frame = {
        .width = app->manifest.width,
        .height = app->manifest.height,
        .index = app->frame_index++,
        .pts_ns = pts_ns,
        .format = app->passthrough_format,
        .encoded = app->last_idr,
        .encoded_size = app->last_idr_size,
        .keyframe = true,
    };
    app->outputs.video(app->outputs.context, app->outputs.generation, &frame);
    app->last_emit_now_ns = now;
    return;
  }
  vt_video frame = {
      .pixels = app->pixels,
      .width = app->manifest.width,
      .height = app->manifest.height,
      .pitch_bytes = app->manifest.width * sizeof(*app->pixels),
      .index = app->frame_index++,
      .pts_ns = pts_ns,
  };
  app->outputs.video(app->outputs.context, app->outputs.generation, &frame);
  app->last_emit_now_ns = now;
}

static void emit_passthrough_packet(vt_app *app, uint64_t pts_ns,
                                    uint64_t now) {
  if (!app->outputs.video || !app->pending_pkt || app->pending_pkt->size <= 0) {
    return;
  }
  bool key = (app->pending_pkt->flags & AV_PKT_FLAG_KEY) != 0;
  size_t size = (size_t)app->pending_pkt->size;
  if (key) {
    if (size > app->last_idr_cap) {
      uint8_t *grown = realloc(app->last_idr, size);
      if (grown) {
        app->last_idr = grown;
        app->last_idr_cap = size;
      }
    }
    if (app->last_idr && size <= app->last_idr_cap) {
      memcpy(app->last_idr, app->pending_pkt->data, size);
      app->last_idr_size = size;
      app->have_display = true;
    }
  }
  vt_video frame = {
      .width = app->manifest.width,
      .height = app->manifest.height,
      .index = app->frame_index++,
      .pts_ns = pts_ns,
      .format = app->passthrough_format,
      .encoded = app->pending_pkt->data,
      .encoded_size = size,
      .keyframe = key,
  };
  app->outputs.video(app->outputs.context, app->outputs.generation, &frame);
  app->last_emit_now_ns = now;
}

static bool seek_to(vt_app *app, uint64_t target_ms, uint64_t now,
                    bool announce) {
  uint64_t target_ns = target_ms * UINT64_C(1000000);
  int64_t seek_ts = app->have_start_pts
                        ? (app->start_pts_ns + (int64_t)target_ns) / 1000
                        : (int64_t)(target_ms * UINT64_C(1000));
  if (av_seek_frame(app->fmt, -1, seek_ts, AVSEEK_FLAG_BACKWARD) < 0) {
    return false;
  }
  if (app->passthrough) {
    av_bsf_flush(app->bsf);
    av_packet_unref(app->pending_pkt);
  } else {
    avcodec_flush_buffers(app->vdec);
  }
  if (app->adec) {
    avcodec_flush_buffers(app->adec);
  }
  if (app->swr) {
    swr_free(&app->swr);
  }
  app->eof_demux = false;
  app->ended = false;
  app->have_pending_video = false;
  app->pcm_head = 0;
  app->pcm_count = 0;
  app->have_pcm_pts = false;
  app->pos_ns = target_ns;
  app->origin_now_ns = now >= target_ns ? now - target_ns : 0;
  app->audio_sample_index = ns_to_samples(target_ns, MEDIA_AUDIO_RATE);
  app->audio_next_ns = now;
  app->have_audio_next = true;

  pump_decoders(app, true, app->adec != NULL, target_ns, app->passthrough,
                MEDIA_SEEK_MAX_PACKETS);
  if (app->have_pending_video) {
    app->pos_ns = app->pending_video_pts_ns;
    app->origin_now_ns = now >= app->pos_ns ? now - app->pos_ns : 0;
    app->audio_sample_index = ns_to_samples(app->pos_ns, MEDIA_AUDIO_RATE);
    if (app->passthrough) {
      emit_passthrough_packet(app, app->pos_ns, now);
      av_packet_unref(app->pending_pkt);
    } else {
      size_t bytes = (size_t)app->manifest.width * app->manifest.height *
                     sizeof(*app->pixels);
      memcpy(app->pixels, app->pending_pixels, bytes);
      app->have_display = true;
      emit_video_frame(app, app->pos_ns, now);
    }
    app->have_pending_video = false;
  }
  if (announce) {
    char msg[96];
    snprintf(msg, sizeof(msg), "seeked pos=%" PRIu64 "ms",
             app->pos_ns / UINT64_C(1000000));
    emit_notice(app, VT_NOTICE_INFO, msg);
  }
  return true;
}

static void close_media(vt_app *app) {
  if (!app) {
    return;
  }
  sws_freeContext(app->sws);
  swr_free(&app->swr);
  av_bsf_free(&app->bsf);
  av_frame_free(&app->vframe);
  av_frame_free(&app->aframe);
  av_packet_free(&app->pkt);
  av_packet_free(&app->pending_pkt);
  avcodec_free_context(&app->vdec);
  avcodec_free_context(&app->adec);
  avformat_close_input(&app->fmt);
  free(app->pixels);
  free(app->pending_pixels);
  free(app->last_idr);
  free(app);
}

static int open_media(const vt_config *config, const vt_outputs *outputs,
                      vt_app **result) {
  *result = NULL;
  char source[512] = {0};
  if (!config_get(config ? config->config_text : NULL, "source", source,
                  sizeof(source))) {
    const char *env = getenv("VULTITAP_MEDIA_SOURCE");
    if (env && *env) {
      snprintf(source, sizeof(source), "%s", env);
    } else if (!resolve_bundled_source("assets/media.mp4", source,
                                       sizeof(source)) ||
               !file_readable(source)) {
      if (!resolve_bundled_source("assets/video.mp4", source, sizeof(source)) ||
          !file_readable(source)) {
        source[0] = '\0';
      }
    }
  } else if (source[0] != '/') {
    char resolved[512] = {0};
    if (resolve_bundled_source(source, resolved, sizeof(resolved)) &&
        file_readable(resolved)) {
      snprintf(source, sizeof(source), "%s", resolved);
    }
  }
  if (!source[0]) {
    fputs("media source not configured (set config.source=<path>)\n", stderr);
    return -1;
  }

  vt_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  app->outputs = *outputs;
  app->vstream = -1;
  app->astream = -1;

  char val[64] = {0};
  if (config_get(config ? config->config_text : NULL, "loop", val,
                 sizeof(val))) {
    app->loop = !strcmp(val, "1") || !strcmp(val, "true");
  }
  uint64_t start_ms = 0;
  if (config_get(config ? config->config_text : NULL, "start_ms", val,
                 sizeof(val))) {
    (void)parse_u64(val, &start_ms);
  }
  if (config_get(config ? config->config_text : NULL, "title", app->title,
                 sizeof(app->title))) {
    /* explicit display title provided */
  } else {
    snprintf(app->title, sizeof(app->title), "media");
  }

  int passthrough_want = 2; /* 0=off, 1=force, 2=auto */
  if (config_get(config ? config->config_text : NULL, "passthrough", val,
                 sizeof(val))) {
    if (!strcmp(val, "0") || !strcmp(val, "false") || !strcmp(val, "off")) {
      passthrough_want = 0;
    } else if (!strcmp(val, "1") || !strcmp(val, "true") ||
               !strcmp(val, "on")) {
      passthrough_want = 1;
    }
  }

  if (avformat_open_input(&app->fmt, source, NULL, NULL) < 0) {
    fputs("could not open media source\n", stderr);
    goto fail;
  }
  if (avformat_find_stream_info(app->fmt, NULL) < 0) {
    fputs("could not inspect media streams\n", stderr);
    goto fail;
  }
  const AVCodec *vcodec = NULL;
  app->vstream =
      av_find_best_stream(app->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &vcodec, 0);
  if (app->vstream < 0) {
    fputs("media source has no supported video stream\n", stderr);
    goto fail;
  }
  AVStream *vs = app->fmt->streams[app->vstream];
  app->vtb = vs->time_base;

  uint32_t src_w =
      vs->codecpar->width > 0 ? (uint32_t)vs->codecpar->width : 640u;
  uint32_t src_h =
      vs->codecpar->height > 0 ? (uint32_t)vs->codecpar->height : 360u;
  uint32_t out_w = config && config->width ? config->width : src_w;
  uint32_t out_h = config && config->height ? config->height : src_h;
  if (config_get(config ? config->config_text : NULL, "width", val,
                 sizeof(val))) {
    uint64_t parsed = 0;
    if (parse_u64(val, &parsed) && parsed >= 16 &&
        parsed <= VT_VIDEO_MAX_WIDTH) {
      out_w = (uint32_t)parsed;
    }
  }
  if (config_get(config ? config->config_text : NULL, "height", val,
                 sizeof(val))) {
    uint64_t parsed = 0;
    if (parse_u64(val, &parsed) && parsed >= 16 &&
        parsed <= VT_VIDEO_MAX_HEIGHT) {
      out_h = (uint32_t)parsed;
    }
  }
  /* clamp to even dimensions inside VT_VIDEO_MAX_PIXELS */
  if (out_w > VT_VIDEO_MAX_WIDTH) {
    out_w = VT_VIDEO_MAX_WIDTH;
  }
  if (out_h > VT_VIDEO_MAX_HEIGHT) {
    out_h = VT_VIDEO_MAX_HEIGHT;
  }
  out_w &= ~1u;
  out_h &= ~1u;
  if (!out_w || !out_h || out_w > VT_VIDEO_MAX_PIXELS / out_h) {
    fputs("unsupported media output dimensions\n", stderr);
    goto fail;
  }

  bool is_h264 = vs->codecpar->codec_id == AV_CODEC_ID_H264;
  bool is_hevc = vs->codecpar->codec_id == AV_CODEC_ID_HEVC;
  bool can_passthrough = (is_h264 || is_hevc) &&
                         vs->codecpar->video_delay == 0 && out_w == src_w &&
                         out_h == src_h && src_w >= 16 && src_h >= 16 &&
                         !(src_w & 1u) && !(src_h & 1u);
  if (passthrough_want && can_passthrough) {
    const char *bsf_name = is_hevc ? "hevc_mp4toannexb" : "h264_mp4toannexb";
    const AVBitStreamFilter *filter = av_bsf_get_by_name(bsf_name);
    if (filter && av_bsf_alloc(filter, &app->bsf) == 0 &&
        avcodec_parameters_copy(app->bsf->par_in, vs->codecpar) >= 0) {
      app->bsf->time_base_in = vs->time_base;
      if (av_bsf_init(app->bsf) == 0) {
        app->passthrough = true;
        app->passthrough_format = is_hevc ? VT_PIXFMT_HEVC : VT_PIXFMT_H264;
      } else {
        av_bsf_free(&app->bsf);
      }
    } else {
      av_bsf_free(&app->bsf);
    }
  }
  if (passthrough_want == 1 && !app->passthrough) {
    fputs("passthrough requires non-reordered H.264 or HEVC at native size\n",
          stderr);
    goto fail;
  }

  if (!app->passthrough) {
    if (!vcodec) {
      fputs("media source has no supported video decoder\n", stderr);
      goto fail;
    }
    app->vdec = avcodec_alloc_context3(vcodec);
    if (!app->vdec ||
        avcodec_parameters_to_context(app->vdec, vs->codecpar) < 0) {
      goto fail;
    }
    app->vdec->thread_type = FF_THREAD_SLICE;
    app->vdec->thread_count = 2;
    if (avcodec_open2(app->vdec, vcodec, NULL) < 0) {
      fputs("could not open video decoder\n", stderr);
      goto fail;
    }
  }

  const AVCodec *acodec = NULL;
  app->astream = av_find_best_stream(app->fmt, AVMEDIA_TYPE_AUDIO, -1,
                                     app->vstream, &acodec, 0);
  if (app->astream >= 0 && acodec) {
    AVStream *as = app->fmt->streams[app->astream];
    app->atb = as->time_base;
    app->adec = avcodec_alloc_context3(acodec);
    if (app->adec &&
        avcodec_parameters_to_context(app->adec, as->codecpar) == 0 &&
        avcodec_open2(app->adec, acodec, NULL) == 0) {
      /* audio enabled */
    } else {
      avcodec_free_context(&app->adec);
      app->astream = -1;
    }
  }

  /* preserve source aspect ratio with letterbox/pillarbox padding */
  uint64_t lhs = (uint64_t)src_w * out_h;
  uint64_t rhs = (uint64_t)out_w * src_h;
  if (lhs >= rhs) {
    app->dst_w = out_w;
    app->dst_h = (uint32_t)(((uint64_t)out_w * src_h + src_w / 2) / src_w);
  } else {
    app->dst_h = out_h;
    app->dst_w = (uint32_t)(((uint64_t)out_h * src_w + src_h / 2) / src_h);
  }
  if (app->dst_w < 2) {
    app->dst_w = 2;
  }
  if (app->dst_h < 2) {
    app->dst_h = 2;
  }
  if (app->dst_w > out_w) {
    app->dst_w = out_w;
  }
  if (app->dst_h > out_h) {
    app->dst_h = out_h;
  }
  app->dst_w &= ~1u;
  app->dst_h &= ~1u;
  app->dst_x = ((out_w - app->dst_w) / 2u) & ~1u;
  app->dst_y = ((out_h - app->dst_h) / 2u) & ~1u;

  double fps_d = 30.0;
  AVRational fr = av_guess_frame_rate(app->fmt, vs, NULL);
  if (fr.num > 0 && fr.den > 0) {
    fps_d = av_q2d(fr);
  }
  if (fps_d < 1.0 || fps_d > 120.0) {
    fps_d = 30.0;
  }
  uint32_t fps = (uint32_t)(fps_d + 0.5);
  app->frame_period_ns = (uint64_t)(1000000000.0 / fps_d);

  app->pkt = av_packet_alloc();
  app->pending_pkt = av_packet_alloc();
  app->aframe = av_frame_alloc();
  if (!app->passthrough) {
    size_t npix = (size_t)out_w * out_h;
    app->pixels = calloc(npix, sizeof(*app->pixels));
    app->pending_pixels = calloc(npix, sizeof(*app->pending_pixels));
    app->vframe = av_frame_alloc();
    if (!app->pixels || !app->pending_pixels || !app->vframe) {
      goto fail;
    }
  }
  if (!app->pkt || !app->pending_pkt || !app->aframe) {
    goto fail;
  }

  app->manifest = (vt_manifest){
      .width = out_w,
      .height = out_h,
      .ticks_per_second = fps,
      .audio_rate = app->adec ? MEDIA_AUDIO_RATE : 0,
      .endpoint_count = 0,
      .native_video_fps = fps,
      .reconfigure = true,
      .encoded_video = app->passthrough,
      .encoded_format = app->passthrough ? (uint8_t)app->passthrough_format : 0,
  };
  snprintf(app->manifest.profile, sizeof(app->manifest.profile), "av-v1");

  if (start_ms) {
    app->started = true;
    (void)seek_to(app, start_ms, 0, false);
    app->started = false;
  }

  *result = app;
  return 0;

fail:
  close_media(app);
  return -1;
}

static int describe_media(vt_app *app, vt_manifest *manifest) {
  *manifest = app->manifest;
  return 0;
}

static bool input_media(vt_app *app, const vt_input *event) {
  (void)app;
  (void)event;
  return false;
}

static int reset_media(vt_app *app, uint32_t seat) {
  (void)app;
  (void)seat;
  return 0;
}

static bool reconfigure_media(vt_app *app, const char *config_text) {
  if (!app || !config_text || !*config_text) {
    return false;
  }
  uint64_t now = app->origin_now_ns + app->pos_ns;
  bool changed = false;
  char val[64] = {0};

  if (config_get(config_text, "keyframe", val, sizeof(val)) &&
      (!strcmp(val, "1") || !strcmp(val, "true"))) {
    if (app->passthrough && app->have_display && (app->paused || app->ended)) {
      emit_video_frame(app, app->pos_ns, now);
    }
    changed = true;
  }
  if (config_get(config_text, "bitrate_kbps", val, sizeof(val))) {
    changed = true;
  }
  if (config_get(config_text, "loop", val, sizeof(val))) {
    app->loop = !strcmp(val, "1") || !strcmp(val, "true");
    changed = true;
  }
  if (config_get(config_text, "seek", val, sizeof(val)) ||
      config_get(config_text, "seek_ms", val, sizeof(val))) {
    uint64_t ms = 0;
    if (!parse_u64(val, &ms) || !seek_to(app, ms, now, true)) {
      return false;
    }
    changed = true;
  }
  if (config_has_word(config_text, "pause") ||
      (config_get(config_text, "paused", val, sizeof(val)) &&
       (!strcmp(val, "1") || !strcmp(val, "true")))) {
    if (!app->paused) {
      app->paused = true;
      char msg[96];
      snprintf(msg, sizeof(msg), "paused pos=%" PRIu64 "ms",
               app->pos_ns / UINT64_C(1000000));
      emit_notice(app, VT_NOTICE_INFO, msg);
    }
    changed = true;
  } else if (config_has_word(config_text, "resume") ||
             config_has_word(config_text, "play") ||
             (config_get(config_text, "paused", val, sizeof(val)) &&
              (!strcmp(val, "0") || !strcmp(val, "false")))) {
    if (app->paused) {
      app->paused = false;
      app->have_audio_next = false;
      char msg[96];
      snprintf(msg, sizeof(msg), "playing pos=%" PRIu64 "ms",
               app->pos_ns / UINT64_C(1000000));
      emit_notice(app, VT_NOTICE_INFO, msg);
    }
    changed = true;
  }
  return changed;
}

static int step_media(vt_app *app, uint64_t now, uint64_t *wake) {
  if (!app->started) {
    app->started = true;
    app->origin_now_ns = now >= app->pos_ns ? now - app->pos_ns : 0;
    app->last_emit_now_ns = now;
    app->audio_next_ns = now;
    app->have_audio_next = true;
    char msg[128];
    snprintf(msg, sizeof(msg), "playing %.40s %ux%u%s", app->title,
             app->manifest.width, app->manifest.height,
             !app->passthrough ? ""
             : app->passthrough_format == VT_PIXFMT_HEVC
                 ? " (hevc passthrough)"
                 : " (h264 passthrough)");
    emit_notice(app, VT_NOTICE_INFO, msg);
  }
  if (app->paused || app->ended) {
    /* re-anchor so resuming continues seamlessly from pos_ns */
    app->origin_now_ns = now >= app->pos_ns ? now - app->pos_ns : 0;
    if (app->have_display &&
        now >= app->last_emit_now_ns + MEDIA_PAUSE_REFRESH_NS) {
      emit_video_frame(app, app->pos_ns, now);
    }
    *wake = now + UINT64_C(50000000);
    return 0;
  }

  uint64_t elapsed_ns =
      now >= app->origin_now_ns ? now - app->origin_now_ns : 0;
  app->pos_ns = elapsed_ns;

  pump_decoders(app, !app->have_pending_video, app->adec != NULL, 0, false, 32);

  /* emit audio in 10 ms (480-sample) blocks aligned to the shared timeline */
  if (app->adec && app->outputs.audio) {
    if (!app->have_audio_next) {
      app->audio_next_ns = now;
      app->have_audio_next = true;
    }
    while (app->pcm_count >= MEDIA_AUDIO_BLOCK && now >= app->audio_next_ns) {
      int16_t block_pcm[MEDIA_AUDIO_BLOCK * 2];
      for (size_t i = 0; i < MEDIA_AUDIO_BLOCK; i++) {
        size_t idx = (app->pcm_head + i) % MEDIA_PCM_CAP;
        block_pcm[i * 2] = app->pcm[idx * 2];
        block_pcm[i * 2 + 1] = app->pcm[idx * 2 + 1];
      }
      app->pcm_head = (app->pcm_head + MEDIA_AUDIO_BLOCK) % MEDIA_PCM_CAP;
      app->pcm_count -= MEDIA_AUDIO_BLOCK;
      vt_audio block = {
          .samples = block_pcm,
          .frame_count = MEDIA_AUDIO_BLOCK,
          .first_sample = app->audio_sample_index,
          .pts_ns = elapsed_ns,
      };
      app->outputs.audio(app->outputs.context, app->outputs.generation, &block);
      app->audio_sample_index += MEDIA_AUDIO_BLOCK;
      app->audio_next_ns += UINT64_C(10000000);
      if (app->audio_next_ns + UINT64_C(100000000) < now) {
        app->audio_next_ns = now;
      }
    }
  }

  /* emit video frame when its media PTS is due */
  if (app->have_pending_video && app->pending_video_pts_ns <= elapsed_ns) {
    uint64_t pts = app->pending_video_pts_ns;
    if (app->passthrough) {
      emit_passthrough_packet(app, pts, now);
      av_packet_unref(app->pending_pkt);
    } else {
      size_t bytes = (size_t)app->manifest.width * app->manifest.height *
                     sizeof(*app->pixels);
      memcpy(app->pixels, app->pending_pixels, bytes);
      app->have_display = true;
      emit_video_frame(app, pts, now);
    }
    app->have_pending_video = false;
    /* prefetch next frame so wake deadline is accurate */
    pump_decoders(app, true, false, 0, false, 16);
  }

  if (app->eof_demux && !app->have_pending_video &&
      (!app->adec || app->pcm_count < MEDIA_AUDIO_BLOCK)) {
    if (app->loop && seek_to(app, 0, now, false)) {
      *wake = now + UINT64_C(5000000);
      return 0;
    }
    app->ended = true;
    emit_notice(app, VT_NOTICE_INFO, "ended");
    *wake = now + UINT64_C(50000000);
    return 0;
  }

  uint64_t next_wake = now + UINT64_C(10000000);
  if (app->have_pending_video) {
    uint64_t video_due = app->origin_now_ns + app->pending_video_pts_ns;
    if (video_due < next_wake) {
      next_wake = video_due > now ? video_due : now + UINT64_C(1000000);
    }
  }
  if (app->adec && app->have_audio_next &&
      app->pcm_count >= MEDIA_AUDIO_BLOCK && app->audio_next_ns < next_wake) {
    next_wake =
        app->audio_next_ns > now ? app->audio_next_ns : now + UINT64_C(1000000);
  }
  *wake = next_wake;
  return 0;
}

const vt_app_ops_v1 vt_media_ops = {
    .version = VT_APP_VERSION,
    .open = open_media,
    .describe = describe_media,
    .input = input_media,
    .reset_seat = reset_media,
    .step = step_media,
    .close = close_media,
    .reconfigure = reconfigure_media,
};
