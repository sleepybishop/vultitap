#define _GNU_SOURCE
#include "client/intent_cli.h"
#include "platform/base.h"
#include "platform/mp_json.h"
#include "platform/text.h"

#include <ctype.h>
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

static int hex_nibble(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return 10 + (c - 'a');
  }
  if (c >= 'A' && c <= 'F') {
    return 10 + (c - 'A');
  }
  return -1;
}

bool vt_cli_parse_input_data(const char *spec, char name_out[64],
                             uint8_t *bytes_out, size_t bytes_cap,
                             size_t *len_out) {
  if (!spec || !name_out || !bytes_out || !bytes_cap || !len_out) {
    return false;
  }
  const char *eq = strchr(spec, '=');
  if (!eq || eq == spec || (size_t)(eq - spec) >= 64) {
    return false;
  }
  const char *hex = eq + 1;
  size_t hlen = strlen(hex);
  if (!hlen || (hlen & 1u) != 0 || hlen / 2 > bytes_cap) {
    return false;
  }
  for (size_t i = 0; i < hlen / 2; i++) {
    int hi = hex_nibble(hex[i * 2]);
    int lo = hex_nibble(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) {
      return false;
    }
    bytes_out[i] = (uint8_t)((hi << 4) | lo);
  }
  size_t nlen = (size_t)(eq - spec);
  memcpy(name_out, spec, nlen);
  name_out[nlen] = '\0';
  *len_out = hlen / 2;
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

static cmsgpack *build_offer(const vt_stream_offer *o) {
  cmsgpack *m = cmsgpack_create_map();
  if (!m) {
    return NULL;
  }
  vt_mp_add_str(m, "name", o->name);
  vt_mp_add_str(m, "type", type_name(o->type));
  vt_mp_add_str(m, "delivery", delivery_name(o->delivery));
  vt_mp_add_str(m, "stream", o->stream);
  vt_mp_add_u64(m, "binding", o->binding);
  vt_mp_add_str(m, "label", o->label);
  vt_mp_add_str(m, "purpose", o->purpose);
  vt_mp_add_str(m, "schema", o->schema);
  if (o->queue_mode == VT_STREAM_QUEUE_ORDERED) {
    vt_mp_add_str(m, "queue", "ordered");
  }
  if (o->facing[0]) {
    vt_mp_add_str(m, "facing", o->facing);
  }
  if (o->aggregation[0]) {
    vt_mp_add_str(m, "aggregation", o->aggregation);
  }
  if (o->codec[0]) {
    vt_mp_add_str(m, "codec", o->codec);
  }
  if (o->type == QLINQ_CONTENT_VIDEO) {
    vt_mp_add_u64(m, "width", o->width);
    vt_mp_add_u64(m, "height", o->height);
  }
  if (o->type == QLINQ_CONTENT_AUDIO) {
    if (o->sample_rate) {
      vt_mp_add_u64(m, "sample_rate", o->sample_rate);
    }
    if (o->channels) {
      vt_mp_add_u64(m, "channels", o->channels);
    }
  }
  return m;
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

static cmsgpack *build_input_offer(const vt_input_offer *in) {
  cmsgpack *m = cmsgpack_create_map();
  if (!m) {
    return NULL;
  }
  vt_mp_add_str(m, "name", in->name);
  vt_mp_add_u64(m, "binding", in->binding);
  vt_mp_add_str(m, "label", in->label);
  vt_mp_add_str(m, "purpose", in->purpose);
  vt_mp_add_str(m, "schema", in->schema);
  vt_mp_add_str(m, "contract", contract_name(in->contract));
  if (in->expiry_ms) {
    vt_mp_add_u64(m, "expiry_ms", in->expiry_ms);
  }
  if (in->max_bytes) {
    vt_mp_add_u64(m, "max_bytes", in->max_bytes);
  }
  return m;
}

static cmsgpack *build_command_offer(const vt_command_offer *cmd) {
  cmsgpack *m = cmsgpack_create_map();
  if (!m) {
    return NULL;
  }
  vt_mp_add_str(m, "name", cmd->name);
  vt_mp_add_u64(m, "binding", cmd->binding);
  vt_mp_add_str(m, "label", cmd->label);
  vt_mp_add_str(m, "req_schema", cmd->req_schema);
  vt_mp_add_str(m, "resp_schema", cmd->resp_schema);
  return m;
}

bool vt_cli_discovery(vt_discovery_status status,
                      const vt_stream_catalog *catalog,
                      const vt_stream_selection *selections, size_t count) {
  cmsgpack_arena_t *arena = cmsgpack_arena_create(4096);
  if (!arena) {
    return false;
  }
  cmsgpack_use_arena(arena);
  cmsgpack *root = cmsgpack_create_map();
  bool ok = root != NULL;
  if (ok) {
    vt_mp_add_u64(root, "v", 1);
    vt_mp_add_str(root, "event", "catalog");
    vt_mp_add_str(root, "status", status_name(status));
    if (catalog) {
      vt_mp_add_u64(root, "version", 1);
      vt_mp_add_u64(root, "generation", catalog->generation);
      vt_mp_add_u64(root, "revision", catalog->revision);
      cmsgpack *tracks = vt_mp_add_array(root, "tracks");
      for (size_t i = 0; tracks && i < catalog->count; i++) {
        cmsgpack *entry = build_offer(&catalog->tracks[i]);
        if (!entry || !cmsgpack_add_item_to_array(tracks, entry)) {
          ok = false;
          break;
        }
      }
      if (ok && catalog->input_count) {
        cmsgpack *inputs = vt_mp_add_array(root, "inputs");
        for (size_t i = 0; inputs && i < catalog->input_count; i++) {
          cmsgpack *entry = build_input_offer(&catalog->inputs[i]);
          if (!entry || !cmsgpack_add_item_to_array(inputs, entry)) {
            ok = false;
            break;
          }
        }
      }
      if (ok && catalog->command_count) {
        cmsgpack *cmds = vt_mp_add_array(root, "commands");
        for (size_t i = 0; cmds && i < catalog->command_count; i++) {
          cmsgpack *entry = build_command_offer(&catalog->commands[i]);
          if (!entry || !cmsgpack_add_item_to_array(cmds, entry)) {
            ok = false;
            break;
          }
        }
      }
    }
    if (ok) {
      ok = vt_mp_print_json_line(stdout, root);
    }
  }
  for (size_t i = 0; ok && i < count; i++) {
    const vt_stream_selection *selection = &selections[i];
    cmsgpack *sel = cmsgpack_create_map();
    if (!sel) {
      ok = false;
      break;
    }
    vt_mp_add_u64(sel, "v", 1);
    vt_mp_add_str(sel, "event", "selection");
    vt_mp_add_u64(sel, "intent", i);
    vt_mp_add_str(sel, "status", status_name(selection->status));
    if (catalog) {
      vt_mp_add_u64(sel, "generation", catalog->generation);
      vt_mp_add_u64(sel, "revision", catalog->revision);
    }
    cmsgpack *tracks = vt_mp_add_array(sel, "tracks");
    for (size_t j = 0; tracks && j < selection->count; j++) {
      size_t index = selection->tracks[j];
      if (!catalog || index >= catalog->count ||
          !cmsgpack_add_item_to_array(
              tracks, cmsgpack_create_string(catalog->tracks[index].name))) {
        ok = false;
        break;
      }
    }
    if (ok) {
      ok = vt_mp_print_json_line(stdout, sel);
    }
  }
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(arena);
  return ok;
}

bool vt_cli_record(uint64_t generation, const vt_stream_offer *offer,
                   uint64_t sequence, uint64_t pts_ns, const uint8_t *data,
                   size_t size) {
  cmsgpack_arena_t *arena = cmsgpack_arena_create(2048);
  if (!arena) {
    return false;
  }
  cmsgpack_use_arena(arena);
  cmsgpack *m = cmsgpack_create_map();
  bool ok = m != NULL;
  if (ok) {
    vt_mp_add_u64(m, "v", 1);
    vt_mp_add_u64(m, "generation", generation);
    vt_mp_add_u64(m, "binding", offer->binding);
    vt_mp_add_u64(m, "sequence", sequence);
    vt_mp_add_u64(m, "pts_us", pts_ns / 1000);
    vt_mp_add_str(m, "event", "record");
    vt_mp_add_u64(m, "bytes", size);
    if (data && size) {
      vt_mp_add_str_len(m, "data", data, size);
    }
    vt_mp_add_str(m, "schema", offer->schema);
    vt_mp_add_str(m, "stream", offer->stream);
    vt_mp_add_str(m, "track", offer->name);
    ok = vt_mp_print_json_line(stdout, m);
  }
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(arena);
  return ok;
}

bool vt_cli_stream_gap(uint64_t generation, const vt_stream_offer *offer,
                       vt_stream_gap_reason reason, uint64_t expected_sequence,
                       uint64_t received_sequence) {
  cmsgpack_arena_t *arena = cmsgpack_arena_create(1024);
  if (!arena) {
    return false;
  }
  cmsgpack_use_arena(arena);
  cmsgpack *m = cmsgpack_create_map();
  bool ok = m != NULL;
  if (ok) {
    vt_mp_add_u64(m, "v", 1);
    vt_mp_add_u64(m, "generation", generation);
    vt_mp_add_u64(m, "binding", offer->binding);
    vt_mp_add_str(m, "event", "stream_gap");
    vt_mp_add_str(m, "reason",
                  reason == VT_STREAM_GAP_OVERRUN ? "overrun" : "sequence");
    vt_mp_add_u64(m, "expected", expected_sequence);
    vt_mp_add_u64(m, "received", received_sequence);
    vt_mp_add_str(m, "schema", offer->schema);
    vt_mp_add_str(m, "stream", offer->stream);
    vt_mp_add_str(m, "track", offer->name);
    ok = vt_mp_print_json_line(stdout, m);
  }
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(arena);
  return ok;
}

bool vt_cli_frame(uint64_t generation, const vt_stream_offer *offer,
                  uint64_t sequence, const vt_video *frame, const char *app,
                  const char *image) {
  cmsgpack_arena_t *arena = cmsgpack_arena_create(1024);
  if (!arena) {
    return false;
  }
  cmsgpack_use_arena(arena);
  cmsgpack *m = cmsgpack_create_map();
  bool ok = m != NULL;
  if (ok) {
    vt_mp_add_u64(m, "v", 1);
    vt_mp_add_u64(m, "generation", generation);
    vt_mp_add_u64(m, "binding", offer->binding);
    vt_mp_add_u64(m, "sequence", sequence);
    vt_mp_add_u64(m, "pts_us", frame->pts_ns / 1000);
    vt_mp_add_u64(m, "frame", frame->index);
    vt_mp_add_str(m, "event", "frame");
    vt_mp_add_str(m, "app", app);
    vt_mp_add_u64(m, "width", frame->width);
    vt_mp_add_u64(m, "height", frame->height);
    if (image) {
      vt_mp_add_str(m, "image", image);
    }
    vt_mp_add_str(m, "stream", offer->stream);
    vt_mp_add_str(m, "track", offer->name);
    ok = vt_mp_print_json_line(stdout, m);
  }
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(arena);
  return ok;
}

bool vt_cli_message_reply(uint64_t generation, uint64_t request_id, bool ok,
                          const uint8_t *reply, size_t size) {
  cmsgpack_arena_t *arena = cmsgpack_arena_create(2048);
  if (!arena) {
    return false;
  }
  cmsgpack_use_arena(arena);
  cmsgpack *m = cmsgpack_create_map();
  bool wrote = m != NULL;
  if (wrote) {
    vt_mp_add_u64(m, "v", 1);
    vt_mp_add_u64(m, "generation", generation);
    vt_mp_add_u64(m, "request_id", request_id);
    vt_mp_add_str(m, "event", "message_reply");
    vt_mp_add_bool(m, "ok", ok);
    vt_mp_add_u64(m, "bytes", size);
    if (reply && size) {
      vt_mp_add_str_len(m, "reply", reply, size);
    }
    wrote = vt_mp_print_json_line(stdout, m);
  }
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(arena);
  return wrote;
}

static const char *grant_status_name(vt_input_grant_status status) {
  switch (status) {
  case VT_INPUT_GRANT_GRANTED:
    return "granted";
  case VT_INPUT_GRANT_RELEASED:
    return "released";
  case VT_INPUT_GRANT_REJECTED:
    return "rejected";
  case VT_INPUT_GRANT_REVOKED:
    return "revoked";
  default:
    return "unknown";
  }
}

bool vt_cli_input_grant(uint64_t generation, uint64_t request_id,
                        vt_input_grant_status status,
                        const vt_binding_grant *grant) {
  cmsgpack_arena_t *arena = cmsgpack_arena_create(512);
  if (!arena) {
    return false;
  }
  cmsgpack_use_arena(arena);
  cmsgpack *m = cmsgpack_create_map();
  bool ok = m != NULL;
  if (ok) {
    vt_mp_add_u64(m, "v", 1);
    vt_mp_add_u64(m, "generation", generation);
    vt_mp_add_u64(m, "request_id", request_id);
    vt_mp_add_str(m, "event", "input_grant");
    vt_mp_add_str(m, "status", grant_status_name(status));
    vt_mp_add_u64(m, "binding", grant ? grant->binding : 0);
    vt_mp_add_u64(m, "lease", grant ? grant->lease : 0);
    ok = vt_mp_print_json_line(stdout, m);
  }
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(arena);
  return ok;
}
