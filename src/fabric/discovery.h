#ifndef VULTITAP_DISCOVERY_H
#define VULTITAP_DISCOVERY_H

#include "apps/app.h"
#include "fabric/grant.h"
#include "qlinq.h"

enum {
  VT_CATALOG_BYTES = 16384,
  VT_CATALOG_TRACKS = 64,
  VT_CATALOG_COMMANDS = 32,
  VT_INTENT_CODECS = 8,
  VT_MAX_INTENTS = 8
};

typedef enum {
  VT_STREAM_QUEUE_LATEST = 0,
  VT_STREAM_QUEUE_ORDERED = 1,
} vt_stream_queue_mode;

typedef struct {
  char name[64], stream[64], label[128];
  char purpose[64], facing[32], aggregation[32], schema[64], codec[32];
  qlinq_content_type_t type;
  qlinq_delivery_t delivery;
  vt_stream_queue_mode queue_mode;
  uint64_t binding;
  uint32_t width, height;
} vt_stream_offer;

typedef struct {
  char name[64], label[128], req_schema[64], resp_schema[64];
  uint64_t binding;
} vt_command_offer;

typedef struct {
  uint64_t generation, revision;
  size_t count;
  vt_stream_offer tracks[VT_CATALOG_TRACKS];
  size_t input_count;
  vt_input_offer inputs[VT_CATALOG_INPUTS];
  size_t command_count;
  vt_command_offer commands[VT_CATALOG_COMMANDS];
} vt_stream_catalog;

/* binary TLV catalog record; returns zero on error */
size_t vt_catalog_encode(const vt_stream_catalog *, uint8_t *, size_t capacity);
bool vt_catalog_decode(const uint8_t *, size_t, vt_stream_catalog *);

/* VTS1 sample bound to a track in the current catalog */
enum {
  VT_SAMPLE_HEADER = 40,
  VT_SAMPLE_FLAG_KEYFRAME = 1u << 0,
  VT_SAMPLE_FLAG_OVERRUN = 1u << 1,
};
typedef struct {
  uint64_t sequence, pts_ns;
  bool keyframe;
  bool overrun;
  const uint8_t *data;
  size_t size;
} vt_stream_sample;

bool vt_stream_sample_decode(const qlinq_record_t *, uint64_t generation,
                             uint64_t binding, vt_stream_sample *);

/* match every nonempty field; codecs ranks compatible encodings best first */
typedef struct {
  bool all;
  qlinq_content_type_t type;
  char stream[64], purpose[64], facing[32], aggregation[32], schema[64];
  char codecs[VT_INTENT_CODECS][32];
} vt_stream_intent;

typedef enum {
  VT_DISCOVERY_PENDING,
  VT_DISCOVERY_READY,
  VT_DISCOVERY_UNAVAILABLE,
  VT_DISCOVERY_AMBIGUOUS,
  VT_DISCOVERY_ERROR
} vt_discovery_status;

typedef struct {
  vt_discovery_status status;
  size_t count;
  size_t tracks[VT_CATALOG_TRACKS]; /* indices in current snapshot */
} vt_stream_selection;

bool vt_intent_valid(const vt_stream_intent *);
bool vt_offer_same_binding(const vt_stream_offer *, const vt_stream_offer *);
bool vt_input_offer_same_binding(const vt_input_offer *,
                                 const vt_input_offer *);
bool vt_command_offer_same_binding(const vt_command_offer *,
                                   const vt_command_offer *);

/* eligible[] filters local capabilities, current[] breaks ties */
vt_stream_selection vt_resolve_intent(const vt_stream_catalog *,
                                      const vt_stream_intent *,
                                      const bool *eligible,
                                      const bool *current);
#endif
