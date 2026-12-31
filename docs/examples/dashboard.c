#include "client/runtime.h"
#include "ipc/record.h"

#include <stdio.h>

enum { LOW_PERCENT = 20, READINGS = 6 };

static void show_battery(void *opaque, const vt_stream_offer *offer,
                         uint64_t sequence, uint64_t pts_ns,
                         const uint8_t *data, size_t size) {
  (void)sequence;
  (void)pts_ns;
  unsigned *count = opaque;
  if (size != 1 || data[0] > 100 || *count >= READINGS) {
    return;
  }
  unsigned percent = data[0];
  printf("%s  %3u%%%s\n", offer->label, percent,
         percent <= LOW_PERCENT ? "  LOW" : "");
  fflush(stdout);
  ++*count;
}

int main(void) {
  vt_invite invite;
  if (!vt_invite_read_fd(0, &invite)) {
    fputs("Pipe a fresh watch invite into this program.\n", stderr);
    return 1;
  }

  const vt_stream_intent want = {
      .type = QLINQ_CONTENT_DATA,
      .stream = "rover/battery",
  };
  const vt_data_schema accepts = {.schema = "battery-v1"};
  unsigned count = 0;
  const vt_client_config config = {
      .observe = true,
      .discover = true,
      .intents = &want,
      .intent_count = 1,
      .data_schemas = &accepts,
      .data_schema_count = 1,
      .callbacks = {.opaque = &count, .on_stream_record = show_battery},
  };
  vt_client_runtime *client = vt_client_create(&config);
  if (!client) {
    fputs("Could not create the client.\n", stderr);
    return 1;
  }
  char error[256] = {0};
  if (!vt_client_connect_invite(client, &invite, error, sizeof(error))) {
    fprintf(stderr, "Could not connect. %s\n", error);
    vt_client_destroy(client);
    return 1;
  }

  uint64_t deadline = vt_ipc_deadline_ms(10000);
  while (count < READINGS && vt_ipc_now() < deadline) {
    if (!vt_client_step(client, 20)) {
      break;
    }
  }
  vt_client_destroy(client);
  if (count != READINGS) {
    fputs("Check the battery app, stream name and schema, then retry with a "
          "fresh invite.\n",
          stderr);
    return 1;
  }
  return 0;
}
