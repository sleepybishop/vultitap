#define _POSIX_C_SOURCE 200809L

#include "apps/app.h"
#include "fabric/stream_source.h"
#include "ipc/helper.h"
#include "platform/file.h"
#include "platform/platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const char *vtap_fixture_tag(void);

struct vt_app {
  vt_stream_source *streams;
  uint64_t generation;
  uint64_t next_ns;
  uint64_t seq;
  char payload[256];
  size_t payload_len;
};

static bool read_asset(char *out, size_t cap) {
  char exe[1024];
  if (!vt_executable_path(exe, sizeof(exe))) {
    return false;
  }
  /* locate ../assets/banner.txt relative to <bundle>/bin/app */
  char *slash = strrchr(exe, '/');
  if (!slash) {
    return false;
  }
  *slash = '\0';
  slash = strrchr(exe, '/');
  if (!slash) {
    return false;
  }
  *slash = '\0';
  char asset_path[1200];
  int n = snprintf(asset_path, sizeof(asset_path), "%s/assets/banner.txt", exe);
  if (n <= 0 || (size_t)n >= sizeof(asset_path)) {
    return false;
  }
  size_t len = 0;
  char *raw = vt_file_read(asset_path, 256, &len);
  if (!raw) {
    return false;
  }
  while (len && (raw[len - 1] == '\n' || raw[len - 1] == '\r')) {
    len--;
  }
  if (len >= cap) {
    len = cap - 1;
  }
  memcpy(out, raw, len);
  out[len] = '\0';
  free(raw);
  return len > 0;
}

static unsigned bump_save_counter(const char *save_dir) {
  if (!save_dir || !*save_dir) {
    return 0;
  }
  char path[1024];
  int n = snprintf(path, sizeof(path), "%s/counter.txt", save_dir);
  if (n <= 0 || (size_t)n >= sizeof(path)) {
    return 0;
  }
  unsigned count = 0;
  size_t len = 0;
  char *raw = vt_file_read(path, 64, &len);
  if (raw) {
    char tmp[65];
    memcpy(tmp, raw, len);
    tmp[len] = '\0';
    count = (unsigned)strtoul(tmp, NULL, 10);
    free(raw);
  }
  count++;
  char buf[32];
  int bn = snprintf(buf, sizeof(buf), "%u\n", count);
  if (bn > 0 && (size_t)bn < sizeof(buf)) {
    (void)vt_file_write(path, buf, (size_t)bn);
  }
  return count;
}

static int fixture_open(const vt_config *config, const vt_outputs *outputs,
                        vt_app **out) {
  *out = NULL;
  if (!config->streams) {
    return -1;
  }
  char asset[128] = {0};
  if (!read_asset(asset, sizeof(asset))) {
    return -1;
  }
  unsigned counter = bump_save_counter(config->save_dir);
  vt_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  app->streams = config->streams;
  app->generation = outputs->generation;
  int n = snprintf(app->payload, sizeof(app->payload),
                   "{\"lib\":\"%s\",\"asset\":\"%s\",\"counter\":%u}",
                   vtap_fixture_tag(), asset, counter);
  if (n <= 0 || (size_t)n >= sizeof(app->payload)) {
    free(app);
    return -1;
  }
  app->payload_len = (size_t)n;
  vt_stream_offer offer = {
      .name = "sensors/summary",
      .stream = "telemetry/samples",
      .type = QLINQ_CONTENT_DATA,
      .delivery = QLINQ_DELIVERY_DATAGRAM,
      .label = "Bundle fixture telemetry",
      .purpose = "telemetry",
      .aggregation = "combined",
      .schema = "samples-v1",
  };
  if (!vt_stream_source_declare(app->streams, app->generation, &offer, 1)) {
    free(app);
    return -1;
  }
  *out = app;
  return 0;
}

static void fixture_close(vt_app *app) { free(app); }

static int fixture_describe(vt_app *app, vt_manifest *m) {
  (void)app;
  *m = (vt_manifest){
      .ticks_per_second = 20,
      .profile = "telemetry-v1",
  };
  return 0;
}

static int fixture_step(vt_app *app, uint64_t now_ns, uint64_t *wake_ns) {
  if (now_ns >= app->next_ns) {
    app->seq++;
    if (!vt_stream_source_post(app->streams, app->generation, 0, app->seq,
                               now_ns, false, app->payload, app->payload_len)) {
      return -1;
    }
    app->next_ns = now_ns + UINT64_C(50000000);
  }
  *wake_ns = app->next_ns;
  return 0;
}

static bool fixture_input(vt_app *app, const vt_input *event) {
  (void)app;
  (void)event;
  return false;
}

static int fixture_reset(vt_app *app, uint32_t seat) {
  (void)app;
  (void)seat;
  return 0;
}

static const vt_app_ops_v1 fixture_ops = {
    .version = VT_APP_VERSION,
    .open = fixture_open,
    .close = fixture_close,
    .describe = fixture_describe,
    .step = fixture_step,
    .input = fixture_input,
    .reset_seat = fixture_reset,
};

int main(void) { return vt_helper_run(&fixture_ops, 2); }
