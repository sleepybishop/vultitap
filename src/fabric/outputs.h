#ifndef VULTITAP_OUTPUTS_H
#define VULTITAP_OUTPUTS_H

#include "fabric/stream_source.h"

typedef struct vt_outputs_net vt_outputs_net;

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
bool vt_outputs_net_update(vt_outputs_net *, vt_stream_source *,
                           uint64_t generation);
void vt_outputs_net_subscriber(vt_outputs_net *, const qlinq_stream_t *stream,
                               uint32_t peer_id, bool joined);
void vt_outputs_net_peer_left(vt_outputs_net *, uint32_t peer_id);
void vt_outputs_net_writable(vt_outputs_net *, const qlinq_stream_t *stream);
const vt_stream_catalog *vt_outputs_net_catalog(const vt_outputs_net *);
const uint8_t *vt_outputs_net_bytes(const vt_outputs_net *, size_t *length);

#endif
