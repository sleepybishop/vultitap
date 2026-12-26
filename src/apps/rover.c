#include "apps/rover.h"
#include "fabric/outputs.h"
#include "ipc/helper.h"
#include "ipc/wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

enum { BOTH, RAW, FRONT, RENAMED, EMPTY };
enum { SUMMARY, FRONT_RAW, AFT_RAW, AFT_ZSTD, TRACKS };
enum { WIDTH = 96, HEIGHT = 64, PIXEL_BYTES = WIDTH * HEIGHT * 2, HZ = 10 };

struct vt_app {
  vt_stream_source *streams;
  const vt_rover_config *options;
  int requested_mode;
  int mode;
  uint64_t generation, sequence, next_wake_ns;
  uint8_t pixels[PIXEL_BYTES], compressed[ZSTD_COMPRESSBOUND(PIXEL_BYTES)];
};

static int parse_mode(const char *mode) {
  static const char *const names[] = {[BOTH] = "both",
                                      [RAW] = "raw",
                                      [FRONT] = "front",
                                      [RENAMED] = "renamed",
                                      [EMPTY] = "empty"};
  if (mode) {
    for (int i = BOTH; i <= EMPTY; i++) {
      if (!strcmp(mode, names[i])) {
        return i;
      }
    }
  }
  return -1;
}

bool vt_rover_set_mode(vt_rover_config *config, const char *mode) {
  int parsed = parse_mode(mode);
  if (config && parsed >= 0) {
    atomic_store(&config->mode, parsed);
    return true;
  }
  return false;
}

static bool declare_feeds(vt_app *app) {
  int mode =
      app->options ? atomic_load(&app->options->mode) : app->requested_mode;
  if (mode < BOTH || mode > EMPTY) {
    return false;
  }
  if (mode == app->mode) {
    return true;
  }
  /* stable slots let each withdrawal just shorten the offer list */
  static const size_t count[] = {[BOTH] = TRACKS,
                                 [RAW] = AFT_ZSTD,
                                 [FRONT] = AFT_RAW,
                                 [RENAMED] = AFT_ZSTD,
                                 [EMPTY] = 0};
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
                     .type = QLINQ_CONTENT_VIDEO,
                     .delivery = QLINQ_DELIVERY_FIXEDRATE,
                     .label = "Forward camera",
                     .purpose = "camera",
                     .facing = "front",
                     .schema = "video-v1",
                     .codec = "rgb565",
                     .width = WIDTH,
                     .height = HEIGHT},
      [AFT_RAW] = {.name = "cam/2/raw",
                   .stream = "camera/aft",
                   .type = QLINQ_CONTENT_VIDEO,
                   .delivery = QLINQ_DELIVERY_FIXEDRATE,
                   .label = "Aft camera",
                   .purpose = "camera",
                   .facing = "aft",
                   .schema = "video-v1",
                   .codec = "rgb565",
                   .width = WIDTH,
                   .height = HEIGHT},
  };
  tracks[AFT_ZSTD] = tracks[AFT_RAW];
  strcpy(tracks[AFT_ZSTD].name, "cam/2/zstd");
  strcpy(tracks[AFT_ZSTD].codec, "zstd");
  if (mode == RENAMED) {
    strcpy(tracks[AFT_RAW].name, "camera/rear/raw");
  }
  if (!vt_stream_source_declare(app->streams, app->generation, tracks,
                                count[mode])) {
    return false;
  }
  app->mode = mode;
  return true;
}

static int rover_open(const vt_config *config, const vt_outputs *outputs,
                      vt_app **result) {
  *result = NULL;
  if (!config->streams) {
    return -1;
  }
  vt_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  app->options = config->options;
  app->streams = config->streams;
  app->generation = outputs->generation;
  app->requested_mode = BOTH;
  char mode_buf[32];
  if (vt_app_config_get(config->config_text, "mode", mode_buf,
                        sizeof(mode_buf))) {
    int parsed = parse_mode(mode_buf);
    if (parsed < 0) {
      free(app);
      return -1;
    }
    app->requested_mode = parsed;
  }
  app->mode = -1;
  if (!declare_feeds(app)) {
    free(app);
    return -1;
  }
  *result = app;
  return 0;
}

static int rover_describe(vt_app *app, vt_manifest *manifest) {
  (void)app;
  *manifest = (vt_manifest){
      .ticks_per_second = HZ,
      .reconfigure = true,
      .profile = "telemetry-v1",
  };
  return 0;
}

static bool rover_reconfigure(vt_app *app, const char *config_text) {
  if (!app || !config_text) {
    return false;
  }
  char mode_buf[32];
  int parsed = -1;
  if (vt_app_config_get(config_text, "mode", mode_buf, sizeof(mode_buf))) {
    parsed = parse_mode(mode_buf);
  } else {
    parsed = parse_mode(config_text);
  }
  if (parsed < 0) {
    return false;
  }
  if (app->options) {
    atomic_store(&((vt_rover_config *)app->options)->mode, parsed);
  } else {
    app->requested_mode = parsed;
  }
  return declare_feeds(app);
}

static bool rover_input(vt_app *app, const vt_input *input) {
  (void)app;
  (void)input;
  return false;
}

static int rover_reset_seat(vt_app *app, uint32_t seat) {
  (void)app;
  (void)seat;
  return 0;
}

/* blue up arrow for front view, red down arrow for aft */
static void paint_camera(vt_app *app, bool aft) {
  uint16_t color = aft ? 0xf800 : 0x001f;
  for (int y = 0; y < HEIGHT; y++) {
    int row = aft ? HEIGHT - y - 1 : y;
    for (int x = 0; x < WIDTH; x++) {
      int dx = abs(x - WIDTH / 2);
      bool arrow = (row >= 10 && row <= 28 && dx <= row - 10) ||
                   (row > 28 && row < 53 && dx <= 6);
      bool stripe = dx >= 33 && dx < 37 && (row + 2 * app->sequence) % 16 < 10;
      vt_put16(&app->pixels[2 * (y * WIDTH + x)],
               arrow || stripe ? 0xffff : color);
    }
  }
}

static bool post(vt_app *app, size_t slot, uint64_t now_ns, const void *data,
                 size_t size) {
  return vt_stream_source_post(app->streams, app->generation, slot,
                               app->sequence, now_ns, slot != SUMMARY, data,
                               size);
}

static bool post_feeds(vt_app *app, uint64_t now_ns) {
  char sample[80];
  unsigned speed = 500 + 10 * (app->sequence % 40);
  unsigned battery = 12800 - app->sequence % 1000;
  int n = snprintf(sample, sizeof(sample),
                   "{\"speed_mm_s\":%u,\"battery_mv\":%u}", speed, battery);
  if (n <= 0 || (size_t)n >= sizeof(sample) ||
      !post(app, SUMMARY, now_ns, sample, (size_t)n)) {
    return false;
  }
  paint_camera(app, false);
  if (!post(app, FRONT_RAW, now_ns, app->pixels, sizeof(app->pixels))) {
    return false;
  }
  if (app->mode == FRONT) {
    return true;
  }
  paint_camera(app, true);
  if (!post(app, AFT_RAW, now_ns, app->pixels, sizeof(app->pixels))) {
    return false;
  }
  if (app->mode == BOTH) {
    size_t size = ZSTD_compress(app->compressed, sizeof(app->compressed),
                                app->pixels, sizeof(app->pixels), 1);
    return !ZSTD_isError(size) &&
           post(app, AFT_ZSTD, now_ns, app->compressed, size);
  }
  return true;
}

static int rover_step(vt_app *app, uint64_t now_ns, uint64_t *next_wake_ns) {
  const uint64_t interval = UINT64_C(1000000000) / HZ;
  if (!declare_feeds(app)) {
    return -1;
  }
  if (now_ns >= app->next_wake_ns) {
    if (now_ns > UINT64_MAX - interval) {
      return -1;
    }
    if (!app->sequence || now_ns - app->next_wake_ns >= interval) {
      app->next_wake_ns = now_ns;
    }
    app->next_wake_ns += interval;
    app->sequence++;
    if (app->mode != EMPTY && !post_feeds(app, now_ns)) {
      return -1;
    }
  }
  *next_wake_ns = app->next_wake_ns;
  return 0;
}

static void rover_close(vt_app *app) { free(app); }

const vt_app_ops_v1 vt_rover_ops = {
    .version = VT_APP_VERSION,
    .open = rover_open,
    .describe = rover_describe,
    .input = rover_input,
    .reset_seat = rover_reset_seat,
    .step = rover_step,
    .close = rover_close,
    .reconfigure = rover_reconfigure,
};
