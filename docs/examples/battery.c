#include "fabric/stream_source.h"
#include "ipc/helper.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct vt_app {
  vt_stream_source *streams;
  uint64_t generation;
  uint64_t sequence;
  uint8_t percent;
};

static int battery_open(const vt_config *config, const vt_outputs *outputs,
                        vt_app **result) {
  const vt_stream_offer offer = {
      .name = "rover/battery/raw",
      .stream = "rover/battery",
      .label = "Rover battery",
      .type = QLINQ_CONTENT_DATA,
      .purpose = "telemetry",
      .schema = "battery-v1",
      .delivery = QLINQ_DELIVERY_DATAGRAM,
      .queue_mode = VT_STREAM_QUEUE_LATEST,
  };
  vt_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  app->streams = config->streams;
  app->generation = outputs->generation;
  if (!vt_stream_source_declare(app->streams, app->generation, &offer, 1)) {
    free(app);
    return -1;
  }
  *result = app;
  return 0;
}

static int battery_describe(vt_app *app, vt_manifest *manifest) {
  (void)app;
  *manifest = (vt_manifest){.ticks_per_second = 2, .profile = "telemetry-v1"};
  return 0;
}

static int battery_step(vt_app *app, uint64_t now_ns, uint64_t *next_wake_ns) {
  /* simulate a battery discharging from 23% to 18%, then repeat */
  app->percent = (uint8_t)(23 - app->sequence % 6);
  ++app->sequence;
  if (!vt_stream_source_post(app->streams, app->generation, 0, app->sequence,
                             now_ns, false, &app->percent,
                             sizeof(app->percent))) {
    return -1;
  }
  *next_wake_ns = now_ns + UINT64_C(500000000);
  return 0;
}

/* answer one private question without interrupting the public readings */
static bool battery_message(vt_app *app, const uint8_t *request, size_t length,
                            uint8_t *reply, size_t *reply_len) {
  size_t capacity = *reply_len;
  *reply_len = 0;
  if (!app->sequence || length != 5 || memcmp(request, "level", 5) != 0) {
    return false;
  }
  int n = snprintf((char *)reply, capacity, "%u%%", (unsigned)app->percent);
  if (n < 0 || (size_t)n >= capacity) {
    return false;
  }
  *reply_len = (size_t)n;
  return true;
}

/* the helper API requires both callbacks even when there are no controls */
static bool battery_input(vt_app *app, const vt_input *input) {
  (void)app;
  (void)input;
  return false;
}

static int battery_reset(vt_app *app, uint32_t seat) {
  (void)app;
  (void)seat;
  return 0;
}

static void battery_close(vt_app *app) { free(app); }

int main(void) {
  const vt_app_ops_v1 ops = {
      .version = VT_APP_VERSION,
      .open = battery_open,
      .describe = battery_describe,
      .step = battery_step,
      .message = battery_message,
      .input = battery_input,
      .reset_seat = battery_reset,
      .close = battery_close,
  };
  return vt_helper_run(&ops, 1);
}
