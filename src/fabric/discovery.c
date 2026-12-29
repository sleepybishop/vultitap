#include "fabric/discovery.h"
#include "platform/text.h"

#include <stdlib.h>
#include <string.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define TERMINATED(s) (memchr((s), 0, sizeof(s)) != NULL)

enum {
  CATALOG_HEADER_SIZE = 28,
  CATALOG_VERSION = 1,
  CATALOG_FLAG_EXTENSIONS = 1u << 0,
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
  ITAG_NAME = 1,
  ITAG_BINDING = 2,
  ITAG_LABEL = 3,
  ITAG_PURPOSE = 4,
  ITAG_SCHEMA = 5,
  ITAG_CONTRACT = 6,
  ITAG_EXPIRY_MS = 7,
  ITAG_MAX_BYTES = 8,
  CTAG_NAME = 1,
  CTAG_BINDING = 2,
  CTAG_LABEL = 3,
  CTAG_REQ_SCHEMA = 4,
  CTAG_RESP_SCHEMA = 5,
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
  return vt_utf8_text_valid((const uint8_t *)s, len);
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

static bool valid_input_contract(vt_input_contract contract) {
  return contract == VT_INPUT_CONTRACT_LATEST ||
         contract == VT_INPUT_CONTRACT_ORDERED ||
         contract == VT_INPUT_CONTRACT_HELD;
}

static bool valid_input_offer(const vt_input_offer *in) {
  if (!valid_input_contract(in->contract) || !in->binding ||
      !valid_string(in->name, sizeof(in->name), true) ||
      !valid_string(in->label, sizeof(in->label), true) ||
      !valid_string(in->purpose, sizeof(in->purpose), true) ||
      !valid_string(in->schema, sizeof(in->schema), true) ||
      reserved_name(in->name) || in->max_bytes > VT_INPUT_DATA_MAX) {
    return false;
  }
  if (in->contract == VT_INPUT_CONTRACT_HELD) {
    return in->expiry_ms > 0 && in->expiry_ms <= VT_INPUT_EXPIRY_MAX_MS;
  }
  return in->expiry_ms == 0;
}

static bool valid_command_offer(const vt_command_offer *cmd) {
  return cmd->binding != 0 &&
         valid_string(cmd->name, sizeof(cmd->name), true) &&
         valid_string(cmd->label, sizeof(cmd->label), true) &&
         valid_string(cmd->req_schema, sizeof(cmd->req_schema), true) &&
         valid_string(cmd->resp_schema, sizeof(cmd->resp_schema), true) &&
         !reserved_name(cmd->name);
}

/* one source may have several formats, but its identity must agree across
 * every encoding; transport names are unique within a content type; bindings
 * are unique across outputs, inputs and commands */
static bool binding_used_before(const vt_stream_catalog *c, uint64_t binding,
                                size_t track_limit, size_t input_limit,
                                size_t command_limit) {
  for (size_t j = 0; j < track_limit; ++j) {
    if (c->tracks[j].binding == binding) {
      return true;
    }
  }
  for (size_t j = 0; j < input_limit; ++j) {
    if (c->inputs[j].binding == binding) {
      return true;
    }
  }
  for (size_t j = 0; j < command_limit; ++j) {
    if (c->commands[j].binding == binding) {
      return true;
    }
  }
  return false;
}

static bool valid_catalog(const vt_stream_catalog *c) {
  if (!c || c->count > VT_CATALOG_TRACKS ||
      c->input_count > VT_CATALOG_INPUTS ||
      c->command_count > VT_CATALOG_COMMANDS ||
      ((c->count || c->input_count || c->command_count) && !c->generation) ||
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
  for (size_t i = 0; i < c->input_count; ++i) {
    const vt_input_offer *a = &c->inputs[i];
    if (!valid_input_offer(a) ||
        binding_used_before(c, a->binding, c->count, i, 0)) {
      return false;
    }
    for (size_t j = 0; j < i; ++j) {
      if (!strcmp(a->name, c->inputs[j].name)) {
        return false;
      }
    }
  }
  for (size_t i = 0; i < c->command_count; ++i) {
    const vt_command_offer *a = &c->commands[i];
    if (!valid_command_offer(a) ||
        binding_used_before(c, a->binding, c->count, c->input_count, i)) {
      return false;
    }
    for (size_t j = 0; j < i; ++j) {
      if (!strcmp(a->name, c->commands[j].name)) {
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

static bool encode_input_offer(writer *w, const vt_input_offer *in) {
  if (w->cap - w->len < 2) {
    return false;
  }
  size_t len_pos = w->len;
  w->len += 2;
  size_t body_start = w->len;
  if (!write_str_tlv(w, ITAG_NAME, in->name) ||
      !write_u64_tlv(w, ITAG_BINDING, in->binding) ||
      !write_str_tlv(w, ITAG_LABEL, in->label) ||
      !write_str_tlv(w, ITAG_PURPOSE, in->purpose) ||
      !write_str_tlv(w, ITAG_SCHEMA, in->schema) ||
      !write_u8_tlv(w, ITAG_CONTRACT, (uint8_t)in->contract)) {
    return false;
  }
  if (in->expiry_ms && !write_u32_tlv(w, ITAG_EXPIRY_MS, in->expiry_ms)) {
    return false;
  }
  if (in->max_bytes && !write_u32_tlv(w, ITAG_MAX_BYTES, in->max_bytes)) {
    return false;
  }
  size_t body_len = w->len - body_start;
  if (body_len > UINT16_MAX) {
    return false;
  }
  put16(w->buf + len_pos, (uint16_t)body_len);
  return true;
}

static bool encode_command_offer(writer *w, const vt_command_offer *cmd) {
  if (w->cap - w->len < 2) {
    return false;
  }
  size_t len_pos = w->len;
  w->len += 2;
  size_t body_start = w->len;
  if (!write_str_tlv(w, CTAG_NAME, cmd->name) ||
      !write_u64_tlv(w, CTAG_BINDING, cmd->binding) ||
      !write_str_tlv(w, CTAG_LABEL, cmd->label) ||
      !write_str_tlv(w, CTAG_REQ_SCHEMA, cmd->req_schema) ||
      !write_str_tlv(w, CTAG_RESP_SCHEMA, cmd->resp_schema)) {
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
  bool has_ext = c->input_count > 0 || c->command_count > 0;
  memcpy(bytes, "VTC1", 4);
  put16(bytes + 4, CATALOG_VERSION);
  put16(bytes + 6, has_ext ? CATALOG_FLAG_EXTENSIONS : 0);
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
  if (has_ext) {
    if (w.cap - w.len < 4) {
      return 0;
    }
    put16(w.buf + w.len, (uint16_t)c->input_count);
    put16(w.buf + w.len + 2, (uint16_t)c->command_count);
    w.len += 4;
    for (size_t i = 0; i < c->input_count; ++i) {
      if (!encode_input_offer(&w, &c->inputs[i])) {
        return 0;
      }
    }
    for (size_t i = 0; i < c->command_count; ++i) {
      if (!encode_command_offer(&w, &c->commands[i])) {
        return 0;
      }
    }
  }
  return w.len;
}

static bool copy_str(const uint8_t *val, size_t len, char *dst, size_t cap) {
  if (!len || len >= cap || !vt_utf8_text_valid(val, len)) {
    return false;
  }
  memcpy(dst, val, len);
  dst[len] = '\0';
  return true;
}

/* advance one TLV entry and track duplicate tags in tracked_mask */
static bool tlv_next(const uint8_t *buf, size_t len, size_t *pos,
                     uint32_t tracked_mask, uint32_t *seen, uint8_t *tag,
                     const uint8_t **val, uint16_t *vlen) {
  if (len - *pos < TLV_HEADER_SIZE) {
    return false;
  }
  uint8_t t = buf[*pos];
  uint16_t vl = get16(buf + *pos + 1);
  *pos += TLV_HEADER_SIZE;
  if (len - *pos < vl || t == 0) {
    return false;
  }
  if (t < 32 && (tracked_mask & (UINT32_C(1) << t))) {
    uint32_t bit = UINT32_C(1) << t;
    if (*seen & bit) {
      return false;
    }
    *seen |= bit;
  }
  *tag = t;
  *val = buf + *pos;
  *vlen = vl;
  *pos += vl;
  return true;
}

static bool read_len_slice(const uint8_t *bytes, size_t size, size_t *pos,
                           const uint8_t **slice, size_t *slice_len) {
  if (size - *pos < 2) {
    return false;
  }
  size_t n = get16(bytes + *pos);
  *pos += 2;
  if (size - *pos < n) {
    return false;
  }
  *slice = bytes + *pos;
  *slice_len = n;
  *pos += n;
  return true;
}

static bool decode_offer(const uint8_t *buf, size_t len, vt_stream_offer *o) {
  const uint32_t tracked = ((UINT32_C(1) << (TAG_HEIGHT + 1)) - 2u) |
                           (UINT32_C(1) << TAG_QUEUE_MODE);
  uint32_t seen = 0;
  size_t pos = 0;
  while (pos < len) {
    uint8_t tag = 0;
    const uint8_t *val = NULL;
    uint16_t vlen = 0;
    if (!tlv_next(buf, len, &pos, tracked, &seen, &tag, &val, &vlen)) {
      return false;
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

static bool decode_input_offer(const uint8_t *buf, size_t len,
                               vt_input_offer *in) {
  const uint32_t tracked = (UINT32_C(1) << (ITAG_MAX_BYTES + 1)) - 2u;
  uint32_t seen = 0;
  size_t pos = 0;
  while (pos < len) {
    uint8_t tag = 0;
    const uint8_t *val = NULL;
    uint16_t vlen = 0;
    if (!tlv_next(buf, len, &pos, tracked, &seen, &tag, &val, &vlen)) {
      return false;
    }
    switch (tag) {
    case ITAG_NAME:
      if (!copy_str(val, vlen, in->name, sizeof(in->name))) {
        return false;
      }
      break;
    case ITAG_BINDING:
      if (vlen != 8) {
        return false;
      }
      in->binding = get64(val);
      break;
    case ITAG_LABEL:
      if (!copy_str(val, vlen, in->label, sizeof(in->label))) {
        return false;
      }
      break;
    case ITAG_PURPOSE:
      if (!copy_str(val, vlen, in->purpose, sizeof(in->purpose))) {
        return false;
      }
      break;
    case ITAG_SCHEMA:
      if (!copy_str(val, vlen, in->schema, sizeof(in->schema))) {
        return false;
      }
      break;
    case ITAG_CONTRACT:
      if (vlen != 1) {
        return false;
      }
      in->contract = (vt_input_contract)val[0];
      break;
    case ITAG_EXPIRY_MS:
      if (vlen != 4) {
        return false;
      }
      in->expiry_ms = get32(val);
      if (!in->expiry_ms) {
        return false;
      }
      break;
    case ITAG_MAX_BYTES:
      if (vlen != 4) {
        return false;
      }
      in->max_bytes = get32(val);
      if (!in->max_bytes) {
        return false;
      }
      break;
    default:
      /* ignore unknown optional TLV tags for forward compatibility */
      break;
    }
  }
  const uint32_t required =
      (UINT32_C(1) << ITAG_NAME) | (UINT32_C(1) << ITAG_BINDING) |
      (UINT32_C(1) << ITAG_LABEL) | (UINT32_C(1) << ITAG_PURPOSE) |
      (UINT32_C(1) << ITAG_SCHEMA) | (UINT32_C(1) << ITAG_CONTRACT);
  return (seen & required) == required;
}

static bool decode_command_offer(const uint8_t *buf, size_t len,
                                 vt_command_offer *cmd) {
  const uint32_t tracked = (UINT32_C(1) << (CTAG_RESP_SCHEMA + 1)) - 2u;
  uint32_t seen = 0;
  size_t pos = 0;
  while (pos < len) {
    uint8_t tag = 0;
    const uint8_t *val = NULL;
    uint16_t vlen = 0;
    if (!tlv_next(buf, len, &pos, tracked, &seen, &tag, &val, &vlen)) {
      return false;
    }
    switch (tag) {
    case CTAG_NAME:
      if (!copy_str(val, vlen, cmd->name, sizeof(cmd->name))) {
        return false;
      }
      break;
    case CTAG_BINDING:
      if (vlen != 8) {
        return false;
      }
      cmd->binding = get64(val);
      break;
    case CTAG_LABEL:
      if (!copy_str(val, vlen, cmd->label, sizeof(cmd->label))) {
        return false;
      }
      break;
    case CTAG_REQ_SCHEMA:
      if (!copy_str(val, vlen, cmd->req_schema, sizeof(cmd->req_schema))) {
        return false;
      }
      break;
    case CTAG_RESP_SCHEMA:
      if (!copy_str(val, vlen, cmd->resp_schema, sizeof(cmd->resp_schema))) {
        return false;
      }
      break;
    default:
      /* ignore unknown optional TLV tags for forward compatibility */
      break;
    }
  }
  const uint32_t required =
      (UINT32_C(1) << CTAG_NAME) | (UINT32_C(1) << CTAG_BINDING) |
      (UINT32_C(1) << CTAG_LABEL) | (UINT32_C(1) << CTAG_REQ_SCHEMA) |
      (UINT32_C(1) << CTAG_RESP_SCHEMA);
  return (seen & required) == required;
}

bool vt_catalog_decode(const uint8_t *bytes, size_t size,
                       vt_stream_catalog *out) {
  if (!bytes || size < CATALOG_HEADER_SIZE || size > VT_CATALOG_BYTES || !out) {
    return false;
  }
  uint16_t flags = get16(bytes + 6);
  if (memcmp(bytes, "VTC1", 4) != 0 || get16(bytes + 4) != CATALOG_VERSION ||
      (flags & ~CATALOG_FLAG_EXTENSIONS) != 0 || get16(bytes + 26) != 0) {
    return false;
  }
  uint64_t generation = get64(bytes + 8);
  uint64_t revision = get64(bytes + 16);
  size_t count = get16(bytes + 24);
  if (!revision || count > VT_CATALOG_TRACKS) {
    return false;
  }
  vt_stream_catalog *candidate = calloc(1, sizeof(*candidate));
  if (!candidate) {
    return false;
  }
  candidate->generation = generation;
  candidate->revision = revision;
  candidate->count = count;
  size_t pos = CATALOG_HEADER_SIZE;
  bool ok = true;
  for (size_t i = 0; ok && i < count; ++i) {
    const uint8_t *slice = NULL;
    size_t slice_len = 0;
    ok = read_len_slice(bytes, size, &pos, &slice, &slice_len) &&
         decode_offer(slice, slice_len, &candidate->tracks[i]);
  }
  if (ok && (flags & CATALOG_FLAG_EXTENSIONS) != 0) {
    if (size - pos < 4) {
      ok = false;
    } else {
      size_t input_count = get16(bytes + pos);
      size_t command_count = get16(bytes + pos + 2);
      pos += 4;
      if ((!input_count && !command_count) || input_count > VT_CATALOG_INPUTS ||
          command_count > VT_CATALOG_COMMANDS) {
        ok = false;
      } else {
        candidate->input_count = input_count;
        candidate->command_count = command_count;
        for (size_t i = 0; ok && i < input_count; ++i) {
          const uint8_t *slice = NULL;
          size_t slice_len = 0;
          ok = read_len_slice(bytes, size, &pos, &slice, &slice_len) &&
               decode_input_offer(slice, slice_len, &candidate->inputs[i]);
        }
        for (size_t i = 0; ok && i < command_count; ++i) {
          const uint8_t *slice = NULL;
          size_t slice_len = 0;
          ok = read_len_slice(bytes, size, &pos, &slice, &slice_len) &&
               decode_command_offer(slice, slice_len, &candidate->commands[i]);
        }
      }
    }
  }
  if (!ok || pos != size || !valid_catalog(candidate)) {
    free(candidate);
    return false;
  }
  *out = *candidate;
  free(candidate);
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

bool vt_input_offer_same_binding(const vt_input_offer *a,
                                 const vt_input_offer *b) {
  return a->contract == b->contract && a->expiry_ms == b->expiry_ms &&
         a->max_bytes == b->max_bytes && !strcmp(a->name, b->name) &&
         !strcmp(a->purpose, b->purpose) && !strcmp(a->schema, b->schema);
}

bool vt_command_offer_same_binding(const vt_command_offer *a,
                                   const vt_command_offer *b) {
  return !strcmp(a->name, b->name) && !strcmp(a->req_schema, b->req_schema) &&
         !strcmp(a->resp_schema, b->resp_schema);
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
