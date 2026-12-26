#include "fabric/outputs.h"
#include "fabric/qlinq_session.h"

#include "ipc/wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct vt_outputs_net {
  qlinq_endpoint_t *endpoint;
  qlinq_stream_t *publishers[VT_CATALOG_TRACKS];
  vt_stream_sample_buf pending[VT_CATALOG_TRACKS];
  uint64_t retry_at;
  uint64_t blocked_until[VT_CATALOG_TRACKS];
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

static bool same_track(const vt_stream_offer *a, const vt_stream_offer *b) {
  return a->type == b->type && !strcmp(a->name, b->name);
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
  if (!size) {
    return false;
  }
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
  if (extra->count > VT_CATALOG_TRACKS - n->base_count) {
    return false;
  }
  vt_stream_catalog next = n->catalog;
  next.revision = extra->revision;
  next.count = n->base_count + extra->count;
  memcpy(next.tracks + n->base_count, extra->tracks,
         extra->count * sizeof(*extra->tracks));
  size_t length = vt_catalog_encode(&next, n->encoded, sizeof(n->encoded));
  if (!length) {
    return false;
  }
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
    if (n->publishers[i]) {
      continue;
    }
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
    if (!n->publishers[i]) {
      return false;
    }
  }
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
  if (!n->retry_at || wake < n->retry_at) {
    n->retry_at = wake;
  }
  return true;
}

bool vt_outputs_net_update(vt_outputs_net *n, vt_stream_source *s,
                           uint64_t generation) {
  if (!n || !s || n->catalog.generation != generation) {
    return true;
  }
  vt_stream_sample_buf samples[VT_CATALOG_TRACKS];
  vt_stream_catalog extra;
  bool changed = false;
  size_t count = 0;
  if (!vt_stream_source_take(s, generation, n->catalog.revision, &changed,
                             &extra, samples, &count)) {
    return true;
  }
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
      n->pending[i] = (vt_stream_sample_buf){0};
    }
    uint8_t *bytes = samples[i].bytes;
    if (!bytes) {
      continue;
    }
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
          n->blocked_until[i] = vt_ipc_now() + UINT64_C(1000000);
          if (!retain_sample(n, i, samples[i])) {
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
