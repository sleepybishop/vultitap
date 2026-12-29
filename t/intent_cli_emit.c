#include "client/intent_cli.h"
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv) {
  unsigned char data[4096];
  size_t n = fread(data, 1, sizeof data, stdin);
  vt_stream_offer o = {.schema = "samples-v1", .name = "test", .stream = "s"};
  if (argc > 1 && !strcmp(argv[1], "--catalog")) {
    vt_stream_catalog cat = {.generation = 1, .revision = 1, .count = 1};
    cat.tracks[0] = o;
    if (argc > 2) {
      snprintf(cat.tracks[0].name, sizeof cat.tracks[0].name, "%s", argv[2]);
    }
    if (argc > 3) {
      snprintf(cat.tracks[0].label, sizeof cat.tracks[0].label, "%s", argv[3]);
    }
    return !vt_cli_discovery(VT_DISCOVERY_READY, &cat, NULL, 0);
  }
  if (argc > 1) {
    snprintf(o.name, sizeof o.name, "%s", argv[1]);
  }
  if (argc > 2) {
    snprintf(o.stream, sizeof o.stream, "%s", argv[2]);
  }
  return !vt_cli_record(1, &o, 2, 3000, data, n);
}
