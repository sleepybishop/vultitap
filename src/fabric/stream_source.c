#include "fabric/stream_source.h"
#include "ipc/wire.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(VT_SAMPLE_HEADER + 2u * VT_VIDEO_PIXELS <=
                   QLINQ_MAX_FEC_OBJECT_BYTES,
               "max VTS1 raw video frame must fit QLINQ FEC object limit");

typedef struct {
  vt_stream_sample_buf items[VT_STREAM_ORDERED_QUEUE];
  size_t head;
  size_t count;
  size_t total_bytes;
} ordered_ring;

struct vt_stream_source {
  pthread_mutex_t lock;
  vt_stream_sink sink;
  vt_stream_catalog declared;
  uint64_t binding_generation, last_binding;
  /* recent display presentation keys survive host drains; PTS is only an
   * equality key within this producer declaration, never a host clock */
  struct {
    uint64_t sequence, pts_ns, captured_ns;
  } anchors[VT_CATALOG_TRACKS];
  size_t next_anchor;
  vt_stream_sample_buf samples[VT_CATALOG_TRACKS];
  ordered_ring *ordered[VT_CATALOG_TRACKS];
  uint64_t ordered_seq[VT_CATALOG_TRACKS];
};

vt_stream_source *vt_stream_source_create(void) {
  vt_stream_source *s = calloc(1, sizeof(*s));
  if (s && pthread_mutex_init(&s->lock, NULL)) {
    free(s);
    return NULL;
  }
  return s;
}

static void clear_ordered_ring(ordered_ring *ring) {
  if (!ring) {
    return;
  }
  for (size_t i = 0; i < ring->count; i++) {
    size_t idx = (ring->head + i) % VT_STREAM_ORDERED_QUEUE;
    free(ring->items[idx].bytes);
    ring->items[idx] = (vt_stream_sample_buf){0};
  }
  ring->head = 0;
  ring->count = 0;
  ring->total_bytes = 0;
}

static void clear_samples(vt_stream_source *s) {
  for (size_t i = 0; i < VT_CATALOG_TRACKS; i++) {
    free(s->samples[i].bytes);
    s->samples[i] = (vt_stream_sample_buf){0};
    clear_ordered_ring(s->ordered[i]);
    free(s->ordered[i]);
    s->ordered[i] = NULL;
    s->ordered_seq[i] = 0;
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
      {QLINQ_CONTENT_VIDEO, "video/hevc"},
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

/* an older client rejects any new binding below the largest ID it has seen.
 * don't overtake a declaration waiting to be published by the host */
uint64_t vt_stream_source_reserve_binding(vt_stream_source *s,
                                          uint64_t generation,
                                          uint64_t revision) {
  if (!s || !generation) {
    return 0;
  }
  pthread_mutex_lock(&s->lock);
  uint64_t id = 0;
  uint64_t current =
      s->declared.generation == generation ? s->declared.revision : 1;
  if (generation >= s->binding_generation && current == revision) {
    if (generation != s->binding_generation) {
      s->binding_generation = generation;
      s->last_binding = VT_CATALOG_TRACKS;
    }
    if (s->last_binding != UINT64_MAX) {
      id = ++s->last_binding;
    }
  }
  pthread_mutex_unlock(&s->lock);
  return id;
}

bool vt_stream_source_declare_catalog(
    vt_stream_source *s, uint64_t generation, const vt_stream_offer *offers,
    size_t count, const vt_input_offer *inputs, size_t input_count,
    const vt_command_offer *commands, size_t command_count) {
  if (!s || !generation || count > VT_CATALOG_TRACKS || (count && !offers) ||
      input_count > VT_CATALOG_INPUTS || (input_count && !inputs) ||
      command_count > VT_CATALOG_COMMANDS || (command_count && !commands)) {
    return false;
  }
  vt_stream_catalog *next = calloc(1, sizeof(*next));
  uint8_t *encoded = malloc(VT_CATALOG_BYTES);
  if (!next || !encoded) {
    free(next);
    free(encoded);
    return false;
  }
  next->generation = generation;
  next->revision = 1;
  next->count = count;
  next->input_count = input_count;
  next->command_count = command_count;
  uint64_t temp_id = 0;
  for (size_t i = 0; i < count; i++) {
    next->tracks[i] = offers[i];
    next->tracks[i].binding = ++temp_id;
  }
  for (size_t i = 0; i < input_count; i++) {
    next->inputs[i] = inputs[i];
    next->inputs[i].binding = ++temp_id;
  }
  for (size_t i = 0; i < command_count; i++) {
    next->commands[i] = commands[i];
    next->commands[i].binding = ++temp_id;
  }
  /* validate all fixed-size strings before using them as C strings */
  if (!vt_catalog_encode(next, encoded, VT_CATALOG_BYTES)) {
    free(next);
    free(encoded);
    return false;
  }
  pthread_mutex_lock(&s->lock);
  const vt_stream_catalog *old = &s->declared;
  bool same = old->generation == generation;
  if (generation < s->binding_generation) {
    goto fail;
  }
  /* fixed startup media own low IDs; late media share the native counter */
  uint64_t id =
      s->binding_generation == generation ? s->last_binding : VT_CATALOG_TRACKS;
  next->revision = same ? old->revision + 1 : 2;
  uint64_t next_seq[VT_CATALOG_TRACKS] = {0};
  ordered_ring *next_ordered[VT_CATALOG_TRACKS] = {0};
  size_t previous[VT_CATALOG_TRACKS];
  for (size_t i = 0; i < count; i++)
    previous[i] = VT_CATALOG_TRACKS;
  for (size_t i = 0; i < count; i++) {
    vt_stream_offer *o = &next->tracks[i];
    if (legacy_track(o) || !strcmp(o->stream, "video/main") ||
        !strcmp(o->stream, "audio/main")) {
      goto fail;
    }
    o->binding = 0;
    for (size_t j = 0; same && j < old->count; j++) {
      if (vt_offer_same_binding(o, &old->tracks[j])) {
        o->binding = old->tracks[j].binding;
        next_seq[i] = s->ordered_seq[j];
        previous[i] = j;
        break;
      }
    }
    if (!o->binding) {
      o->binding = ++id;
    }
  }
  for (size_t i = 0; i < input_count; i++) {
    vt_input_offer *in = &next->inputs[i];
    in->binding = 0;
    for (size_t j = 0; same && j < old->input_count; j++) {
      if (vt_input_offer_same_binding(in, &old->inputs[j])) {
        in->binding = old->inputs[j].binding;
        break;
      }
    }
    if (!in->binding) {
      in->binding = ++id;
    }
  }
  for (size_t i = 0; i < command_count; i++) {
    vt_command_offer *cmd = &next->commands[i];
    cmd->binding = 0;
    for (size_t j = 0; same && j < old->command_count; j++) {
      if (vt_command_offer_same_binding(cmd, &old->commands[j])) {
        cmd->binding = old->commands[j].binding;
        break;
      }
    }
    if (!cmd->binding) {
      cmd->binding = ++id;
    }
  }
  if (!vt_catalog_encode(next, encoded, VT_CATALOG_BYTES)) {
    goto fail;
  }
  vt_stream_sink sink = s->sink;
  /* move the FIFO and its watermark together; replaceable samples and
   * display timing anchors still reset on declaration, as in the helper */
  for (size_t i = 0; i < count; i++) {
    size_t j = previous[i];
    if (j == VT_CATALOG_TRACKS)
      continue;
    next_ordered[i] = s->ordered[j];
    s->ordered[j] = NULL;
  }
  clear_samples(s);
  memcpy(s->ordered, next_ordered, sizeof(next_ordered));
  memcpy(s->ordered_seq, next_seq, sizeof(next_seq));
  memset(s->anchors, 0, sizeof(s->anchors));
  s->next_anchor = 0;
  s->declared = *next;
  s->binding_generation = generation;
  s->last_binding = id;
  pthread_mutex_unlock(&s->lock);
  free(encoded);
  bool ok = true;
  if (sink.on_declare_catalog) {
    ok = sink.on_declare_catalog(sink.context, generation, next);
  }
  free(next);
  return ok;
fail:
  pthread_mutex_unlock(&s->lock);
  free(next);
  free(encoded);
  return false;
}

bool vt_stream_source_declare(vt_stream_source *s, uint64_t generation,
                              const vt_stream_offer *offers, size_t count) {
  return vt_stream_source_declare_catalog(s, generation, offers, count, NULL, 0,
                                          NULL, 0);
}

bool vt_stream_source_declare_vtc1(vt_stream_source *s, uint64_t generation,
                                   const uint8_t *bytes, size_t size) {
  if (!s || !generation) {
    return false;
  }
  vt_stream_catalog *catalog = calloc(1, sizeof(*catalog));
  if (!catalog) {
    return false;
  }
  bool ok =
      vt_catalog_decode(bytes, size, catalog) &&
      vt_stream_source_declare_catalog(
          s, generation, catalog->tracks, catalog->count, catalog->inputs,
          catalog->input_count, catalog->commands, catalog->command_count);
  free(catalog);
  return ok;
}

vt_stream_post_result vt_stream_source_post_ex(vt_stream_source *s,
                                               uint64_t generation, size_t slot,
                                               uint64_t sequence,
                                               uint64_t pts_ns, bool keyframe,
                                               const void *data, size_t size) {
  if (!s || !sequence || !data || !size ||
      size > QLINQ_MAX_FEC_OBJECT_BYTES - VT_SAMPLE_HEADER) {
    return VT_STREAM_POST_ERROR;
  }
  pthread_mutex_lock(&s->lock);
  if (generation != s->declared.generation || slot >= s->declared.count) {
    pthread_mutex_unlock(&s->lock);
    return VT_STREAM_POST_ERROR;
  }
  const vt_stream_offer *offer = &s->declared.tracks[slot];
  bool grouped = offer->type == QLINQ_CONTENT_DATA &&
                 (offer->delivery == QLINQ_DELIVERY_FIXEDRATE ||
                  offer->delivery == QLINQ_DELIVERY_RATELESS);
  if (grouped && size + VT_SAMPLE_HEADER > QLINQ_MAX_FEC_RECORD_BYTES) {
    pthread_mutex_unlock(&s->lock);
    return VT_STREAM_POST_ERROR;
  }
  bool ordered = offer->queue_mode == VT_STREAM_QUEUE_ORDERED;
  uint64_t binding = offer->binding;
  if (ordered && sequence <= s->ordered_seq[slot]) {
    pthread_mutex_unlock(&s->lock);
    return VT_STREAM_POST_ERROR;
  }
  vt_stream_sink sink = s->sink;
  if (sink.on_post_ex) {
    pthread_mutex_unlock(&s->lock);
    vt_stream_post_result res = sink.on_post_ex(
        sink.context, generation, slot, sequence, pts_ns, keyframe, data, size);
    if (ordered && res == VT_STREAM_POST_OK) {
      pthread_mutex_lock(&s->lock);
      if (generation == s->declared.generation && slot < s->declared.count &&
          s->declared.tracks[slot].binding == binding &&
          sequence > s->ordered_seq[slot]) {
        s->ordered_seq[slot] = sequence;
      }
      pthread_mutex_unlock(&s->lock);
    }
    return res;
  }
  size_t total = VT_SAMPLE_HEADER + size;
  ordered_ring *ring = NULL;
  if (ordered) {
    ring = s->ordered[slot];
    if (!ring) {
      ring = calloc(1, sizeof(*ring));
      if (!ring) {
        pthread_mutex_unlock(&s->lock);
        return VT_STREAM_POST_ERROR;
      }
      s->ordered[slot] = ring;
    }
    if (ring->count >= VT_STREAM_ORDERED_QUEUE ||
        (ring->count &&
         ring->total_bytes + total > VT_STREAM_ORDERED_MAX_BYTES)) {
      pthread_mutex_unlock(&s->lock);
      return VT_STREAM_POST_FULL;
    }
  }
  uint8_t *bytes = malloc(total);
  if (!bytes) {
    pthread_mutex_unlock(&s->lock);
    return VT_STREAM_POST_ERROR;
  }
  memcpy(bytes, "VTS1", 4);
  vt_put32(bytes + 4, keyframe ? VT_SAMPLE_FLAG_KEYFRAME : 0);
  vt_put64(bytes + 8, generation);
  vt_put64(bytes + 16, binding);
  vt_put64(bytes + 24, sequence);
  vt_put64(bytes + 32, pts_ns);
  memcpy(bytes + VT_SAMPLE_HEADER, data, size);
  uint64_t captured_ns = vt_ipc_now();
  if (ordered) {
    size_t idx = (ring->head + ring->count++) % VT_STREAM_ORDERED_QUEUE;
    ring->items[idx] = (vt_stream_sample_buf){bytes, total, captured_ns};
    ring->total_bytes += total;
    s->ordered_seq[slot] = sequence;
    pthread_mutex_unlock(&s->lock);
    return VT_STREAM_POST_OK;
  }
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
  s->samples[slot] = (vt_stream_sample_buf){bytes, total, captured_ns};
  pthread_mutex_unlock(&s->lock);
  return VT_STREAM_POST_OK;
}

bool vt_stream_source_post(vt_stream_source *s, uint64_t generation,
                           size_t slot, uint64_t sequence, uint64_t pts_ns,
                           bool keyframe, const void *data, size_t size) {
  return vt_stream_source_post_ex(s, generation, slot, sequence, pts_ns,
                                  keyframe, data, size) == VT_STREAM_POST_OK;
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

size_t vt_stream_source_take_ordered_checked(vt_stream_source *s,
                                             uint64_t generation,
                                             uint64_t revision,
                                             uint64_t binding, size_t slot,
                                             vt_stream_sample_buf *out,
                                             size_t max_count) {
  if (!s || !out || !max_count) {
    return 0;
  }
  pthread_mutex_lock(&s->lock);
  if (s->declared.generation != generation || slot >= s->declared.count ||
      (revision && s->declared.revision != revision) ||
      (binding && s->declared.tracks[slot].binding != binding) ||
      !s->ordered[slot]) {
    pthread_mutex_unlock(&s->lock);
    return 0;
  }
  ordered_ring *ring = s->ordered[slot];
  size_t taken = 0;
  while (taken < max_count && ring->count) {
    vt_stream_sample_buf item = ring->items[ring->head];
    ring->items[ring->head] = (vt_stream_sample_buf){0};
    ring->head = (ring->head + 1) % VT_STREAM_ORDERED_QUEUE;
    ring->count--;
    if (ring->total_bytes >= item.size) {
      ring->total_bytes -= item.size;
    } else {
      ring->total_bytes = 0;
    }
    out[taken++] = item;
  }
  pthread_mutex_unlock(&s->lock);
  return taken;
}

size_t vt_stream_source_take_ordered(vt_stream_source *s, uint64_t generation,
                                     size_t slot, vt_stream_sample_buf *out,
                                     size_t max_count) {
  return vt_stream_source_take_ordered_checked(s, generation, 0, 0, slot, out,
                                               max_count);
}

bool vt_stream_source_resolve_binding(vt_stream_source *s, uint64_t generation,
                                      uint64_t binding, size_t *slot) {
  if (!s || !binding || !slot) {
    return false;
  }
  pthread_mutex_lock(&s->lock);
  bool found = false;
  if (s->declared.generation == generation) {
    for (size_t i = 0; i < s->declared.count; i++) {
      if (s->declared.tracks[i].binding == binding) {
        *slot = i;
        found = true;
        break;
      }
    }
  }
  pthread_mutex_unlock(&s->lock);
  return found;
}

/* retire only the declaration rejected by publication, never a newer one */
bool vt_stream_source_retire(vt_stream_source *s, uint64_t generation,
                             uint64_t revision) {
  if (!s)
    return false;
  pthread_mutex_lock(&s->lock);
  bool current =
      s->declared.generation == generation && s->declared.revision == revision;
  if (current) {
    clear_samples(s);
    s->declared.count = 0;
    s->declared.input_count = 0;
    s->declared.command_count = 0;
    s->declared.revision++;
  }
  pthread_mutex_unlock(&s->lock);
  return current;
}
