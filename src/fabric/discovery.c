#include "fabric/discovery.h"

#include <string.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define TERMINATED(s) (memchr((s), 0, sizeof(s)) != NULL)

enum {
  CATALOG_HEADER_SIZE = 28,
  CATALOG_VERSION = 1,
  TLV_HEADER_SIZE = 3,
  TAG_NAME = 1,
  TAG_TYPE = 2,
  TAG_DELIVERY = 3,
  TAG_STREAM = 4,
  TAG_BINDING = 5,
  TAG_LABEL = 6,
  TAG_PURPOSE = 7,
  TAG_SCHEMA = 8,
  TAG_FACING = 9,
  TAG_AGGREGATION = 10,
  TAG_CODEC = 11,
  TAG_WIDTH = 12,
  TAG_HEIGHT = 13,
  TAG_QUEUE_MODE = 16,
};

static void put16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v >> 8);
  p[1] = (uint8_t)v;
}

static void put32(uint8_t *p, uint32_t v) {
  put16(p, (uint16_t)(v >> 16));
  put16(p + 2, (uint16_t)v);
}

static void put64(uint8_t *p, uint64_t v) {
  put32(p, (uint32_t)(v >> 32));
  put32(p + 4, (uint32_t)v);
}

static uint16_t get16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static uint32_t get32(const uint8_t *p) {
  return (uint32_t)get16(p) << 16 | get16(p + 2);
}

static uint64_t get64(const uint8_t *p) {
  return (uint64_t)get32(p) << 32 | get32(p + 4);
}

static bool valid_utf8(const uint8_t *s, size_t n) {
  size_t i = 0;
  while (i < n) {
    uint8_t b = s[i];
    if (b == 0) {
      return false;
    }
    if (b < 0x80) {
      i++;
    } else if (b >= 0xc2 && b <= 0xdf) {
      if (i + 1 >= n || (s[i + 1] & 0xc0) != 0x80) {
        return false;
      }
      i += 2;
    } else if (b >= 0xe0 && b <= 0xef) {
      if (i + 2 >= n || (s[i + 1] & 0xc0) != 0x80 ||
          (s[i + 2] & 0xc0) != 0x80) {
        return false;
      }
      uint32_t cp = ((uint32_t)(b & 0x0f) << 12) |
                    ((uint32_t)(s[i + 1] & 0x3f) << 6) | (s[i + 2] & 0x3f);
      if (cp < 0x800 || (cp >= 0xd800 && cp <= 0xdfff)) {
        return false;
      }
      i += 3;
    } else if (b >= 0xf0 && b <= 0xf4) {
      if (i + 3 >= n || (s[i + 1] & 0xc0) != 0x80 ||
          (s[i + 2] & 0xc0) != 0x80 || (s[i + 3] & 0xc0) != 0x80) {
        return false;
      }
      uint32_t cp = ((uint32_t)(b & 0x07) << 18) |
                    ((uint32_t)(s[i + 1] & 0x3f) << 12) |
                    ((uint32_t)(s[i + 2] & 0x3f) << 6) | (s[i + 3] & 0x3f);
      if (cp < 0x10000 || cp > 0x10ffff) {
        return false;
      }
      i += 4;
    } else {
      return false;
    }
  }
  return true;
}

static bool valid_type(qlinq_content_type_t type) {
  return type == QLINQ_CONTENT_VIDEO || type == QLINQ_CONTENT_AUDIO ||
         type == QLINQ_CONTENT_DATA;
}

static bool valid_delivery(qlinq_delivery_t delivery) {
  return delivery == QLINQ_DELIVERY_DATAGRAM ||
         delivery == QLINQ_DELIVERY_RELIABLE ||
         delivery == QLINQ_DELIVERY_FIXEDRATE ||
         delivery == QLINQ_DELIVERY_RATELESS;
}

static bool reserved_name(const char *name) {
  static const char *const reserved[] = {
      "session/state",  "session/request",  "input/state",
      "input/events",   "vultitap/catalog", "admin/request",
      "admin/response", "transfer/control", "transfer/data",
  };
  for (size_t i = 0; i < COUNT(reserved); ++i) {
    if (!strcmp(name, reserved[i])) {
      return true;
    }
  }
  return false;
}

static bool valid_string(const char *s, size_t cap, bool required) {
  const char *nul = memchr(s, 0, cap);
  if (!nul) {
    return false;
  }
  size_t len = (size_t)(nul - s);
  if (!len) {
    return !required;
  }
  return valid_utf8((const uint8_t *)s, len);
}

static bool valid_queue_mode(vt_stream_queue_mode mode) {
  return mode == VT_STREAM_QUEUE_LATEST || mode == VT_STREAM_QUEUE_ORDERED;
}

static bool valid_offer(const vt_stream_offer *o) {
  if (!valid_type(o->type) || !valid_delivery(o->delivery) ||
      !valid_queue_mode(o->queue_mode) || !o->binding ||
      !valid_string(o->name, sizeof(o->name), true) ||
      !valid_string(o->stream, sizeof(o->stream), true) ||
      !valid_string(o->label, sizeof(o->label), true) ||
      !valid_string(o->purpose, sizeof(o->purpose), true) ||
      !valid_string(o->schema, sizeof(o->schema), true) ||
      !valid_string(o->facing, sizeof(o->facing), false) ||
      !valid_string(o->aggregation, sizeof(o->aggregation), false) ||
      !valid_string(o->codec, sizeof(o->codec),
                    o->type != QLINQ_CONTENT_DATA) ||
      reserved_name(o->name)) {
    return false;
  }
  if (o->queue_mode == VT_STREAM_QUEUE_ORDERED &&
      (o->type != QLINQ_CONTENT_DATA ||
       o->delivery != QLINQ_DELIVERY_RELIABLE)) {
    return false;
  }
  return o->type == QLINQ_CONTENT_VIDEO ? o->width && o->height
                                        : !o->width && !o->height;
}

/* one source may have several formats, but its identity must agree across
 * every encoding; transport names are unique within a content type */
static bool valid_catalog(const vt_stream_catalog *c) {
  if (!c || c->count > VT_CATALOG_TRACKS || (c->count && !c->generation) ||
      !c->revision) {
    return false;
  }
  for (size_t i = 0; i < c->count; ++i) {
    const vt_stream_offer *a = &c->tracks[i];
    if (!valid_offer(a)) {
      return false;
    }
    for (size_t j = 0; j < i; ++j) {
      const vt_stream_offer *b = &c->tracks[j];
      if (a->binding == b->binding ||
          (a->type == b->type && !strcmp(a->name, b->name))) {
        return false;
      }
      if (!strcmp(a->stream, b->stream) &&
          (a->type != b->type || strcmp(a->purpose, b->purpose) ||
           strcmp(a->label, b->label) || strcmp(a->facing, b->facing) ||
           strcmp(a->aggregation, b->aggregation))) {
        return false;
      }
    }
  }
  return true;
}

typedef struct {
  uint8_t *buf;
  size_t len, cap;
} writer;

static bool write_tlv(writer *w, uint8_t tag, const void *val, size_t len) {
  if (len > UINT16_MAX || w->cap - w->len < TLV_HEADER_SIZE + len) {
    return false;
  }
  w->buf[w->len] = tag;
  put16(w->buf + w->len + 1, (uint16_t)len);
  if (len) {
    memcpy(w->buf + w->len + TLV_HEADER_SIZE, val, len);
  }
  w->len += TLV_HEADER_SIZE + len;
  return true;
}

static bool write_str_tlv(writer *w, uint8_t tag, const char *s) {
  size_t len = strlen(s);
  return !len || write_tlv(w, tag, s, len);
}

static bool write_u8_tlv(writer *w, uint8_t tag, uint8_t v) {
  return write_tlv(w, tag, &v, 1);
}

static bool write_u32_tlv(writer *w, uint8_t tag, uint32_t v) {
  uint8_t tmp[4];
  put32(tmp, v);
  return write_tlv(w, tag, tmp, sizeof(tmp));
}

static bool write_u64_tlv(writer *w, uint8_t tag, uint64_t v) {
  uint8_t tmp[8];
  put64(tmp, v);
  return write_tlv(w, tag, tmp, sizeof(tmp));
}

static bool encode_offer(writer *w, const vt_stream_offer *o) {
  if (w->cap - w->len < 2) {
    return false;
  }
  size_t len_pos = w->len;
  w->len += 2;
  size_t body_start = w->len;
  if (!write_str_tlv(w, TAG_NAME, o->name) ||
      !write_u8_tlv(w, TAG_TYPE, (uint8_t)o->type) ||
      !write_u8_tlv(w, TAG_DELIVERY, (uint8_t)o->delivery) ||
      !write_str_tlv(w, TAG_STREAM, o->stream) ||
      !write_u64_tlv(w, TAG_BINDING, o->binding) ||
      !write_str_tlv(w, TAG_LABEL, o->label) ||
      !write_str_tlv(w, TAG_PURPOSE, o->purpose) ||
      !write_str_tlv(w, TAG_SCHEMA, o->schema) ||
      !write_str_tlv(w, TAG_FACING, o->facing) ||
      !write_str_tlv(w, TAG_AGGREGATION, o->aggregation) ||
      !write_str_tlv(w, TAG_CODEC, o->codec)) {
    return false;
  }
  if (o->type == QLINQ_CONTENT_VIDEO &&
      (!write_u32_tlv(w, TAG_WIDTH, o->width) ||
       !write_u32_tlv(w, TAG_HEIGHT, o->height))) {
    return false;
  }
  if (o->queue_mode == VT_STREAM_QUEUE_ORDERED &&
      !write_u8_tlv(w, TAG_QUEUE_MODE, (uint8_t)o->queue_mode)) {
    return false;
  }
  size_t body_len = w->len - body_start;
  if (body_len > UINT16_MAX) {
    return false;
  }
  put16(w->buf + len_pos, (uint16_t)body_len);
  return true;
}

size_t vt_catalog_encode(const vt_stream_catalog *c, uint8_t *bytes,
                         size_t capacity) {
  if (!bytes || !capacity || !valid_catalog(c)) {
    return 0;
  }
  if (capacity > VT_CATALOG_BYTES) {
    capacity = VT_CATALOG_BYTES;
  }
  if (capacity < CATALOG_HEADER_SIZE) {
    return 0;
  }
  memcpy(bytes, "VTC1", 4);
  put16(bytes + 4, CATALOG_VERSION);
  put16(bytes + 6, 0);
  put64(bytes + 8, c->generation);
  put64(bytes + 16, c->revision);
  put16(bytes + 24, (uint16_t)c->count);
  put16(bytes + 26, 0);
  writer w = {.buf = bytes, .len = CATALOG_HEADER_SIZE, .cap = capacity};
  for (size_t i = 0; i < c->count; ++i) {
    if (!encode_offer(&w, &c->tracks[i])) {
      return 0;
    }
  }
  return w.len;
}

static bool copy_str(const uint8_t *val, size_t len, char *dst, size_t cap) {
  if (!len || len >= cap || !valid_utf8(val, len)) {
    return false;
  }
  memcpy(dst, val, len);
  dst[len] = '\0';
  return true;
}

static bool decode_offer(const uint8_t *buf, size_t len, vt_stream_offer *o) {
  uint32_t seen = 0;
  size_t pos = 0;
  while (pos < len) {
    if (len - pos < TLV_HEADER_SIZE) {
      return false;
    }
    uint8_t tag = buf[pos];
    uint16_t vlen = get16(buf + pos + 1);
    pos += TLV_HEADER_SIZE;
    if (len - pos < vlen) {
      return false;
    }
    const uint8_t *val = buf + pos;
    pos += vlen;
    if (tag == 0) {
      return false;
    }
    if (tag <= TAG_HEIGHT || tag == TAG_QUEUE_MODE) {
      uint32_t bit = UINT32_C(1) << tag;
      if (seen & bit) {
        return false;
      }
      seen |= bit;
    }
    switch (tag) {
    case TAG_NAME:
      if (!copy_str(val, vlen, o->name, sizeof(o->name))) {
        return false;
      }
      break;
    case TAG_TYPE:
      if (vlen != 1) {
        return false;
      }
      o->type = (qlinq_content_type_t)val[0];
      break;
    case TAG_DELIVERY:
      if (vlen != 1) {
        return false;
      }
      o->delivery = (qlinq_delivery_t)val[0];
      break;
    case TAG_STREAM:
      if (!copy_str(val, vlen, o->stream, sizeof(o->stream))) {
        return false;
      }
      break;
    case TAG_BINDING:
      if (vlen != 8) {
        return false;
      }
      o->binding = get64(val);
      break;
    case TAG_LABEL:
      if (!copy_str(val, vlen, o->label, sizeof(o->label))) {
        return false;
      }
      break;
    case TAG_PURPOSE:
      if (!copy_str(val, vlen, o->purpose, sizeof(o->purpose))) {
        return false;
      }
      break;
    case TAG_SCHEMA:
      if (!copy_str(val, vlen, o->schema, sizeof(o->schema))) {
        return false;
      }
      break;
    case TAG_FACING:
      if (!copy_str(val, vlen, o->facing, sizeof(o->facing))) {
        return false;
      }
      break;
    case TAG_AGGREGATION:
      if (!copy_str(val, vlen, o->aggregation, sizeof(o->aggregation))) {
        return false;
      }
      break;
    case TAG_CODEC:
      if (!copy_str(val, vlen, o->codec, sizeof(o->codec))) {
        return false;
      }
      break;
    case TAG_WIDTH:
      if (vlen != 4) {
        return false;
      }
      o->width = get32(val);
      break;
    case TAG_HEIGHT:
      if (vlen != 4) {
        return false;
      }
      o->height = get32(val);
      break;
    case TAG_QUEUE_MODE:
      if (vlen != 1 || val[0] != VT_STREAM_QUEUE_ORDERED) {
        return false;
      }
      o->queue_mode = (vt_stream_queue_mode)val[0];
      break;
    default:
      /* ignore unknown optional TLV tags for forward compatibility */
      break;
    }
  }
  const uint32_t required =
      (UINT32_C(1) << TAG_NAME) | (UINT32_C(1) << TAG_TYPE) |
      (UINT32_C(1) << TAG_DELIVERY) | (UINT32_C(1) << TAG_STREAM) |
      (UINT32_C(1) << TAG_BINDING) | (UINT32_C(1) << TAG_LABEL) |
      (UINT32_C(1) << TAG_PURPOSE) | (UINT32_C(1) << TAG_SCHEMA);
  if ((seen & required) != required) {
    return false;
  }
  bool have_dim =
      (seen & ((UINT32_C(1) << TAG_WIDTH) | (UINT32_C(1) << TAG_HEIGHT))) != 0;
  if (o->type != QLINQ_CONTENT_VIDEO && have_dim) {
    return false;
  }
  return true;
}

bool vt_catalog_decode(const uint8_t *bytes, size_t size,
                       vt_stream_catalog *out) {
  if (!bytes || size < CATALOG_HEADER_SIZE || size > VT_CATALOG_BYTES || !out) {
    return false;
  }
  if (memcmp(bytes, "VTC1", 4) != 0 || get16(bytes + 4) != CATALOG_VERSION ||
      get16(bytes + 6) != 0 || get16(bytes + 26) != 0) {
    return false;
  }
  uint64_t generation = get64(bytes + 8);
  uint64_t revision = get64(bytes + 16);
  size_t count = get16(bytes + 24);
  if (!revision || count > VT_CATALOG_TRACKS) {
    return false;
  }
  vt_stream_catalog candidate = {
      .generation = generation, .revision = revision, .count = count};
  size_t pos = CATALOG_HEADER_SIZE;
  for (size_t i = 0; i < count; ++i) {
    if (size - pos < 2) {
      return false;
    }
    size_t track_len = get16(bytes + pos);
    pos += 2;
    if (size - pos < track_len ||
        !decode_offer(bytes + pos, track_len, &candidate.tracks[i])) {
      return false;
    }
    pos += track_len;
  }
  if (pos != size || !valid_catalog(&candidate)) {
    return false;
  }
  *out = candidate;
  return true;
}

bool vt_offer_same_binding(const vt_stream_offer *a, const vt_stream_offer *b) {
  return a->type == b->type && !strcmp(a->name, b->name) &&
         a->delivery == b->delivery && a->queue_mode == b->queue_mode &&
         a->width == b->width && a->height == b->height &&
         !strcmp(a->stream, b->stream) && !strcmp(a->purpose, b->purpose) &&
         !strcmp(a->schema, b->schema) && !strcmp(a->codec, b->codec) &&
         !strcmp(a->facing, b->facing) &&
         !strcmp(a->aggregation, b->aggregation);
}

bool vt_intent_valid(const vt_stream_intent *intent) {
  if (!intent || !valid_type(intent->type) || !TERMINATED(intent->stream) ||
      !TERMINATED(intent->purpose) || !TERMINATED(intent->schema) ||
      !TERMINATED(intent->facing) || !TERMINATED(intent->aggregation)) {
    return false;
  }
  for (size_t i = 0; i < VT_INTENT_CODECS; ++i) {
    if (!TERMINATED(intent->codecs[i]) ||
        (i && intent->codecs[i][0] && !intent->codecs[i - 1][0])) {
      return false;
    }
  }
  return true;
}

static bool matches(const vt_stream_offer *o, const vt_stream_intent *want) {
  return o->type == want->type &&
         (!want->stream[0] || !strcmp(o->stream, want->stream)) &&
         (!want->purpose[0] || !strcmp(o->purpose, want->purpose)) &&
         (!want->facing[0] || !strcmp(o->facing, want->facing)) &&
         (!want->aggregation[0] ||
          !strcmp(o->aggregation, want->aggregation)) &&
         (!want->schema[0] || !strcmp(o->schema, want->schema));
}

static size_t rank_codec(const vt_stream_intent *want, const char *codec) {
  if (!want->codecs[0][0]) {
    return 0;
  }
  for (size_t i = 0; i < VT_INTENT_CODECS && want->codecs[i][0]; ++i) {
    if (!strcmp(codec, want->codecs[i])) {
      return i;
    }
  }
  return VT_INTENT_CODECS;
}

vt_stream_selection vt_resolve_intent(const vt_stream_catalog *catalog,
                                      const vt_stream_intent *want,
                                      const bool *eligible,
                                      const bool *current) {
  if (!vt_intent_valid(want) || !valid_catalog(catalog)) {
    return (vt_stream_selection){.status = VT_DISCOVERY_ERROR};
  }
  vt_stream_selection result = {.status = VT_DISCOVERY_UNAVAILABLE};
  for (size_t i = 0; i < catalog->count; ++i) {
    const vt_stream_offer *o = &catalog->tracks[i];
    if ((eligible && !eligible[i]) || !matches(o, want)) {
      continue;
    }
    size_t rank = rank_codec(want, o->codec);
    /* stable order keeps camera grid positions independent of catalog order */
    size_t pos = 0;
    while (pos < result.count &&
           strcmp(catalog->tracks[result.tracks[pos]].stream, o->stream) < 0) {
      ++pos;
    }
    if (pos < result.count &&
        !strcmp(catalog->tracks[result.tracks[pos]].stream, o->stream)) {
      size_t selected = result.tracks[pos];
      const vt_stream_offer *old = &catalog->tracks[selected];
      size_t old_rank = rank_codec(want, old->codec);
      bool prefer = current && current[i] != current[selected]
                        ? current[i]
                        : strcmp(o->name, old->name) < 0;
      if (rank < old_rank || (rank == old_rank && prefer)) {
        result.tracks[pos] = i;
      }
      continue;
    }
    if (!want->all && result.count) {
      return (vt_stream_selection){.status = VT_DISCOVERY_AMBIGUOUS};
    }
    memmove(&result.tracks[pos + 1], &result.tracks[pos],
            (result.count - pos) * sizeof(result.tracks[0]));
    result.tracks[pos] = i;
    result.count++;
    result.status = VT_DISCOVERY_READY;
  }
  return result;
}

bool vt_stream_sample_decode(const qlinq_record_t *record, uint64_t generation,
                             uint64_t binding, vt_stream_sample *out) {
  const uint8_t *p = record ? record->data : NULL;
  if (!p || !out || record->size < VT_SAMPLE_HEADER ||
      record->size > QLINQ_MAX_FEC_OBJECT_BYTES || memcmp(p, "VTS1", 4) ||
      get64(p + 8) != generation || get64(p + 16) != binding ||
      !get64(p + 24)) {
    return false;
  }
  uint32_t flags = get32(p + 4);
  if (flags == VT_SAMPLE_FLAG_OVERRUN) {
    if (record->size != VT_SAMPLE_HEADER) {
      return false;
    }
    *out = (vt_stream_sample){
        .sequence = get64(p + 24), .pts_ns = get64(p + 32), .overrun = true};
    return true;
  }
  if ((flags & ~VT_SAMPLE_FLAG_KEYFRAME) != 0 ||
      record->size == VT_SAMPLE_HEADER) {
    return false;
  }
  *out = (vt_stream_sample){.sequence = get64(p + 24),
                            .pts_ns = get64(p + 32),
                            .keyframe = (flags & VT_SAMPLE_FLAG_KEYFRAME) != 0,
                            .data = p + VT_SAMPLE_HEADER,
                            .size = record->size - VT_SAMPLE_HEADER};
  return true;
}
