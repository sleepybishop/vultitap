#ifndef VULTITAP_OUTPUTS_H
#define VULTITAP_OUTPUTS_H

#include "fabric/stream_source.h"

typedef struct vt_outputs_net vt_outputs_net;

/* send results count attempts, including retries; expiry and replacement
 * count locally discarded records, even if no send was attempted */
typedef struct {
  uint64_t sent, partial, blocked, failed, no_subscribers;
  uint64_t expired, replaced;
} vt_track_send_stats;

/* borrowed on the host thread until the next publish; track counters use
 * the same index as the current catalog, including its base A/V offers */
typedef struct {
  const vt_stream_catalog *catalog;
  const vt_track_send_stats *tracks;
} vt_stream_send_view;

vt_stream_send_view vt_outputs_net_send_view(const vt_outputs_net *);
vt_track_send_stats *vt_outputs_net_media_stats(vt_outputs_net *,
                                                const qlinq_stream_config_t *);
uint64_t vt_outputs_net_media_binding(const vt_outputs_net *,
                                      const qlinq_stream_config_t *);
const vt_stream_offer *
vt_outputs_net_media_offer(const vt_outputs_net *,
                           const qlinq_stream_config_t *);
bool vt_outputs_net_declared_slot(const vt_outputs_net *, uint64_t binding,
                                  size_t *slot);
qlinq_stream_t *vt_outputs_net_binding_publisher(const vt_outputs_net *,
                                                 uint64_t binding);
void vt_track_note_send(vt_track_send_stats *, qlinq_send_result_t);

/* host network thread only; base catalog describes legacy A/V */
vt_outputs_net *vt_outputs_net_open(qlinq_endpoint_t *);
void vt_outputs_net_set_video_policy(vt_outputs_net *,
                                     const qlinq_repair_policy_t *,
                                     uint64_t budget_ns);
void vt_outputs_net_take_stats(vt_outputs_net *, uint64_t *bytes,
                               uint64_t *frames);
uint64_t vt_outputs_net_retry_at(const vt_outputs_net *);
void vt_outputs_net_close(vt_outputs_net *);
void vt_outputs_net_clear(vt_outputs_net *);
bool vt_outputs_net_reset(vt_outputs_net *, const vt_stream_catalog *base);
bool vt_outputs_net_add_media(vt_outputs_net *, vt_stream_source *,
                              const vt_stream_offer *);
bool vt_outputs_net_remove_media(vt_outputs_net *,
                                 const qlinq_stream_config_t *);
bool vt_outputs_net_update(vt_outputs_net *, vt_stream_source *,
                           uint64_t generation);
void vt_outputs_net_subscriber(vt_outputs_net *, const qlinq_stream_t *stream,
                               uint32_t peer_id, bool joined);
void vt_outputs_net_peer_left(vt_outputs_net *, uint32_t peer_id);
void vt_outputs_net_writable(vt_outputs_net *, const qlinq_stream_t *stream);
const vt_stream_catalog *vt_outputs_net_catalog(const vt_outputs_net *);
const uint8_t *vt_outputs_net_bytes(const vt_outputs_net *, size_t *length);

#endif
