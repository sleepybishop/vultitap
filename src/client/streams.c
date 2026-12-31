#include "client/streams.h"
#include "client/audio_receiver.h"
#include "client/video_receiver.h"
#include "ipc/codec.h"
#include "media/compact.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  qlinq_stream_t *handle;
  uint64_t pending_overrun;
  bool failed;
  uint64_t track_epoch;
  uint64_t last_received_sequence, last_delivery_sequence, last_sequence,
      last_keyframe_sequence;
  uint64_t assembled_seq;
  uint64_t last_arrival_ns, started_ns, max_gap_ns;
  uint64_t skew_seq, skew_ns;
  vt_video_assembly assembly;
  vt_audio_receiver audio_rx;
} subscription;

struct vt_client_streams {
  bool explicit_discover;
  bool allow_play;
  size_t count;
  vt_stream_intent intents[VT_MAX_INTENTS];
  vt_stream_selection selections[VT_MAX_INTENTS];
  size_t data_schema_count;
  vt_data_schema data_schemas[VT_MAX_DATA_SCHEMAS];
  bool compatible, invalid, reported;
  bool multi_audio_prepared;
  size_t budget;
  uint64_t max_binding, max_media_binding;
  uint64_t next_track_epoch;
  vt_discovery_status status;
  qlinq_stream_t *watch;
  vt_stream_catalog catalog;
  uint8_t snapshot[VT_CATALOG_BYTES];
  size_t size;
  subscription subscriptions[VT_CATALOG_TRACKS];
  bool user_selected[VT_CATALOG_TRACKS];
  bool multi_audio[VT_CATALOG_TRACKS];
  int video_track;
  int audio_track;
  int16_t pcm[VT_OPUS_MAX_FRAMES * 2];
};

static bool copy_intents(vt_client_streams *s, const vt_stream_intent *intents,
                         size_t count) {
  if (count > VT_MAX_INTENTS || (count && !intents)) {
    return false;
  }
  for (size_t i = 0; i < count; i++) {
    if (!vt_intent_valid(&intents[i])) {
      return false;
    }
  }
  if (count) {
    memcpy(s->intents, intents, count * sizeof(*intents));
  }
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
  if (!s) {
    return NULL;
  }
  s->video_track = -1;
  s->audio_track = -1;
  if (config) {
    s->explicit_discover = config->discover || config->intent_count != 0;
    s->allow_play = config->allow_play;
    if (!copy_intents(s, config->intents, config->intent_count) ||
        !copy_data_schemas(s, config->data_schemas,
                           config->data_schema_count)) {
      free(s);
      return NULL;
    }
  }
  return s;
}

static void release_track(vt_client_streams *s, size_t index,
                          vt_client_runtime *rt) {
  subscription *sub = &s->subscriptions[index];
  if ((int)index == s->video_track) {
    s->video_track = -1;
    if (rt) {
      vt_client_on_video_offer_changed(rt, NULL, NULL);
    }
  }
  if ((int)index == s->audio_track) {
    s->audio_track = -1;
    if (rt) {
      vt_client_on_audio_offer_changed(rt, NULL, NULL);
    }
  }
  if (sub->handle) {
    qlinq_stream_close(sub->handle);
  }
  if (rt && index < s->catalog.count &&
      s->catalog.tracks[index].type == QLINQ_CONTENT_VIDEO) {
    vt_client_cancel_stream_video(rt, s->catalog.tracks[index].binding);
  }
  vt_audio_receiver_close(&sub->audio_rx);
  free(sub->assembly.bytes);
  *sub = (subscription){0};
  s->user_selected[index] = false;
  s->multi_audio[index] = false;
}

void vt_streams_reset(vt_client_streams *s, vt_client_runtime *rt) {
  if (!s) {
    return;
  }
  for (size_t i = 0; i < s->catalog.count; i++) {
    release_track(s, i, rt);
  }
  s->video_track = -1;
  s->audio_track = -1;
  s->multi_audio_prepared = false;
  if (rt) {
    vt_client_on_video_offer_changed(rt, NULL, NULL);
    vt_client_on_audio_offer_changed(rt, NULL, NULL);
  }
  if (s->watch) {
    qlinq_stream_close(s->watch);
  }
  s->watch = NULL;
  s->catalog = (vt_stream_catalog){0};
  s->size = 0;
  s->compatible = s->invalid = s->reported = false;
  s->budget = 0;
  s->max_binding = s->max_media_binding = 0;
}

void vt_streams_destroy(vt_client_streams *s) {
  vt_streams_reset(s, NULL);
  free(s);
}

qlinq_stream_t *vt_streams_watch_handle(const vt_client_streams *s) {
  return s ? s->watch : NULL;
}

bool vt_streams_user_selected(const vt_client_streams *s,
                              const qlinq_stream_t *handle) {
  if (!s || !handle) {
    return false;
  }
  for (size_t i = 0; i < s->catalog.count; i++) {
    if (s->subscriptions[i].handle == handle &&
        (s->user_selected[i] || s->multi_audio[i])) {
      return true;
    }
  }
  return false;
}

bool vt_streams_offers_codec(const vt_client_streams *s, const char *stream,
                             const char *codec) {
  if (!s || !stream || !codec || s->status != VT_DISCOVERY_READY) {
    return false;
  }
  for (size_t i = 0; i < s->catalog.count; i++) {
    const vt_stream_offer *o = &s->catalog.tracks[i];
    if (!strcmp(o->stream, stream) && !strcmp(o->codec, codec)) {
      return true;
    }
  }
  return false;
}

static bool supported(const vt_client_streams *s, const vt_client_runtime *rt,
                      const vt_stream_offer *o) {
  switch (o->type) {
  case QLINQ_CONTENT_VIDEO: {
    if (strcmp(o->schema, "video-v1") || !o->width || !o->height ||
        o->width > VT_VIDEO_MAX_WIDTH || o->height > VT_VIDEO_MAX_HEIGHT ||
        o->width > VT_VIDEO_MAX_PIXELS / o->height) {
      return false;
    }
    if (!strcmp(o->codec, "rgb565")) {
      return o->width <= VT_VIDEO_PIXELS / o->height;
    }
    if (!strcmp(o->codec, "zstd")) {
      return o->width <= VT_VIDEO_PIXELS / o->height && vt_compact_available();
    }
    vt_video_codec mode = vt_video_codec_from_name(o->codec);
    return vt_predictive_dimensions_supported(mode, o->width, o->height) &&
           (vt_predictive_can_decode(mode) ||
            (!s->explicit_discover && rt->raw_encoded_video &&
             rt->callbacks.on_encoded_video));
  }
  case QLINQ_CONTENT_AUDIO:
    if (strcmp(o->schema, "audio-v1")) {
      return false;
    }
    if (!strcmp(o->codec, "pcm16")) {
      return true;
    }
    if (!strcmp(o->codec, "opus")) {
      return (s->explicit_discover && !rt->callbacks.on_stream_audio)
                 ? true
                 : vt_opus_available();
    }
    return false;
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

bool vt_streams_audio_playable(const vt_stream_offer *o,
                               uint32_t fallback_rate) {
  if (o->type != QLINQ_CONTENT_AUDIO || strcmp(o->schema, "audio-v1") ||
      (o->channels && o->channels != 2)) {
    return false;
  }
  if (!strcmp(o->codec, "pcm16")) {
    uint32_t rate = o->sample_rate ? o->sample_rate : fallback_rate;
    return rate && rate <= 192000;
  }
  return !strcmp(o->codec, "opus") &&
         (!o->sample_rate || o->sample_rate == VT_OPUS_RATE) &&
         vt_opus_available();
}

static qlinq_stream_t *subscribe_offer(vt_client_runtime *rt,
                                       const vt_stream_offer *o) {
  qlinq_stream_config_t cfg = {
      .name = o->name, .content_type = o->type, .delivery = o->delivery};
  if (o->type == QLINQ_CONTENT_VIDEO &&
      vt_video_codec_from_name(o->codec) != VT_VIDEO_RAW) {
    cfg.repair_policy = (qlinq_repair_policy_t){
        .present = QLINQ_REPAIR_REACTIVE,
        .reactive_repair = true,
    };
  }
  return qlinq_subscribe(rt->endpoint, &cfg);
}

static void report(vt_client_streams *s, vt_client_runtime *rt,
                   vt_discovery_status status, bool notify_discovery) {
  bool ready = status == VT_DISCOVERY_READY;
  if (ready) {
    for (size_t i = 0; i < s->catalog.count; i++) {
      if (s->subscriptions[i].handle && !s->subscriptions[i].started_ns) {
        s->subscriptions[i].started_ns = vt_ipc_now();
      }
    }
  } else {
    for (size_t i = 0; i < s->catalog.count; i++) {
      release_track(s, i, rt);
    }
    for (size_t i = 0; i < s->count; i++) {
      s->selections[i] = (vt_stream_selection){.status = status};
    }
    rt->have_video = false;
  }
  if (!ready && s->reported && s->status == status) {
    return;
  }
  s->reported = true;
  s->status = status;
  if (notify_discovery && s->explicit_discover && rt->callbacks.on_discovery) {
    rt->callbacks.on_discovery(rt->callbacks.opaque, status,
                               ready ? &s->catalog : NULL, s->selections,
                               s->count);
  }
  if (rt->callbacks.on_dirty) {
    rt->callbacks.on_dirty(rt->callbacks.opaque);
  }
}

static int resolve_audio_track(vt_client_streams *s, vt_client_runtime *rt,
                               const bool *eligible, const bool *current,
                               const bool *user_wanted, bool *wanted,
                               size_t *remaining) {
  vt_stream_catalog *c = &s->catalog;
  bool audio_eligible[VT_CATALOG_TRACKS] = {0};
  for (size_t i = 0; i < c->count; i++) {
    audio_eligible[i] =
        eligible[i] &&
        vt_streams_audio_playable(&c->tracks[i], rt->state.manifest.audio_rate);
  }
  /* reuse an explicit user audio/main selection instead of subscribing twice */
  if (user_wanted) {
    for (size_t i = 0; i < c->count; i++) {
      const vt_stream_offer *o = &c->tracks[i];
      if (user_wanted[i] && audio_eligible[i] && !s->subscriptions[i].failed &&
          !strcmp(o->stream, "audio/main") && !strcmp(o->purpose, "sound")) {
        return (int)i;
      }
    }
  }
  vt_stream_intent audio_intent = {
      .type = QLINQ_CONTENT_AUDIO,
      .stream = "audio/main",
      .purpose = "sound",
      .schema = "audio-v1",
      .codecs = {"opus", "pcm16"},
  };
  vt_stream_selection sel =
      vt_resolve_intent(c, &audio_intent, audio_eligible, current);
  if (sel.status != VT_DISCOVERY_READY || sel.count != 1) {
    return -1;
  }
  size_t idx = sel.tracks[0];
  if (s->subscriptions[idx].failed) {
    return -1;
  }
  size_t need = !wanted[idx];
  if (need > *remaining) {
    return -1;
  }
  *remaining -= need;
  wanted[idx] = true;
  return (int)idx;
}

static uint32_t parse_seat_stream(const char *stream, const char *prefix) {
  size_t plen = strlen(prefix);
  if (!stream || strncmp(stream, prefix, plen) != 0) {
    return 0;
  }
  const char *p = stream + plen;
  if (*p < '1' || *p > '9' || p[1] != '\0') {
    return 0;
  }
  return (uint32_t)(*p - '0');
}

static bool resolve(vt_client_streams *s, vt_client_runtime *rt,
                    bool notify_discovery) {
  bool eligible[VT_CATALOG_TRACKS] = {0}, current[VT_CATALOG_TRACKS] = {0},
       wanted[VT_CATALOG_TRACKS] = {0}, user_wanted[VT_CATALOG_TRACKS] = {0},
       multi_audio_wanted[VT_CATALOG_TRACKS] = {0};
  bool any_multi_audio = false;
  vt_stream_catalog *c = &s->catalog;
  size_t remaining = s->budget;
  bool wants = vt_client_wants_app(rt);
  for (size_t i = 0; i < c->count; i++) {
    eligible[i] = wants && supported(s, rt, &c->tracks[i]);
    current[i] = s->subscriptions[i].handle != NULL;
  }
  int next_video = -1;
  int next_audio = -1;
  if (s->explicit_discover) {
    /* limit the union of subscriptions, not the number of local views */
    bool user_playable = s->count > 0;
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
        for (size_t j = 0; j < sel.count; j++) {
          wanted[sel.tracks[j]] = true;
          user_wanted[sel.tracks[j]] = true;
        }
      }
      s->selections[i] = sel;
      if (sel.status != VT_DISCOVERY_READY || !sel.count) {
        user_playable = false;
      }
    }
    if (!rt->observe && !rt->mute && rt->callbacks.on_stream_audio) {
      for (size_t i = 0; i < c->count; i++) {
        if (user_wanted[i] && c->tracks[i].type == QLINQ_CONTENT_AUDIO &&
            vt_streams_audio_playable(&c->tracks[i],
                                      rt->state.manifest.audio_rate)) {
          multi_audio_wanted[i] = true;
          any_multi_audio = true;
        }
      }
    }
    if (s->allow_play && !rt->observe && !rt->mute && user_playable) {
      next_audio = resolve_audio_track(s, rt, eligible, current, user_wanted,
                                       wanted, &remaining);
      if (next_audio >= 0 && multi_audio_wanted[next_audio]) {
        next_audio = -1;
      }
    }
  } else {
    /* catalog-driven auto-subscription: subscribe to video/main if advertised,
     * plus any remote video/seatN and audio/seatN tracks */
    vt_stream_intent video_intent = {
        .type = QLINQ_CONTENT_VIDEO,
        .stream = "video/main",
        .purpose = "display",
        .schema = "video-v1",
        .codecs = {"hevc", "h264", "zstd", "rgb565"},
    };
    vt_stream_selection vsel =
        vt_resolve_intent(c, &video_intent, eligible, current);
    if (vsel.status == VT_DISCOVERY_READY && vsel.count == 1) {
      size_t idx = vsel.tracks[0];
      if (!s->subscriptions[idx].failed && remaining >= 1) {
        remaining--;
        wanted[idx] = true;
        next_video = (int)idx;
      }
    }
    uint32_t my_seat = rt->grant.lease ? rt->grant.seat : 0u;
    int best_vid[VT_MAX_ENDPOINTS + 1];
    int best_vid_rank[VT_MAX_ENDPOINTS + 1];
    int best_aud[VT_MAX_ENDPOINTS + 1];
    int best_aud_rank[VT_MAX_ENDPOINTS + 1];
    for (size_t s_i = 0; s_i <= VT_MAX_ENDPOINTS; s_i++) {
      best_vid[s_i] = best_aud[s_i] = -1;
      best_vid_rank[s_i] = best_aud_rank[s_i] = -1;
    }
    for (size_t i = 0; i < c->count; i++) {
      if (!eligible[i] || s->subscriptions[i].failed) {
        continue;
      }
      if (c->tracks[i].type == QLINQ_CONTENT_VIDEO) {
        uint32_t track_seat =
            parse_seat_stream(c->tracks[i].stream, "video/seat");
        if (!track_seat || track_seat > VT_MAX_ENDPOINTS ||
            track_seat == my_seat) {
          continue;
        }
        int rank = !strcmp(c->tracks[i].codec, "hevc")   ? 4
                   : !strcmp(c->tracks[i].codec, "h264") ? 3
                   : !strcmp(c->tracks[i].codec, "zstd") ? 2
                                                         : 1;
        if (rank > best_vid_rank[track_seat]) {
          best_vid_rank[track_seat] = rank;
          best_vid[track_seat] = (int)i;
        }
      } else if (c->tracks[i].type == QLINQ_CONTENT_AUDIO &&
                 vt_streams_audio_playable(&c->tracks[i],
                                           rt->state.manifest.audio_rate)) {
        uint32_t track_seat =
            parse_seat_stream(c->tracks[i].stream, "audio/seat");
        if (!track_seat || track_seat > VT_MAX_ENDPOINTS ||
            track_seat == my_seat) {
          continue;
        }
        int rank = !strcmp(c->tracks[i].codec, "opus") ? 2 : 1;
        if (rank > best_aud_rank[track_seat]) {
          best_aud_rank[track_seat] = rank;
          best_aud[track_seat] = (int)i;
        }
      }
    }
    for (size_t seat = 1; seat <= VT_MAX_ENDPOINTS && remaining > 0; seat++) {
      if (best_vid[seat] >= 0) {
        size_t idx = (size_t)best_vid[seat];
        if (!wanted[idx]) {
          wanted[idx] = true;
          user_wanted[idx] = true;
          remaining--;
        }
        if (next_video < 0) {
          next_video = (int)idx;
        }
      }
    }
    if (!rt->observe && !rt->mute && remaining > 0) {
      for (size_t seat = 1; seat <= VT_MAX_ENDPOINTS && remaining > 0; seat++) {
        if (best_aud[seat] >= 0) {
          size_t idx = (size_t)best_aud[seat];
          if (!wanted[idx]) {
            wanted[idx] = true;
            multi_audio_wanted[idx] = true;
            any_multi_audio = true;
            remaining--;
          }
        }
      }
      if (next_video >= 0 && !user_wanted[next_video]) {
        next_audio = resolve_audio_track(s, rt, eligible, current, NULL, wanted,
                                         &remaining);
      }
    }
  }

  bool video = false;
  for (size_t i = 0; i < c->count; i++) {
    if (!wanted[i] && !s->subscriptions[i].failed) {
      release_track(s, i, rt);
    } else if (c->tracks[i].type == QLINQ_CONTENT_VIDEO &&
               s->subscriptions[i].last_sequence) {
      video = true;
    }
  }
  if ((s->explicit_discover && !video) ||
      (!s->explicit_discover && next_video < 0)) {
    rt->have_video = false;
  }
  memcpy(s->user_selected, user_wanted, sizeof(s->user_selected));
  memcpy(s->multi_audio, multi_audio_wanted, sizeof(s->multi_audio));

  /* prepare audio device before subscribing or adopting playback audio */
  if (((next_audio >= 0 && !rt->audio_stream) ||
       (any_multi_audio && !s->multi_audio_prepared)) &&
      rt->callbacks.on_audio_prepare) {
    if (!rt->callbacks.on_audio_prepare(rt->callbacks.opaque)) {
      return false;
    }
    if (any_multi_audio) {
      s->multi_audio_prepared = true;
    }
  }

  for (size_t i = 0; i < c->count; i++) {
    subscription *sub = &s->subscriptions[i];
    if (!wanted[i] || sub->handle) {
      continue;
    }
    sub->handle = subscribe_offer(rt, &c->tracks[i]);
    if (!sub->handle) {
      report(s, rt, VT_DISCOVERY_ERROR, notify_discovery);
      return true;
    }
    sub->track_epoch = ++s->next_track_epoch;
  }

  s->video_track = next_video;
  if (next_video >= 0) {
    vt_client_on_video_offer_changed(rt, &c->tracks[next_video],
                                     s->subscriptions[next_video].handle);
  } else {
    vt_client_on_video_offer_changed(rt, NULL, NULL);
  }

  s->audio_track = next_audio;
  if (next_audio >= 0) {
    vt_client_on_audio_offer_changed(rt, &c->tracks[next_audio],
                                     s->subscriptions[next_audio].handle);
  } else {
    vt_client_on_audio_offer_changed(rt, NULL, NULL);
  }

  report(s, rt, VT_DISCOVERY_READY, notify_discovery);
  return true;
}

bool vt_streams_sync(vt_client_streams *s, vt_client_runtime *rt) {
  if (!s) {
    return true;
  }
  if (!rt->ready || (rt->invited && !rt->have_welcome)) {
    report(s, rt, VT_DISCOVERY_PENDING, true);
    return true;
  }
  if (!s->compatible) {
    report(s, rt,
           rt->have_state ? VT_DISCOVERY_UNAVAILABLE : VT_DISCOVERY_PENDING,
           true);
    return true;
  }
  if (!s->watch) {
    s->watch = qlinq_subscribe(rt->endpoint, &vt_net_catalog_stream);
    if (!s->watch) {
      report(s, rt, VT_DISCOVERY_ERROR, true);
      return true;
    }
  }
  if (s->invalid) {
    report(s, rt, VT_DISCOVERY_ERROR, true);
  } else if (!rt->have_state || !s->size ||
             s->catalog.generation != rt->state.generation ||
             (!rt->state.app_id[0] && s->catalog.count)) {
    report(s, rt, VT_DISCOVERY_PENDING, true);
  } else if (!s->reported || s->status != VT_DISCOVERY_READY) {
    return resolve(s, rt, true);
  }
  return true;
}

bool vt_streams_resync_audio(vt_client_streams *s, vt_client_runtime *rt) {
  if (!s) {
    return true;
  }
  if (s->status != VT_DISCOVERY_READY) {
    return vt_streams_sync(s, rt);
  }
  return resolve(s, rt, false);
}

bool vt_streams_resubscribe_video(vt_client_streams *s, vt_client_runtime *rt) {
  if (!s || s->explicit_discover || s->video_track < 0 ||
      (size_t)s->video_track >= s->catalog.count) {
    return true;
  }
  size_t idx = (size_t)s->video_track;
  subscription *sub = &s->subscriptions[idx];
  const vt_stream_offer *o = &s->catalog.tracks[idx];
  if (sub->handle) {
    qlinq_stream_close(sub->handle);
    sub->handle = NULL;
  }
  vt_client_on_video_offer_changed(rt, NULL, NULL);
  sub->handle = subscribe_offer(rt, o);
  if (!sub->handle) {
    return false;
  }
  vt_client_on_video_offer_changed(rt, o, sub->handle);
  return true;
}

bool vt_streams_ready(vt_client_streams *s, vt_client_runtime *rt,
                      uint32_t peer_id) {
  if (!s) {
    return true;
  }
  qlinq_peer_info_t limits;
  bool have_limits = qlinq_endpoint_get_peer(rt->endpoint, peer_id, &limits);
  if ((!s->explicit_discover || s->allow_play) && have_limits &&
      limits.max_reliable_record_bytes < VT_CATALOG_BYTES) {
    char message[160];
    snprintf(message, sizeof(message),
             "incompatible reliable-record limit: negotiated %zu bytes, "
             "playback requires %u bytes",
             (size_t)limits.max_reliable_record_bytes,
             (unsigned)VT_CATALOG_BYTES);
    rt->ready = rt->joined = false;
    if (rt->callbacks.on_disconnected) {
      return rt->callbacks.on_disconnected(rt->callbacks.opaque, message, "");
    }
    fprintf(stderr, "%s\n", message);
    return false;
  }
  /* reserve session/state and vultitap/catalog; playback needs video too */
  const size_t reserved = 2;
  bool playback = !s->explicit_discover || s->allow_play;
  size_t required = playback ? reserved + 1 : reserved;
  if (playback && have_limits && limits.max_subscriptions_per_peer < required) {
    char message[160];
    snprintf(message, sizeof(message),
             "incompatible subscription limit: negotiated %zu slots, "
             "playback requires at least %zu slots",
             (size_t)limits.max_subscriptions_per_peer, required);
    rt->ready = rt->joined = false;
    if (rt->callbacks.on_disconnected) {
      return rt->callbacks.on_disconnected(rt->callbacks.opaque, message, "");
    }
    fprintf(stderr, "%s\n", message);
    return false;
  }
  s->compatible = have_limits &&
                  limits.max_reliable_record_bytes >= VT_CATALOG_BYTES &&
                  limits.max_subscriptions_per_peer >= required;
  if (s->compatible) {
    s->budget = limits.max_subscriptions_per_peer - reserved;
  }
  return vt_streams_sync(s, rt);
}

bool vt_streams_set(vt_client_streams *s, vt_client_runtime *rt,
                    const vt_stream_intent *intents, size_t count) {
  if (!s || !s->explicit_discover || !copy_intents(s, intents, count)) {
    return false;
  }
  /* reapplying intents explicitly retries failed subscriptions */
  for (size_t i = 0; i < s->catalog.count; i++) {
    s->subscriptions[i].failed = false;
  }
  s->reported = false;
  return vt_streams_sync(s, rt);
}

bool vt_streams_playable(const vt_client_streams *s) {
  if (!s || s->status != VT_DISCOVERY_READY) {
    return false;
  }
  if (!s->explicit_discover) {
    return s->video_track >= 0 && (size_t)s->video_track < s->catalog.count &&
           s->subscriptions[s->video_track].handle != NULL;
  }
  if (!s->count) {
    return false;
  }
  for (size_t i = 0; i < s->count; i++) {
    if (s->selections[i].status != VT_DISCOVERY_READY ||
        !s->selections[i].count) {
      return false;
    }
  }
  return true;
}

static bool snapshot(vt_client_streams *s, vt_client_runtime *rt,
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
    return true;
  }
  if (next->generation == old->generation && next->revision == old->revision) {
    if (s->size != record->size || memcmp(s->snapshot, record->data, s->size)) {
      free(next);
      goto invalid;
    }
    if (!s->invalid) {
      free(next);
      return true;
    }
  }
  /* move subscriptions by binding; validate whole replacement first */
  subscription keep[VT_CATALOG_TRACKS] = {0};
  bool keep_user[VT_CATALOG_TRACKS] = {0};
  bool keep_multi_audio[VT_CATALOG_TRACKS] = {0};
  bool retained[VT_CATALOG_TRACKS] = {0};
  int next_video = -1, next_audio = -1;
  /* accept older hosts that add a low H.264 ID after native tracks appear.
   * new hosts allocate late media from the same counter as native tracks */
  uint64_t previous = next->generation == old->generation ? s->max_binding : 0;
  uint64_t highest = previous;
  uint64_t media_previous =
      next->generation == old->generation ? s->max_media_binding : 0;
  uint64_t media_highest = media_previous;
  for (size_t i = 0; i < next->count; i++) {
    if (next->tracks[i].binding > highest) {
      highest = next->tracks[i].binding;
    }
    uint64_t limit = previous;
    if (next->tracks[i].binding <= VT_CATALOG_TRACKS) {
      limit = media_previous;
      if (next->tracks[i].binding > media_highest) {
        media_highest = next->tracks[i].binding;
      }
    }
    if (next->tracks[i].binding <= limit) {
      bool found = false;
      for (size_t j = 0; j < old->count; j++) {
        if (next->tracks[i].binding == old->tracks[j].binding) {
          if (!vt_offer_same_binding(&next->tracks[i], &old->tracks[j])) {
            free(next);
            goto invalid;
          }
          keep[i] = s->subscriptions[j];
          keep_user[i] = s->user_selected[j];
          keep_multi_audio[i] = s->multi_audio[j];
          if ((int)j == s->video_track) {
            next_video = (int)i;
          }
          if ((int)j == s->audio_track) {
            next_audio = (int)i;
          }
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
    if (next->inputs[i].binding <= VT_CATALOG_TRACKS &&
        next->inputs[i].binding > media_highest) {
      media_highest = next->inputs[i].binding;
    }
    if (next->inputs[i].binding > highest) {
      highest = next->inputs[i].binding;
    }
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
    if (next->commands[i].binding <= VT_CATALOG_TRACKS &&
        next->commands[i].binding > media_highest) {
      media_highest = next->commands[i].binding;
    }
    if (next->commands[i].binding > highest) {
      highest = next->commands[i].binding;
    }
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
  s->max_media_binding = media_highest;
  for (size_t j = 0; j < old->count; j++) {
    if (!retained[j]) {
      release_track(s, j, rt);
    }
  }
  memcpy(s->subscriptions, keep, sizeof(keep));
  memcpy(s->user_selected, keep_user, sizeof(keep_user));
  memcpy(s->multi_audio, keep_multi_audio, sizeof(keep_multi_audio));
  s->video_track = next_video;
  s->audio_track = next_audio;
  s->catalog = *next;
  free(next);
  memcpy(s->snapshot, record->data, record->size);
  s->size = record->size;
  s->invalid = false;
  s->reported = false;
  return vt_streams_sync(s, rt);
invalid:
  s->invalid = true;
  report(s, rt, VT_DISCOVERY_ERROR, true);
  return true;
}

/* explicit video intents may select several feeds, decoded on the worker */
static bool video(vt_client_streams *s, vt_client_runtime *rt, size_t i,
                  const qlinq_event_t *event, vt_stream_sample sample) {
  const vt_stream_offer *o = &s->catalog.tracks[i];
  subscription *sub = &s->subscriptions[i];
  vt_video_codec mode = vt_video_codec_from_name(o->codec);
  bool compact = !strcmp(o->codec, "zstd");
  uint32_t fw = sample.has_dims ? sample.width : o->width;
  uint32_t fh = sample.has_dims ? sample.height : o->height;
  uint64_t arrival = vt_ipc_now();
  vt_video frame = {
      .width = fw,
      .height = fh,
      .pitch_bytes = (size_t)fw * 2,
      .index = sample.has_frame_index ? sample.frame_index : sample.sequence,
      .pts_ns = sample.pts_ns,
      .echo_count = sample.echo_count,
  };
  for (size_t e = 0; e < sample.echo_count; e++) {
    frame.echoes[e] = sample.echoes[e];
  }
  if (mode != VT_VIDEO_RAW) {
    if (!vt_predictive_dimensions_supported(mode, fw, fh) || !sample.size) {
      return true;
    }
    bool key_cont = sub->assembly.size && sub->assembly.key &&
                    sample.sequence == sub->assembly.sequence + 1;
    if (sample.sequence <= sub->last_received_sequence && !key_cont &&
        (!sample.keyframe || sample.sequence <= sub->last_keyframe_sequence ||
         sample.sequence <= sub->last_sequence)) {
      return true;
    }
    bool seq_gap = sub->last_received_sequence &&
                   sample.sequence > sub->last_received_sequence + 1;
    if (sample.sequence > sub->last_received_sequence) {
      sub->last_received_sequence = sample.sequence;
    }
    const uint8_t *au_bytes = sample.data;
    size_t au_size = sample.size;
    bool au_key = sample.keyframe;
    uint64_t au_arrival = arrival;
    bool need_initial_key = !sub->last_sequence && !sub->assembled_seq;
    if (!vt_video_assemble_sample(
            &sub->assembly, event->record.group_id, event->record.priority,
            mode, seq_gap, need_initial_key, &sample, arrival, &frame.index,
            &au_bytes, &au_size, &au_key, &au_arrival)) {
      if (sub->assembly.discontinuity) {
        vt_client_note_keyframe_state(rt, o->binding, sample.sequence, false,
                                      true);
      }
      return true;
    }
    bool frame_gap = seq_gap || sub->assembly.recovered;
    if (au_key) {
      sub->last_keyframe_sequence = sample.sequence;
      vt_client_note_keyframe_state(rt, o->binding, sample.sequence, true,
                                    false);
    } else if (seq_gap) {
      vt_client_note_keyframe_state(rt, o->binding, sample.sequence, false,
                                    true);
    }
    if (sub->last_sequence && sample.sequence <= sub->last_sequence) {
      return true;
    }
    sub->assembled_seq += frame_gap ? 2u : 1u;
    size_t wire_bytes =
        au_size > event->record.size ? au_size : event->record.size;
    return vt_client_submit_stream_video(
        rt, s->catalog.generation, sub->track_epoch, o->binding, mode, false,
        false, au_key, sample.sequence, sub->assembled_seq, au_arrival,
        wire_bytes, &frame, au_bytes, au_size);
  }
  if (sample.sequence <= sub->last_received_sequence) {
    return true;
  }
  if (!fw || !fh || fw > VT_VIDEO_MAX_WIDTH || fh > VT_VIDEO_MAX_HEIGHT ||
      fw > VT_VIDEO_PIXELS / fh) {
    return true;
  }
  sub->last_received_sequence = sample.sequence;
  return vt_client_submit_stream_video(
      rt, s->catalog.generation, sub->track_epoch, o->binding, VT_VIDEO_RAW,
      compact, sample.raw_fallback, false, sample.sequence, 0, arrival,
      event->record.size, &frame, sample.data, sample.size);
}

bool vt_streams_present_video(vt_client_streams *s, vt_client_runtime *rt,
                              uint64_t generation, uint64_t epoch,
                              uint64_t binding, uint64_t delivery_seq,
                              const vt_video *frame,
                              const vt_client_video_timing *timing,
                              bool waiting_for_keyframe) {
  if (!s || !rt || !timing || !rt->have_state || !vt_client_wants_app(rt) ||
      s->status != VT_DISCOVERY_READY || s->catalog.generation != generation ||
      s->catalog.generation != rt->state.generation) {
    return true;
  }
  size_t i = s->catalog.count;
  for (size_t k = 0; k < s->catalog.count; k++) {
    if (s->catalog.tracks[k].binding == binding) {
      i = k;
      break;
    }
  }
  if (i == s->catalog.count) {
    return true;
  }
  const vt_stream_offer *o = &s->catalog.tracks[i];
  subscription *sub = &s->subscriptions[i];
  if (!sub->handle || sub->track_epoch != epoch ||
      o->type != QLINQ_CONTENT_VIDEO) {
    return true;
  }
  uint64_t order_seq = delivery_seq ? delivery_seq : timing->sequence;
  if (waiting_for_keyframe) {
    vt_client_note_keyframe_state(rt, o->binding, order_seq, false, true);
    return true;
  }
  if (!frame || (sub->last_delivery_sequence &&
                 order_seq <= sub->last_delivery_sequence)) {
    return true;
  }
  uint64_t arrived = timing->arrival_ns ? timing->arrival_ns : vt_ipc_now();
  if (sub->last_arrival_ns && arrived > sub->last_arrival_ns &&
      arrived - sub->last_arrival_ns > sub->max_gap_ns) {
    sub->max_gap_ns = arrived - sub->last_arrival_ns;
  }
  sub->last_arrival_ns = arrived;
  if (order_seq > sub->last_delivery_sequence) {
    sub->last_delivery_sequence = order_seq;
  }
  sub->last_sequence = timing->sequence;
  if (timing->sequence) {
    for (size_t j = 0; j < s->catalog.count; j++) {
      subscription *other = &s->subscriptions[j];
      if (i == j || !other->handle ||
          s->catalog.tracks[j].type != QLINQ_CONTENT_VIDEO ||
          other->last_sequence != timing->sequence || !other->last_arrival_ns) {
        continue;
      }
      uint64_t skew = arrived > other->last_arrival_ns
                          ? arrived - other->last_arrival_ns
                          : other->last_arrival_ns - arrived;
      if (sub->skew_seq != timing->sequence || skew > sub->skew_ns) {
        sub->skew_seq = timing->sequence;
        sub->skew_ns = skew;
      }
      if (other->skew_seq != timing->sequence || skew > other->skew_ns) {
        other->skew_seq = timing->sequence;
        other->skew_ns = skew;
      }
    }
  }
  rt->have_video = true;
  rt->video_received++;
  if (!rt->video_stream) {
    rt->video_index = frame->index;
  }
  rt->frames++;
  vt_client_note_stream_video(rt, order_seq, timing->payload_bytes);
  return !rt->callbacks.on_stream_video ||
         rt->callbacks.on_stream_video(rt->callbacks.opaque, o, frame,
                                       timing->sequence);
}

static void overrun(vt_client_streams *s, vt_client_runtime *rt, size_t index,
                    uint64_t sequence) {
  subscription *sub = &s->subscriptions[index];
  release_track(s, index, rt);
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
  if (s->audio_track >= 0 && vt_streams_playable(s)) {
    kept[s->audio_track] = true;
  }
  bool video = false;
  for (size_t i = 0; i < s->catalog.count; i++) {
    if (!kept[i] && !s->subscriptions[i].failed) {
      release_track(s, i, rt);
    } else if (kept[i] && s->catalog.tracks[i].type == QLINQ_CONTENT_VIDEO &&
               s->subscriptions[i].last_sequence) {
      video = true;
    }
  }
  if (!video) {
    rt->have_video = false;
  }
  if (rt->callbacks.on_stream_gap) {
    rt->callbacks.on_stream_gap(rt->callbacks.opaque, &s->catalog.tracks[index],
                                VT_STREAM_GAP_OVERRUN, sequence, 0);
  }
  /* the catalog and unrelated subscriptions remain usable */
  if (s->status == VT_DISCOVERY_READY && sub->failed) {
    report(s, rt, VT_DISCOVERY_READY, true);
  }
}

vt_defer_result vt_streams_defer_data(vt_client_streams *s,
                                      const qlinq_event_t *event, bool full) {
  if (!s || !event->stream || event->delivery != QLINQ_DELIVERY_RELIABLE ||
      event->content_type != QLINQ_CONTENT_DATA) {
    return VT_DEFER_NORMAL;
  }
  for (size_t i = 0; i < s->catalog.count; i++) {
    subscription *sub = &s->subscriptions[i];
    const vt_stream_offer *offer = &s->catalog.tracks[i];
    if (event->stream != sub->handle ||
        offer->queue_mode != VT_STREAM_QUEUE_ORDERED) {
      continue;
    }
    if (sub->pending_overrun) {
      return VT_DEFER_OVERRUN;
    }
    if (!full) {
      return VT_DEFER_ORDERED;
    }
    vt_stream_sample sample;
    if (vt_stream_sample_decode(&event->record, s->catalog.generation,
                                offer->binding, &sample)) {
      sub->pending_overrun = sample.sequence;
    }
    return VT_DEFER_OVERRUN;
  }
  return VT_DEFER_NORMAL;
}

void vt_streams_flush_overruns(vt_client_streams *s, vt_client_runtime *rt) {
  if (!s) {
    return;
  }
  for (size_t i = 0; i < s->catalog.count; i++) {
    uint64_t seq = s->subscriptions[i].pending_overrun;
    if (seq) {
      overrun(s, rt, i, seq);
    }
  }
}

typedef struct {
  vt_client_runtime *rt;
  const vt_stream_offer *offer;
} multi_audio_ctx;

static bool deliver_multi_audio(void *opaque, const vt_audio *block,
                                uint32_t audio_rate, bool opus,
                                bool protected_audio, bool plc,
                                uint64_t missing, size_t wire_bytes) {
  multi_audio_ctx *ctx = opaque;
  vt_client_runtime *rt = ctx->rt;
  if (!plc) {
    vt_client_perf_note_audio(&rt->perf, vt_ipc_now(), wire_bytes);
    rt->blocks++;
    if (missing) {
      rt->audio_missing_samples += missing;
      rt->audio_gaps++;
    }
  }
  if (rt->callbacks.on_stream_audio) {
    return rt->callbacks.on_stream_audio(rt->callbacks.opaque, ctx->offer,
                                         block, audio_rate, opus, wire_bytes);
  }
  if (rt->callbacks.on_audio_block) {
    return rt->callbacks.on_audio_block(rt->callbacks.opaque, block, audio_rate,
                                        opus, protected_audio, plc, missing,
                                        wire_bytes);
  }
  return true;
}

static bool receive_multi_audio(vt_client_streams *s, vt_client_runtime *rt,
                                size_t i, const qlinq_event_t *event,
                                const vt_stream_sample *sample) {
  const vt_stream_offer *o = &s->catalog.tracks[i];
  subscription *sub = &s->subscriptions[i];
  bool protected_audio =
      !strcmp(o->codec, "opus") && o->delivery == QLINQ_DELIVERY_FIXEDRATE;
  multi_audio_ctx ctx = {.rt = rt, .offer = o};
  return vt_audio_receiver_receive(
      &sub->audio_rx, s->pcm, VT_OPUS_MAX_FRAMES, o,
      rt->state.manifest.audio_rate, protected_audio, sample,
      event->record.size, event->record.has_playout_deadline,
      event->record.playout_expires_ns, deliver_multi_audio, &ctx);
}

bool vt_streams_pump_audio(vt_client_streams *s, vt_client_runtime *rt,
                           uint64_t now_ns) {
  if (!s || !rt) {
    return true;
  }
  for (size_t i = 0; i < s->catalog.count; i++) {
    if (!s->multi_audio[i] || !s->subscriptions[i].handle) {
      continue;
    }
    multi_audio_ctx ctx = {.rt = rt, .offer = &s->catalog.tracks[i]};
    if (!vt_audio_receiver_pump(&s->subscriptions[i].audio_rx, s->pcm,
                                VT_OPUS_MAX_FRAMES, now_ns, deliver_multi_audio,
                                &ctx)) {
      return false;
    }
  }
  return true;
}

bool vt_streams_receive(vt_client_streams *s, vt_client_runtime *rt,
                        const qlinq_event_t *event) {
  if (!s || !event->stream) {
    return true;
  }
  if (event->stream == s->watch) {
    return snapshot(s, rt, &event->record);
  }
  if (!rt->have_state || !vt_client_wants_app(rt) ||
      s->status != VT_DISCOVERY_READY ||
      s->catalog.generation != rt->state.generation) {
    return true;
  }
  for (size_t i = 0; i < s->catalog.count; i++) {
    subscription *sub = &s->subscriptions[i];
    if (event->stream != sub->handle) {
      continue;
    }
    const vt_stream_offer *o = &s->catalog.tracks[i];
    vt_stream_sample sample = {0};
    if (!vt_stream_sample_decode(&event->record, s->catalog.generation,
                                 o->binding, &sample)) {
      return true;
    }
    if (sample.overrun) {
      if (o->queue_mode != VT_STREAM_QUEUE_ORDERED) {
        return true;
      }
      overrun(s, rt, i, sample.sequence);
      break;
    }
    if (o->type == QLINQ_CONTENT_VIDEO) {
      return video(s, rt, i, event, sample);
    }
    if (s->multi_audio[i]) {
      return receive_multi_audio(s, rt, i, event, &sample);
    }
    if ((int)i == s->audio_track &&
        !vt_client_receive_audio_sample(rt, o, &sample, event->record.size,
                                        event->record.has_playout_deadline,
                                        event->record.playout_expires_ns)) {
      return false;
    }
    if (!s->user_selected[i]) {
      break;
    }
    if (sample.sequence <= sub->last_sequence) {
      return true;
    }
    if (o->queue_mode == VT_STREAM_QUEUE_ORDERED && sub->last_sequence &&
        sample.sequence > sub->last_sequence + 1 &&
        rt->callbacks.on_stream_gap) {
      rt->callbacks.on_stream_gap(rt->callbacks.opaque, o,
                                  VT_STREAM_GAP_SEQUENCE,
                                  sub->last_sequence + 1, sample.sequence);
    }
    sub->last_sequence = sample.sequence;
    if (rt->callbacks.on_stream_record) {
      rt->callbacks.on_stream_record(rt->callbacks.opaque, o, sample.sequence,
                                     sample.pts_ns, sample.data, sample.size);
    }
    break;
  }
  return true;
}

size_t vt_streams_health(vt_client_streams *s, vt_client_display_health *out,
                         size_t capacity, uint64_t now) {
  if (!s || !s->explicit_discover || s->status != VT_DISCOVERY_READY) {
    return 0;
  }
  size_t count = 0;
  for (size_t i = 0; i < s->catalog.count; i++) {
    subscription *sub = &s->subscriptions[i];
    if (!sub->handle || s->catalog.tracks[i].type != QLINQ_CONTENT_VIDEO) {
      continue;
    }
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
  if (s) {
    for (size_t i = 0; i < s->catalog.count; i++) {
      s->subscriptions[i].max_gap_ns = 0;
    }
  }
}
