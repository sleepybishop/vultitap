#ifndef VULTITAP_OUTPUTS_H
#define VULTITAP_OUTPUTS_H

#include "fabric/discovery.h"

typedef struct vt_stream_source vt_stream_source;
typedef struct vt_outputs_net vt_outputs_net;

/* native output extension v1; host owns one source per app; latest sample
 * wins on each slot, including when the network is busy */
vt_stream_source *vt_stream_source_create(void);
void vt_stream_source_destroy(vt_stream_source *);
bool vt_stream_source_declare(vt_stream_source *, uint64_t generation,
                              const vt_stream_offer *, size_t count);
bool vt_stream_source_post(vt_stream_source *, uint64_t generation, size_t slot,
                           uint64_t sequence, uint64_t pts_ns, bool keyframe,
                           const void *data, size_t size);

enum { VT_SAMPLE_HEADER = 40 };
typedef struct {
  uint64_t sequence, pts_ns;
  bool keyframe;
  const uint8_t *data;
  size_t size;
} vt_stream_sample;

bool vt_stream_sample_decode(const qlinq_record_t *, uint64_t generation,
                             uint64_t binding, vt_stream_sample *);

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
const vt_stream_catalog *vt_outputs_net_catalog(const vt_outputs_net *);
const uint8_t *vt_outputs_net_bytes(const vt_outputs_net *, size_t *length);

#endif
