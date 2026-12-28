#include "stream_fixture.h"
#include "fabric/stream_source.h"
#include "ipc/helper.h"
#include "ipc/wire.h"
#include "media/compact.h"

#include <stdlib.h>
#include <string.h>

enum { SUMMARY, FRONT_RAW, AFT_RAW, AFT_ZSTD, TRACKS };
enum {
  FRAME_BYTES = VT_STREAM_FIXTURE_WIDTH * VT_STREAM_FIXTURE_HEIGHT * 2,
  HZ = 10
};

struct vt_app {
  vt_stream_source *streams;
  uint64_t generation, sequence, next_ns;
  size_t count, compressed_size;
  uint8_t front[FRAME_BYTES], aft[FRAME_BYTES];
  uint8_t compressed[FRAME_BYTES];
};

static bool configure(vt_app *app, const char *text) {
  char mode[16];
  if (!vt_app_config_get(text, "mode", mode, sizeof(mode))) {
    return false;
  }
  vt_stream_offer tracks[TRACKS] = {
      [SUMMARY] = {.name = "sensors/summary",
                   .stream = "telemetry/samples",
                   .type = QLINQ_CONTENT_DATA,
                   .delivery = QLINQ_DELIVERY_DATAGRAM,
                   .label = "Aggregated telemetry",
                   .purpose = "telemetry",
                   .aggregation = "combined",
                   .schema = "samples-v1"},
      [FRONT_RAW] = {.name = "cam/1/raw",
                     .stream = "camera/front",
                     .label = "Forward camera",
                     .facing = "front",
                     .codec = "rgb565"},
      [AFT_RAW] = {.name = "cam/2/raw",
                   .stream = "camera/aft",
                   .label = "Aft camera",
                   .facing = "aft",
                   .codec = "rgb565"}};
  tracks[AFT_ZSTD] = tracks[AFT_RAW];
  strcpy(tracks[AFT_ZSTD].name, "cam/2/zstd");
  strcpy(tracks[AFT_ZSTD].codec, "zstd");
  for (size_t i = FRONT_RAW; i < TRACKS; ++i) {
    tracks[i].type = QLINQ_CONTENT_VIDEO;
    tracks[i].delivery = QLINQ_DELIVERY_FIXEDRATE;
    strcpy(tracks[i].purpose, "camera");
    strcpy(tracks[i].schema, "video-v1");
    tracks[i].width = VT_STREAM_FIXTURE_WIDTH;
    tracks[i].height = VT_STREAM_FIXTURE_HEIGHT;
  }

  /* each mode exposes a prefix of the same sample slots */
  size_t count;
  if (!strcmp(mode, "both")) {
    count = app->compressed_size ? TRACKS : AFT_ZSTD;
  } else if (!strcmp(mode, "raw")) {
    count = AFT_ZSTD;
  } else if (!strcmp(mode, "front")) {
    count = AFT_RAW;
  } else if (!strcmp(mode, "renamed")) {
    count = AFT_ZSTD;
    strcpy(tracks[AFT_RAW].name, "camera/rear/raw");
  } else if (!strcmp(mode, "empty")) {
    count = 0;
  } else {
    return false;
  }
  if (!vt_stream_source_declare(app->streams, app->generation, tracks, count)) {
    return false;
  }
  app->count = count;
  return true;
}

static int fixture_open(const vt_config *config, const vt_outputs *outputs,
                        vt_app **result) {
  *result = NULL;
  if (!config->streams) {
    return -1;
  }
  vt_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  app->streams = config->streams;
  app->generation = outputs->generation;
  for (size_t i = 0; i < FRAME_BYTES; i += 2) {
    vt_put16(app->front + i, 0x001f);
    vt_put16(app->aft + i, 0xf800);
  }
  if (vt_compact_available()) {
    vt_compact_encoder *encoder = NULL;
    app->compressed_size =
        vt_compact_encode(&encoder, app->compressed, sizeof(app->compressed),
                          app->aft, sizeof(app->aft));
    vt_compact_close(encoder);
    if (!app->compressed_size) {
      free(app);
      return -1;
    }
  }
  const char *text = config->config_text;
  if (!configure(app, text && *text ? text : "mode=both")) {
    free(app);
    return -1;
  }
  *result = app;
  return 0;
}

static int describe(vt_app *app, vt_manifest *manifest) {
  (void)app;
  *manifest = (vt_manifest){
      .ticks_per_second = HZ, .reconfigure = true, .profile = "telemetry-v1"};
  return 0;
}

static int step(vt_app *app, uint64_t now_ns, uint64_t *next_wake_ns) {
  if (now_ns >= app->next_ns) {
    static const char json[] = "{\"speed_mm_s\":500,\"battery_mv\":12800}";
    const struct {
      const void *bytes;
      size_t size;
    } samples[TRACKS] = {[SUMMARY] = {json, sizeof(json) - 1},
                         [FRONT_RAW] = {app->front, sizeof(app->front)},
                         [AFT_RAW] = {app->aft, sizeof(app->aft)},
                         [AFT_ZSTD] = {app->compressed, app->compressed_size}};
    app->sequence++;
    for (size_t i = 0; i < app->count; i++) {
      if (!vt_stream_source_post(app->streams, app->generation, i,
                                 app->sequence, now_ns, i != SUMMARY,
                                 samples[i].bytes, samples[i].size)) {
        return -1;
      }
    }
    app->next_ns = now_ns + UINT64_C(1000000000) / HZ;
  }
  *next_wake_ns = app->next_ns;
  return 0;
}

static bool input(vt_app *app, const vt_input *event) {
  (void)app;
  (void)event;
  return false;
}

static int reset_seat(vt_app *app, uint32_t seat) {
  (void)app;
  (void)seat;
  return 0;
}

static void fixture_close(vt_app *app) { free(app); }

const vt_app_ops_v1 vt_stream_fixture_ops = {
    .version = VT_APP_VERSION,
    .open = fixture_open,
    .describe = describe,
    .input = input,
    .reset_seat = reset_seat,
    .step = step,
    .close = fixture_close,
    .reconfigure = configure,
};
