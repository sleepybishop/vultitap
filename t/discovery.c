#include "fabric/discovery.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);          \
      exit(EXIT_FAILURE);                                                      \
    }                                                                          \
  } while (0)

static const vt_stream_catalog camera_catalog = {
    .generation = 42,
    .revision = 8,
    .count = 4,
    .tracks =
        {
            {.name = "cam/1/avc",
             .type = QLINQ_CONTENT_VIDEO,
             .delivery = QLINQ_DELIVERY_FIXEDRATE,
             .stream = "camera/front",
             .binding = 6,
             .label = "Forward camera",
             .purpose = "camera",
             .facing = "front",
             .schema = "video-v1",
             .codec = "h264",
             .width = 640,
             .height = 360},
            {.name = "cam/2/avc",
             .type = QLINQ_CONTENT_VIDEO,
             .delivery = QLINQ_DELIVERY_FIXEDRATE,
             .stream = "camera/aft",
             .binding = 7,
             .label = "Aft camera",
             .purpose = "camera",
             .facing = "aft",
             .schema = "video-v1",
             .codec = "h264",
             .width = 640,
             .height = 360},
            {.name = "cam/2/raw",
             .type = QLINQ_CONTENT_VIDEO,
             .delivery = QLINQ_DELIVERY_FIXEDRATE,
             .stream = "camera/aft",
             .binding = 8,
             .label = "Aft camera",
             .purpose = "camera",
             .facing = "aft",
             .schema = "video-v1",
             .codec = "rgb565",
             .width = 640,
             .height = 360},
            {.name = "sensors/summary",
             .type = QLINQ_CONTENT_DATA,
             .delivery = QLINQ_DELIVERY_DATAGRAM,
             .stream = "telemetry/samples",
             .binding = 9,
             .label = "Aggregated telemetry",
             .purpose = "telemetry",
             .aggregation = "combined",
             .schema = "samples-v1"},
        },
};

static void test_selection(void) {
  vt_stream_intent rear = {.type = QLINQ_CONTENT_VIDEO,
                           .purpose = "camera",
                           .facing = "aft",
                           .schema = "video-v1",
                           .codecs = {"h264", "rgb565"}};
  vt_stream_intent grid = {.all = true,
                           .type = QLINQ_CONTENT_VIDEO,
                           .purpose = "camera",
                           .schema = "video-v1"};
  vt_stream_intent logger = {.all = true,
                             .type = QLINQ_CONTENT_DATA,
                             .purpose = "telemetry",
                             .aggregation = "combined",
                             .schema = "samples-v1"};
  uint8_t bytes[VT_CATALOG_BYTES];
  size_t n = vt_catalog_encode(&camera_catalog, bytes, sizeof(bytes));
  CHECK(n > 0);
  vt_stream_catalog c;
  CHECK(vt_catalog_decode(bytes, n, &c));
  CHECK(c.generation == 42 && c.revision == 8 && c.count == 4);
  CHECK(c.tracks[1].binding == 7 && c.tracks[1].width == 640 &&
        c.tracks[1].height == 360 && !strcmp(c.tracks[1].label, "Aft camera"));
  vt_stream_selection s = vt_resolve_intent(&c, &logger, NULL, NULL);
  CHECK(s.status == VT_DISCOVERY_READY && s.count == 1 && s.tracks[0] == 3);
  CHECK(c.tracks[3].delivery == QLINQ_DELIVERY_DATAGRAM);
  c.tracks[3].aggregation[0] = 0;
  CHECK(vt_resolve_intent(&c, &logger, NULL, NULL).status ==
        VT_DISCOVERY_UNAVAILABLE);

  /* keep existing binding on ties, but prefer higher-ranked codec */
  bool current[] = {false, false, true, false};
  s = vt_resolve_intent(&c, &grid, NULL, current);
  CHECK(s.status == VT_DISCOVERY_READY && s.count == 2 && s.tracks[0] == 2 &&
        s.tracks[1] == 0);
  s = vt_resolve_intent(&c, &rear, NULL, current);
  CHECK(s.status == VT_DISCOVERY_READY && s.count == 1 && s.tracks[0] == 1);
  bool eligible[] = {true, false, true, true};
  s = vt_resolve_intent(&c, &rear, eligible, NULL);
  CHECK(s.status == VT_DISCOVERY_READY && s.count == 1 && s.tracks[0] == 2);
  rear.codecs[1][0] = 0;
  /* preferences rank compatible encodings without hiding other fallbacks */
  s = vt_resolve_intent(&c, &rear, eligible, NULL);
  CHECK(s.status == VT_DISCOVERY_READY && s.count == 1 && s.tracks[0] == 2);

  grid.all = false;
  s = vt_resolve_intent(&c, &grid, NULL, NULL);
  CHECK(s.status == VT_DISCOVERY_AMBIGUOUS && !s.count);
  strcpy(grid.stream, "camera/aft");
  c.tracks[2] = camera_catalog.tracks[1];
  c.tracks[1] = camera_catalog.tracks[2];
  s = vt_resolve_intent(&c, &grid, NULL, NULL);
  CHECK(s.status == VT_DISCOVERY_READY && s.count == 1 && s.tracks[0] == 2);
  c.count = 1;
  CHECK(vt_resolve_intent(&c, &rear, NULL, NULL).status ==
        VT_DISCOVERY_UNAVAILABLE);
  c.tracks[1] = camera_catalog.tracks[1];
  c.count = 2;
  strcpy(c.tracks[1].name, "new/rear");
  c.tracks[1].binding = 10;
  s = vt_resolve_intent(&c, &rear, NULL, NULL);
  CHECK(s.status == VT_DISCOVERY_READY && s.count == 1 && s.tracks[0] == 1);
  strcpy(c.tracks[1].schema, "video-v2");
  CHECK(vt_resolve_intent(&c, &rear, NULL, NULL).status ==
        VT_DISCOVERY_UNAVAILABLE);
  strcpy(c.tracks[1].schema, "video-v1");
  c.tracks[1].facing[0] = 0;
  CHECK(vt_resolve_intent(&c, &rear, NULL, NULL).status ==
        VT_DISCOVERY_UNAVAILABLE);
}

static void put16_be(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v >> 8);
  p[1] = (uint8_t)v;
}

static size_t append_tlv(uint8_t *buf, size_t len, uint8_t tag, const void *val,
                         uint16_t vlen) {
  buf[len] = tag;
  put16_be(buf + len + 1, vlen);
  if (vlen) {
    memcpy(buf + len + 3, val, vlen);
  }
  return len + 3 + vlen;
}

static void test_tlv(void) {
  vt_stream_catalog single = {
      .generation = 3,
      .revision = 1,
      .count = 1,
      .tracks = {{.name = "s",
                  .stream = "app",
                  .label = "A\"B",
                  .purpose = "stats",
                  .schema = "x",
                  .type = QLINQ_CONTENT_DATA,
                  .delivery = QLINQ_DELIVERY_RELIABLE,
                  .binding = 1}},
  };
  uint8_t base[VT_CATALOG_BYTES + 16];
  size_t base_len = vt_catalog_encode(&single, base, VT_CATALOG_BYTES);
  CHECK(base_len > 28);

  /* invalid decode leaves output untouched */
  vt_stream_catalog c = camera_catalog;
  uint8_t bad[VT_CATALOG_BYTES + 16];

  /* truncated header and truncated body */
  CHECK(!vt_catalog_decode(base, 0, &c));
  CHECK(!vt_catalog_decode(base, 27, &c));
  CHECK(!vt_catalog_decode(base, base_len - 1, &c));
  CHECK(c.generation == 42 && c.revision == 8 && c.count == 4);

  /* trailing byte after valid catalog */
  memcpy(bad, base, base_len);
  bad[base_len] = 0;
  CHECK(!vt_catalog_decode(bad, base_len + 1, &c));

  /* bad magic, version, flags, reserved, zero revision, too many tracks */
  memcpy(bad, base, base_len);
  bad[0] = 'X';
  CHECK(!vt_catalog_decode(bad, base_len, &c));
  memcpy(bad, base, base_len);
  put16_be(bad + 4, 2);
  CHECK(!vt_catalog_decode(bad, base_len, &c));
  memcpy(bad, base, base_len);
  put16_be(bad + 6, 1);
  CHECK(!vt_catalog_decode(bad, base_len, &c));
  memcpy(bad, base, base_len);
  put16_be(bad + 26, 1);
  CHECK(!vt_catalog_decode(bad, base_len, &c));
  memcpy(bad, base, base_len);
  memset(bad + 16, 0, 8);
  CHECK(!vt_catalog_decode(bad, base_len, &c));
  memcpy(bad, base, base_len);
  put16_be(bad + 24, VT_CATALOG_TRACKS + 1);
  CHECK(!vt_catalog_decode(bad, base_len, &c));

  /* duplicate tag inside a track (second TAG_NAME = 1) */
  memcpy(bad, base, base_len);
  uint16_t orig_tlen = (uint16_t)((uint16_t)bad[28] << 8 | bad[29]);
  size_t dup_len = append_tlv(bad, base_len, 1, "t", 1);
  put16_be(bad + 28, (uint16_t)(orig_tlen + 4));
  CHECK(!vt_catalog_decode(bad, dup_len, &c));

  /* tag 0 inside a track */
  memcpy(bad, base, base_len);
  size_t zero_len = append_tlv(bad, base_len, 0, "x", 1);
  put16_be(bad + 28, (uint16_t)(orig_tlen + 4));
  CHECK(!vt_catalog_decode(bad, zero_len, &c));

  /* width TLV on a non-video track */
  memcpy(bad, base, base_len);
  uint8_t zero4[4] = {0};
  size_t dim_len = append_tlv(bad, base_len, 12, zero4, 4);
  put16_be(bad + 28, (uint16_t)(orig_tlen + 7));
  CHECK(!vt_catalog_decode(bad, dim_len, &c));

  /* embedded NUL and invalid UTF-8 in optional facing TLV (tag 9) */
  memcpy(bad, base, base_len);
  const uint8_t nul_val[3] = {'a', 0, 'b'};
  size_t nul_len = append_tlv(bad, base_len, 9, nul_val, 3);
  put16_be(bad + 28, (uint16_t)(orig_tlen + 6));
  CHECK(!vt_catalog_decode(bad, nul_len, &c));

  memcpy(bad, base, base_len);
  const uint8_t utf_val[2] = {'a', 0xff};
  size_t utf_len = append_tlv(bad, base_len, 9, utf_val, 2);
  put16_be(bad + 28, (uint16_t)(orig_tlen + 5));
  CHECK(!vt_catalog_decode(bad, utf_len, &c));

  /* unknown optional TLV tag is skipped for forward compatibility */
  memcpy(bad, base, base_len);
  size_t ext_len = append_tlv(bad, base_len, 99, "extra", 5);
  put16_be(bad + 28, (uint16_t)(orig_tlen + 8));
  CHECK(vt_catalog_decode(bad, ext_len, &c));
  CHECK(c.count == 1 && !strcmp(c.tracks[0].label, "A\"B"));

  /* exact capacity encode succeeds, capacity - 1 fails */
  uint8_t bytes[VT_CATALOG_BYTES + 1];
  size_t n = vt_catalog_encode(&c, bytes, sizeof(bytes));
  CHECK(n && vt_catalog_encode(&c, bytes, n) == n);
  CHECK(!vt_catalog_encode(&c, bytes, n - 1));
  CHECK(!vt_catalog_decode(bytes, VT_CATALOG_BYTES + 1, &c));

  /* empty catalog with generation 0 and revision 1 */
  c = (vt_stream_catalog){.revision = 1};
  n = vt_catalog_encode(&c, bytes, sizeof(bytes));
  CHECK(n && vt_catalog_decode(bytes, n, &c) && !c.count && !c.generation);

  /* reserved names and duplicate track/binding rejected */
  c = single;
  strcpy(c.tracks[0].name, "session/state");
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));
  strcpy(c.tracks[0].name, "vultitap/catalog");
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));
  strcpy(c.tracks[0].name, "transfer/control");
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));
  strcpy(c.tracks[0].name, "transfer/data");
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));
  c = single;
  c.count = 2;
  c.tracks[1] = c.tracks[0];
  c.tracks[1].binding = 2;
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));
  strcpy(c.tracks[1].name, "t");
  c.tracks[1].binding = 1;
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));
}

static void test_native_bounds(void) {
  vt_stream_catalog c = camera_catalog;
  uint8_t bytes[VT_CATALOG_BYTES];
  strcpy(c.tracks[2].facing, "front");
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));
  c = camera_catalog;
  c.tracks[1].height = 0;
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));
  c = camera_catalog;
  memset(c.tracks[1].name, 'a', sizeof(c.tracks[1].name));
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));
  c.tracks[1].name[63] = 0;
  CHECK(vt_catalog_encode(&c, bytes, sizeof(bytes)) > 0);
  c.count = VT_CATALOG_TRACKS;
  for (size_t i = 0; i < c.count; ++i) {
    c.tracks[i] = (vt_stream_offer){.type = QLINQ_CONTENT_AUDIO,
                                    .delivery = QLINQ_DELIVERY_RELIABLE,
                                    .purpose = "sound",
                                    .label = "Sound",
                                    .binding = i + 1,
                                    .codec = "pcm16",
                                    .schema = "audio-v1"};
    snprintf(c.tracks[i].name, sizeof(c.tracks[i].name), "t%zu", i);
    snprintf(c.tracks[i].stream, sizeof(c.tracks[i].stream), "audio/%02zu", i);
  }
  size_t n = vt_catalog_encode(&c, bytes, sizeof(bytes));
  CHECK(n && vt_catalog_decode(bytes, n, &c));
  vt_stream_intent all = {.type = QLINQ_CONTENT_AUDIO, .all = true};
  CHECK(vt_resolve_intent(&c, &all, NULL, NULL).count == VT_CATALOG_TRACKS);
  /* fill strings past VT_CATALOG_BYTES to verify overflow rejection */
  for (size_t i = 0; i < c.count; ++i) {
    memset(c.tracks[i].label, 'X', sizeof(c.tracks[i].label) - 1);
    memset(c.tracks[i].purpose, 'P', sizeof(c.tracks[i].purpose) - 1);
    memset(c.tracks[i].schema, 'S', sizeof(c.tracks[i].schema) - 1);
  }
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));
  c.count++;
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));
}

static void test_data_contracts(void) {
  uint8_t bytes[VT_CATALOG_BYTES];
  vt_stream_catalog c = {
      .generation = 7,
      .revision = 2,
      .count = 2,
      .tracks =
          {
              {.name = "events/log",
               .stream = "events/main",
               .label = "Ordered events",
               .purpose = "events",
               .schema = "events-v1",
               .type = QLINQ_CONTENT_DATA,
               .delivery = QLINQ_DELIVERY_RELIABLE,
               .queue_mode = VT_STREAM_QUEUE_ORDERED,
               .binding = 10},
              {.name = "events/cbor",
               .stream = "events/alt",
               .label = "CBOR telemetry",
               .purpose = "telemetry",
               .schema = "hal-v1",
               .codec = "cbor",
               .type = QLINQ_CONTENT_DATA,
               .delivery = QLINQ_DELIVERY_DATAGRAM,
               .queue_mode = VT_STREAM_QUEUE_LATEST,
               .binding = 11},
          },
  };
  size_t ordered_len = vt_catalog_encode(&c, bytes, sizeof(bytes));
  CHECK(ordered_len > 0);
  vt_stream_catalog decoded = {0};
  CHECK(vt_catalog_decode(bytes, ordered_len, &decoded));
  CHECK(decoded.count == 2);
  CHECK(decoded.tracks[0].queue_mode == VT_STREAM_QUEUE_ORDERED);
  CHECK(decoded.tracks[1].queue_mode == VT_STREAM_QUEUE_LATEST);
  CHECK(!strcmp(decoded.tracks[1].codec, "cbor"));

  /* canonical latest-value encoding omits queue_mode tag (4 bytes smaller) */
  vt_stream_offer alt = c.tracks[0];
  alt.queue_mode = VT_STREAM_QUEUE_LATEST;
  CHECK(!vt_offer_same_binding(&c.tracks[0], &alt));
  c.tracks[0].queue_mode = VT_STREAM_QUEUE_LATEST;
  size_t latest_len = vt_catalog_encode(&c, bytes, sizeof(bytes));
  CHECK(latest_len + 4 == ordered_len);

  /* ordered mode requires DATA + RELIABLE */
  c.tracks[0].queue_mode = VT_STREAM_QUEUE_ORDERED;
  c.tracks[0].delivery = QLINQ_DELIVERY_DATAGRAM;
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));
  c.tracks[0].delivery = QLINQ_DELIVERY_FIXEDRATE;
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));
  c.tracks[0].delivery = QLINQ_DELIVERY_RELIABLE;
  c.tracks[0].type = QLINQ_CONTENT_AUDIO;
  strcpy(c.tracks[0].codec, "pcm16");
  CHECK(!vt_catalog_encode(&c, bytes, sizeof(bytes)));

  /* invalid queue_mode tag values in raw VTC1 are rejected */
  c.tracks[0].type = QLINQ_CONTENT_DATA;
  c.tracks[0].codec[0] = '\0';
  ordered_len = vt_catalog_encode(&c, bytes, sizeof(bytes));
  CHECK(ordered_len > 4);
  /* locate TAG_QUEUE_MODE (16, len=1, val=1) in track 0 */
  size_t tag_pos = 0;
  for (size_t i = 28; i + 4 <= ordered_len; i++) {
    if (bytes[i] == 16 && bytes[i + 1] == 0 && bytes[i + 2] == 1 &&
        bytes[i + 3] == 1) {
      tag_pos = i;
      break;
    }
  }
  CHECK(tag_pos > 0);
  bytes[tag_pos + 3] = 0;
  CHECK(!vt_catalog_decode(bytes, ordered_len, &decoded));
  bytes[tag_pos + 3] = 2;
  CHECK(!vt_catalog_decode(bytes, ordered_len, &decoded));

  /* VTS1 overrun sentinel decode and validation */
  uint8_t rec_bytes[VT_SAMPLE_HEADER + 4] = {0};
  memcpy(rec_bytes, "VTS1", 4);
  rec_bytes[7] = VT_SAMPLE_FLAG_OVERRUN;
  rec_bytes[15] = 7;  /* generation = 7 */
  rec_bytes[23] = 10; /* binding = 10 */
  rec_bytes[31] = 42; /* expected sequence = 42 */
  rec_bytes[39] = 5;  /* dropped = 5 */
  qlinq_record_t rec = {.data = rec_bytes, .size = VT_SAMPLE_HEADER};
  vt_stream_sample sample = {0};
  CHECK(vt_stream_sample_decode(&rec, 7, 10, &sample));
  CHECK(sample.overrun && !sample.keyframe && sample.sequence == 42 &&
        sample.pts_ns == 5 && sample.size == 0);

  /* overrun with payload or combined flags is rejected */
  rec.size = VT_SAMPLE_HEADER + 1;
  CHECK(!vt_stream_sample_decode(&rec, 7, 10, &sample));
  rec.size = VT_SAMPLE_HEADER;
  rec_bytes[7] = VT_SAMPLE_FLAG_OVERRUN | VT_SAMPLE_FLAG_KEYFRAME;
  CHECK(!vt_stream_sample_decode(&rec, 7, 10, &sample));
  rec_bytes[7] = 0;
  CHECK(!vt_stream_sample_decode(&rec, 7, 10, &sample));
}

static void test_symmetric_catalog(void) {
  uint8_t bytes[VT_CATALOG_BYTES];
  vt_stream_catalog c = {
      .generation = 9,
      .revision = 3,
      .count = 1,
      .tracks =
          {
              {.name = "state/memory",
               .stream = "state/memory",
               .label = "Live WRAM",
               .purpose = "telemetry",
               .schema = "retro-state-v1",
               .type = QLINQ_CONTENT_DATA,
               .delivery = QLINQ_DELIVERY_RELIABLE,
               .binding = 65},
          },
      .input_count = 3,
      .inputs =
          {
              {.name = "assist/pad",
               .label = "Assist gamepad overlay",
               .purpose = "control",
               .schema = "pad-mask-v1",
               .contract = VT_INPUT_CONTRACT_HELD,
               .expiry_ms = 200,
               .max_bytes = 4,
               .binding = 66},
              {.name = "assist/target",
               .label = "Target hint",
               .purpose = "advisory",
               .schema = "target-v1",
               .contract = VT_INPUT_CONTRACT_LATEST,
               .binding = 67},
              {.name = "events/notes",
               .label = "Ordered annotations",
               .purpose = "events",
               .schema = "note-v1",
               .contract = VT_INPUT_CONTRACT_ORDERED,
               .max_bytes = 256,
               .binding = 68},
          },
      .command_count = 2,
      .commands =
          {
              {.name = "memory.read",
               .label = "Read RAM bytes",
               .req_schema = "text-line-v1",
               .resp_schema = "json-v1",
               .binding = 69},
              {.name = "memory.poke",
               .label = "Write RAM bytes",
               .req_schema = "text-line-v1",
               .resp_schema = "json-v1",
               .binding = 70},
          },
  };
  size_t n = vt_catalog_encode(&c, bytes, sizeof(bytes));
  CHECK(n > 28);
  CHECK(bytes[6] == 0 && bytes[7] == 1); /* CATALOG_FLAG_EXTENSIONS */

  vt_stream_catalog decoded = {0};
  CHECK(vt_catalog_decode(bytes, n, &decoded));
  CHECK(decoded.generation == 9 && decoded.revision == 3);
  CHECK(decoded.count == 1 && decoded.input_count == 3 &&
        decoded.command_count == 2);
  CHECK(!strcmp(decoded.inputs[0].name, "assist/pad") &&
        decoded.inputs[0].contract == VT_INPUT_CONTRACT_HELD &&
        decoded.inputs[0].expiry_ms == 200 &&
        decoded.inputs[0].max_bytes == 4 && decoded.inputs[0].binding == 66);
  CHECK(!strcmp(decoded.inputs[1].name, "assist/target") &&
        decoded.inputs[1].contract == VT_INPUT_CONTRACT_LATEST &&
        decoded.inputs[1].expiry_ms == 0 && decoded.inputs[1].max_bytes == 0);
  CHECK(!strcmp(decoded.inputs[2].name, "events/notes") &&
        decoded.inputs[2].contract == VT_INPUT_CONTRACT_ORDERED &&
        decoded.inputs[2].max_bytes == 256);
  CHECK(!strcmp(decoded.commands[0].name, "memory.read") &&
        decoded.commands[0].binding == 69 &&
        !strcmp(decoded.commands[0].req_schema, "text-line-v1") &&
        !strcmp(decoded.commands[0].resp_schema, "json-v1"));
  CHECK(!strcmp(decoded.commands[1].name, "memory.poke") &&
        decoded.commands[1].binding == 70);

  /* label edits preserve binding; contract/expiry/schema edits change it */
  vt_input_offer in_alt = decoded.inputs[0];
  strcpy(in_alt.label, "Renamed assist pad");
  CHECK(vt_input_offer_same_binding(&decoded.inputs[0], &in_alt));
  in_alt.expiry_ms = 250;
  CHECK(!vt_input_offer_same_binding(&decoded.inputs[0], &in_alt));
  vt_command_offer cmd_alt = decoded.commands[0];
  strcpy(cmd_alt.label, "Renamed read");
  CHECK(vt_command_offer_same_binding(&decoded.commands[0], &cmd_alt));
  strcpy(cmd_alt.resp_schema, "cbor-v1");
  CHECK(!vt_command_offer_same_binding(&decoded.commands[0], &cmd_alt));

  /* validation rejections */
  vt_stream_catalog bad = c;
  bad.inputs[0].expiry_ms = 0; /* held requires nonzero expiry */
  CHECK(!vt_catalog_encode(&bad, bytes, sizeof(bytes)));
  bad = c;
  bad.inputs[0].expiry_ms = VT_INPUT_EXPIRY_MAX_MS + 1;
  CHECK(!vt_catalog_encode(&bad, bytes, sizeof(bytes)));
  bad = c;
  bad.inputs[1].expiry_ms = 100; /* latest forbids expiry */
  CHECK(!vt_catalog_encode(&bad, bytes, sizeof(bytes)));
  bad = c;
  bad.inputs[0].max_bytes = VT_INPUT_DATA_MAX + 1;
  CHECK(!vt_catalog_encode(&bad, bytes, sizeof(bytes)));
  bad = c;
  strcpy(bad.inputs[1].name, bad.inputs[0].name); /* duplicate input name */
  CHECK(!vt_catalog_encode(&bad, bytes, sizeof(bytes)));
  bad = c;
  strcpy(bad.commands[1].name, bad.commands[0].name); /* duplicate cmd name */
  CHECK(!vt_catalog_encode(&bad, bytes, sizeof(bytes)));
  bad = c;
  bad.inputs[0].binding = bad.tracks[0].binding; /* binding collision */
  CHECK(!vt_catalog_encode(&bad, bytes, sizeof(bytes)));
  bad = c;
  bad.commands[0].binding = bad.inputs[0].binding; /* binding collision */
  CHECK(!vt_catalog_encode(&bad, bytes, sizeof(bytes)));

  /* empty extension section (flags=1 with 0 inputs and 0 commands) rejected */
  vt_stream_catalog only_tracks = c;
  only_tracks.input_count = 0;
  only_tracks.command_count = 0;
  size_t base_n = vt_catalog_encode(&only_tracks, bytes, sizeof(bytes));
  CHECK(base_n > 28 && bytes[6] == 0 && bytes[7] == 0);
  uint8_t raw[VT_CATALOG_BYTES];
  memcpy(raw, bytes, base_n);
  put16_be(raw + 6, 1);
  memset(raw + base_n, 0, 4);
  CHECK(!vt_catalog_decode(raw, base_n + 4, &decoded));
  put16_be(raw + 6, 2); /* unknown flag */
  CHECK(!vt_catalog_decode(raw, base_n + 4, &decoded));

  /* inputs-only catalog (zero tracks) round-trips cleanly */
  vt_stream_catalog inputs_only = {
      .generation = 4,
      .revision = 1,
      .input_count = 1,
      .inputs = {c.inputs[0]},
  };
  n = vt_catalog_encode(&inputs_only, bytes, sizeof(bytes));
  CHECK(n > 28 && vt_catalog_decode(bytes, n, &decoded) && decoded.count == 0 &&
        decoded.input_count == 1 && decoded.command_count == 0);
}

static void test_audio_and_vts1_extensions(void) {
  uint8_t bytes[VT_CATALOG_BYTES];
  vt_stream_catalog c = {
      .generation = 11,
      .revision = 1,
      .count = 2,
      .tracks =
          {
              {.name = "audio/main",
               .stream = "audio/main",
               .label = "Main audio",
               .purpose = "sound",
               .schema = "audio-v1",
               .codec = "pcm16",
               .type = QLINQ_CONTENT_AUDIO,
               .delivery = QLINQ_DELIVERY_DATAGRAM,
               .sample_rate = 32000,
               .channels = 2,
               .binding = 1},
              {.name = "audio/voice",
               .stream = "audio/voice",
               .label = "Mono voice",
               .purpose = "sound",
               .schema = "audio-v1",
               .codec = "opus",
               .type = QLINQ_CONTENT_AUDIO,
               .delivery = QLINQ_DELIVERY_FIXEDRATE,
               .sample_rate = 48000,
               .channels = 1,
               .binding = 2},
          },
  };
  size_t n = vt_catalog_encode(&c, bytes, sizeof(bytes));
  CHECK(n > 28);
  vt_stream_catalog dec = {0};
  CHECK(vt_catalog_decode(bytes, n, &dec));
  CHECK(dec.tracks[0].sample_rate == 32000 && dec.tracks[0].channels == 2);
  CHECK(dec.tracks[1].sample_rate == 48000 && dec.tracks[1].channels == 1);

  /* channels=0 defaults to 2 for audio offers and matches binding identity */
  vt_stream_offer implicit_stereo = dec.tracks[0];
  implicit_stereo.channels = 0;
  CHECK(vt_offer_same_binding(&dec.tracks[0], &implicit_stereo));
  implicit_stereo.sample_rate = 48000;
  CHECK(!vt_offer_same_binding(&dec.tracks[0], &implicit_stereo));
  implicit_stereo = dec.tracks[0];
  implicit_stereo.channels = 1;
  CHECK(!vt_offer_same_binding(&dec.tracks[0], &implicit_stereo));

  /* audio metadata validation */
  vt_stream_catalog bad = c;
  bad.tracks[0].sample_rate = 4000;
  CHECK(vt_catalog_encode(&bad, bytes, sizeof(bytes)));
  bad = c;
  bad.tracks[0].sample_rate = 200000;
  CHECK(!vt_catalog_encode(&bad, bytes, sizeof(bytes)));
  bad = c;
  bad.tracks[0].channels = 9;
  CHECK(!vt_catalog_encode(&bad, bytes, sizeof(bytes)));
  /* sample_rate/channels forbidden on non-audio tracks */
  bad = camera_catalog;
  bad.tracks[0].sample_rate = 48000;
  CHECK(!vt_catalog_encode(&bad, bytes, sizeof(bytes)));
  bad = camera_catalog;
  bad.tracks[0].channels = 2;
  CHECK(!vt_catalog_encode(&bad, bytes, sizeof(bytes)));

  /* VTS1 extended metadata round-trip */
  vt_input_echo echoes[2] = {{.endpoint = 1, .sequence = 77},
                             {.endpoint = 2, .sequence = 99}};
  vt_stream_sample_meta meta = {
      .keyframe = true,
      .slice_more = true,
      .raw_fallback = true,
      .has_frame_index = true,
      .has_dims = true,
      .frame_index = 123456,
      .width = 2560,
      .height = 1440,
      .echoes = echoes,
      .echo_count = 2,
  };
  uint8_t wire[256];
  size_t hdr = vt_stream_sample_write_header(wire, sizeof(wire), 11, 5, 42,
                                             987654321, &meta);
  CHECK(hdr == vt_stream_sample_header_size(&meta));
  CHECK(hdr == VT_SAMPLE_HEADER + 1 + 24 + 8 + 3);
  const uint8_t payload[4] = {0xde, 0xad, 0xbe, 0xef};
  memcpy(wire + hdr, payload, sizeof(payload));
  qlinq_record_t rec = {.data = wire, .size = hdr + sizeof(payload)};
  vt_stream_sample sample = {0};
  CHECK(vt_stream_sample_decode(&rec, 11, 5, &sample));
  CHECK(sample.sequence == 42 && sample.pts_ns == 987654321 &&
        sample.keyframe && sample.slice_more && sample.raw_fallback &&
        !sample.overrun && sample.has_frame_index &&
        sample.frame_index == 123456 && sample.has_dims &&
        sample.width == 2560 && sample.height == 1440 &&
        sample.echo_count == 2 && sample.echoes[0].endpoint == 1 &&
        sample.echoes[0].sequence == 77 && sample.echoes[1].endpoint == 2 &&
        sample.echoes[1].sequence == 99 && sample.size == sizeof(payload) &&
        memcmp(sample.data, payload, sizeof(payload)) == 0);
  /* wrong generation or binding rejected */
  CHECK(!vt_stream_sample_decode(&rec, 12, 5, &sample));
  CHECK(!vt_stream_sample_decode(&rec, 11, 6, &sample));
  /* truncated extended header rejected */
  rec.size = hdr;
  CHECK(!vt_stream_sample_decode(&rec, 11, 5, &sample));
  rec.size = VT_SAMPLE_HEADER + 10;
  CHECK(!vt_stream_sample_decode(&rec, 11, 5, &sample));

  /* audio-v1 PCM16 encode/decode */
  int16_t src_pcm[8] = {100, -200, 32767, -32768, 0, 1, -1, 1234};
  vt_audio in_audio = {.samples = src_pcm,
                       .frame_count = 4,
                       .first_sample = 5000,
                       .pts_ns = 125000000};
  size_t pcm_len =
      vt_audio_v1_encode_pcm(wire, sizeof(wire), 11, 1, 9, &in_audio);
  CHECK(pcm_len == VT_SAMPLE_HEADER + VT_AUDIO_V1_HEADER + 4 * 4);
  rec = (qlinq_record_t){.data = wire, .size = pcm_len};
  CHECK(vt_stream_sample_decode(&rec, 11, 1, &sample));
  int16_t out_pcm[8] = {0};
  vt_audio out_audio = {0};
  CHECK(vt_audio_v1_decode_pcm(&sample, out_pcm, 4, &out_audio));
  CHECK(out_audio.frame_count == 4 && out_audio.first_sample == 5000 &&
        out_audio.pts_ns == 125000000 &&
        memcmp(src_pcm, out_pcm, sizeof(src_pcm)) == 0);
  CHECK(!vt_audio_v1_decode_pcm(&sample, out_pcm, 3, &out_audio));

  /* audio-v1 Opus encode/decode */
  const uint8_t fake_opus[6] = {1, 2, 3, 4, 5, 6};
  size_t opus_len =
      vt_audio_v1_encode_opus(wire, sizeof(wire), 11, 2, 10, 9600, 200000000,
                              fake_opus, sizeof(fake_opus));
  CHECK(opus_len == VT_SAMPLE_HEADER + VT_AUDIO_V1_HEADER + sizeof(fake_opus));
  CHECK(!vt_audio_v1_encode_opus(wire, sizeof(wire), 11, 2, 10, 0, 0, fake_opus,
                                 SIZE_MAX));
  CHECK(!vt_audio_v1_encode_opus(wire, 8, 11, 2, 10, 0, 0, fake_opus,
                                 sizeof(fake_opus)));
  rec = (qlinq_record_t){.data = wire, .size = opus_len};
  CHECK(vt_stream_sample_decode(&rec, 11, 2, &sample));
  uint64_t first = 0;
  const uint8_t *pkt = NULL;
  size_t pkt_len = 0;
  CHECK(vt_audio_v1_decode_opus(&sample, &first, &pkt, &pkt_len));
  CHECK(first == 9600 && pkt_len == sizeof(fake_opus) &&
        memcmp(pkt, fake_opus, sizeof(fake_opus)) == 0);
}

static void test_maximum_raw_sample(void) {
  /* legal rectangle reaching the raw pixel ceiling exactly */
  const size_t pixels = 858u * 611u;
  CHECK(pixels == VT_VIDEO_PIXELS);
  vt_input_echo echoes[VT_MAX_ENDPOINTS] = {0};
  for (size_t i = 0; i < VT_MAX_ENDPOINTS; ++i) {
    echoes[i] =
        (vt_input_echo){.endpoint = (uint32_t)i + 1, .sequence = 100 + i};
  }
  vt_stream_sample_meta meta = {.has_dims = true,
                                .width = 858,
                                .height = 611,
                                .has_frame_index = true,
                                .frame_index = UINT64_MAX,
                                .echoes = echoes,
                                .echo_count = VT_MAX_ENDPOINTS};
  uint8_t *wire = malloc(QLINQ_MAX_FEC_OBJECT_BYTES);
  CHECK(wire);
  size_t hdr = vt_stream_sample_write_header(wire, QLINQ_MAX_FEC_OBJECT_BYTES,
                                             1, 2, 3, 4, &meta);
  CHECK(hdr == vt_stream_sample_header_size(&meta));
  CHECK(hdr + pixels * 2 == QLINQ_MAX_FEC_OBJECT_BYTES);
  memset(wire + hdr, 0xab, pixels * 2);
  qlinq_record_t rec = {.data = wire, .size = hdr + pixels * 2};
  vt_stream_sample sample;
  CHECK(vt_stream_sample_decode(&rec, 1, 2, &sample));
  CHECK(sample.width == 858 && sample.height == 611 &&
        sample.frame_index == UINT64_MAX && sample.has_frame_index &&
        sample.echo_count == VT_MAX_ENDPOINTS && sample.size == pixels * 2 &&
        sample.data[0] == 0xab && sample.data[sample.size - 1] == 0xab);
  for (size_t i = 0; i < VT_MAX_ENDPOINTS; ++i) {
    CHECK(sample.echoes[i].endpoint == echoes[i].endpoint &&
          sample.echoes[i].sequence == echoes[i].sequence);
  }
  /* both 12-bit endpoints retain their one-based dimension values */
  meta.width = 4096;
  meta.height = 1;
  hdr = vt_stream_sample_write_header(wire, QLINQ_MAX_FEC_OBJECT_BYTES, 1, 2, 3,
                                      4, &meta);
  CHECK(hdr);
  wire[hdr] = 0;
  rec.size = hdr + 1;
  CHECK(vt_stream_sample_decode(&rec, 1, 2, &sample));
  CHECK(sample.width == 4096 && sample.height == 1);
  meta.width = 1;
  meta.height = VT_VIDEO_MAX_HEIGHT;
  CHECK(vt_stream_sample_write_header(wire, QLINQ_MAX_FEC_OBJECT_BYTES, 1, 2, 3,
                                      4, &meta) == hdr);
  CHECK(vt_stream_sample_decode(&rec, 1, 2, &sample));
  CHECK(sample.width == 1 && sample.height == VT_VIDEO_MAX_HEIGHT);
  free(wire);
}

int main(void) {
  test_maximum_raw_sample();
  test_selection();
  test_tlv();
  test_native_bounds();
  test_data_contracts();
  test_symmetric_catalog();
  test_audio_and_vts1_extensions();
  puts("Stream discovery and intent selection passed");
  return 0;
}
