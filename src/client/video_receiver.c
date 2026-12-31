#include "client/video_receiver.h"
#include "fabric/qlinq_protocol.h"
#include "ipc/codec.h"
#include "media/compact.h"

#include <stdlib.h>
#include <string.h>

vt_video_codec vt_video_codec_from_name(const char *codec) {
  if (!codec) {
    return VT_VIDEO_RAW;
  }
  if (!strcmp(codec, "h264")) {
    return VT_VIDEO_H264;
  }
  if (!strcmp(codec, "hevc")) {
    return VT_VIDEO_HEVC;
  }
  return VT_VIDEO_RAW;
}

void vt_video_decoder_close(vt_video_decoder *dec) {
  if (!dec) {
    return;
  }
  vt_predictive_close(&dec->codec);
  dec->binding = 0;
  dec->epoch = 0;
  dec->last_decoded = 0;
  dec->width = 0;
  dec->height = 0;
  dec->pending_count = 0;
}

void vt_video_planes_free(vt_video_planes *planes) {
  if (!planes) {
    return;
  }
  free(planes->pixels);
  free(planes->yuv);
  planes->pixels = NULL;
  planes->pixels_cap = 0;
  planes->yuv = NULL;
  planes->yuv_cap = 0;
}

bool vt_video_assemble_sample(vt_video_assembly *assembly, uint64_t group_id,
                              uint32_t priority, vt_video_codec mode,
                              bool seq_gap, bool need_initial_key,
                              const vt_stream_sample *sample,
                              uint64_t arrival_ns, uint64_t *out_frame_index,
                              const uint8_t **out_bytes, size_t *out_size,
                              bool *out_keyframe, uint64_t *out_arrival_ns) {
  if (!assembly || !sample || !out_frame_index || !out_bytes || !out_size ||
      !out_keyframe || !out_arrival_ns) {
    return false;
  }
  vt_video_boundary boundary =
      (group_id & VT_NET_VIDEO_FRAMED)
          ? ((priority & VT_NET_VIDEO_FIRST) ? VT_VIDEO_BOUNDARY_FIRST
                                             : VT_VIDEO_BOUNDARY_CONTINUATION)
          : (!sample->slice_more && !assembly->size ? VT_VIDEO_BOUNDARY_FIRST
                                                    : VT_VIDEO_BOUNDARY_LEGACY);
  uint64_t index =
      vt_video_assemble_index(assembly, boundary, sample->has_frame_index,
                              sample->frame_index, sample->sequence);
  *out_frame_index = index;
  if (need_initial_key && !assembly->size) {
    assembly->need_key = true;
  }
  const uint8_t *bytes = sample->data;
  size_t size = sample->size;
  bool key = sample->keyframe;
  uint64_t arrival = arrival_ns;
  if (!vt_video_assemble_framed(assembly, boundary, index, sample->sequence,
                                mode, seq_gap, sample->slice_more, key, arrival,
                                &bytes, &size, &key, &arrival)) {
    return false;
  }
  *out_bytes = bytes;
  *out_size = size;
  *out_keyframe = key;
  *out_arrival_ns = arrival;
  return true;
}

static bool ensure_pixels(vt_video_planes *planes, size_t pixels) {
  if (pixels > planes->pixels_cap) {
    uint16_t *grown = realloc(planes->pixels, pixels * sizeof(*grown));
    if (!grown) {
      return false;
    }
    planes->pixels = grown;
    planes->pixels_cap = pixels;
  }
  return true;
}

static bool ensure_yuv(vt_video_planes *planes, uint32_t w, uint32_t h) {
  size_t y_size = (size_t)w * h;
  size_t uv_size = (size_t)(w / 2) * (h / 2);
  size_t need = y_size + 2 * uv_size;
  if (need > planes->yuv_cap) {
    uint8_t *grown = realloc(planes->yuv, need);
    if (!grown) {
      return false;
    }
    planes->yuv = grown;
    planes->yuv_cap = need;
  }
  return true;
}

static void push_pending(vt_video_decoder *dec, uint64_t id,
                         const vt_video *frame,
                         const vt_video_decode_meta *timing) {
  if (dec->pending_count == VT_VIDEO_DECODER_PENDING) {
    memmove(&dec->pending[0], &dec->pending[1],
            (VT_VIDEO_DECODER_PENDING - 1) * sizeof(dec->pending[0]));
    dec->pending_count--;
  }
  dec->pending[dec->pending_count++] = (vt_video_pending_meta){
      .id = id,
      .frame = *frame,
      .timing = timing ? *timing : (vt_video_decode_meta){0},
  };
}

static bool take_pending(vt_video_decoder *dec, uint64_t id,
                         vt_video *out_frame,
                         vt_video_decode_meta *out_timing) {
  for (size_t i = 0; i < dec->pending_count; i++) {
    if (dec->pending[i].id == id) {
      *out_frame = dec->pending[i].frame;
      if (out_timing) {
        *out_timing = dec->pending[i].timing;
      }
      if (i + 1 < dec->pending_count) {
        memmove(&dec->pending[i], &dec->pending[i + 1],
                (dec->pending_count - i - 1) * sizeof(dec->pending[0]));
      }
      dec->pending_count--;
      return true;
    }
  }
  return false;
}

static bool take_pending_oldest(vt_video_decoder *dec, vt_video *out_frame,
                                vt_video_decode_meta *out_timing) {
  if (!dec->pending_count) {
    return false;
  }
  *out_frame = dec->pending[0].frame;
  if (out_timing) {
    *out_timing = dec->pending[0].timing;
  }
  if (dec->pending_count > 1) {
    memmove(&dec->pending[0], &dec->pending[1],
            (dec->pending_count - 1) * sizeof(dec->pending[0]));
  }
  dec->pending_count--;
  return true;
}

vt_video_decode_status vt_video_decoder_decode_predictive(
    vt_video_decoder *dec, vt_video_codec mode, bool prefer_yuv420p,
    uint64_t epoch, uint64_t step_seq, bool keyframe, const uint8_t *bytes,
    size_t length, const vt_video *meta, const vt_video_decode_meta *in_timing,
    vt_video_planes *planes, vt_video *out_frame,
    vt_video_decode_meta *out_timing) {
  if (!dec || !bytes || !length || !meta || !planes || !out_frame) {
    return VT_VIDEO_DECODE_DROP;
  }
  uint32_t w = meta->width;
  uint32_t h = meta->height;
  if (!vt_predictive_dimensions_supported(mode, w, h)) {
    return VT_VIDEO_DECODE_DROP;
  }
  /* a late repair must not rewind a decoder that already made progress */
  if (dec->epoch == epoch && dec->last_decoded &&
      step_seq <= dec->last_decoded) {
    return VT_VIDEO_DECODE_DROP;
  }
  if (dec->epoch != epoch || dec->width != w || dec->height != h) {
    vt_predictive_close(&dec->codec);
    dec->epoch = epoch;
    dec->width = w;
    dec->height = h;
    dec->last_decoded = 0;
    dec->pending_count = 0;
  } else if (dec->last_decoded && step_seq != dec->last_decoded + 1) {
    /* keep the decoder instance open across packet loss and wait for an IDR */
    dec->last_decoded = 0;
  }
  if (!keyframe && (!dec->codec || !dec->last_decoded)) {
    return VT_VIDEO_DECODE_NEED_KEY;
  }
  bool use_yuv =
      prefer_yuv420p && (mode == VT_VIDEO_H264 || mode == VT_VIDEO_HEVC);
  uint64_t in_id = ++dec->next_frame_id;
  if (!in_id) {
    in_id = ++dec->next_frame_id;
  }
  uint64_t out_id = 0;
  vt_decode_result dres;
  if (use_yuv) {
    if (!ensure_yuv(planes, w, h)) {
      return VT_VIDEO_DECODE_DROP;
    }
    dres = vt_predictive_decode_yuv_ex(&dec->codec, mode, w, h, bytes, length,
                                       in_id, &out_id, planes->yuv,
                                       planes->yuv_cap);
  } else {
    if (!ensure_pixels(planes, (size_t)w * h)) {
      return VT_VIDEO_DECODE_DROP;
    }
    dres = vt_predictive_decode_ex(&dec->codec, mode, w, h, bytes, length,
                                   in_id, &out_id, planes->pixels);
  }
  if (dres == VT_DECODE_OK) {
    dec->last_decoded = step_seq;
    if (out_id == in_id || (!out_id && !dec->pending_count)) {
      *out_frame = *meta;
      if (out_timing && in_timing) {
        *out_timing = *in_timing;
      }
    } else {
      /* resolve returned tag before pushing in_id so full rings never evict
       * the entry about to be returned */
      bool matched = out_id ? take_pending(dec, out_id, out_frame, out_timing)
                            : take_pending_oldest(dec, out_frame, out_timing);
      push_pending(dec, in_id, meta, in_timing);
      if (!matched && !take_pending_oldest(dec, out_frame, out_timing)) {
        *out_frame = *meta;
        if (out_timing && in_timing) {
          *out_timing = *in_timing;
        }
      }
    }
    if (use_yuv) {
      vt_video_bind_yuv420p(out_frame, planes->yuv);
    } else {
      out_frame->format = VT_PIXFMT_RGB565;
      out_frame->pixels = planes->pixels;
      out_frame->pitch_bytes = (size_t)w * 2;
    }
    return VT_VIDEO_DECODE_OK;
  }
  if (dres == VT_DECODE_BUFFERED) {
    push_pending(dec, in_id, meta, in_timing);
    dec->last_decoded = step_seq;
    return VT_VIDEO_DECODE_BUFFERED;
  }
  dec->pending_count = 0;
  if (keyframe) {
    vt_predictive_close(&dec->codec);
    dec->width = 0;
    dec->height = 0;
  }
  dec->last_decoded = 0;
  return VT_VIDEO_DECODE_NEED_KEY;
}

bool vt_video_decoder_decode_raw(bool compact, bool raw_fallback,
                                 const uint8_t *bytes, size_t length,
                                 const vt_video *meta, uint8_t *scratch,
                                 vt_video_planes *planes, vt_video *out_frame) {
  if (!bytes || !meta || !planes || !out_frame) {
    return false;
  }
  uint32_t w = meta->width;
  uint32_t h = meta->height;
  if (!w || !h || w > VT_VIDEO_MAX_WIDTH || h > VT_VIDEO_MAX_HEIGHT ||
      w > VT_VIDEO_PIXELS / h) {
    return false;
  }
  size_t need = (size_t)w * h;
  size_t raw_size = need * 2;
  if (!ensure_pixels(planes, need)) {
    return false;
  }
  const uint8_t *src = NULL;
  if (compact && !raw_fallback) {
    if (scratch && vt_compact_decode(scratch, raw_size, bytes, length)) {
      src = scratch;
    }
  } else if (length == raw_size) {
    src = bytes;
  }
  if (!src) {
    return false;
  }
  for (size_t i = 0; i < need; i++) {
    planes->pixels[i] = vt_get16(src + 2 * i);
  }
  *out_frame = *meta;
  out_frame->format = VT_PIXFMT_RGB565;
  out_frame->pixels = planes->pixels;
  out_frame->pitch_bytes = (size_t)w * 2;
  return true;
}
