#include "client/intent_cli.h"
#include <stdio.h>
int main(void) {
  unsigned char data[4096];
  size_t n = fread(data, 1, sizeof data, stdin);
  vt_stream_offer o = {.schema = "samples-v1", .name = "test"};
  return !vt_cli_record(1, &o, 2, 3000, data, n);
}
