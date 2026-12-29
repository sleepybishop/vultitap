#define _POSIX_C_SOURCE 200809L

#include "pattern.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
  TICKS_PER_SECOND = 60,
  AUDIO_RATE = 48000,
  SAMPLES_PER_TICK = AUDIO_RATE / TICKS_PER_SECOND,
  KEY_COUNT = UINT8_MAX + 1,
  GRID_COLUMNS = 16,
  INPUT_FLASH_TICKS = TICKS_PER_SECOND / 6,
};

struct vt_app {
  vt_manifest manifest;
  vt_outputs outputs;
  uint16_t *pixels;
  uint64_t input_sequences[VT_MAX_ENDPOINTS];
  uint64_t input_ticks[VT_MAX_ENDPOINTS];
  uint16_t pad_buttons[VT_MAX_ENDPOINTS];
  bool keys[KEY_COUNT];
  uint8_t last_key;
  struct {
    uint32_t x;
    uint32_t y;
    uint16_t buttons;
    bool visible;
  } pointer;
  uint64_t tick;
  uint64_t next_wake_ns;
  uint64_t start_ns;
  uint64_t fps_window_ns;
  uint64_t fps_window_tick;
  unsigned fps_tenths;
  bool have_fps;
  bool manual_clock;
  bool started;
  uint64_t camera_lease;
  uint64_t microphone_lease;
  bool camera_ready;
  bool microphone_ready;
  uint16_t camera_pixel;
  int16_t microphone_samples[2];
};

static bool config_kv(const char *cfg, const char *key, char *out, size_t cap) {
  if (!cfg || !key || !out || !cap) {
    return false;
  }
  size_t klen = strlen(key);
  const char *p = cfg;
  while (*p) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    if (len > klen + 1 && !strncmp(p, key, klen) && p[klen] == '=') {
      size_t vlen = len - klen - 1;
      if (vlen && p[klen + 1 + vlen - 1] == '\r') {
        vlen--;
      }
      if (vlen >= cap) {
        return false;
      }
      memcpy(out, p + klen + 1, vlen);
      out[vlen] = '\0';
      return true;
    }
    p = nl ? nl + 1 : p + len;
  }
  return false;
}

static bool parse_u32_opt(const char *cfg, const char *key, uint32_t *out) {
  char buf[32];
  if (!config_kv(cfg, key, buf, sizeof(buf))) {
    return false;
  }
  char *end = NULL;
  unsigned long v = strtoul(buf, &end, 10);
  if (!buf[0] || !end || *end || v > UINT32_MAX) {
    return false;
  }
  *out = (uint32_t)v;
  return true;
}

static int pattern_open(const vt_config *config, const vt_outputs *outputs,
                        vt_app **result) {
  *result = NULL;
  uint32_t width = config->width;
  uint32_t height = config->height;
  if (width == 0 && height == 0) {
    width = 256;
    height = 224;
    (void)parse_u32_opt(config->config_text, "width", &width);
    (void)parse_u32_opt(config->config_text, "height", &height);
  }
  vt_layout layout = config->layout;
  char layout_name[32];
  if (config_kv(config->config_text, "layout", layout_name,
                sizeof(layout_name))) {
    if (!strcmp(layout_name, "quad-pad")) {
      layout = VT_LAYOUT_QUAD_PAD;
    } else if (!strcmp(layout_name, "dual-pad")) {
      layout = VT_LAYOUT_DUAL_PAD;
    } else if (!strcmp(layout_name, "keyboard-pointer")) {
      layout = VT_LAYOUT_KEYBOARD_POINTER;
    } else {
      fprintf(stderr, "unsupported pattern layout %s\n", layout_name);
      return -1;
    }
  }
  bool supported_size = (width == 64 && height == 56) ||
                        (width == 256 && height == 224) ||
                        (width == 640 && height == 360);
  bool supported_layout = layout == VT_LAYOUT_DUAL_PAD ||
                          layout == VT_LAYOUT_KEYBOARD_POINTER ||
                          layout == VT_LAYOUT_QUAD_PAD;
  if (!supported_size) {
    fprintf(stderr,
            "unsupported pattern size %ux%u (expected 64x56, 256x224, or "
            "640x360)\n",
            width, height);
    return -1;
  }
  if (!supported_layout) {
    fprintf(stderr, "unsupported pattern layout %u\n", (unsigned)layout);
    return -1;
  }

  vt_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  app->pixels = malloc((size_t)width * height * sizeof(*app->pixels));
  if (!app->pixels) {
    free(app);
    return -1;
  }

  app->manifest = (vt_manifest){
      .width = width,
      .height = height,
      .ticks_per_second = TICKS_PER_SECOND,
      .audio_rate = AUDIO_RATE,
      .endpoint_count = 2,
      .camera = true,
      .microphone = true,
      .endpoints = {{1, 1, VT_DEVICE_GAMEPAD}, {2, 2, VT_DEVICE_GAMEPAD}},
  };
  if (layout == VT_LAYOUT_KEYBOARD_POINTER) {
    app->manifest.endpoints[0] = (vt_endpoint){1, 1, VT_DEVICE_KEYBOARD};
    app->manifest.endpoints[1] = (vt_endpoint){1, 2, VT_DEVICE_POINTER};
  } else if (layout == VT_LAYOUT_QUAD_PAD) {
    app->manifest.endpoint_count = VT_MAX_ENDPOINTS;
    for (uint32_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
      app->manifest.endpoints[i] =
          (vt_endpoint){i + 1, i + 1, VT_DEVICE_GAMEPAD};
    }
  }
  app->outputs = *outputs;
  app->manual_clock = config->manual_clock;
  *result = app;
  return 0;
}

static int pattern_describe(vt_app *app, vt_manifest *manifest) {
  *manifest = app->manifest;
  return 0;
}

static uint32_t move_pointer(uint32_t position, int32_t delta, uint32_t limit) {
  int64_t next = (int64_t)position + delta;
  if (next < 0) {
    return 0;
  }
  if (next >= limit) {
    return limit - 1;
  }
  return (uint32_t)next;
}

static bool pattern_input(vt_app *app, const vt_input *input) {
  if (input->endpoint == 0 || input->endpoint > app->manifest.endpoint_count ||
      input->sequence == 0) {
    return false;
  }
  size_t index = input->endpoint - 1;
  const vt_endpoint *endpoint = &app->manifest.endpoints[index];
  if (input->seat != endpoint->seat || input->device != endpoint->device) {
    return false;
  }

  switch (input->device) {
  case VT_DEVICE_GAMEPAD:
    app->pad_buttons[index] = input->state.pad_buttons;
    break;
  case VT_DEVICE_KEYBOARD:
    app->last_key = input->state.key.code;
    app->keys[app->last_key] = input->state.key.pressed;
    break;
  case VT_DEVICE_POINTER:
    if (input->state.pointer.absolute) {
      app->pointer.x = app->manifest.width > 1
                           ? (uint32_t)input->state.pointer.x *
                                 (app->manifest.width - 1) / 65535u
                           : 0;
      app->pointer.y = app->manifest.height > 1
                           ? (uint32_t)input->state.pointer.y *
                                 (app->manifest.height - 1) / 65535u
                           : 0;
    } else {
      app->pointer.x = move_pointer(app->pointer.x, input->state.pointer.dx,
                                    app->manifest.width);
      app->pointer.y = move_pointer(app->pointer.y, input->state.pointer.dy,
                                    app->manifest.height);
    }
    app->pointer.buttons = input->state.pointer.buttons;
    app->pointer.visible = true;
    break;
  case VT_DEVICE_TOUCH:
    return false;
  }
  app->input_sequences[index] = input->sequence;
  app->input_ticks[index] = app->tick;
  return true;
}

static int pattern_reset_seat(vt_app *app, uint32_t seat) {
  for (size_t index = 0; index < app->manifest.endpoint_count; index++) {
    const vt_endpoint *endpoint = &app->manifest.endpoints[index];
    if (endpoint->seat != seat) {
      continue;
    }
    app->input_sequences[index] = 0;
    switch (endpoint->device) {
    case VT_DEVICE_GAMEPAD:
      app->pad_buttons[index] = 0;
      break;
    case VT_DEVICE_KEYBOARD:
      memset(app->keys, 0, sizeof(app->keys));
      break;
    case VT_DEVICE_POINTER:
      memset(&app->pointer, 0, sizeof(app->pointer));
      break;
    case VT_DEVICE_TOUCH:
      break;
    }
  }
  return 0;
}

static int pattern_bind_media(vt_app *app, vt_media_endpoint endpoint,
                              uint64_t lease) {
  switch (endpoint) {
  case VT_MEDIA_CAMERA:
    app->camera_lease = lease;
    app->camera_ready = false;
    return 0;
  case VT_MEDIA_MICROPHONE:
    app->microphone_lease = lease;
    app->microphone_ready = false;
    return 0;
  }
  return -1;
}

static bool pattern_media(vt_app *app, uint64_t lease,
                          const vt_media_input *media) {
  if (lease == 0) {
    return false;
  }
  switch (media->endpoint) {
  case VT_MEDIA_CAMERA:
    if (lease != app->camera_lease) {
      return false;
    }
    app->camera_pixel = media->data.video.pixels[0];
    app->camera_ready = true;
    return true;
  case VT_MEDIA_MICROPHONE:
    if (lease != app->microphone_lease) {
      return false;
    }
    memcpy(app->microphone_samples, media->data.audio.samples,
           sizeof(app->microphone_samples));
    app->microphone_ready = true;
    return true;
  }
  return false;
}

static void paint_rect(vt_app *app, uint32_t x, uint32_t y, uint32_t width,
                       uint32_t height, uint16_t color) {
  uint32_t pitch = app->manifest.width;
  for (uint32_t row = y; row < y + height && row < app->manifest.height;
       row++) {
    for (uint32_t col = x; col < x + width && col < pitch; col++) {
      app->pixels[(size_t)row * pitch + col] = color;
    }
  }
}

#define RGB565(rgb)                                                            \
  ((((rgb) >> 8) & 0xf800) | (((rgb) >> 5) & 0x07e0) | (((rgb) >> 3) & 0x001f))

static void paint_bars(vt_app *app, uint32_t y, uint32_t height,
                       const uint16_t *colors, size_t count) {
  uint32_t width = app->manifest.width;
  for (size_t i = 0; i < count; i++) {
    uint32_t left = (uint32_t)(width * i / count);
    uint32_t right = (uint32_t)(width * (i + 1) / count);
    paint_rect(app, left, y, right - left, height, colors[i]);
  }
}

static void paint_test_card(vt_app *app, uint32_t panel_top, uint32_t scale) {
  /* nord snow storm, aurora and frost in classic color-bar order */
  static const uint16_t color_bars[] = {
      RGB565(0xeceff4), RGB565(0xebcb8b), RGB565(0x88c0d0), RGB565(0xa3be8c),
      RGB565(0xb48ead), RGB565(0xbf616a), RGB565(0x5e81ac),
  };
  static const uint16_t reference_bars[] = {
      RGB565(0x5e81ac), RGB565(0x2e3440), RGB565(0xb48ead), RGB565(0x2e3440),
      RGB565(0x88c0d0), RGB565(0x2e3440), RGB565(0xeceff4),
  };
  static const uint16_t luma_bars[] = {
      RGB565(0x2e3440), RGB565(0x3b4252), RGB565(0x434c5e), RGB565(0x4c566a),
      RGB565(0xd8dee9), RGB565(0xe5e9f0), RGB565(0xeceff4),
  };
  uint32_t width = app->manifest.width;
  uint32_t bar_end = panel_top - 20 * scale;
  paint_bars(app, 0, bar_end, color_bars,
             sizeof(color_bars) / sizeof(*color_bars));
  paint_bars(app, bar_end, 10 * scale, reference_bars,
             sizeof(reference_bars) / sizeof(*reference_bars));
  paint_bars(app, bar_end + 10 * scale, 10 * scale, luma_bars,
             sizeof(luma_bars) / sizeof(*luma_bars));
  paint_rect(app, 0, panel_top, width, app->manifest.height - panel_top,
             RGB565(0x2e3440));

  /* moving marker makes repeated or frozen frames visible between flashes */
  uint32_t marker_width = 8 * scale;
  uint32_t marker_x =
      (uint32_t)((width - marker_width) * (app->tick % TICKS_PER_SECOND) /
                 (TICKS_PER_SECOND - 1));
  paint_rect(app, marker_x, bar_end - 5 * scale, marker_width, 5 * scale,
             RGB565(0x2e3440));
  paint_rect(app, marker_x + 2 * scale, bar_end - 4 * scale, 4 * scale,
             3 * scale, RGB565(0xeceff4));
}

#undef RGB565

/* five columns by seven rows, most significant bit at the left */
static const uint8_t glyphs[128][7] = {
    ['0'] = {14, 17, 19, 21, 25, 17, 14}, ['1'] = {4, 12, 4, 4, 4, 4, 14},
    ['2'] = {14, 17, 1, 2, 4, 8, 31},     ['3'] = {30, 1, 1, 14, 1, 1, 30},
    ['4'] = {2, 6, 10, 18, 31, 2, 2},     ['5'] = {31, 16, 16, 30, 1, 1, 30},
    ['6'] = {14, 16, 16, 30, 17, 17, 14}, ['7'] = {31, 1, 2, 4, 8, 8, 8},
    ['8'] = {14, 17, 17, 14, 17, 17, 14}, ['9'] = {14, 17, 17, 15, 1, 1, 14},
    ['A'] = {14, 17, 17, 31, 17, 17, 17}, ['B'] = {30, 17, 17, 30, 17, 17, 30},
    ['C'] = {15, 16, 16, 16, 16, 16, 15}, ['D'] = {30, 17, 17, 17, 17, 17, 30},
    ['E'] = {31, 16, 16, 30, 16, 16, 31}, ['F'] = {31, 16, 16, 30, 16, 16, 16},
    ['G'] = {14, 17, 16, 23, 17, 17, 15}, ['I'] = {14, 4, 4, 4, 4, 4, 14},
    ['K'] = {17, 18, 20, 24, 20, 18, 17}, ['L'] = {16, 16, 16, 16, 16, 16, 31},
    ['M'] = {17, 27, 21, 21, 17, 17, 17}, ['N'] = {17, 25, 21, 19, 17, 17, 17},
    ['O'] = {14, 17, 17, 17, 17, 17, 14}, ['P'] = {30, 17, 17, 30, 16, 16, 16},
    ['R'] = {30, 17, 17, 30, 20, 18, 17}, ['S'] = {15, 16, 16, 14, 1, 1, 30},
    ['T'] = {31, 4, 4, 4, 4, 4, 4},       ['U'] = {17, 17, 17, 17, 17, 17, 14},
    ['W'] = {17, 17, 17, 21, 21, 27, 17}, ['X'] = {17, 17, 10, 4, 10, 17, 17},
    ['Y'] = {17, 17, 10, 4, 4, 4, 4},     ['Z'] = {31, 1, 2, 4, 8, 16, 31},
    [':'] = {0, 4, 4, 0, 4, 4, 0},        ['.'] = {0, 0, 0, 0, 0, 4, 4},
    ['-'] = {0, 0, 0, 14, 0, 0, 0},       ['#'] = {10, 10, 31, 10, 31, 10, 10},
};

static void paint_text(vt_app *app, uint32_t x, uint32_t y, uint32_t scale,
                       uint16_t color, const char *text) {
  for (; *text; text++, x += 6 * scale) {
    unsigned char ch = (unsigned char)*text;
    if (ch >= sizeof(glyphs) / sizeof(*glyphs)) {
      continue;
    }
    const uint8_t *glyph = glyphs[ch];
    for (uint32_t row = 0; row < 7; row++) {
      for (uint32_t col = 0; col < 5; col++) {
        if (glyph[row] & (16u >> col)) {
          paint_rect(app, x + col * scale, y + row * scale, scale, scale,
                     color);
        }
      }
    }
  }
}

static void paint_centered(vt_app *app, uint32_t y, uint32_t scale,
                           uint16_t color, const char *text) {
  size_t length = strlen(text);
  if (!length) {
    return;
  }
  uint32_t width = (uint32_t)(6 * length - 1) * scale;
  uint32_t x =
      width < app->manifest.width ? (app->manifest.width - width) / 2 : 0;
  paint_text(app, x, y, scale, color, text);
}

static void paint_clock(vt_app *app, uint64_t pts_ns, uint32_t y,
                        uint32_t scale) {
  const char *label = "ELAPSED";
  uint64_t ms = (pts_ns - app->start_ns) / 1000000;
  if (!app->manual_clock) {
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) == 0 && now.tv_sec >= 0) {
      label = "UTC";
      ms = (uint64_t)(now.tv_sec % 86400) * 1000 +
           (uint64_t)now.tv_nsec / 1000000;
    }
  }
  char clock[13];
  snprintf(clock, sizeof(clock), "%02u:%02u:%02u.%03u",
           (unsigned)(ms / 3600000 % 24), (unsigned)(ms / 60000 % 60),
           (unsigned)(ms / 1000 % 60), (unsigned)(ms % 1000));
  paint_centered(app, y, scale, 0x9df3, label);
  paint_centered(app, y + 11 * scale, 2 * scale, 0xffff, clock);
}

static void paint_fps(vt_app *app, uint32_t y, uint32_t scale) {
  char fps[24] = "--.- FPS";
  if (app->have_fps) {
    snprintf(fps, sizeof(fps), "%u.%u FPS", app->fps_tenths / 10,
             app->fps_tenths % 10);
  }
  uint32_t text_width = (6 * (uint32_t)strlen(fps) - 1) * scale;
  uint32_t x = app->manifest.width - 16 * scale - text_width;
  paint_text(app, x, y, scale, 0x9df3, fps);
}

static void paint_joypad(vt_app *app, uint32_t x, uint32_t y, uint32_t scale,
                         uint16_t buttons, uint16_t accent) {
  /* bit order within the pattern controller mask */
  static const char labels[] = "ABCXYZUDLRSM";
  for (uint32_t bit = 0; bit < sizeof(labels) - 1; bit++) {
    bool pressed = (buttons & (1u << bit)) != 0;
    uint32_t gap = (bit >= 6 ? 3u : 0u) + (bit >= 10 ? 2u : 0u);
    uint32_t left = x + (8u * bit + gap) * scale;
    const char label[] = {labels[bit], '\0'};
    paint_rect(app, left, y, 7 * scale, 9 * scale, pressed ? accent : 0x31a8);
    paint_text(app, left + scale, y + scale, scale, pressed ? 0x0842 : 0xc638,
               label);
  }
}

static void paint_input(vt_app *app, size_t index, uint32_t x, uint32_t y,
                        uint32_t scale, uint32_t card_width) {
  const vt_endpoint *endpoint = &app->manifest.endpoints[index];
  uint64_t sequence = app->input_sequences[index];
  bool recent =
      sequence && app->tick - app->input_ticks[index] < INPUT_FLASH_TICKS;
  static const uint16_t accents[VT_MAX_ENDPOINTS] = {0x07ec, 0x4e9f, 0xe64b,
                                                     0xb495};
  static const char *const pad_labels[VT_MAX_ENDPOINTS] = {"PAD 1", "PAD 2",
                                                           "PAD 3", "PAD 4"};
  uint16_t accent = accents[index % VT_MAX_ENDPOINTS];
  const char *label = pad_labels[index % VT_MAX_ENDPOINTS];
  char detail[32] = {0};
  switch (endpoint->device) {
  case VT_DEVICE_GAMEPAD:
    break;
  case VT_DEVICE_KEYBOARD:
    label = "KEYBOARD";
    snprintf(detail, sizeof(detail), "KEY %02X %s", (unsigned)app->last_key,
             app->keys[app->last_key] ? "DOWN" : "UP");
    break;
  case VT_DEVICE_POINTER:
    label = "POINTER";
    snprintf(detail, sizeof(detail), "X%03u Y%03u %04X",
             (unsigned)app->pointer.x, (unsigned)app->pointer.y,
             (unsigned)app->pointer.buttons);
    break;
  case VT_DEVICE_TOUCH:
    break;
  }

  paint_rect(app, x, y, card_width, 38 * scale, 0x10a4);
  paint_rect(app, x + 5 * scale, y + 5 * scale, 5 * scale, 7 * scale,
             recent ? accent : 0x39c7);
  paint_text(app, x + 14 * scale, y + 5 * scale, scale, accent, label);
  bool joypad = endpoint->device == VT_DEVICE_GAMEPAD;
  if (joypad) {
    uint16_t buttons = app->pad_buttons[index];
    char mask[5];
    snprintf(mask, sizeof(mask), "%04X", (unsigned)buttons);
    paint_text(app, x + card_width - 28 * scale, y + 5 * scale, scale, 0x9df3,
               mask);
    paint_joypad(app, x + 5 * scale, y + 15 * scale, scale, buttons, accent);
  } else if (sequence) {
    paint_text(app, x + 5 * scale, y + 16 * scale, scale, 0xffff, detail);
  }

  char receipt[18] = "WAITING";
  if (sequence) {
    snprintf(receipt, sizeof(receipt), "#%016" PRIX64, sequence);
  }
  paint_text(app, x + 5 * scale, y + 27 * scale, scale, 0x9df3, receipt);
}

static void paint_overlay(vt_app *app, uint64_t pts_ns, uint32_t panel_top,
                          uint32_t scale) {
  uint32_t width = app->manifest.width;
  uint32_t margin = 8 * scale;
  uint32_t card_width = (width - 3 * margin) / 2;
  bool quad = app->manifest.endpoint_count > 2;
  uint32_t panel_height = (quad ? 122u : 82u) * scale;

  paint_rect(app, margin, panel_top, width - 2 * margin, panel_height, 0x0842);
  paint_clock(app, pts_ns, panel_top + 8 * scale, scale);
  paint_fps(app, panel_top + 8 * scale, scale);
  paint_input(app, 0, margin, panel_top + 42 * scale, scale, card_width);
  paint_input(app, 1, 2 * margin + card_width, panel_top + 42 * scale, scale,
              card_width);
  if (quad) {
    paint_input(app, 2, margin, panel_top + 82 * scale, scale, card_width);
    paint_input(app, 3, 2 * margin + card_width, panel_top + 82 * scale, scale,
                card_width);
  }
}

static void emit_video(vt_app *app, uint64_t pts_ns, bool flash) {
  uint32_t width = app->manifest.width;
  uint32_t height = app->manifest.height;

  /* small network test card keeps input and tick indicators without overlay */
  bool overlay = width >= 256;
  uint32_t scale = overlay ? width / 256 : 1;
  bool quad = app->manifest.endpoint_count > 2;
  uint32_t panel_top =
      overlay ? height - (quad ? 133u : 93u) * scale - 12 : height;

  paint_test_card(app, panel_top, scale);
  if (flash) {
    paint_rect(app, 0, 16, width, 16, 0xffff);
  }
  if (app->manifest.endpoints[0].device == VT_DEVICE_GAMEPAD) {
    uint32_t cell = width / 32;
    if (quad) {
      for (uint32_t pad = 0; pad < app->manifest.endpoint_count; pad++) {
        uint32_t y = (pad / 2) * 8;
        for (uint32_t bit = 0; bit < 16; bit++) {
          uint16_t color = (app->pad_buttons[pad] & (1u << bit)) ? 0x07e0 : 0;
          paint_rect(app, ((pad % 2) * 16 + bit) * cell, y, cell, 8, color);
        }
      }
    } else {
      for (uint32_t pad = 0; pad < 2; pad++) {
        for (uint32_t bit = 0; bit < 16; bit++) {
          uint16_t color = (app->pad_buttons[pad] & (1u << bit)) ? 0x07e0 : 0;
          paint_rect(app, (pad * 16 + bit) * cell, 0, cell, 16, color);
        }
      }
    }
  } else {
    for (uint32_t key = 0; key < KEY_COUNT; key++) {
      uint16_t color = app->keys[key] ? 0x07e0 : 0;
      paint_rect(app, key % GRID_COLUMNS * 4, 32 + key / GRID_COLUMNS * 4, 4, 4,
                 color);
    }
  }
  if (overlay) {
    paint_overlay(app, pts_ns, panel_top, scale);
  }
  if (app->pointer.visible) {
    uint16_t color = app->pointer.buttons ? 0xf800 : 0xffe0;
    paint_rect(app, app->pointer.x, app->pointer.y, 5, 5, color);
  }
  /* show the low 32 bits of the tick as a row of binary indicators */
  for (uint32_t bit = 0; bit < 32; bit++) {
    uint16_t color = (app->tick & (UINT64_C(1) << bit)) ? 0xffff : 0;
    uint32_t cell = overlay ? 4 : 2;
    paint_rect(app, bit * cell, height - 4, cell, 4, color);
  }

  if (app->camera_ready) {
    app->pixels[(size_t)width * height - 1] = app->camera_pixel;
    app->camera_ready = false;
  }
  vt_video frame = {
      .pixels = app->pixels,
      .width = width,
      .height = height,
      .pitch_bytes = width * sizeof(*app->pixels),
      .index = app->tick,
      .pts_ns = pts_ns,
      .echo_count = app->manifest.endpoint_count,
  };
  for (size_t index = 0; index < frame.echo_count; index++) {
    frame.echoes[index] = (vt_input_echo){
        app->manifest.endpoints[index].endpoint, app->input_sequences[index]};
  }
  app->outputs.video(app->outputs.context, app->outputs.generation, &frame);
}

static void emit_audio(vt_app *app, uint64_t pts_ns, bool flash) {
  int16_t samples[SAMPLES_PER_TICK * 2] = {0};
  if (flash) {
    for (size_t frame = 0; frame < 48; frame++) {
      int16_t click = frame < 24 ? 10000 : -10000;
      samples[frame * 2] = click;
      samples[frame * 2 + 1] = click;
    }
  }

  if (app->microphone_ready) {
    memcpy(samples, app->microphone_samples, sizeof(app->microphone_samples));
    app->microphone_ready = false;
  }
  vt_audio block = {samples, SAMPLES_PER_TICK, app->tick * SAMPLES_PER_TICK,
                    pts_ns};
  app->outputs.audio(app->outputs.context, app->outputs.generation, &block);
}

static void measure_fps(vt_app *app, uint64_t now_ns) {
  if (now_ns <= app->fps_window_ns) {
    return;
  }
  uint64_t span_ns = now_ns - app->fps_window_ns;
  if (span_ns >= UINT64_C(1000000000)) {
    /* count produced frames over monotonic time, including producer stalls */
    double tenths = (double)(app->tick - app->fps_window_tick) * 10000000000.0 /
                    (double)span_ns;
    app->fps_tenths = tenths >= 9999.0 ? 9999 : (unsigned)(tenths + 0.5);
    app->fps_window_ns = now_ns;
    app->fps_window_tick = app->tick;
    app->have_fps = true;
  }
}

static int pattern_step(vt_app *app, uint64_t now_ns, uint64_t *next_wake_ns) {
  if (!app->started) {
    app->next_wake_ns = now_ns;
    app->start_ns = now_ns;
    app->fps_window_ns = now_ns;
    app->started = true;
  }

  if (now_ns >= app->next_wake_ns) {
    /* 60 Hz advances by 50 ms every three ticks without rounding drift */
    uint64_t interval_ns = 16666666 + (app->tick % 3 != 0);
    if (!app->manual_clock && now_ns > app->next_wake_ns + interval_ns) {
      app->next_wake_ns = now_ns;
    }
    if (app->next_wake_ns > UINT64_MAX - interval_ns) {
      return -1;
    }
    bool flash = app->tick % TICKS_PER_SECOND == 0;
    if (app->outputs.video) {
      measure_fps(app, now_ns);
      emit_video(app, app->next_wake_ns, flash);
    }
    if (app->outputs.audio) {
      emit_audio(app, app->next_wake_ns, flash);
    }
    app->tick++;
    app->next_wake_ns += interval_ns;
  }

  *next_wake_ns = app->next_wake_ns;
  return 0;
}

static void pattern_close(vt_app *app) {
  free(app->pixels);
  free(app);
}

const vt_app_ops_v1 vt_pattern_ops = {
    .version = VT_APP_VERSION,
    .open = pattern_open,
    .describe = pattern_describe,
    .input = pattern_input,
    .reset_seat = pattern_reset_seat,
    .bind_media = pattern_bind_media,
    .media = pattern_media,
    .step = pattern_step,
    .close = pattern_close,
};
