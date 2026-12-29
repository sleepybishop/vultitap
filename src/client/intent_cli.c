#define _GNU_SOURCE
#include "client/intent_cli.h"
#include "platform/base.h"
#include "platform/json.h"
#include "platform/text.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static bool parse_codecs(char *list, vt_stream_intent *intent) {
  size_t n = 0;
  char *codec;
  while ((codec = strsep(&list, "|")) != NULL) {
    if (!*codec || n == VT_INTENT_CODECS ||
        strlen(codec) >= sizeof(intent->codecs[n])) {
      return false;
    }
    for (size_t i = 0; i < n; i++) {
      if (!strcmp(codec, intent->codecs[i])) {
        return false;
      }
    }
    if (!vt_str_copy(intent->codecs[n], sizeof(intent->codecs[n]), codec)) {
      return false;
    }
    n++;
  }
  return true;
}

bool vt_cli_parse_intent(const char *spec, vt_stream_intent *out) {
  char text[1024];
  if (!spec || !out || !vt_str_copy(text, sizeof(text), spec)) {
    return false;
  }
  vt_stream_intent intent = {0};
  struct {
    const char *key;
    char *value;
    size_t capacity;
  } fields[] = {
      {"stream", intent.stream, sizeof(intent.stream)},
      {"purpose", intent.purpose, sizeof(intent.purpose)},
      {"facing", intent.facing, sizeof(intent.facing)},
      {"aggregation", intent.aggregation, sizeof(intent.aggregation)},
      {"schema", intent.schema, sizeof(intent.schema)},
  };
  bool have_type = false, have_select = false;
  char *rest = text, *value;
  while ((value = strsep(&rest, ",")) != NULL) {
    char *key = strsep(&value, "=");
    if (!value || !*value) {
      return false;
    }
    if (!strcmp(key, "type") && !have_type) {
      have_type = true;
      if (!strcmp(value, "video")) {
        intent.type = QLINQ_CONTENT_VIDEO;
      } else if (!strcmp(value, "audio")) {
        intent.type = QLINQ_CONTENT_AUDIO;
      } else if (!strcmp(value, "data")) {
        intent.type = QLINQ_CONTENT_DATA;
      } else {
        return false;
      }
    } else if (!strcmp(key, "select") && !have_select) {
      have_select = true;
      intent.all = !strcmp(value, "all");
      if (!intent.all && strcmp(value, "one")) {
        return false;
      }
    } else if (!strcmp(key, "prefer") && !intent.codecs[0][0]) {
      if (!parse_codecs(value, &intent)) {
        return false;
      }
    } else {
      size_t i = 0, count = sizeof(fields) / sizeof(fields[0]);
      while (i < count && strcmp(key, fields[i].key)) {
        i++;
      }
      if (i == count || fields[i].value[0] ||
          !vt_str_copy(fields[i].value, fields[i].capacity, value)) {
        return false;
      }
    }
  }
  if (!have_type) {
    return false;
  }
  *out = intent;
  return true;
}

bool vt_cli_parse_data_schema(const char *spec, vt_data_schema *out) {
  if (!spec || !*spec || !out) {
    return false;
  }
  vt_data_schema parsed = {0};
  const char *colon = strchr(spec, ':');
  if (!colon) {
    if (!vt_str_copy(parsed.schema, sizeof(parsed.schema), spec)) {
      return false;
    }
  } else {
    size_t slen = (size_t)(colon - spec);
    const char *codec = colon + 1;
    if (!slen || slen >= sizeof(parsed.schema) || !*codec ||
        strchr(codec, ':') ||
        !vt_str_copy(parsed.codec, sizeof(parsed.codec), codec)) {
      return false;
    }
    memcpy(parsed.schema, spec, slen);
    parsed.schema[slen] = '\0';
  }
  *out = parsed;
  return true;
}

static const char *status_name(vt_discovery_status status) {
  switch (status) {
  case VT_DISCOVERY_PENDING:
    return "pending";
  case VT_DISCOVERY_READY:
    return "ready";
  case VT_DISCOVERY_UNAVAILABLE:
    return "unavailable";
  case VT_DISCOVERY_AMBIGUOUS:
    return "ambiguous";
  default:
    return "error";
  }
}

static const char *type_name(qlinq_content_type_t type) {
  switch (type) {
  case QLINQ_CONTENT_VIDEO:
    return "video";
  case QLINQ_CONTENT_AUDIO:
    return "audio";
  case QLINQ_CONTENT_DATA:
    return "data";
  default:
    return "unknown";
  }
}

static const char *delivery_name(qlinq_delivery_t delivery) {
  switch (delivery) {
  case QLINQ_DELIVERY_DATAGRAM:
    return "datagram";
  case QLINQ_DELIVERY_RELIABLE:
    return "reliable";
  case QLINQ_DELIVERY_FIXEDRATE:
    return "fixedrate";
  case QLINQ_DELIVERY_RATELESS:
    return "rateless";
  default:
    return "unknown";
  }
}

/* encode peer-provided text as valid UTF-8 JSON */
static bool write_json_str(const char *s) { return vt_json_fputs(stdout, s); }

static bool write_json_kv(const char *key, const char *value) {
  return printf(",\"%s\":", key) >= 0 && write_json_str(value);
}

static bool write_offer_json(const vt_stream_offer *o) {
  bool ok =
      fputs("{\"name\":", stdout) != EOF && write_json_str(o->name) &&
      write_json_kv("type", type_name(o->type)) &&
      write_json_kv("delivery", delivery_name(o->delivery)) &&
      write_json_kv("stream", o->stream) &&
      printf(",\"binding\":%" PRIu64, o->binding) >= 0 &&
      write_json_kv("label", o->label) &&
      write_json_kv("purpose", o->purpose) &&
      write_json_kv("schema", o->schema) &&
      (o->queue_mode != VT_STREAM_QUEUE_ORDERED ||
       write_json_kv("queue", "ordered")) &&
      (!o->facing[0] || write_json_kv("facing", o->facing)) &&
      (!o->aggregation[0] || write_json_kv("aggregation", o->aggregation)) &&
      (!o->codec[0] || write_json_kv("codec", o->codec));
  if (ok && o->type == QLINQ_CONTENT_VIDEO) {
    ok = printf(",\"width\":%" PRIu32 ",\"height\":%" PRIu32, o->width,
                o->height) >= 0;
  }
  return ok && putchar('}') != EOF;
}

static const char *contract_name(vt_input_contract contract) {
  switch (contract) {
  case VT_INPUT_CONTRACT_LATEST:
    return "latest";
  case VT_INPUT_CONTRACT_ORDERED:
    return "ordered";
  case VT_INPUT_CONTRACT_HELD:
    return "held";
  default:
    return "unknown";
  }
}

static bool write_input_offer_json(const vt_input_offer *in) {
  bool ok = fputs("{\"name\":", stdout) != EOF && write_json_str(in->name) &&
            printf(",\"binding\":%" PRIu64, in->binding) >= 0 &&
            write_json_kv("label", in->label) &&
            write_json_kv("purpose", in->purpose) &&
            write_json_kv("schema", in->schema) &&
            write_json_kv("contract", contract_name(in->contract));
  if (ok && in->expiry_ms) {
    ok = printf(",\"expiry_ms\":%" PRIu32, in->expiry_ms) >= 0;
  }
  if (ok && in->max_bytes) {
    ok = printf(",\"max_bytes\":%" PRIu32, in->max_bytes) >= 0;
  }
  return ok && putchar('}') != EOF;
}

static bool write_command_offer_json(const vt_command_offer *cmd) {
  bool ok = fputs("{\"name\":", stdout) != EOF && write_json_str(cmd->name) &&
            printf(",\"binding\":%" PRIu64, cmd->binding) >= 0 &&
            write_json_kv("label", cmd->label) &&
            write_json_kv("req_schema", cmd->req_schema) &&
            write_json_kv("resp_schema", cmd->resp_schema);
  return ok && putchar('}') != EOF;
}

bool vt_cli_discovery(vt_discovery_status status,
                      const vt_stream_catalog *catalog,
                      const vt_stream_selection *selections, size_t count) {
  bool ok = printf("{\"v\":1,\"event\":\"catalog\",\"status\":\"%s\"",
                   status_name(status)) >= 0;
  if (ok && catalog) {
    ok = printf(",\"version\":1,\"generation\":%" PRIu64
                ",\"revision\":%" PRIu64 ",\"tracks\":[",
                catalog->generation, catalog->revision) >= 0;
    for (size_t i = 0; ok && i < catalog->count; i++) {
      if (i && putchar(',') == EOF) {
        ok = false;
        break;
      }
      ok = write_offer_json(&catalog->tracks[i]);
    }
    ok = ok && putchar(']') != EOF;
    if (ok && catalog->input_count) {
      ok = fputs(",\"inputs\":[", stdout) != EOF;
      for (size_t i = 0; ok && i < catalog->input_count; i++) {
        if (i && putchar(',') == EOF) {
          ok = false;
          break;
        }
        ok = write_input_offer_json(&catalog->inputs[i]);
      }
      ok = ok && putchar(']') != EOF;
    }
    if (ok && catalog->command_count) {
      ok = fputs(",\"commands\":[", stdout) != EOF;
      for (size_t i = 0; ok && i < catalog->command_count; i++) {
        if (i && putchar(',') == EOF) {
          ok = false;
          break;
        }
        ok = write_command_offer_json(&catalog->commands[i]);
      }
      ok = ok && putchar(']') != EOF;
    }
  }
  if (!ok || puts("}") == EOF) {
    return false;
  }
  for (size_t i = 0; i < count; i++) {
    const vt_stream_selection *selection = &selections[i];
    ok = printf("{\"v\":1,\"event\":\"selection\",\"intent\":%zu,"
                "\"status\":\"%s\"",
                i, status_name(selection->status)) >= 0;
    if (ok && catalog) {
      ok = printf(",\"generation\":%" PRIu64 ",\"revision\":%" PRIu64,
                  catalog->generation, catalog->revision) >= 0;
    }
    ok = ok && fputs(",\"tracks\":[", stdout) != EOF;
    for (size_t j = 0; ok && j < selection->count; j++) {
      size_t index = selection->tracks[j];
      if (!catalog || index >= catalog->count) {
        return false;
      }
      if (j && putchar(',') == EOF) {
        ok = false;
        break;
      }
      ok = write_json_str(catalog->tracks[index].name);
    }
    if (!ok || puts("]}") == EOF) {
      return false;
    }
  }
  return true;
}

static bool write_json_bytes(const uint8_t *data, size_t size) {
  if (putchar('"') == EOF) {
    return false;
  }
  size_t i = 0;
  while (i < size) {
    if (!data[i]) {
      if (fputs("\\u0000", stdout) == EOF) {
        return false;
      }
      i++;
      continue;
    }
    size_t consumed = 0;
    char esc[7];
    uint8_t chunk[8] = {0};
    size_t avail = size - i;
    if (avail > 4) {
      avail = 4;
    }
    size_t copy = 0;
    while (copy < avail && data[i + copy]) {
      chunk[copy] = data[i + copy];
      copy++;
    }
    size_t n = vt_json_escape_next(chunk, &consumed, esc);
    if (!n || !consumed || fwrite(esc, 1, n, stdout) != n) {
      return false;
    }
    i += consumed;
  }
  return putchar('"') != EOF;
}

bool vt_cli_record(uint64_t generation, const vt_stream_offer *offer,
                   uint64_t sequence, uint64_t pts_ns, const uint8_t *data,
                   size_t size) {
  bool ok =
      printf("{\"v\":1,\"generation\":%" PRIu64 ",\"binding\":%" PRIu64
             ",\"sequence\":%" PRIu64 ",\"pts_us\":%" PRIu64
             ",\"event\":\"record\",\"bytes\":%zu",
             generation, offer->binding, sequence, pts_ns / 1000, size) >= 0;
  if (ok && data && size) {
    ok = fputs(",\"data\":", stdout) != EOF && write_json_bytes(data, size);
  }
  return ok && write_json_kv("schema", offer->schema) &&
         write_json_kv("stream", offer->stream) &&
         write_json_kv("track", offer->name) && puts("}") != EOF;
}

bool vt_cli_stream_gap(uint64_t generation, const vt_stream_offer *offer,
                       vt_stream_gap_reason reason, uint64_t expected_sequence,
                       uint64_t received_sequence) {
  const char *name = reason == VT_STREAM_GAP_OVERRUN ? "overrun" : "sequence";
  bool ok = printf("{\"v\":1,\"generation\":%" PRIu64 ",\"binding\":%" PRIu64
                   ",\"event\":\"stream_gap\",\"reason\":\"%s\","
                   "\"expected\":%" PRIu64 ",\"received\":%" PRIu64,
                   generation, offer->binding, name, expected_sequence,
                   received_sequence) >= 0;
  return ok && write_json_kv("schema", offer->schema) &&
         write_json_kv("stream", offer->stream) &&
         write_json_kv("track", offer->name) && puts("}") != EOF;
}

bool vt_cli_frame(uint64_t generation, const vt_stream_offer *offer,
                  uint64_t sequence, const vt_video *frame, const char *app,
                  const char *image) {
  bool ok = printf("{\"v\":1,\"generation\":%" PRIu64 ",\"binding\":%" PRIu64
                   ",\"sequence\":%" PRIu64 ",\"pts_us\":%" PRIu64
                   ",\"frame\":%" PRIu64 ",\"event\":\"frame\"",
                   generation, offer->binding, sequence, frame->pts_ns / 1000,
                   frame->index) >= 0 &&
            write_json_kv("app", app) &&
            printf(",\"width\":%" PRIu32 ",\"height\":%" PRIu32, frame->width,
                   frame->height) >= 0 &&
            (!image || write_json_kv("image", image)) &&
            write_json_kv("stream", offer->stream) &&
            write_json_kv("track", offer->name) && puts("}") != EOF;
  return ok;
}
