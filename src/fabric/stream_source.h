#ifndef VULTITAP_STREAM_SOURCE_H
#define VULTITAP_STREAM_SOURCE_H

#include "fabric/discovery.h"

typedef struct vt_stream_source vt_stream_source;

enum {
  VT_STREAM_ORDERED_QUEUE = 64,
  VT_STREAM_ORDERED_MAX_BYTES = 4 * 1024 * 1024,
};

typedef enum {
  VT_STREAM_POST_OK = 0,
  VT_STREAM_POST_FULL = 1,
  VT_STREAM_POST_ERROR = 2,
} vt_stream_post_result;

typedef struct {
  void *context;
  bool (*on_declare)(void *context, uint64_t generation,
                     const vt_stream_offer *offers, size_t count);
  bool (*on_declare_catalog)(void *context, uint64_t generation,
                             const vt_stream_catalog *catalog);
  bool (*on_post)(void *context, uint64_t generation, size_t slot,
                  uint64_t sequence, uint64_t pts_ns, bool keyframe,
                  const void *data, size_t size);
  vt_stream_post_result (*on_post_ex)(void *context, uint64_t generation,
                                      size_t slot, uint64_t sequence,
                                      uint64_t pts_ns, bool keyframe,
                                      const void *data, size_t size);
} vt_stream_sink;

typedef struct {
  uint8_t *bytes;
  size_t size;
  uint64_t captured_ns;
} vt_stream_sample_buf;

/* app-side stream handoff; latest-value slots overwrite, ordered slots bound */
vt_stream_source *vt_stream_source_create(void);
void vt_stream_source_destroy(vt_stream_source *);
void vt_stream_source_set_sink(vt_stream_source *, const vt_stream_sink *);
bool vt_stream_source_declare(vt_stream_source *, uint64_t generation,
                              const vt_stream_offer *, size_t count);
bool vt_stream_source_declare_catalog(
    vt_stream_source *, uint64_t generation, const vt_stream_offer *offers,
    size_t offer_count, const vt_input_offer *inputs, size_t input_count,
    const vt_command_offer *commands, size_t command_count);
bool vt_stream_source_declare_vtc1(vt_stream_source *, uint64_t generation,
                                   const uint8_t *bytes, size_t size);
bool vt_stream_source_find_input_binding(vt_stream_source *,
                                         uint64_t generation, const char *name,
                                         uint64_t *binding_out);
vt_stream_post_result vt_stream_source_post_ex(vt_stream_source *,
                                               uint64_t generation, size_t slot,
                                               uint64_t sequence,
                                               uint64_t pts_ns, bool keyframe,
                                               const void *data, size_t size);
bool vt_stream_source_post(vt_stream_source *, uint64_t generation, size_t slot,
                           uint64_t sequence, uint64_t pts_ns, bool keyframe,
                           const void *data, size_t size);

/* drain pending declaration and latest-value samples on the host thread */
bool vt_stream_source_take(vt_stream_source *, uint64_t generation,
                           uint64_t last_revision, bool *changed,
                           vt_stream_catalog *declared,
                           vt_stream_sample_buf samples[VT_CATALOG_TRACKS],
                           size_t *count);

/* drain up to max_count queued records from an ordered slot in FIFO order */
size_t vt_stream_source_take_ordered(vt_stream_source *, uint64_t generation,
                                     size_t slot, vt_stream_sample_buf *out,
                                     size_t max_count);

/* conditional drain prevents a redeclaration from routing a batch to an old
 * publisher */
size_t vt_stream_source_take_ordered_checked(
    vt_stream_source *, uint64_t generation, uint64_t revision,
    uint64_t binding, size_t slot, vt_stream_sample_buf *out, size_t max_count);
bool vt_stream_source_retire(vt_stream_source *, uint64_t generation,
                             uint64_t revision);
#endif
