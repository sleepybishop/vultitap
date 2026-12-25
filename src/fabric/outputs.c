#include "fabric/outputs.h"
#include "fabric/qlinq_session.h"

#include "ipc/wire.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* native app never uses a QLINQ handle; samples are tagged before queueing */
typedef struct {
  uint8_t *bytes;
  size_t size;
  uint64_t captured_ns;
} sample_buffer;

struct vt_stream_source {
  pthread_mutex_t lock;
  vt_stream_catalog declared;
  uint64_t last_binding;
  sample_buffer samples[VT_CATALOG_TRACKS];
};

struct vt_outputs_net {
  qlinq_endpoint_t *endpoint;
  qlinq_stream_t *publishers[VT_CATALOG_TRACKS];
  sample_buffer pending[VT_CATALOG_TRACKS];
  uint64_t retry_at;
  uint64_t tx_bytes, tx_frames, last_video_sequence;
  size_t base_count;
  bool suspended;
  bool reported[VT_CATALOG_TRACKS];
  qlinq_repair_policy_t video_repair_policy;
  uint64_t video_budget_ns;
  vt_stream_catalog catalog;
  uint8_t encoded[VT_CATALOG_BYTES];
  size_t size;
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
    s->samples[i] = (sample_buffer){0};
  }
}

void vt_stream_source_destroy(vt_stream_source *s) {
  if (s) {
    clear_samples(s);
    pthread_mutex_destroy(&s->lock);
    free(s);
  }
}

static bool same_track(const vt_stream_offer *a, const vt_stream_offer *b) {
  return a->type == b->type && !strcmp(a->name, b->name);
}

static bool legacy_track(const vt_stream_offer *offer) {
  const qlinq_stream_config_t *const fixed[] = {
      &vt_net_video_stream,          &vt_net_compact_video_stream,
      &vt_net_h264_stream,           &vt_net_zmbv_stream,
      &vt_net_audio_stream,          &vt_net_opus_stream,
      &vt_net_protected_audio_stream};
  for (size_t i = 0; i < sizeof(fixed) / sizeof(*fixed); i++) {
    if (offer->type == fixed[i]->content_type &&
        !strcmp(offer->name, fixed[i]->name))
      return true;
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
  clear_samples(s);
  s->declared = next;
  s->last_binding = id;
  pthread_mutex_unlock(&s->lock);
  return true;
fail:
  pthread_mutex_unlock(&s->lock);
  return false;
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
  free(s->samples[slot].bytes);
  s->samples[slot] =
      (sample_buffer){bytes, VT_SAMPLE_HEADER + size, vt_ipc_now()};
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

vt_outputs_net *vt_outputs_net_open(qlinq_endpoint_t *ep) {
  vt_outputs_net *n = calloc(1, sizeof(*n));
  if (n)
    n->endpoint = ep;
  return n;
}

void vt_outputs_net_set_video_policy(vt_outputs_net *n,
                                     const qlinq_repair_policy_t *policy,
                                     uint64_t budget_ns) {
  if (!n) {
    return;
  }
  n->video_repair_policy = policy ? *policy : (qlinq_repair_policy_t){0};
  n->video_budget_ns = budget_ns;
}

uint64_t vt_outputs_net_retry_at(const vt_outputs_net *n) {
  return n && n->retry_at ? n->retry_at : UINT64_MAX;
}

static void close_publishers(vt_outputs_net *n) {
  for (size_t i = 0; i < VT_CATALOG_TRACKS; i++) {
    free(n->pending[i].bytes);
    n->pending[i] = (sample_buffer){0};
  }
  n->retry_at = 0;
  for (size_t i = n->base_count; i < n->catalog.count; i++) {
    if (n->publishers[i]) {
      qlinq_stream_close(n->publishers[i]);
      n->publishers[i] = NULL;
    }
  }
}

void vt_outputs_net_clear(vt_outputs_net *n) {
  if (n->catalog.revision) {
    close_publishers(n);
    n->catalog = (vt_stream_catalog){0};
    n->size = n->base_count = 0;
  }
}

void vt_outputs_net_close(vt_outputs_net *n) {
  if (n) {
    close_publishers(n);
    free(n);
  }
}

bool vt_outputs_net_reset(vt_outputs_net *n, const vt_stream_catalog *base) {
  size_t size = vt_catalog_encode(base, n->encoded, sizeof(n->encoded));
  if (!size)
    return false;
  close_publishers(n);
  n->last_video_sequence = 0;
  n->base_count = base->count;
  n->suspended = false;
  n->catalog = *base;
  n->size = size;
  return true;
}

const vt_stream_catalog *vt_outputs_net_catalog(const vt_outputs_net *n) {
  return &n->catalog;
}

const uint8_t *vt_outputs_net_bytes(const vt_outputs_net *n, size_t *length) {
  *length = n->size;
  return n->encoded;
}

static bool replace_publishers(vt_outputs_net *n,
                               const vt_stream_catalog *extra) {
  if (extra->count > VT_CATALOG_TRACKS - n->base_count)
    return false;
  vt_stream_catalog next = n->catalog;
  next.revision = extra->revision;
  next.count = n->base_count + extra->count;
  memcpy(next.tracks + n->base_count, extra->tracks,
         extra->count * sizeof(*extra->tracks));
  size_t length = vt_catalog_encode(&next, n->encoded, sizeof(n->encoded));
  if (!length)
    return false;
  /* preserve publisher handles across label changes and slot reordering */
  qlinq_stream_t *keep[VT_CATALOG_TRACKS] = {0};
  for (size_t i = n->base_count; i < next.count; i++) {
    const vt_stream_offer *o = &next.tracks[i];
    for (size_t j = n->base_count; j < n->catalog.count; j++) {
      if (same_track(o, &n->catalog.tracks[j]) &&
          o->delivery == n->catalog.tracks[j].delivery) {
        keep[i] = n->publishers[j];
        n->publishers[j] = NULL;
        break;
      }
    }
  }
  close_publishers(n);
  memcpy(n->publishers, keep, sizeof(keep));
  n->catalog = next;
  n->size = length;
  for (size_t i = n->base_count; i < next.count; i++) {
    if (n->publishers[i])
      continue;
    const vt_stream_offer *o = &next.tracks[i];
    qlinq_stream_config_t cfg = {
        .name = o->name, .content_type = o->type, .delivery = o->delivery};
    if (o->type == QLINQ_CONTENT_VIDEO &&
        (o->delivery == QLINQ_DELIVERY_FIXEDRATE ||
         o->delivery == QLINQ_DELIVERY_RATELESS) &&
        n->video_repair_policy.present) {
      cfg.repair_policy = n->video_repair_policy;
    }
    n->publishers[i] = qlinq_publish(n->endpoint, &cfg);
    if (!n->publishers[i])
      return false;
  }
  return true;
}

bool vt_outputs_net_update(vt_outputs_net *n, vt_stream_source *s,
                           uint64_t generation) {
  sample_buffer samples[VT_CATALOG_TRACKS];
  vt_stream_catalog extra;
  pthread_mutex_lock(&s->lock);
  if (s->declared.generation != generation ||
      n->catalog.generation != generation) {
    pthread_mutex_unlock(&s->lock);
    return true;
  }
  bool changed = s->declared.revision != n->catalog.revision;
  if (changed)
    extra = s->declared;
  size_t count = s->declared.count;
  memcpy(samples, s->samples, count * sizeof(*samples));
  memset(s->samples, 0, count * sizeof(*samples));
  pthread_mutex_unlock(&s->lock);
  bool ok = true;
  if (changed) {
    memset(n->reported, 0, sizeof(n->reported));
    n->suspended = !replace_publishers(n, &extra);
    if (n->suspended) {
      /* withdraw extras if combined declaration exceeds limits */
      fputs("Cannot publish native stream set. Check track names and catalog "
            "limits.\n",
            stderr);
      close_publishers(n);
      n->catalog.count = n->base_count;
      n->catalog.revision = extra.revision;
      n->size = vt_catalog_encode(&n->catalog, n->encoded, sizeof(n->encoded));
      ok = n->size != 0;
    }
  }
  n->retry_at = 0;
  for (size_t i = 0; i < count; i++) {
    if (n->pending[i].bytes) {
      if (samples[i].bytes) {
        free(n->pending[i].bytes);
      } else {
        samples[i] = n->pending[i];
      }
      n->pending[i] = (sample_buffer){0};
    }
    uint8_t *bytes = samples[i].bytes;
    if (!bytes)
      continue;
    if (!n->suspended) {
      size_t index = n->base_count + i;
      const vt_stream_offer *offer = &n->catalog.tracks[index];
      qlinq_stream_t *publisher = n->publishers[index];
      bool reliable = offer->delivery == QLINQ_DELIVERY_RELIABLE;
      qlinq_record_t rec = {.data = bytes,
                            .size = samples[i].size,
                            .group_id = generation,
                            .sequence = vt_get64(bytes + 24),
                            .keyframe = vt_get32(bytes + 4) != 0,
                            .priority = 1};
      bool expired = false;
      if (offer->type == QLINQ_CONTENT_VIDEO && !reliable &&
          n->video_budget_ns) {
        uint64_t now = vt_ipc_now();
        uint64_t expires_ns = samples[i].captured_ns + n->video_budget_ns;
        if (expires_ns <= now || expires_ns - now < 1000) {
          expired = true;
        } else {
          rec.deadline_mode = QLINQ_DEADLINE_FINITE;
          rec.deadline_budget_us = (expires_ns - now) / 1000;
        }
      }
      /* busy receiver may skip a sample; catalog retries happen separately */
      if (!expired) {
        qlinq_send_result_t sent =
            reliable ? qlinq_stream_send_independent(publisher, &rec)
                     : qlinq_stream_send(publisher, &rec);
        if (sent == QLINQ_SEND_SENT || sent == QLINQ_SEND_BUFFERED ||
            sent == QLINQ_SEND_PARTIAL) {
          n->tx_bytes += rec.size;
          if (offer->type == QLINQ_CONTENT_VIDEO &&
              rec.sequence > n->last_video_sequence) {
            n->last_video_sequence = rec.sequence;
            n->tx_frames++;
          }
        }
        if (sent == QLINQ_SEND_WOULD_BLOCK && !reliable &&
            offer->type == QLINQ_CONTENT_VIDEO) {
          n->pending[i] = samples[i];
          n->retry_at = vt_ipc_now() + UINT64_C(1000000);
          continue;
        }
        if ((sent == QLINQ_SEND_FAILED || sent == QLINQ_SEND_INVALID) &&
            !n->reported[index]) {
          fprintf(
              stderr,
              "QLINQ could not send native sample on slot %zu (result %d)\n", i,
              (int)sent);
          n->reported[index] = true;
        }
      }
    }
    free(bytes);
  }
  return ok;
}

void vt_outputs_net_take_stats(vt_outputs_net *n, uint64_t *bytes,
                               uint64_t *frames) {
  *bytes = n ? n->tx_bytes : 0;
  *frames = n ? n->tx_frames : 0;
  if (n)
    n->tx_bytes = n->tx_frames = 0;
}
