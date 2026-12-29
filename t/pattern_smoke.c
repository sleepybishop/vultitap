#include "test_app.h"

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

enum { TEST_TICKS = 61 };

typedef struct {
  uint64_t video[TEST_TICKS];
  uint64_t audio[TEST_TICKS];
} pattern_checksums;

typedef struct {
  vt_config config;
  pattern_checksums *checksums;
  uint64_t frame_count;
  uint64_t sample_count;
  uint64_t video_pts_ns;
  uint64_t audio_pts_ns;
  uint16_t seat_one_pixel;
  uint16_t seat_two_pixel;
  uint16_t flash_pixel;
  uint16_t key_pixel;
  uint16_t pointer_pixel;
  uint16_t input_lights[2];
  uint16_t joypad_status[2];
  uint64_t clock_digits;
  uint8_t fps_digit[2];
  int16_t first_sample;
  uint64_t echoed_sequences[2];
} pattern_capture;

static uint64_t checksum(const void *buffer, size_t size) {
  const unsigned char *bytes = buffer;
  uint64_t hash = UINT64_C(14695981039346656037);
  for (size_t index = 0; index < size; index++) {
    hash = (hash ^ bytes[index]) * UINT64_C(1099511628211);
  }
  return hash;
}

static void capture_video(void *context, uint64_t generation,
                          const vt_video *frame) {
  CHECK(generation == 1);
  pattern_capture *capture = context;
  CHECK(frame->index == capture->frame_count++);
  CHECK(frame->index < TEST_TICKS);
  CHECK(frame->width == capture->config.width);
  CHECK(frame->height == capture->config.height);
  CHECK(frame->pitch_bytes == frame->width * sizeof(*frame->pixels));
  capture->video_pts_ns = frame->pts_ns;
  capture->seat_one_pixel = frame->pixels[0];
  capture->seat_two_pixel = frame->pixels[frame->width / 2];
  capture->flash_pixel = frame->pixels[16 * frame->width];
  capture->key_pixel = frame->pixels[32 * frame->width + 4];
  capture->pointer_pixel = frame->pixels[100 * frame->width + frame->width - 1];
  uint32_t scale = frame->width / 256;
  uint32_t panel_top = frame->height - 93 * scale - 12;
  uint32_t card_width = (frame->width - 24 * scale) / 2;
  const uint16_t *fps_top =
      frame->pixels + (size_t)(panel_top + 8 * scale) * frame->width;
  /* top row of the first glyph for a two-digit or one-digit FPS value */
  for (uint32_t i = 0; i < 2; i++) {
    uint8_t bits = 0;
    uint32_t x = frame->width - (63 - i * 6) * scale;
    for (uint32_t col = 0; col < 5; col++) {
      bits = (uint8_t)((bits << 1) | (fps_top[x + col * scale] == 0x9df3));
    }
    capture->fps_digit[i] = bits;
  }
  size_t lights = (size_t)(panel_top + 47 * scale) * frame->width;
  capture->input_lights[0] = frame->pixels[lights + 13 * scale];
  capture->input_lights[1] = frame->pixels[lights + 21 * scale + card_width];
  CHECK(frame->pixels[70 * frame->width + frame->width * 5 / 14] == 0x8e1a);
  bool is_dual_pad =
      !capture->config.config_text ||
      strstr(capture->config.config_text, "keyboard-pointer") == NULL;
  if (is_dual_pad) {
    size_t row = (size_t)(panel_top + 57 * scale) * frame->width;
    for (uint32_t pad = 0; pad < 2; pad++) {
      uint32_t left = 13 * scale + pad * (card_width + 8 * scale);
      uint16_t accent = pad == 0 ? 0x07ec : 0x4e9f;
      capture->joypad_status[pad] = 0;
      for (uint32_t bit = 0; bit < 12; bit++) {
        uint32_t gap = (bit >= 6 ? 3u : 0u) + (bit >= 10 ? 2u : 0u);
        uint32_t chip = (8u * bit + gap) * scale;
        if (frame->pixels[row + left + chip] == accent) {
          capture->joypad_status[pad] =
              (uint16_t)(capture->joypad_status[pad] | (1u << bit));
        }
      }
    }
  }
  capture->clock_digits = 0;
  for (uint32_t row = 0; row < 14 * scale; row++) {
    const uint16_t *line =
        frame->pixels + (size_t)(panel_top + 19 * scale + row) * frame->width;
    capture->clock_digits =
        capture->clock_digits * 31 +
        checksum(line + 8 * scale, (frame->width - 16 * scale) * sizeof(*line));
  }
  CHECK(frame->echo_count == 2);
  for (size_t index = 0; index < frame->echo_count; index++) {
    CHECK(frame->echoes[index].endpoint == index + 1);
    capture->echoed_sequences[index] = frame->echoes[index].sequence;
  }
  capture->checksums->video[frame->index] =
      checksum(frame->pixels, frame->height * frame->pitch_bytes);
}

static void capture_audio(void *context, uint64_t generation,
                          const vt_audio *block) {
  CHECK(generation == 1);
  pattern_capture *capture = context;
  CHECK(block->first_sample == capture->sample_count);
  CHECK(block->frame_count == 800);
  CHECK(block->samples[0] == block->samples[1]);
  uint64_t tick = block->first_sample / block->frame_count;
  CHECK(tick < TEST_TICKS);
  capture->checksums->audio[tick] = checksum(
      block->samples, block->frame_count * 2 * sizeof(*block->samples));
  capture->sample_count += block->frame_count;
  capture->audio_pts_ns = block->pts_ns;
  capture->first_sample = block->samples[0];
}

static void pad_input(vt_app *app, uint32_t seat, uint32_t endpoint,
                      uint64_t sequence, uint16_t buttons) {
  vt_test_app_ops.input(app, &(vt_input){
                                 .seat = seat,
                                 .endpoint = endpoint,
                                 .device = VT_DEVICE_GAMEPAD,
                                 .sequence = sequence,
                                 .state.pad_buttons = buttons,
                             });
}

static void keyboard_input(vt_app *app, bool pressed, uint64_t sequence) {
  vt_test_app_ops.input(app, &(vt_input){
                                 .seat = 1,
                                 .endpoint = 1,
                                 .device = VT_DEVICE_KEYBOARD,
                                 .sequence = sequence,
                                 .state.key = {.code = 1, .pressed = pressed},
                             });
}

static void check_pattern(vt_config config, uint64_t start_ns,
                          pattern_checksums *checksums) {
  pattern_capture capture = {.config = config, .checksums = checksums};
  const vt_outputs outputs = {&capture, capture_video, capture_audio, 1, NULL};
  const vt_app_ops_v1 *ops = &vt_test_app_ops;
  vt_app *app;
  vt_manifest manifest;
  uint64_t next_wake_ns;
  bool dual_pad = !config.config_text ||
                  strstr(config.config_text, "keyboard-pointer") == NULL;

  CHECK(ops->version == VT_APP_VERSION);
  CHECK(ops->open(&config, &outputs, &app) == 0);
  CHECK(ops->describe(app, &manifest) == 0);
  CHECK(manifest.width == config.width && manifest.height == config.height);
  CHECK(manifest.ticks_per_second == 60 && manifest.audio_rate == 48000);
  CHECK(manifest.endpoint_count == 2);
  CHECK(manifest.endpoints[0].seat == 1 && manifest.endpoints[0].endpoint == 1);
  CHECK(manifest.endpoints[1].endpoint == 2);

  if (dual_pad) {
    CHECK(manifest.endpoints[0].device == VT_DEVICE_GAMEPAD);
    CHECK(manifest.endpoints[1].device == VT_DEVICE_GAMEPAD);
    CHECK(manifest.endpoints[1].seat == 2);
    pad_input(app, 1, 1, 1, 0x555);
    pad_input(app, 2, 1, 2, 0); /* wrong seat for endpoint 1 */
  } else {
    CHECK(manifest.endpoints[0].device == VT_DEVICE_KEYBOARD);
    CHECK(manifest.endpoints[1].device == VT_DEVICE_POINTER);
    CHECK(manifest.endpoints[1].seat == 1);
    keyboard_input(app, true, 1);
    pad_input(app, 1, 1, 2, 0); /* wrong device for endpoint 1 */
    ops->input(app, &(vt_input){
                        .seat = 1,
                        .endpoint = 2,
                        .device = VT_DEVICE_POINTER,
                        .sequence = 3,
                        .state.pointer = {INT32_MAX, 100, 1},
                    });
  }
  CHECK(ops->step(app, start_ns, &next_wake_ns) == 0);
  CHECK(capture.frame_count == 1 && capture.sample_count == 800);
  CHECK(capture.video_pts_ns == start_ns && capture.audio_pts_ns == start_ns);
  CHECK(capture.flash_pixel == 0xffff && capture.first_sample != 0);
  CHECK(capture.echoed_sequences[0] == 1 && capture.input_lights[0] == 0x07ec);
  uint64_t previous_clock = capture.clock_digits;
  CHECK(capture.fps_digit[0] == 0); /* warm-up dashes */
  if (dual_pad) {
    CHECK(capture.echoed_sequences[1] == 0 &&
          capture.input_lights[1] == 0x39c7);
    CHECK(capture.seat_one_pixel == 0x07e0 && capture.seat_two_pixel == 0);
    CHECK(capture.joypad_status[0] == 0x555 && capture.joypad_status[1] == 0);
    ops->reset_seat(app, 1);
    pad_input(app, 2, 2, 3, 0xaab);
  } else {
    CHECK(capture.echoed_sequences[1] == 3 &&
          capture.input_lights[1] == 0x4e9f);
    CHECK(capture.key_pixel == 0x07e0 && capture.pointer_pixel == 0xf800);
    keyboard_input(app, false, 4);
  }

  CHECK(ops->step(app, next_wake_ns - 1, &next_wake_ns) == 0);
  CHECK(capture.frame_count == 1 && capture.sample_count == 800);
  for (uint64_t tick = 1; tick < TEST_TICKS; tick++) {
    if (!dual_pad && tick == 2) {
      keyboard_input(app, true, 5);
      ops->reset_seat(app, 1); /* clear both endpoints in the same seat */
    }
    CHECK(ops->step(app, next_wake_ns, &next_wake_ns) == 0);
    CHECK(capture.video_pts_ns == start_ns + tick * 1000000000 / 60);
    CHECK(capture.audio_pts_ns == capture.video_pts_ns);
    bool flash = tick % 60 == 0;
    CHECK((capture.flash_pixel == 0xffff) == flash &&
          (capture.first_sample != 0) == flash);
    CHECK(capture.clock_digits != previous_clock);
    previous_clock = capture.clock_digits;
    if (dual_pad) {
      CHECK(capture.echoed_sequences[0] == 0 &&
            capture.echoed_sequences[1] == 3);
      CHECK(capture.seat_one_pixel == 0 && capture.seat_two_pixel == 0x07e0);
      CHECK(capture.joypad_status[0] == 0 && capture.joypad_status[1] == 0xaab);
      CHECK(capture.input_lights[0] == 0x39c7);
      CHECK(capture.input_lights[1] == (tick <= 10 ? 0x4e9f : 0x39c7));
    } else if (tick == 1) {
      CHECK(capture.echoed_sequences[0] == 4 &&
            capture.echoed_sequences[1] == 3);
      CHECK(capture.key_pixel == 0 && capture.pointer_pixel == 0xf800);
      CHECK(capture.input_lights[0] == 0x07ec &&
            capture.input_lights[1] == 0x4e9f);
    } else {
      CHECK(capture.echoed_sequences[0] == 0 &&
            capture.echoed_sequences[1] == 0);
      CHECK(capture.key_pixel == 0 && capture.pointer_pixel != 0xf800);
      CHECK(capture.input_lights[0] == 0x39c7 &&
            capture.input_lights[1] == 0x39c7);
    }
  }
  CHECK(next_wake_ns == start_ns + (uint64_t)TEST_TICKS * 1000000000 / 60);
  CHECK(capture.frame_count == TEST_TICKS &&
        capture.sample_count == TEST_TICKS * 800);
  CHECK(capture.fps_digit[0] == 14); /* leading 6 in 60.0 FPS */

  ops->close(app);
}

static void check_replay(vt_config config) {
  config.manual_clock = true;
  pattern_checksums first, second;
  check_pattern(config, 1000000000, &first);
  check_pattern(config, 8000000000, &second);
  CHECK(memcmp(first.video, second.video, sizeof(first.video)) == 0);
  CHECK(memcmp(first.audio, second.audio, sizeof(first.audio)) == 0);
}

static void check_invalid_and_clamp(void) {
  const vt_outputs empty = {0};
  vt_app *app = (vt_app *)&empty;
  CHECK(vt_test_app_ops.open(&(vt_config){.width = 320, .height = 224}, &empty,
                             &app) != 0);
  CHECK(app == NULL);
  app = (vt_app *)&empty;
  CHECK(vt_test_app_ops.open(&(vt_config){.width = 256,
                                          .height = 224,
                                          .config_text = "layout=bogus\n"},
                             &empty, &app) != 0);
  CHECK(app == NULL);

  pattern_checksums checksums;
  vt_config config = {
      .width = 256, .height = 224, .config_text = "layout=keyboard-pointer\n"};
  pattern_capture capture = {.config = config, .checksums = &checksums};
  const vt_outputs outputs = {&capture, capture_video, capture_audio, 1, NULL};
  uint64_t next_wake_ns;

  CHECK(vt_test_app_ops.open(&config, &outputs, &app) == 0);
  vt_test_app_ops.input(app, &(vt_input){
                                 .seat = 1,
                                 .endpoint = 2,
                                 .device = VT_DEVICE_POINTER,
                                 .sequence = 1,
                                 .state.pointer = {INT32_MIN, INT32_MIN, 0},
                             });
  CHECK(vt_test_app_ops.step(app, 0, &next_wake_ns) == 0);
  CHECK(capture.seat_one_pixel == 0xffe0);
  vt_test_app_ops.close(app);
}

static void check_stalled_fps(void) {
  pattern_checksums checksums;
  vt_config config = {.width = 256, .height = 224, .manual_clock = true};
  pattern_capture capture = {.config = config, .checksums = &checksums};
  const vt_outputs outputs = {&capture, capture_video, NULL, 1, NULL};
  vt_app *app;
  uint64_t next;

  CHECK(vt_test_app_ops.open(&config, &outputs, &app) == 0);
  CHECK(vt_test_app_ops.step(app, 0, &next) == 0);
  CHECK(vt_test_app_ops.step(app, 1000000000, &next) == 0);
  CHECK(capture.fps_digit[0] == 0 && capture.fps_digit[1] == 4); /* 1.0 FPS */
  vt_test_app_ops.close(app);
}

int main(void) {
  check_invalid_and_clamp();
  check_stalled_fps();
  check_replay((vt_config){
      .width = 256, .height = 224, .config_text = "layout=dual-pad\n"});
  check_replay((vt_config){
      .width = 640, .height = 360, .config_text = "layout=dual-pad\n"});
  check_replay((vt_config){
      .width = 256, .height = 224, .config_text = "layout=keyboard-pointer\n"});
  check_replay((vt_config){
      .width = 640, .height = 360, .config_text = "layout=keyboard-pointer\n"});
  puts("Native pattern replay passed for both layouts at 256 x 224 and 640 x "
       "360.");
  return EXIT_SUCCESS;
}
