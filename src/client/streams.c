#include "client/streams.h"
#include "client/video_assembly.h"
#include "ipc/codec.h"
#include "media/compact.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  qlinq_stream_t *handle;
  uint64_t pending_overrun;
  bool failed;
  uint64_t last_sequence, last_keyframe_sequence, last_decoded_sequence;
  uint64_t last_arrival_ns, started_ns, max_gap_ns;
  uint64_t skew_seq, skew_ns;
  vt_video_assembly assembly;
  vt_predictive *decoder;
  uint32_t decoder_w, decoder_h;
} subscription;

struct vt_client_streams {
  size_t count;
  vt_stream_intent intents[VT_MAX_INTENTS];
  vt_stream_selection selections[VT_MAX_INTENTS];
  size_t data_schema_count;
  vt_data_schema data_schemas[VT_MAX_DATA_SCHEMAS];
  bool announced, compatible, invalid, reported;
  size_t budget;
  uint64_t max_binding;
  vt_discovery_status status;
  qlinq_stream_t *watch;
  vt_stream_catalog catalog;
  uint8_t snapshot[VT_CATALOG_BYTES];
  size_t size;
  subscription subscriptions[VT_CATALOG_TRACKS];
  uint16_t *pixels;
  size_t pixels_cap;
  uint8_t *yuv;
  size_t yuv_cap;
};

static bool copy_intents(vt_client_streams *s, const vt_stream_intent *intents,
                         size_t count) {
  if (count > VT_MAX_INTENTS || (count && !intents))
    return false;
  for (size_t i = 0; i < count; i++) {
    if (!vt_intent_valid(&intents[i]))
      return false;
  }
  if (count)
    memcpy(s->intents, intents, count * sizeof(*intents));
  s->count = count;
  return true;
}

static bool copy_data_schemas(vt_client_streams *s,
                              const vt_data_schema *schemas, size_t count) {
  if (count > VT_MAX_DATA_SCHEMAS || (count && !schemas)) {
    return false;
  }
  for (size_t i = 0; i < count; i++) {
    const char *sch_nul =
        memchr(schemas[i].schema, 0, sizeof(schemas[i].schema));
    const char *cod_nul = memchr(schemas[i].codec, 0, sizeof(schemas[i].codec));
    if (!sch_nul || sch_nul == schemas[i].schema || !cod_nul) {
      return false;
    }
  }
  if (count) {
    memcpy(s->data_schemas, schemas, count * sizeof(*schemas));
  }
  s->data_schema_count = count;
  return true;
}

vt_client_streams *vt_streams_create(const vt_client_config *config) {
  vt_client_streams *s = calloc(1, sizeof(*s));
  if (s && (!copy_intents(s, config->intents, config->intent_count) ||
            !copy_data_schemas(s, config->data_schemas,
                               config->data_schema_count))) {
    free(s);
    return NULL;
  }
  return s;
}

static void release(subscription *sub, const vt_client_runtime *rt) {
  if (sub->handle && (!rt || sub->handle != rt->audio_stream))
    qlinq_stream_close(sub->handle);
  vt_predictive_close(&sub->decoder);
  free(sub->assembly.bytes);
  *sub = (subscription){0};
}

void vt_streams_reset(vt_client_streams *s, vt_client_runtime *rt) {
  if (!s)
    return;
  for (size_t i = 0; i < s->catalog.count; i++)
    release(&s->subscriptions[i], rt);
  if (s->watch)
    qlinq_stream_close(s->watch);
  s->watch = NULL;
  s->catalog = (vt_stream_catalog){0};
  s->size = 0;
  s->announced = s->compatible = s->invalid = s->reported = false;
  s->budget = 0;
  s->max_binding = 0;
  free(s->pixels);
  s->pixels = NULL;
  s->pixels_cap = 0;
  free(s->yuv);
  s->yuv = NULL;
  s->yuv_cap = 0;
}

void vt_streams_destroy(vt_client_streams *s) {
  vt_streams_reset(s, NULL);
  free(s);
}

qlinq_stream_t *vt_streams_find_handle(const vt_client_streams *s,
                                       const qlinq_stream_config_t *cfg) {
  if (!s || !cfg)
    return NULL;
  for (size_t i = 0; i < s->catalog.count; i++) {
    const vt_stream_offer *o = &s->catalog.tracks[i];
    if (s->subscriptions[i].handle && o->type == cfg->content_type &&
        o->delivery == cfg->delivery && !strcmp(o->name, cfg->name))
      return s->subscriptions[i].handle;
  }
  return NULL;
}

bool vt_streams_offers(const vt_client_streams *s, uint64_t generation,
                       const qlinq_stream_config_t *cfg) {
  if (!s || !cfg || s->catalog.generation != generation)
    return false;
  for (size_t i = 0; i < s->catalog.count; ++i) {
    const vt_stream_offer *o = &s->catalog.tracks[i];
    if (o->type == cfg->content_type && o->delivery == cfg->delivery &&
        !strcmp(o->name, cfg->name))
      return true;
  }
  return false;
}

bool vt_streams_uses_handle(const vt_client_streams *s,
                            const qlinq_stream_t *handle) {
  if (!s || !handle)
    return false;
  for (size_t i = 0; i < s->catalog.count; i++) {
    if (s->subscriptions[i].handle == handle)
      return true;
  }
  return false;
}

static vt_video_codec predictive(const char *codec) {
  if (!strcmp(codec, "h264"))
    return VT_VIDEO_H264;
  if (!strcmp(codec, "hevc"))
    return VT_VIDEO_HEVC;
  return VT_VIDEO_RAW;
}

static bool legacy(const vt_stream_offer *o) {
  return !strcmp(o->stream, "video/main") || !strcmp(o->stream, "audio/main");
}

/* only fixed v1 media omit the binding header; verify exact mappings */
static bool supported(const vt_client_streams *s, const vt_client_runtime *rt,
                      const vt_stream_offer *o) {
  if (legacy(o)) {
    const vt_manifest *m = &rt->state.manifest;
    if (!strcmp(o->stream, "video/main")) {
      if (o->type != QLINQ_CONTENT_VIDEO || o->width != m->width ||
          o->height != m->height || o->delivery != QLINQ_DELIVERY_FIXEDRATE ||
          strcmp(o->purpose, "display") || o->facing[0] || o->aggregation[0])
        return false;
      const char *name = !strcmp(o->codec, "rgb565") ? vt_net_video_stream.name
                         : !strcmp(o->codec, "zstd")
                             ? vt_net_compact_video_stream.name
                         : !strcmp(o->codec, "hevc") ? vt_net_hevc_stream.name
                                                     : vt_net_h264_stream.name;
      if (strcmp(o->name, name))
        return false;
    } else {
      if (!m->audio_rate || o->type != QLINQ_CONTENT_AUDIO ||
          strcmp(o->purpose, "sound"))
        return false;
      const qlinq_stream_config_t *cfg =
          !strcmp(o->codec, "pcm16") ? &vt_net_audio_stream
          : o->delivery == QLINQ_DELIVERY_DATAGRAM
              ? &vt_net_opus_stream
              : &vt_net_protected_audio_stream;
      if (o->delivery != cfg->delivery || strcmp(o->name, cfg->name))
        return false;
    }
  }
  switch (o->type) {
  case QLINQ_CONTENT_VIDEO: {
    if (strcmp(o->schema, "video-v1") || !o->width || !o->height ||
        o->width > VT_VIDEO_MAX_WIDTH || o->height > VT_VIDEO_MAX_HEIGHT ||
        o->width > VT_VIDEO_MAX_PIXELS / o->height)
      return false;
    if (!strcmp(o->codec, "rgb565"))
      return o->width <= VT_VIDEO_PIXELS / o->height;
    if (!strcmp(o->codec, "zstd"))
      return o->width <= VT_VIDEO_PIXELS / o->height && vt_compact_available();
    vt_video_codec mode = predictive(o->codec);
    return vt_predictive_dimensions_supported(mode, o->width, o->height) &&
           vt_predictive_can_decode(mode);
  }
  case QLINQ_CONTENT_AUDIO:
    return !strcmp(o->schema, "audio-v1") &&
           (!strcmp(o->codec, "pcm16") || !strcmp(o->codec, "opus"));
  case QLINQ_CONTENT_DATA:
    for (size_t i = 0; i < s->data_schema_count; i++) {
      if (!strcmp(o->schema, s->data_schemas[i].schema) &&
          !strcmp(o->codec, s->data_schemas[i].codec)) {
        return true;
      }
    }
    return false;
  default:
    return false;
  }
}

static void report(vt_client_streams *s, vt_client_runtime *rt,
                   vt_discovery_status status) {
  bool ready = status == VT_DISCOVERY_READY;
  if (ready) {
    for (size_t i = 0; i < s->catalog.count; i++)
      if (s->subscriptions[i].handle && !s->subscriptions[i].started_ns)
        s->subscriptions[i].started_ns = vt_ipc_now();
  }
  if (!ready) {
    for (size_t i = 0; i < s->catalog.count; i++)
      release(&s->subscriptions[i], rt);
    for (size_t i = 0; i < s->count; i++)
      s->selections[i] = (vt_stream_selection){.status = status};
    rt->have_video = false;
  }
  if (!ready && s->reported && s->status == status)
    return;
  s->reported = true;
  s->status = status;
  if (rt->callbacks.on_discovery)
    rt->callbacks.on_discovery(rt->callbacks.opaque, status,
                               ready ? &s->catalog : NULL, s->selections,
                               s->count);
  if (rt->callbacks.on_dirty)
    rt->callbacks.on_dirty(rt->callbacks.opaque);
}

static void resolve(vt_client_streams *s, vt_client_runtime *rt) {
  bool eligible[VT_CATALOG_TRACKS] = {0}, current[VT_CATALOG_TRACKS] = {0},
       wanted[VT_CATALOG_TRACKS] = {0};
  vt_stream_catalog *c = &s->catalog;
  size_t remaining = s->budget;
  for (size_t i = 0; i < c->count; i++) {
    eligible[i] = vt_client_wants_app(rt) && supported(s, rt, &c->tracks[i]);
    current[i] = s->subscriptions[i].handle != NULL;
  }
  /* limit the union of subscriptions, not the number of local views */
  for (size_t i = 0; i < s->count; i++) {
    vt_stream_selection sel =
        vt_resolve_intent(c, &s->intents[i], eligible, current);
    size_t need = 0;
    for (size_t j = 0; j < sel.count; j++) {
      if (s->subscriptions[sel.tracks[j]].failed) {
        sel = (vt_stream_selection){.status = VT_DISCOVERY_UNAVAILABLE};
        need = 0;
        break;
      }
      need += !wanted[sel.tracks[j]];
    }
    if (need > remaining) {
      sel = (vt_stream_selection){.status = VT_DISCOVERY_UNAVAILABLE};
    } else {
      remaining -= need;
      for (size_t j = 0; j < sel.count; j++)
        wanted[sel.tracks[j]] = true;
    }
    s->selections[i] = sel;
  }
  bool video = false;
  for (size_t i = 0; i < c->count; i++) {
    if (!wanted[i] && !s->subscriptions[i].failed)
      release(&s->subscriptions[i], rt);
    else if (c->tracks[i].type == QLINQ_CONTENT_VIDEO &&
             s->subscriptions[i].last_sequence)
      video = true;
  }
  if (!video)
    rt->have_video = false;
  for (size_t i = 0; i < c->count; i++) {
    subscription *sub = &s->subscriptions[i];
    if (!wanted[i] || sub->handle)
      continue;
    const vt_stream_offer *o = &c->tracks[i];
    if (rt->audio_stream && vt_client_audio_matches(rt, o)) {
      sub->handle = rt->audio_stream;
      continue;
    }
    qlinq_stream_config_t cfg = {
        .name = o->name, .content_type = o->type, .delivery = o->delivery};
    if (o->type == QLINQ_CONTENT_VIDEO &&
        predictive(o->codec) != VT_VIDEO_RAW) {
      cfg.repair_policy = (qlinq_repair_policy_t){
          .present = QLINQ_REPAIR_REACTIVE,
          .reactive_repair = true,
      };
    }
    sub->handle = qlinq_subscribe(rt->endpoint, &cfg);
    if (!sub->handle) {
      report(s, rt, VT_DISCOVERY_ERROR);
      return;
    }
  }
  report(s, rt, VT_DISCOVERY_READY);
}

void vt_streams_sync(vt_client_streams *s, vt_client_runtime *rt,
                     bool announced) {
  if (!s)
    return;
  s->announced |= announced;
  if (!rt->ready || (rt->invited && !rt->have_welcome)) {
    report(s, rt, VT_DISCOVERY_PENDING);
    return;
  }
  if (!s->compatible || !s->announced) {
    report(s, rt,
           rt->have_state ? VT_DISCOVERY_UNAVAILABLE : VT_DISCOVERY_PENDING);
    return;
  }
  if (!s->watch) {
    s->watch = qlinq_subscribe(rt->endpoint, &vt_net_catalog_stream);
    if (!s->watch) {
      report(s, rt, VT_DISCOVERY_ERROR);
      return;
    }
  }
  if (s->invalid) {
    report(s, rt, VT_DISCOVERY_ERROR);
  } else if (!rt->have_state || !s->size ||
             s->catalog.generation != rt->state.generation ||
             (!rt->state.app_id[0] && s->catalog.count)) {
    report(s, rt, VT_DISCOVERY_PENDING);
  } else if (!s->reported || s->status != VT_DISCOVERY_READY) {
    resolve(s, rt);
  }
}

void vt_streams_ready(vt_client_streams *s, vt_client_runtime *rt,
                      uint32_t peer_id, bool reserve_audio) {
  if (!s)
    return;
  size_t reserved = reserve_audio ? 3 : 2;
  qlinq_peer_info_t info;
  s->compatible = qlinq_endpoint_get_peer(rt->endpoint, peer_id, &info) &&
                  info.max_reliable_record_bytes >= VT_CATALOG_BYTES &&
                  info.max_subscriptions_per_peer >= reserved;
  if (s->compatible)
    s->budget = info.max_subscriptions_per_peer - reserved;
  vt_streams_sync(s, rt, false);
}

bool vt_streams_set(vt_client_streams *s, vt_client_runtime *rt,
                    const vt_stream_intent *intents, size_t count) {
  if (!s || !copy_intents(s, intents, count))
    return false;
  /* reapplying intents explicitly retries failed subscriptions */
  for (size_t i = 0; i < s->catalog.count; i++)
    s->subscriptions[i].failed = false;
  s->reported = false;
  vt_streams_sync(s, rt, false);
  return true;
}

bool vt_streams_playable(const vt_client_streams *s) {
  if (!s || s->status != VT_DISCOVERY_READY || !s->count)
    return false;
  for (size_t i = 0; i < s->count; i++) {
    if (s->selections[i].status != VT_DISCOVERY_READY ||
        !s->selections[i].count)
      return false;
  }
  return true;
}

static void snapshot(vt_client_streams *s, vt_client_runtime *rt,
                     const qlinq_record_t *record) {
  vt_stream_catalog *next = calloc(1, sizeof(*next));
  if (!next || !vt_catalog_decode(record->data, record->size, next)) {
    free(next);
    goto invalid;
  }
  vt_stream_catalog *old = &s->catalog;
  if ((rt->have_state && next->generation < rt->state.generation) ||
      next->generation < old->generation ||
      (next->generation == old->generation && next->revision < old->revision)) {
    free(next);
    return;
  }
  if (next->generation == old->generation && next->revision == old->revision) {
    if (s->size != record->size || memcmp(s->snapshot, record->data, s->size)) {
      free(next);
      goto invalid;
    }
    if (!s->invalid) {
      free(next);
      return;
    }
  }
  /* move subscriptions by binding; validate whole replacement first */
  subscription keep[VT_CATALOG_TRACKS] = {0};
  bool retained[VT_CATALOG_TRACKS] = {0};
  /* binding IDs increase within a generation to catch reuse after withdrawal */
  uint64_t previous = next->generation == old->generation ? s->max_binding : 0;
  uint64_t highest = previous;
  for (size_t i = 0; i < next->count; i++) {
    if (next->tracks[i].binding > highest)
      highest = next->tracks[i].binding;
    if (next->tracks[i].binding <= previous) {
      bool found = false;
      for (size_t j = 0; j < old->count; j++) {
        if (next->tracks[i].binding == old->tracks[j].binding) {
          if (!vt_offer_same_binding(&next->tracks[i], &old->tracks[j])) {
            free(next);
            goto invalid;
          }
          keep[i] = s->subscriptions[j];
          retained[j] = true;
          found = true;
          break;
        }
      }
      if (!found) {
        free(next);
        goto invalid;
      }
    }
  }
  for (size_t i = 0; i < next->input_count; i++) {
    if (next->inputs[i].binding > highest)
      highest = next->inputs[i].binding;
    if (next->inputs[i].binding <= previous) {
      bool found = false;
      for (size_t j = 0; j < old->input_count; j++) {
        if (next->inputs[i].binding == old->inputs[j].binding) {
          if (!vt_input_offer_same_binding(&next->inputs[i], &old->inputs[j])) {
            free(next);
            goto invalid;
          }
          found = true;
          break;
        }
      }
      if (!found) {
        free(next);
        goto invalid;
      }
    }
  }
  for (size_t i = 0; i < next->command_count; i++) {
    if (next->commands[i].binding > highest)
      highest = next->commands[i].binding;
    if (next->commands[i].binding <= previous) {
      bool found = false;
      for (size_t j = 0; j < old->command_count; j++) {
        if (next->commands[i].binding == old->commands[j].binding) {
          if (!vt_command_offer_same_binding(&next->commands[i],
                                             &old->commands[j])) {
            free(next);
            goto invalid;
          }
          found = true;
          break;
        }
      }
      if (!found) {
        free(next);
        goto invalid;
      }
    }
  }
  s->max_binding = highest;
  for (size_t j = 0; j < old->count; j++)
    if (!retained[j])
      release(&s->subscriptions[j], rt);
  memcpy(s->subscriptions, keep, sizeof(keep));
  s->catalog = *next;
  free(next);
  memcpy(s->snapshot, record->data, record->size);
  s->size = record->size;
  s->invalid = false;
  s->reported = false;
  vt_streams_sync(s, rt, false);
  return;
invalid:
  s->invalid = true;
  report(s, rt, VT_DISCOVERY_ERROR);
}

static bool ensure_pixels_buf(vt_client_streams *s, size_t pixels) {
  if (pixels > s->pixels_cap) {
    uint16_t *grown = realloc(s->pixels, pixels * sizeof(*grown));
    if (!grown) {
      return false;
    }
    s->pixels = grown;
    s->pixels_cap = pixels;
  }
  return true;
}

static bool ensure_video_buf(vt_client_streams *s, bool use_yuv, uint32_t w,
                             uint32_t h) {
  size_t pixels = (size_t)w * h;
  if (use_yuv) {
    size_t need_yuv = pixels + 2 * (size_t)(w / 2) * (h / 2);
    if (need_yuv > s->yuv_cap) {
      uint8_t *grown = realloc(s->yuv, need_yuv);
      if (!grown) {
        return false;
      }
      s->yuv = grown;
      s->yuv_cap = need_yuv;
    }
    return true;
  }
  return ensure_pixels_buf(s, pixels);
}

/* returns 1 on decoded frame ready, 0 to skip sample, -1 on OOM */
static int decode_predictive_sample(vt_client_streams *s, vt_client_runtime *rt,
                                    const vt_stream_offer *o, subscription *sub,
                                    vt_video_codec mode, bool use_yuv,
                                    vt_stream_sample sample, uint64_t group,
                                    uint8_t priority, vt_video *frame) {
  bool more = false;
  if (legacy(o) && !vt_net_predictive_payload_ex(
                       &rt->state, sample.data, sample.size, frame,
                       &sample.data, &sample.size, &sample.keyframe, &more))
    return 0;
  uint32_t fw = frame->width, fh = frame->height;
  if (!ensure_video_buf(s, use_yuv, fw, fh))
    return -1;
  if (sample.sequence <= sub->last_sequence &&
      (!sample.keyframe || sample.sequence <= sub->last_keyframe_sequence ||
       sample.sequence <= sub->last_decoded_sequence))
    return 0;
  bool seq_gap = sub->last_sequence && sample.sequence > sub->last_sequence + 1;
  if (sample.sequence > sub->last_sequence)
    sub->last_sequence = sample.sequence;
  uint64_t assembled_arrival = 0;
  if (legacy(o) &&
      !vt_video_assemble_framed(
          &sub->assembly,
          (group & VT_NET_VIDEO_FRAMED) ? ((priority & VT_NET_VIDEO_FIRST)
                                               ? VT_VIDEO_BOUNDARY_FIRST
                                               : VT_VIDEO_BOUNDARY_CONTINUATION)
                                        : VT_VIDEO_BOUNDARY_LEGACY,
          frame->index, sample.sequence, mode, seq_gap, more, sample.keyframe,
          assembled_arrival, &sample.data, &sample.size, &sample.keyframe,
          &assembled_arrival)) {
    if (sub->assembly.discontinuity)
      vt_client_note_keyframe_state(rt, sample.sequence, false, true);
    return 0;
  }
  if (sample.keyframe) {
    sub->last_keyframe_sequence = sample.sequence;
    if (legacy(o))
      vt_client_note_keyframe_state(rt, sample.sequence, true, false);
  } else if (seq_gap && legacy(o)) {
    vt_client_note_keyframe_state(rt, sample.sequence, false, true);
  }
  if (sub->last_decoded_sequence &&
      sample.sequence <= sub->last_decoded_sequence)
    return 0;
  if ((sub->last_decoded_sequence &&
       (legacy(o) ? seq_gap || sub->assembly.recovered
                  : sample.sequence != sub->last_decoded_sequence + 1)) ||
      sub->decoder_w != fw || sub->decoder_h != fh) {
    vt_predictive_close(&sub->decoder);
    sub->decoder_w = fw;
    sub->decoder_h = fh;
    sub->last_decoded_sequence = 0;
  }
  if (!sample.keyframe && !sub->decoder) {
    if (legacy(o))
      vt_client_note_keyframe_state(rt, sample.sequence, false, true);
    return 0;
  }
  vt_decode_result dres =
      use_yuv ? vt_predictive_decode_yuv_ex(&sub->decoder, mode, fw, fh,
                                            sample.data, sample.size, s->yuv,
                                            s->yuv_cap)
              : vt_predictive_decode_ex(&sub->decoder, mode, fw, fh,
                                        sample.data, sample.size, s->pixels);
  if (dres == VT_DECODE_BUFFERED) {
    sub->last_decoded_sequence = sample.sequence;
    return 0;
  }
  if (dres != VT_DECODE_OK) {
    vt_predictive_close(&sub->decoder);
    sub->decoder_w = sub->decoder_h = 0;
    sub->last_decoded_sequence = 0;
    if (legacy(o))
      vt_client_note_keyframe_state(rt, sample.sequence, false, true);
    return 0;
  }
  sub->last_decoded_sequence = sample.sequence;
  return 1;
}

/* explicit video intents may select several feeds, each with own decoder */
static bool video(vt_client_streams *s, vt_client_runtime *rt, size_t i,
                  const qlinq_event_t *event, vt_stream_sample sample,
                  uint8_t *scratch) {
  const vt_stream_offer *o = &s->catalog.tracks[i];
  subscription *sub = &s->subscriptions[i];
  vt_video_codec mode = predictive(o->codec);
  bool use_yuv =
      rt->prefer_yuv420p && (mode == VT_VIDEO_H264 || mode == VT_VIDEO_HEVC);
  if (!ensure_video_buf(s, use_yuv, o->width, o->height))
    return false;
  vt_video frame = {.width = o->width,
                    .height = o->height,
                    .pitch_bytes = o->width * 2,
                    .index = sample.sequence,
                    .pts_ns = sample.pts_ns};
  if (mode != VT_VIDEO_RAW) {
    int rc = decode_predictive_sample(s, rt, o, sub, mode, use_yuv, sample,
                                      event->record.group_id,
                                      event->record.priority, &frame);
    if (rc <= 0)
      return rc == 0;
  } else if (legacy(o)) {
    if (sample.sequence <= sub->last_sequence)
      return true;
    if (!ensure_pixels_buf(s, VT_VIDEO_PIXELS))
      return false;
    if (!vt_net_decode_video(&rt->state, event, scratch, s->pixels,
                             s->pixels_cap, &frame))
      return true;
  } else {
    if (sample.sequence <= sub->last_sequence)
      return true;
    size_t size = (size_t)o->width * o->height * 2;
    if (!strcmp(o->codec, "zstd")) {
      if (!vt_compact_decode(scratch, size, sample.data, sample.size))
        return true;
      sample.data = scratch;
    } else if (sample.size != size)
      return true;
    for (size_t p = 0; p < size / 2; p++)
      s->pixels[p] = vt_get16(sample.data + 2 * p);
  }
  if (use_yuv) {
    vt_video_bind_yuv420p(&frame, s->yuv);
  } else {
    frame.format = VT_PIXFMT_RGB565;
    frame.pixels = s->pixels;
  }
  uint64_t arrived = vt_ipc_now();
  if (sub->last_arrival_ns && arrived - sub->last_arrival_ns > sub->max_gap_ns)
    sub->max_gap_ns = arrived - sub->last_arrival_ns;
  sub->last_arrival_ns = arrived;
  if (sample.sequence > sub->last_sequence)
    sub->last_sequence = sample.sequence;
  if (sample.sequence) {
    for (size_t j = 0; j < s->catalog.count; j++) {
      subscription *other = &s->subscriptions[j];
      if (i == j || !other->handle ||
          s->catalog.tracks[j].type != QLINQ_CONTENT_VIDEO ||
          other->last_sequence != sample.sequence || !other->last_arrival_ns)
        continue;
      uint64_t skew = arrived > other->last_arrival_ns
                          ? arrived - other->last_arrival_ns
                          : other->last_arrival_ns - arrived;
      if (sub->skew_seq != sample.sequence || skew > sub->skew_ns) {
        sub->skew_seq = sample.sequence;
        sub->skew_ns = skew;
      }
      if (other->skew_seq != sample.sequence || skew > other->skew_ns) {
        other->skew_seq = sample.sequence;
        other->skew_ns = skew;
      }
    }
  }
  rt->have_video = true;
  rt->video_received++;
  rt->video_index = frame.index;
  rt->frames++;
  vt_client_note_stream_video(rt, sample.sequence, event->record.size);
  return !rt->callbacks.on_stream_video ||
         rt->callbacks.on_stream_video(rt->callbacks.opaque, o, &frame,
                                       sample.sequence);
}

static void overrun(vt_client_streams *s, vt_client_runtime *rt, size_t index,
                    uint64_t sequence) {
  subscription *sub = &s->subscriptions[index];
  release(sub, rt);
  sub->failed = true;
  bool kept[VT_CATALOG_TRACKS] = {0};
  for (size_t i = 0; i < s->count; i++) {
    vt_stream_selection *sel = &s->selections[i];
    bool affected = false;
    for (size_t j = 0; j < sel->count; j++) {
      if (sel->tracks[j] == index) {
        affected = true;
        break;
      }
    }
    if (affected) {
      *sel = (vt_stream_selection){.status = VT_DISCOVERY_UNAVAILABLE};
    } else {
      for (size_t j = 0; j < sel->count; j++) {
        kept[sel->tracks[j]] = true;
      }
    }
  }
  bool video = false;
  for (size_t i = 0; i < s->catalog.count; i++) {
    if (!kept[i] && !s->subscriptions[i].failed) {
      release(&s->subscriptions[i], rt);
    } else if (kept[i] && s->catalog.tracks[i].type == QLINQ_CONTENT_VIDEO &&
               s->subscriptions[i].last_sequence) {
      video = true;
    }
  }
  if (!video) {
    rt->have_video = false;
  }
  if (rt->callbacks.on_stream_gap)
    rt->callbacks.on_stream_gap(rt->callbacks.opaque, &s->catalog.tracks[index],
                                VT_STREAM_GAP_OVERRUN, sequence, 0);
  /* the catalog and unrelated subscriptions remain usable */
  if (s->status == VT_DISCOVERY_READY && sub->failed)
    report(s, rt, VT_DISCOVERY_READY);
}

vt_defer_result vt_streams_defer_data(vt_client_streams *s,
                                      const qlinq_event_t *event, bool full) {
  if (!s || !event->stream || event->delivery != QLINQ_DELIVERY_RELIABLE ||
      event->content_type != QLINQ_CONTENT_DATA)
    return VT_DEFER_NORMAL;
  for (size_t i = 0; i < s->catalog.count; i++) {
    subscription *sub = &s->subscriptions[i];
    const vt_stream_offer *offer = &s->catalog.tracks[i];
    if (event->stream != sub->handle ||
        offer->queue_mode != VT_STREAM_QUEUE_ORDERED)
      continue;
    if (sub->pending_overrun)
      return VT_DEFER_OVERRUN;
    if (!full)
      return VT_DEFER_ORDERED;
    vt_stream_sample sample;
    if (vt_stream_sample_decode(&event->record, s->catalog.generation,
                                offer->binding, &sample))
      sub->pending_overrun = sample.sequence;
    return VT_DEFER_OVERRUN;
  }
  return VT_DEFER_NORMAL;
}

void vt_streams_flush_overruns(vt_client_streams *s, vt_client_runtime *rt) {
  for (size_t i = 0; i < s->catalog.count; i++) {
    uint64_t seq = s->subscriptions[i].pending_overrun;
    if (seq)
      overrun(s, rt, i, seq);
  }
}

bool vt_streams_receive(vt_client_streams *s, vt_client_runtime *rt,
                        const qlinq_event_t *event, uint8_t *scratch) {
  if (!s || !event->stream)
    return true;
  if (event->stream == s->watch) {
    snapshot(s, rt, &event->record);
    return true;
  }
  if (!rt->have_state || !vt_client_wants_app(rt) ||
      s->status != VT_DISCOVERY_READY ||
      s->catalog.generation != rt->state.generation)
    return true;
  for (size_t i = 0; i < s->catalog.count; i++) {
    subscription *sub = &s->subscriptions[i];
    if (event->stream != sub->handle)
      continue;
    const vt_stream_offer *o = &s->catalog.tracks[i];
    vt_stream_sample sample = {0};
    if (legacy(o)) {
      if (!vt_net_media_current(&rt->state, event))
        return true;
      sample.sequence = event->record.sequence;
      sample.data = event->record.data;
      sample.size = event->record.size;
      if (o->type == QLINQ_CONTENT_AUDIO) {
        if (vt_get16(sample.data + 6) == VT_IPC_AUDIO) {
          if (sample.size < VT_IPC_HEADER + 20)
            return true;
          sample.pts_ns = vt_get64(sample.data + VT_IPC_HEADER + 12);
        } else {
          if (sample.size <= VT_IPC_HEADER + 8)
            return true;
          uint64_t first = vt_get64(sample.data + VT_IPC_HEADER);
          sample.pts_ns =
              first / VT_OPUS_RATE * UINT64_C(1000000000) +
              first % VT_OPUS_RATE * UINT64_C(1000000000) / VT_OPUS_RATE;
        }
      }
    } else if (!vt_stream_sample_decode(&event->record, s->catalog.generation,
                                        o->binding, &sample))
      return true;
    if (sample.overrun) {
      if (o->queue_mode != VT_STREAM_QUEUE_ORDERED) {
        return true;
      }
      overrun(s, rt, i, sample.sequence);
      break;
    }
    if (o->type == QLINQ_CONTENT_VIDEO)
      return video(s, rt, i, event, sample, scratch);
    if (sample.sequence <= sub->last_sequence)
      return true;
    if (o->queue_mode == VT_STREAM_QUEUE_ORDERED && sub->last_sequence &&
        sample.sequence > sub->last_sequence + 1 &&
        rt->callbacks.on_stream_gap) {
      rt->callbacks.on_stream_gap(rt->callbacks.opaque, o,
                                  VT_STREAM_GAP_SEQUENCE,
                                  sub->last_sequence + 1, sample.sequence);
    }
    sub->last_sequence = sample.sequence;
    if (rt->callbacks.on_stream_record)
      rt->callbacks.on_stream_record(rt->callbacks.opaque, o, sample.sequence,
                                     sample.pts_ns, sample.data, sample.size);
    break;
  }
  return true;
}

size_t vt_streams_health(vt_client_streams *s, vt_client_display_health *out,
                         size_t capacity, uint64_t now) {
  if (!s || s->status != VT_DISCOVERY_READY)
    return 0;
  size_t count = 0;
  for (size_t i = 0; i < s->catalog.count; i++) {
    subscription *sub = &s->subscriptions[i];
    if (!sub->handle || s->catalog.tracks[i].type != QLINQ_CONTENT_VIDEO)
      continue;
    uint64_t origin =
        sub->last_arrival_ns ? sub->last_arrival_ns : sub->started_ns;
    if (out && count < capacity) {
      vt_client_display_health *h = &out[count];
      *h = (vt_client_display_health){
          .binding = s->catalog.tracks[i].binding,
          .sequence = sub->last_sequence,
          .age_ms = origin && now >= origin ? (now - origin) / 1000000 : 0,
          .max_gap_ms = sub->max_gap_ns / 1000000,
          .skew_ms = sub->skew_seq ? sub->skew_ns / 1000000 : 0,
          .have_skew = sub->skew_seq != 0};
      snprintf(h->stream, sizeof(h->stream), "%s", s->catalog.tracks[i].stream);
    }
    count++;
  }
  return count;
}

void vt_streams_health_reset_window(vt_client_streams *s) {
  if (s)
    for (size_t i = 0; i < s->catalog.count; i++)
      s->subscriptions[i].max_gap_ns = 0;
}
