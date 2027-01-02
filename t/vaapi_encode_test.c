#include "media/codecs.h"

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

static uint8_t source[1920 * 1080 * 3 / 2];
static uint8_t decoded[sizeof source];
static uint8_t packet[VT_VIDEO_ENCODED_MAX];

static bool has_idr(size_t size) {
  for (size_t i = 3; i < size; ++i) {
    if (!packet[i - 3] && !packet[i - 2] && packet[i - 1] == 1 &&
        (packet[i] & 31) == 5)
      return true;
  }
  return false;
}

int main(int argc, char **argv) {
  const char *encoder = getenv("VULTITAP_VIDEO_ENCODER");
  const char *decoder = getenv("VULTITAP_VIDEO_DECODER");
  CHECK(encoder && strcmp(encoder, "vaapi") == 0);
  CHECK(decoder && strcmp(decoder, "software") == 0);
  bool bad_device = argc == 2 && strcmp(argv[1], "--bad-device") == 0;
  CHECK(argc == 1 || bad_device);
  CHECK(vt_predictive_available(VT_VIDEO_H264) == !bad_device);

  vt_predictive *enc = NULL, *dec = NULL;
  bool saw_inter = false;
  for (unsigned id = 1; id <= 10; ++id) {
    unsigned w = id <= 8 ? 1920 : 1280, h = id <= 8 ? 1080 : 720;
    size_t pixels = (size_t)w * h;
    vt_video frame = {
        .width = w,
        .height = h,
        .index = id,
        .format = VT_PIXFMT_YUV420P,
        .planes = {source, source + pixels, source + pixels * 5 / 4},
        .plane_pitch = {w, w / 2, w / 2},
    };
    /* A moving band and distinct chroma catch stale frames and UV swaps. */
    memset(source, 40, pixels);
    memset(source + (id % 4) * (pixels / 4), 210, pixels / 4);
    memset(source + pixels, 80, pixels / 4);
    memset(source + pixels * 5 / 4, 176, pixels / 4);

    bool force = id == 4 || id == 7, key = false;
    size_t size = vt_predictive_encode(&enc, VT_VIDEO_H264, &frame, 60, 8000,
                                       force, packet, sizeof packet, &key);
    if (bad_device) {
      CHECK(!size);
      vt_predictive_close(&enc);
      return 0;
    }
    CHECK(size && size <= sizeof packet);
    CHECK(key == has_idr(size));
    if (force || id == 1 || id == 9) {
      CHECK(key);
      vt_predictive_close(&dec);
    }
    if (!key && id <= 8)
      saw_inter = true;
    uint64_t decoded_id = 0;
    CHECK(vt_predictive_decode_yuv_ex(&dec, VT_VIDEO_H264, w, h, packet, size,
                                      id, &decoded_id, decoded,
                                      sizeof decoded) == VT_DECODE_OK);
    CHECK(decoded_id == id);
    /* Sample the middle of each band and each chroma plane. */
    for (size_t i = pixels / 8 + w / 4; i < pixels * 3 / 2; i += pixels / 4)
      CHECK(abs(decoded[i] - source[i]) < 24);
  }
  CHECK(saw_inter);
  vt_predictive_close(&enc);
  vt_predictive_close(&dec);
  puts("VA-API H.264 round trip passed (1080p, forced IDRs, 720p resize)");
  return 0;
}
