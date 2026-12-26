#include "fabric/stream_source.h"
#include "ipc/wire.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct vt_stream_source {
  pthread_mutex_t lock;
  vt_stream_sink sink;
  vt_stream_catalog declared;
  uint64_t last_binding;
  /* recent display presentation keys survive host drains; PTS is only an
   * equality key within this producer declaration, never a host clock */
  struct {
    uint64_t sequence, pts_ns, captured_ns;
  } anchors[VT_CATALOG_TRACKS];
  size_t next_anchor;
  vt_stream_sample_buf samples[VT_CATALOG_TRACKS];
};

vt_stream_source *vt_stream_source_create(void) {
  vt_stream_source *s = calloc(1, sizeof(*s));
  if (s && pthread_mutex_init(&s->lock, NULL)) {
    free(s);
    return NULL;
  }
  return s;
}

static void clear_samples(vt_stream_source *s) {
  for (size_t i = 0; i < s->declared.count; i++) {
    free(s->samples[i].bytes);
    s->samples[i] = (vt_stream_sample_buf){0};
  }
}

void vt_stream_source_destroy(vt_stream_source *s) {
  if (s) {
    clear_samples(s);
    pthread_mutex_destroy(&s->lock);
    free(s);
  }
}

void vt_stream_source_set_sink(vt_stream_source *s,
                               const vt_stream_sink *sink) {
  if (!s) {
    return;
  }
  pthread_mutex_lock(&s->lock);
  s->sink = sink ? *sink : (vt_stream_sink){0};
  pthread_mutex_unlock(&s->lock);
}

static bool legacy_track(const vt_stream_offer *offer) {
  static const struct {
    qlinq_content_type_t type;
    const char *name;
  } fixed[] = {
      {QLINQ_CONTENT_VIDEO, "video/main"},
      {QLINQ_CONTENT_VIDEO, "video/compact"},
      {QLINQ_CONTENT_VIDEO, "video/h264"},
      {QLINQ_CONTENT_VIDEO, "video/zmbv"},
      {QLINQ_CONTENT_AUDIO, "audio/main"},
      {QLINQ_CONTENT_AUDIO, "audio/opus"},
      {QLINQ_CONTENT_AUDIO, "audio/opus-fec"},
  };
  for (size_t i = 0; i < sizeof(fixed) / sizeof(*fixed); i++) {
    if (offer->type == fixed[i].type && !strcmp(offer->name, fixed[i].name)) {
      return true;
    }
  }
  return false;
}

bool vt_stream_source_declare(vt_stream_source *s, uint64_t generation,
                              const vt_stream_offer *offers, size_t count) {
  if (!s || !generation || count > VT_CATALOG_TRACKS || (count && !offers)) {
    return false;
  }
  vt_stream_catalog next = {
      .generation = generation, .revision = 1, .count = count};
  for (size_t i = 0; i < count; i++) {
    next.tracks[i] = offers[i];
    next.tracks[i].binding = i + 1;
  }
  /* validate all fixed-size strings before using them as C strings */
  uint8_t encoded[VT_CATALOG_BYTES];
  if (!vt_catalog_encode(&next, encoded, sizeof(encoded))) {
    return false;
  }
  pthread_mutex_lock(&s->lock);
  const vt_stream_catalog *old = &s->declared;
  bool same = old->generation == generation;
  if (generation < old->generation) {
    goto fail;
  }
  /* low IDs belong to the fixed v1 media publishers */
  uint64_t id = same ? s->last_binding : VT_CATALOG_TRACKS;
  next.revision = same ? old->revision + 1 : 2;
  for (size_t i = 0; i < count; i++) {
    vt_stream_offer *o = &next.tracks[i];
    if (legacy_track(o) || !strcmp(o->stream, "video/main") ||
        !strcmp(o->stream, "audio/main")) {
      goto fail;
    }
    o->binding = 0;
    for (size_t j = 0; same && j < old->count; j++) {
      if (vt_offer_same_binding(o, &old->tracks[j])) {
        o->binding = old->tracks[j].binding;
        break;
      }
    }
    if (!o->binding) {
      o->binding = ++id;
    }
  }
  if (!vt_catalog_encode(&next, encoded, sizeof(encoded))) {
    goto fail;
  }
  vt_stream_sink sink = s->sink;
  clear_samples(s);
  memset(s->anchors, 0, sizeof(s->anchors));
  s->next_anchor = 0;
  s->declared = next;
  s->last_binding = id;
  pthread_mutex_unlock(&s->lock);
  if (sink.on_declare) {
    return sink.on_declare(sink.context, generation, next.tracks, next.count);
  }
  return true;
fail:
  pthread_mutex_unlock(&s->lock);
  return false;
}

bool vt_stream_source_declare_vtc1(vt_stream_source *s, uint64_t generation,
                                   const uint8_t *bytes, size_t size) {
  vt_stream_catalog catalog;
  if (!s || !generation || !vt_catalog_decode(bytes, size, &catalog)) {
    return false;
  }
  return vt_stream_source_declare(s, generation, catalog.tracks, catalog.count);
}

bool vt_stream_source_post(vt_stream_source *s, uint64_t generation,
                           size_t slot, uint64_t sequence, uint64_t pts_ns,
                           bool keyframe, const void *data, size_t size) {
  if (!s || !sequence || !data || !size ||
      size > QLINQ_MAX_FEC_OBJECT_BYTES - VT_SAMPLE_HEADER) {
    return false;
  }
  pthread_mutex_lock(&s->lock);
  if (generation != s->declared.generation || slot >= s->declared.count) {
    pthread_mutex_unlock(&s->lock);
    return false;
  }
  const vt_stream_offer *offer = &s->declared.tracks[slot];
  bool grouped = offer->type == QLINQ_CONTENT_DATA &&
                 (offer->delivery == QLINQ_DELIVERY_FIXEDRATE ||
                  offer->delivery == QLINQ_DELIVERY_RATELESS);
  if (grouped && size + VT_SAMPLE_HEADER > QLINQ_MAX_FEC_RECORD_BYTES) {
    pthread_mutex_unlock(&s->lock);
    return false;
  }
  vt_stream_sink sink = s->sink;
  if (sink.on_post) {
    pthread_mutex_unlock(&s->lock);
    return sink.on_post(sink.context, generation, slot, sequence, pts_ns,
                        keyframe, data, size);
  }
  uint8_t *bytes = malloc(VT_SAMPLE_HEADER + size);
  if (!bytes) {
    pthread_mutex_unlock(&s->lock);
    return false;
  }
  memcpy(bytes, "VTS1", 4);
  vt_put32(bytes + 4, keyframe ? 1 : 0);
  vt_put64(bytes + 8, generation);
  vt_put64(bytes + 16, s->declared.tracks[slot].binding);
  vt_put64(bytes + 24, sequence);
  vt_put64(bytes + 32, pts_ns);
  memcpy(bytes + VT_SAMPLE_HEADER, data, size);
  uint64_t captured_ns = vt_ipc_now();
  if (offer->type == QLINQ_CONTENT_VIDEO &&
      !strcmp(offer->purpose, "display") && pts_ns) {
    size_t anchor = VT_CATALOG_TRACKS;
    for (size_t i = 0; i < VT_CATALOG_TRACKS; i++) {
      if (s->anchors[i].sequence == sequence &&
          s->anchors[i].pts_ns == pts_ns) {
        anchor = i;
        break;
      }
    }
    if (anchor == VT_CATALOG_TRACKS) {
      anchor = s->next_anchor++ % VT_CATALOG_TRACKS;
      s->anchors[anchor].sequence = sequence;
      s->anchors[anchor].pts_ns = pts_ns;
      s->anchors[anchor].captured_ns = captured_ns;
    }
    if (s->anchors[anchor].captured_ns < captured_ns) {
      captured_ns = s->anchors[anchor].captured_ns;
    }
  }
  free(s->samples[slot].bytes);
  s->samples[slot] =
      (vt_stream_sample_buf){bytes, VT_SAMPLE_HEADER + size, captured_ns};
  pthread_mutex_unlock(&s->lock);
  return true;
}

bool vt_stream_source_take(vt_stream_source *s, uint64_t generation,
                           uint64_t last_revision, bool *changed,
                           vt_stream_catalog *declared,
                           vt_stream_sample_buf samples[VT_CATALOG_TRACKS],
                           size_t *count) {
  *changed = false;
  *count = 0;
  if (!s) {
    return false;
  }
  pthread_mutex_lock(&s->lock);
  if (s->declared.generation != generation) {
    pthread_mutex_unlock(&s->lock);
    return false;
  }
  *changed = s->declared.revision != last_revision;
  if (*changed) {
    *declared = s->declared;
  }
  *count = s->declared.count;
  memcpy(samples, s->samples, *count * sizeof(*samples));
  memset(s->samples, 0, *count * sizeof(*samples));
  pthread_mutex_unlock(&s->lock);
  return true;
}

bool vt_stream_sample_decode(const qlinq_record_t *record, uint64_t generation,
                             uint64_t binding, vt_stream_sample *out) {
  const uint8_t *p = record ? record->data : NULL;
  if (!p || !out || record->size <= VT_SAMPLE_HEADER ||
      record->size > QLINQ_MAX_FEC_OBJECT_BYTES || memcmp(p, "VTS1", 4) ||
      vt_get32(p + 4) > 1 || vt_get64(p + 8) != generation ||
      vt_get64(p + 16) != binding || !vt_get64(p + 24)) {
    return false;
  }
  *out = (vt_stream_sample){.sequence = vt_get64(p + 24),
                            .pts_ns = vt_get64(p + 32),
                            .keyframe = vt_get32(p + 4) != 0,
                            .data = p + VT_SAMPLE_HEADER,
                            .size = record->size - VT_SAMPLE_HEADER};
  return true;
}
