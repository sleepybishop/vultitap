#include "fabric/outputs.h"
#include "fabric/qlinq_session.h"

#include "ipc/wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  VT_OUTPUTS_ORDERED_HISTORY = 128,
  VT_OUTPUTS_ORDERED_BATCH = 8,
  VT_OUTPUTS_ORDERED_MAX_BYTES = 4 * 1024 * 1024,
  VT_OUTPUTS_ORDERED_BACKOFF_MIN_NS = 1000000,
  VT_OUTPUTS_ORDERED_BACKOFF_MAX_NS = 32000000,
};

typedef struct {
  uint64_t id;
  uint64_t sequence;
  uint8_t *bytes;
  size_t size;
} ordered_record;

typedef struct {
  uint32_t peer_id;
  uint64_t next_id;
  uint64_t retry_at;
  uint64_t delay_ns;
  bool overrun;
  bool overrun_sent;
  uint64_t overrun_seq;
  uint64_t overrun_dropped;
} ordered_sub;

typedef struct {
  ordered_record ring[VT_OUTPUTS_ORDERED_HISTORY];
  size_t head;
  size_t count;
  size_t total_bytes;
  uint64_t next_id;
  ordered_sub *subs;
  size_t sub_count;
  size_t sub_cap;
} ordered_track;

struct vt_outputs_net {
  qlinq_endpoint_t *endpoint;
  qlinq_stream_t *publishers[VT_CATALOG_TRACKS];
  vt_track_send_stats stats[VT_CATALOG_TRACKS];
  ordered_track *ordered[VT_CATALOG_TRACKS];
  vt_stream_sample_buf pending[VT_CATALOG_TRACKS];
  uint64_t retry_at;
  uint64_t blocked_until[VT_CATALOG_TRACKS];
  uint64_t tx_bytes, tx_frames, last_video_sequence;
  size_t base_count;
  uint64_t source_revision, last_media_binding;
  bool suspended;
  bool reported[VT_CATALOG_TRACKS];
  qlinq_repair_policy_t video_repair_policy;
  uint64_t video_budget_ns;
  vt_stream_catalog catalog;
  uint8_t encoded[VT_CATALOG_BYTES];
  size_t size;
};

vt_stream_send_view vt_outputs_net_send_view(const vt_outputs_net *n) {
  return n ? (vt_stream_send_view){&n->catalog, n->stats}
           : (vt_stream_send_view){0};
}

bool vt_outputs_net_declared_slot(const vt_outputs_net *n, uint64_t binding,
                                  size_t *slot) {
  if (!n || !binding || !slot) {
    return false;
  }
  for (size_t i = n->base_count; i < n->catalog.count; i++) {
    if (n->catalog.tracks[i].binding == binding) {
      *slot = i - n->base_count;
      return true;
    }
  }
  return false;
}

qlinq_stream_t *vt_outputs_net_binding_publisher(const vt_outputs_net *n,
                                                 uint64_t binding) {
  if (!n || !binding) {
    return NULL;
  }
  for (size_t i = n->base_count; i < n->catalog.count; i++) {
    if (n->catalog.tracks[i].binding == binding && n->publishers[i]) {
      return n->publishers[i];
    }
  }
  return NULL;
}

/* only base A/V needs a name lookup; app outputs use their catalog index */
vt_track_send_stats *
vt_outputs_net_media_stats(vt_outputs_net *n,
                           const qlinq_stream_config_t *cfg) {
  if (n && cfg) {
    for (size_t i = 0; i < n->base_count; i++) {
      const vt_stream_offer *o = &n->catalog.tracks[i];
      if (o->type == cfg->content_type && !strcmp(o->name, cfg->name)) {
        return &n->stats[i];
      }
    }
  }
  return NULL;
}

const vt_stream_offer *
vt_outputs_net_media_offer(const vt_outputs_net *n,
                           const qlinq_stream_config_t *cfg) {
  if (n && cfg) {
    for (size_t i = 0; i < n->base_count; i++) {
      const vt_stream_offer *o = &n->catalog.tracks[i];
      if (o->type == cfg->content_type && !strcmp(o->name, cfg->name)) {
        return o;
      }
    }
  }
  return NULL;
}

uint64_t vt_outputs_net_media_binding(const vt_outputs_net *n,
                                      const qlinq_stream_config_t *cfg) {
  const vt_stream_offer *o = vt_outputs_net_media_offer(n, cfg);
  return o ? o->binding : 0;
}

void vt_track_note_send(vt_track_send_stats *stats,
                        qlinq_send_result_t result) {
  if (!stats) {
    return;
  }
  switch (result) {
  case QLINQ_SEND_SENT:
  case QLINQ_SEND_BUFFERED:
    stats->sent++;
    break;
  case QLINQ_SEND_PARTIAL:
    stats->partial++;
    break;
  case QLINQ_SEND_WOULD_BLOCK:
    stats->blocked++;
    break;
  case QLINQ_SEND_NO_SUBSCRIBERS:
    stats->no_subscribers++;
    break;
  case QLINQ_SEND_INVALID:
  case QLINQ_SEND_FAILED:
    stats->failed++;
    break;
  }
}

static bool same_track(const vt_stream_offer *a, const vt_stream_offer *b) {
  return a->type == b->type && !strcmp(a->name, b->name);
}

static void ordered_track_free(ordered_track *ot) {
  if (!ot) {
    return;
  }
  for (size_t i = 0; i < ot->count; i++) {
    size_t idx = (ot->head + i) % VT_OUTPUTS_ORDERED_HISTORY;
    free(ot->ring[idx].bytes);
  }
  free(ot->subs);
  free(ot);
}

static ordered_track *ordered_track_ensure(vt_outputs_net *n, size_t index) {
  if (n->ordered[index]) {
    return n->ordered[index];
  }
  ordered_track *ot = calloc(1, sizeof(*ot));
  if (ot) {
    ot->next_id = 1;
    n->ordered[index] = ot;
  }
  return ot;
}

static void ordered_pop_head(ordered_track *ot) {
  if (!ot || !ot->count) {
    return;
  }
  ordered_record *rec = &ot->ring[ot->head];
  if (ot->total_bytes >= rec->size) {
    ot->total_bytes -= rec->size;
  } else {
    ot->total_bytes = 0;
  }
  free(rec->bytes);
  *rec = (ordered_record){0};
  ot->head = (ot->head + 1) % VT_OUTPUTS_ORDERED_HISTORY;
  ot->count--;
}

static void ordered_trim(ordered_track *ot) {
  if (!ot || !ot->count) {
    return;
  }
  uint64_t min_id = ot->next_id;
  for (size_t i = 0; i < ot->sub_count; i++) {
    if (!ot->subs[i].overrun && ot->subs[i].next_id < min_id) {
      min_id = ot->subs[i].next_id;
    }
  }
  while (ot->count && ot->ring[ot->head].id < min_id) {
    ordered_pop_head(ot);
  }
}

static void ordered_remove_sub(ordered_track *ot, size_t idx) {
  if (!ot || idx >= ot->sub_count) {
    return;
  }
  ot->sub_count--;
  if (idx < ot->sub_count) {
    ot->subs[idx] = ot->subs[ot->sub_count];
  }
  ordered_trim(ot);
}

static void ordered_push(ordered_track *ot, vt_stream_sample_buf sample) {
  ordered_trim(ot);
  while (ot->count >= VT_OUTPUTS_ORDERED_HISTORY ||
         (ot->count &&
          ot->total_bytes + sample.size > VT_OUTPUTS_ORDERED_MAX_BYTES)) {
    ordered_record evicted = ot->ring[ot->head];
    for (size_t i = 0; i < ot->sub_count; i++) {
      ordered_sub *sub = &ot->subs[i];
      if (!sub->overrun && sub->next_id <= evicted.id) {
        sub->overrun = true;
        sub->overrun_sent = false;
        sub->overrun_seq = evicted.sequence;
        sub->overrun_dropped = 1;
        sub->retry_at = 0;
        sub->delay_ns = 0;
      } else if (sub->overrun && !sub->overrun_sent) {
        sub->overrun_dropped++;
      }
    }
    ordered_pop_head(ot);
  }
  size_t idx = (ot->head + ot->count++) % VT_OUTPUTS_ORDERED_HISTORY;
  ot->ring[idx] = (ordered_record){
      .id = ot->next_id++,
      .sequence = vt_get64(sample.bytes + 24),
      .bytes = sample.bytes,
      .size = sample.size,
  };
  ot->total_bytes += sample.size;
}

static void note_retry(vt_outputs_net *n, uint64_t wake) {
  if (wake && (!n->retry_at || wake < n->retry_at)) {
    n->retry_at = wake;
  }
}

static void schedule_sub_backoff(vt_outputs_net *n, ordered_sub *sub,
                                 uint64_t now) {
  if (!sub->delay_ns) {
    sub->delay_ns = VT_OUTPUTS_ORDERED_BACKOFF_MIN_NS;
  } else if (sub->delay_ns < VT_OUTPUTS_ORDERED_BACKOFF_MAX_NS) {
    sub->delay_ns *= 2;
    if (sub->delay_ns > VT_OUTPUTS_ORDERED_BACKOFF_MAX_NS) {
      sub->delay_ns = VT_OUTPUTS_ORDERED_BACKOFF_MAX_NS;
    }
  }
  sub->retry_at = now + sub->delay_ns;
  note_retry(n, sub->retry_at);
}

static void flush_ordered_track(vt_outputs_net *n, size_t index,
                                uint64_t generation, uint64_t now) {
  ordered_track *ot = n->ordered[index];
  qlinq_stream_t *publisher = n->publishers[index];
  const vt_stream_offer *offer = &n->catalog.tracks[index];
  if (!ot || !publisher) {
    return;
  }
  size_t s = 0;
  while (s < ot->sub_count) {
    ordered_sub *sub = &ot->subs[s];
    if (sub->overrun) {
      if (sub->overrun_sent) {
        s++;
        continue;
      }
      if (sub->retry_at > now) {
        note_retry(n, sub->retry_at);
        s++;
        continue;
      }
      uint8_t sentinel[VT_SAMPLE_HEADER];
      memcpy(sentinel, "VTS1", 4);
      vt_put32(sentinel + 4, VT_SAMPLE_FLAG_OVERRUN);
      vt_put64(sentinel + 8, generation);
      vt_put64(sentinel + 16, offer->binding);
      vt_put64(sentinel + 24, sub->overrun_seq ? sub->overrun_seq : 1);
      vt_put64(sentinel + 32, sub->overrun_dropped);
      qlinq_record_t rec = {
          .data = sentinel,
          .size = sizeof(sentinel),
          .group_id = generation,
          .sequence = sub->overrun_seq ? sub->overrun_seq : 1,
          .priority = 1,
      };
      qlinq_send_result_t res =
          qlinq_stream_send_peer(publisher, sub->peer_id, &rec);
      vt_track_note_send(&n->stats[index], res);
      if (res == QLINQ_SEND_SENT || res == QLINQ_SEND_BUFFERED) {
        n->tx_bytes += rec.size;
        sub->overrun_sent = true;
        sub->retry_at = 0;
        sub->delay_ns = 0;
        s++;
      } else if (res == QLINQ_SEND_WOULD_BLOCK) {
        schedule_sub_backoff(n, sub, now);
        s++;
      } else if (res == QLINQ_SEND_NO_SUBSCRIBERS) {
        ordered_remove_sub(ot, s);
      } else if (res == QLINQ_SEND_INVALID) {
        sub->overrun_sent = true;
        s++;
      } else {
        schedule_sub_backoff(n, sub, now);
        s++;
      }
      continue;
    }
    if (sub->retry_at > now) {
      note_retry(n, sub->retry_at);
      s++;
      continue;
    }
    bool removed = false;
    while (ot->count && sub->next_id < ot->next_id) {
      uint64_t head_id = ot->ring[ot->head].id;
      if (sub->next_id < head_id) {
        sub->overrun = true;
        sub->overrun_sent = false;
        sub->overrun_seq = ot->ring[ot->head].sequence;
        sub->overrun_dropped = head_id - sub->next_id;
        sub->retry_at = 0;
        sub->delay_ns = 0;
        break;
      }
      size_t offset = (size_t)(sub->next_id - head_id);
      if (offset >= ot->count) {
        break;
      }
      ordered_record *entry =
          &ot->ring[(ot->head + offset) % VT_OUTPUTS_ORDERED_HISTORY];
      qlinq_record_t rec = {
          .data = entry->bytes,
          .size = entry->size,
          .group_id = generation,
          .sequence = entry->sequence,
          .keyframe = vt_get32(entry->bytes + 4) != 0,
          .priority = 1,
      };
      qlinq_send_result_t res =
          qlinq_stream_send_peer(publisher, sub->peer_id, &rec);
      vt_track_note_send(&n->stats[index], res);
      if (res == QLINQ_SEND_SENT || res == QLINQ_SEND_BUFFERED) {
        n->tx_bytes += rec.size;
        sub->next_id++;
        sub->retry_at = 0;
        sub->delay_ns = 0;
      } else if (res == QLINQ_SEND_WOULD_BLOCK) {
        schedule_sub_backoff(n, sub, now);
        break;
      } else if (res == QLINQ_SEND_NO_SUBSCRIBERS) {
        ordered_remove_sub(ot, s);
        removed = true;
        break;
      } else {
        sub->overrun = true;
        sub->overrun_sent = false;
        sub->overrun_seq = entry->sequence;
        sub->overrun_dropped = 1;
        schedule_sub_backoff(n, sub, now);
        break;
      }
    }
    if (!removed) {
      s++;
    }
  }
  ordered_trim(ot);
}

vt_outputs_net *vt_outputs_net_open(qlinq_endpoint_t *ep) {
  vt_outputs_net *n = calloc(1, sizeof(*n));
  if (n) {
    n->endpoint = ep;
  }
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
    n->pending[i] = (vt_stream_sample_buf){0};
    n->blocked_until[i] = 0;
  }
  n->retry_at = 0;
  /* a partially opened replacement may extend beyond the published catalog */
  for (size_t i = n->base_count; i < VT_CATALOG_TRACKS; i++) {
    if (n->publishers[i]) {
      qlinq_stream_close(n->publishers[i]);
      n->publishers[i] = NULL;
    }
    if (n->ordered[i]) {
      ordered_track_free(n->ordered[i]);
      n->ordered[i] = NULL;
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
  if (!size) {
    return false;
  }
  close_publishers(n);
  n->last_video_sequence = 0;
  memset(n->stats, 0, sizeof(n->stats));
  n->base_count = base->count;
  n->source_revision = 1;
  n->last_media_binding = VT_CATALOG_TRACKS;
  n->suspended = false;
  n->catalog = *base;
  n->size = size;
  return true;
}

/* insert or withdraw a base offer without replacing native publishers */
static bool change_media(vt_outputs_net *n, size_t at,
                         const vt_stream_offer *offer, uint64_t binding) {
  if (n->catalog.revision == UINT64_MAX) {
    return false;
  }
  vt_stream_catalog *next = malloc(sizeof(*next));
  uint8_t *encoded = malloc(sizeof(n->encoded));
  if (!next || !encoded) {
    free(next);
    free(encoded);
    return false;
  }
  *next = n->catalog;
  size_t from = offer ? at : at + 1;
  size_t to = offer ? at + 1 : at;
  size_t count = next->count - from;
  memmove(next->tracks + to, next->tracks + from,
          count * sizeof(*next->tracks));
  if (offer) {
    next->tracks[at] = *offer;
    next->tracks[at].binding = binding;
    next->count++;
  } else {
    next->tracks[--next->count] = (vt_stream_offer){0};
  }
  next->revision++;
  size_t size = vt_catalog_encode(next, encoded, sizeof(n->encoded));
  if (!size) {
    free(next);
    free(encoded);
    return false;
  }
  /* pending and blocked_until use native slots, not catalog indices */
  size_t vacant = offer ? at : next->count;
#define SHIFT_MEDIA_FIELD(field)                                               \
  memmove(n->field + to, n->field + from, count * sizeof(*n->field));          \
  memset(n->field + vacant, 0, sizeof(*n->field))
  SHIFT_MEDIA_FIELD(publishers);
  SHIFT_MEDIA_FIELD(stats);
  SHIFT_MEDIA_FIELD(ordered);
  SHIFT_MEDIA_FIELD(reported);
#undef SHIFT_MEDIA_FIELD
  n->base_count = offer ? n->base_count + 1 : n->base_count - 1;
  n->catalog = *next;
  memcpy(n->encoded, encoded, size);
  n->size = size;
  free(next);
  free(encoded);
  return true;
}

bool vt_outputs_net_add_media(vt_outputs_net *n, vt_stream_source *source,
                              const vt_stream_offer *offer) {
  if (!n || !offer || !n->catalog.revision) {
    return false;
  }
  for (size_t i = 0; i < n->base_count; i++) {
    if (!strcmp(n->catalog.tracks[i].name, offer->name)) {
      return true;
    }
  }
  if (n->catalog.count >= VT_CATALOG_TRACKS ||
      n->last_media_binding == UINT64_MAX) {
    return false;
  }
  uint64_t binding =
      source ? vt_stream_source_reserve_binding(source, n->catalog.generation,
                                                n->source_revision)
             : n->last_media_binding + 1;
  if (!binding || !change_media(n, n->base_count, offer, binding)) {
    return false;
  }
  n->last_media_binding = binding;
  return true;
}

bool vt_outputs_net_remove_media(vt_outputs_net *n,
                                 const qlinq_stream_config_t *config) {
  const vt_stream_offer *offer = vt_outputs_net_media_offer(n, config);
  return offer && change_media(n, (size_t)(offer - n->catalog.tracks), NULL, 0);
}

const vt_stream_catalog *vt_outputs_net_catalog(const vt_outputs_net *n) {
  return &n->catalog;
}

const uint8_t *vt_outputs_net_bytes(const vt_outputs_net *n, size_t *length) {
  *length = n->size;
  return n->encoded;
}

void vt_outputs_net_subscriber(vt_outputs_net *n, const qlinq_stream_t *stream,
                               uint32_t peer_id, bool joined) {
  if (!n || !stream || !peer_id) {
    return;
  }
  for (size_t i = n->base_count; i < n->catalog.count; i++) {
    if (n->publishers[i] != stream) {
      continue;
    }
    if (n->catalog.tracks[i].queue_mode != VT_STREAM_QUEUE_ORDERED) {
      return;
    }
    ordered_track *ot = ordered_track_ensure(n, i);
    if (!ot) {
      return;
    }
    for (size_t s = 0; s < ot->sub_count; s++) {
      if (ot->subs[s].peer_id == peer_id) {
        if (joined) {
          ot->subs[s] = (ordered_sub){
              .peer_id = peer_id,
              .next_id = ot->next_id,
          };
          ordered_trim(ot);
        } else {
          ordered_remove_sub(ot, s);
        }
        return;
      }
    }
    if (!joined) {
      return;
    }
    if (ot->sub_count == ot->sub_cap) {
      size_t cap = ot->sub_cap ? ot->sub_cap * 2 : 4;
      ordered_sub *grown = realloc(ot->subs, cap * sizeof(*grown));
      if (!grown) {
        return;
      }
      ot->subs = grown;
      ot->sub_cap = cap;
    }
    ot->subs[ot->sub_count++] = (ordered_sub){
        .peer_id = peer_id,
        .next_id = ot->next_id,
    };
    return;
  }
}

void vt_outputs_net_peer_left(vt_outputs_net *n, uint32_t peer_id) {
  if (!n || !peer_id) {
    return;
  }
  for (size_t i = n->base_count; i < n->catalog.count; i++) {
    ordered_track *ot = n->ordered[i];
    if (!ot) {
      continue;
    }
    for (size_t s = 0; s < ot->sub_count; s++) {
      if (ot->subs[s].peer_id == peer_id) {
        ordered_remove_sub(ot, s);
        break;
      }
    }
  }
}

void vt_outputs_net_writable(vt_outputs_net *n, const qlinq_stream_t *stream) {
  if (!n || !stream) {
    return;
  }
  for (size_t i = n->base_count; i < n->catalog.count; i++) {
    if (n->publishers[i] != stream || !n->ordered[i]) {
      continue;
    }
    ordered_track *ot = n->ordered[i];
    for (size_t s = 0; s < ot->sub_count; s++) {
      ot->subs[s].retry_at = 0;
    }
    return;
  }
}

static bool replace_publishers(vt_outputs_net *n,
                               const vt_stream_catalog *extra) {
  if (extra->count > VT_CATALOG_TRACKS - n->base_count) {
    return false;
  }
  vt_stream_catalog *next = malloc(sizeof(*next));
  if (!next) {
    return false;
  }
  *next = n->catalog;
  next->revision = n->catalog.revision + 1;
  next->count = n->base_count + extra->count;
  memcpy(next->tracks + n->base_count, extra->tracks,
         extra->count * sizeof(*extra->tracks));
  next->input_count = extra->input_count;
  if (extra->input_count) {
    memcpy(next->inputs, extra->inputs,
           extra->input_count * sizeof(*extra->inputs));
  }
  next->command_count = extra->command_count;
  if (extra->command_count) {
    memcpy(next->commands, extra->commands,
           extra->command_count * sizeof(*extra->commands));
  }
  size_t length = vt_catalog_encode(next, n->encoded, sizeof(n->encoded));
  if (!length) {
    free(next);
    return false;
  }
  /* preserve publisher handles across label changes and slot reordering */
  size_t previous[VT_CATALOG_TRACKS];
  qlinq_stream_t *keep[VT_CATALOG_TRACKS] = {0};
  ordered_track *keep_ordered[VT_CATALOG_TRACKS] = {0};
  vt_track_send_stats keep_stats[VT_CATALOG_TRACKS] = {0};
  for (size_t i = n->base_count; i < next->count; i++) {
    const vt_stream_offer *o = &next->tracks[i];
    for (size_t j = n->base_count; j < n->catalog.count; j++) {
      const vt_stream_offer *old = &n->catalog.tracks[j];
      bool same_ordered = o->queue_mode == old->queue_mode &&
                          (o->queue_mode != VT_STREAM_QUEUE_ORDERED ||
                           o->binding == old->binding);
      if (same_track(o, old) && o->delivery == old->delivery && same_ordered) {
        previous[i] = j;
        keep[i] = n->publishers[j];
        keep_ordered[i] = n->ordered[j];
        if (o->binding == old->binding) {
          keep_stats[i] = n->stats[j];
        }
        n->publishers[j] = NULL;
        n->ordered[j] = NULL;
        break;
      }
    }
  }
  close_publishers(n);
  for (size_t i = n->base_count; i < next->count; i++) {
    if (keep[i]) {
      continue;
    }
    const vt_stream_offer *o = &next->tracks[i];
    qlinq_stream_config_t cfg = {
        .name = o->name, .content_type = o->type, .delivery = o->delivery};
    if (o->type == QLINQ_CONTENT_VIDEO &&
        (o->delivery == QLINQ_DELIVERY_FIXEDRATE ||
         o->delivery == QLINQ_DELIVERY_RATELESS) &&
        n->video_repair_policy.present) {
      cfg.repair_policy = n->video_repair_policy;
    }
    n->publishers[i] = qlinq_publish(n->endpoint, &cfg);
    if (!n->publishers[i]) {
      /* Only newly opened publishers are in n. A newer declaration may
       * still need the old subscriptions and their unsent records. */
      close_publishers(n);
      for (size_t k = n->base_count; k < next->count; k++) {
        if (keep[k]) {
          n->publishers[previous[k]] = keep[k];
          n->ordered[previous[k]] = keep_ordered[k];
        }
      }
      free(next);
      return false;
    }
  }
  for (size_t i = n->base_count; i < next->count; i++) {
    if (keep[i]) {
      n->publishers[i] = keep[i];
      n->ordered[i] = keep_ordered[i];
    }
  }
  memcpy(n->stats + n->base_count, keep_stats + n->base_count,
         (next->count - n->base_count) * sizeof(*keep_stats));
  n->catalog = *next;
  n->size = length;
  free(next);
  return true;
}

static bool retain_sample(vt_outputs_net *n, size_t slot,
                          vt_stream_sample_buf sample) {
  uint64_t wake = n->blocked_until[slot];
  if (n->video_budget_ns) {
    uint64_t expires_ns = sample.captured_ns + n->video_budget_ns;
    if (expires_ns <= wake || expires_ns - wake < 1000) {
      return false;
    }
  }
  n->pending[slot] = sample;
  note_retry(n, wake);
  return true;
}

bool vt_outputs_net_update(vt_outputs_net *n, vt_stream_source *s,
                           uint64_t generation) {
  if (!n || !s || n->catalog.generation != generation) {
    return true;
  }
  vt_stream_sample_buf samples[VT_CATALOG_TRACKS];
  vt_stream_catalog *extra = malloc(sizeof(*extra));
  if (!extra) {
    return false;
  }
  bool changed = false;
  size_t count = 0;
  if (!vt_stream_source_take(s, generation, n->source_revision, &changed, extra,
                             samples, &count)) {
    free(extra);
    return true;
  }
  bool ok = true;
  if (changed) {
    n->source_revision = extra->revision;
    memset(n->reported, 0, sizeof(n->reported));
    n->suspended = !replace_publishers(n, extra);
    if (n->suspended) {
      /* withdraw extras if combined declaration exceeds limits */
      fputs("Cannot publish native stream set. Check track names and catalog "
            "limits.\n",
            stderr);
      /* if a newer declaration already won, it may retain bindings from
       * the last published catalog; never announce a withdrawal in between */
      if (vt_stream_source_retire(s, generation, extra->revision)) {
        close_publishers(n);
        n->catalog.count = n->base_count;
        n->catalog.input_count = 0;
        n->catalog.command_count = 0;
        n->source_revision = extra->revision + 1;
        n->catalog.revision++;
      }
      n->size = vt_catalog_encode(&n->catalog, n->encoded, sizeof(n->encoded));
      ok = n->size != 0;
    }
  }
  free(extra);
  n->retry_at = 0;
  for (size_t i = 0; i < count; i++) {
    size_t index = n->base_count + i;
    if (!n->suspended && index < n->catalog.count &&
        n->catalog.tracks[index].queue_mode == VT_STREAM_QUEUE_ORDERED) {
      vt_stream_sample_buf batch[VT_OUTPUTS_ORDERED_BATCH];
      size_t got = vt_stream_source_take_ordered_checked(
          s, generation, n->source_revision, n->catalog.tracks[index].binding,
          i, batch, VT_OUTPUTS_ORDERED_BATCH);
      ordered_track *ot = n->ordered[index];
      if (got) {
        if (ot && ot->sub_count) {
          /* New source work gives backed-off readers one admission retry. */
          for (size_t reader = 0; reader < ot->sub_count; reader++)
            if (!ot->subs[reader].overrun)
              ot->subs[reader].retry_at = 0;
          for (size_t k = 0; k < got; k++) {
            flush_ordered_track(n, index, generation, vt_ipc_now());
            ordered_push(ot, batch[k]);
            flush_ordered_track(n, index, generation, vt_ipc_now());
          }
        } else {
          for (size_t k = 0; k < got; k++) {
            free(batch[k].bytes);
          }
        }
      }
      if (ot) {
        flush_ordered_track(n, index, generation, vt_ipc_now());
      }
      /* A full batch may leave source records behind. Yield to transport,
       * then resume even when the app has no further wake scheduled. */
      if (got == VT_OUTPUTS_ORDERED_BATCH)
        note_retry(n, vt_ipc_now() + VT_OUTPUTS_ORDERED_BACKOFF_MIN_NS);
      free(samples[i].bytes);
      continue;
    }
    if (n->suspended || index >= n->catalog.count) {
      free(n->pending[i].bytes);
      n->pending[i] = (vt_stream_sample_buf){0};
      free(samples[i].bytes);
      continue;
    }
    if (n->pending[i].bytes) {
      if (samples[i].bytes) {
        n->stats[index].replaced++;
        free(n->pending[i].bytes);
      } else {
        samples[i] = n->pending[i];
      }
      n->pending[i] = (vt_stream_sample_buf){0};
    }
    uint8_t *bytes = samples[i].bytes;
    if (!bytes) {
      continue;
    }
    if (!n->suspended) {
      const vt_stream_offer *offer = &n->catalog.tracks[index];
      qlinq_stream_t *publisher = n->publishers[index];
      bool reliable = offer->delivery == QLINQ_DELIVERY_RELIABLE;
      qlinq_record_t rec = {.data = bytes,
                            .size = samples[i].size,
                            .group_id = generation,
                            .sequence = vt_get64(bytes + 24),
                            .keyframe = vt_get32(bytes + 4) != 0,
                            .priority = 1};
      uint64_t now = vt_ipc_now();
      bool expired = false;
      if (offer->type == QLINQ_CONTENT_VIDEO && !reliable &&
          n->video_budget_ns) {
        uint64_t expires_ns = samples[i].captured_ns + n->video_budget_ns;
        if (expires_ns <= now || expires_ns - now < 1000) {
          expired = true;
        } else {
          rec.deadline_mode = QLINQ_DEADLINE_FINITE;
          rec.deadline_budget_us = (expires_ns - now) / 1000;
        }
      }
      if (!expired && n->blocked_until[i] > now) {
        if (retain_sample(n, i, samples[i])) {
          continue;
        }
        expired = true;
      }
      /* busy receiver may skip a sample; catalog retries happen separately */
      if (expired) {
        n->stats[index].expired++;
      } else {
        qlinq_send_result_t sent =
            reliable ? qlinq_stream_send_independent(publisher, &rec)
                     : qlinq_stream_send(publisher, &rec);
        vt_track_note_send(&n->stats[index], sent);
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
          n->blocked_until[i] = vt_ipc_now() + UINT64_C(1000000);
          if (!retain_sample(n, i, samples[i])) {
            n->stats[index].expired++;
            free(bytes);
          }
          continue;
        }
        n->blocked_until[i] = 0;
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
    /* expiring the old sample must not cancel its publisher's cooldown */
    free(bytes);
  }
  return ok;
}

void vt_outputs_net_take_stats(vt_outputs_net *n, uint64_t *bytes,
                               uint64_t *frames) {
  *bytes = n ? n->tx_bytes : 0;
  *frames = n ? n->tx_frames : 0;
  if (n) {
    n->tx_bytes = n->tx_frames = 0;
  }
}
