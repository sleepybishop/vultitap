#define _POSIX_C_SOURCE 200809L

#include "test_app.h"
#include "fabric/stream_source.h"
#include "ipc/record.h"
#include "media/compact.h"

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

enum {
  STREAM_SUMMARY,
  STREAM_FRONT_RAW,
  STREAM_AFT_RAW,
  STREAM_AFT_ZSTD,
  STREAM_TRACKS
};
enum {
  STREAM_FRAME_BYTES = VT_TEST_STREAMS_WIDTH * VT_TEST_STREAMS_HEIGHT * 2,
  STREAM_HZ = 10,
};

enum {
  DF_W = 256,
  DF_H = 192,
  DF_BYTES = DF_W * DF_H * 2,
  DF_FPS = 30,
  DF_AUDIO_RATE = 32000,
  DF_AUDIO_BLOCK = DF_AUDIO_RATE / DF_FPS,
};

typedef enum {
  TEST_KIND_PATTERN = 0,
  TEST_KIND_STREAMS = 1,
  TEST_KIND_DUAL_SCREEN = 2,
} test_app_kind;

typedef enum {
  PATTERN_DUAL_PAD = 0,
  PATTERN_KEYBOARD_POINTER = 1,
  PATTERN_QUAD_PAD = 2,
} pattern_layout;

typedef struct {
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
  char declared_val[64];
  uint64_t declared_seq;
  unsigned declared_resets;
} pattern_state;

typedef struct {
  vt_stream_source *streams;
  uint64_t generation, sequence, next_ns;
  size_t count, compressed_size;
  uint8_t front[STREAM_FRAME_BYTES], aft[STREAM_FRAME_BYTES];
  uint8_t compressed[STREAM_FRAME_BYTES];
} streams_state;

typedef struct {
  vt_stream_source *streams;
  const vt_test_dual_config *config;
  vt_outputs outputs;
  uint64_t generation, tick, next_wake_ns, first_sample;
  uint16_t buttons;
  int16_t touch_x, touch_y;
  bool touch_pressed;
  uint64_t mic_lease;
  uint16_t mic_peak;
  uint64_t mic_blocks;
  uint8_t *buf; /* top, bottom, compressed (3 * DF_BYTES) */
  vt_compact_encoder *encoder;
  int16_t pcm[DF_AUDIO_BLOCK * 2];
} dual_state;

struct vt_app {
  test_app_kind kind;
  union {
    pattern_state pattern;
    streams_state streams;
    dual_state dual;
  } u;
};

/* returns 1 if key found and copied, 0 if absent, -1 if value overflows cap */
static int config_kv_status(const char *cfg, const char *key, char *out,
                            size_t cap) {
  if (!cfg || !key || !out || !cap) {
    return 0;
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
        return -1;
      }
      memcpy(out, p + klen + 1, vlen);
      out[vlen] = '\0';
      return 1;
    }
    p = nl ? nl + 1 : p + len;
  }
  return 0;
}

static bool config_kv(const char *cfg, const char *key, char *out, size_t cap) {
  return config_kv_status(cfg, key, out, cap) == 1;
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

/* --- pattern mode --- */

static int pattern_open(vt_app *app, const vt_config *config,
                        const vt_outputs *outputs) {
  pattern_state *p = &app->u.pattern;
  uint32_t width = config->width;
  uint32_t height = config->height;
  uint32_t audio = 1;
  (void)parse_u32_opt(config->config_text, "audio", &audio);
  if (width == 0 && height == 0) {
    width = 256;
    height = 224;
    (void)parse_u32_opt(config->config_text, "width", &width);
    (void)parse_u32_opt(config->config_text, "height", &height);
  }
  pattern_layout layout = PATTERN_DUAL_PAD;
  char layout_name[32];
  int lstat = config_kv_status(config->config_text, "layout", layout_name,
                               sizeof(layout_name));
  if (lstat < 0) {
    return -1;
  }
  if (lstat == 1) {
    if (!strcmp(layout_name, "quad-pad")) {
      layout = PATTERN_QUAD_PAD;
    } else if (!strcmp(layout_name, "dual-pad")) {
      layout = PATTERN_DUAL_PAD;
    } else if (!strcmp(layout_name, "keyboard-pointer")) {
      layout = PATTERN_KEYBOARD_POINTER;
    } else {
      fprintf(stderr, "unsupported pattern layout %s\n", layout_name);
      return -1;
    }
  }
  bool supported_size = (width == 64 && height == 56) ||
                        (width == 256 && height == 224) ||
                        (width == 640 && height == 360);
  if (!supported_size) {
    fprintf(stderr,
            "unsupported pattern size %ux%u (expected 64x56, 256x224, or "
            "640x360)\n",
            width, height);
    return -1;
  }

  p->pixels = malloc((size_t)width * height * sizeof(*p->pixels));
  if (!p->pixels) {
    return -1;
  }

  p->manifest = (vt_manifest){
      .width = width,
      .height = height,
      .ticks_per_second = TICKS_PER_SECOND,
      .audio_rate = audio ? AUDIO_RATE : 0,
      .endpoint_count = 2,
      .camera = true,
      .microphone = audio != 0,
      .endpoints = {{1, 1, VT_DEVICE_GAMEPAD}, {2, 2, VT_DEVICE_GAMEPAD}},
  };
  if (layout == PATTERN_KEYBOARD_POINTER) {
    p->manifest.endpoints[0] = (vt_endpoint){1, 1, VT_DEVICE_KEYBOARD};
    p->manifest.endpoints[1] = (vt_endpoint){1, 2, VT_DEVICE_POINTER};
    if (config->config_text && strstr(config->config_text, "mixed=1")) {
      p->manifest.endpoint_count = 4;
      p->manifest.endpoints[2] = (vt_endpoint){1, 3, VT_DEVICE_GAMEPAD};
      p->manifest.endpoints[3] = (vt_endpoint){1, 4, VT_DEVICE_TOUCH};
    }
  } else if (layout == PATTERN_QUAD_PAD) {
    p->manifest.endpoint_count = VT_MAX_ENDPOINTS;
    for (uint32_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
      p->manifest.endpoints[i] = (vt_endpoint){i + 1, i + 1, VT_DEVICE_GAMEPAD};
    }
  }
  p->outputs = *outputs;
  p->manual_clock = config->manual_clock;
  if (config->streams && config->config_text &&
      strstr(config->config_text, "inputs=1")) {
    vt_input_offer in = {
        .name = "assist/hold",
        .label = "Held test input",
        .purpose = "control",
        .schema = "text-v1",
        .contract = VT_INPUT_CONTRACT_HELD,
        .expiry_ms = 120,
        .max_bytes = 32,
    };
    vt_command_offer cmd = {
        .name = "ping",
        .label = "Ping",
        .req_schema = "text-v1",
        .resp_schema = "text-v1",
    };
    if (!vt_stream_source_declare_catalog(config->streams, outputs->generation,
                                          NULL, 0, &in, 1, &cmd, 1)) {
      free(p->pixels);
      p->pixels = NULL;
      return -1;
    }
  }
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

static bool pattern_input(pattern_state *p, const vt_input *input) {
  if (input->endpoint == 0 || input->endpoint > p->manifest.endpoint_count ||
      input->sequence == 0) {
    return false;
  }
  size_t index = input->endpoint - 1;
  const vt_endpoint *endpoint = &p->manifest.endpoints[index];
  if (input->seat != endpoint->seat || input->device != endpoint->device) {
    return false;
  }

  switch (input->device) {
  case VT_DEVICE_GAMEPAD:
    p->pad_buttons[index] = input->state.pad_buttons;
    break;
  case VT_DEVICE_KEYBOARD:
    p->last_key = input->state.key.code;
    p->keys[p->last_key] = input->state.key.pressed;
    break;
  case VT_DEVICE_POINTER:
    if (input->state.pointer.absolute) {
      p->pointer.x = p->manifest.width > 1
                         ? (uint32_t)input->state.pointer.x *
                               (p->manifest.width - 1) / 65535u
                         : 0;
      p->pointer.y = p->manifest.height > 1
                         ? (uint32_t)input->state.pointer.y *
                               (p->manifest.height - 1) / 65535u
                         : 0;
    } else {
      p->pointer.x = move_pointer(p->pointer.x, input->state.pointer.dx,
                                  p->manifest.width);
      p->pointer.y = move_pointer(p->pointer.y, input->state.pointer.dy,
                                  p->manifest.height);
    }
    p->pointer.buttons = input->state.pointer.buttons;
    p->pointer.visible = true;
    break;
  case VT_DEVICE_TOUCH:
    break;
  case VT_DEVICE_PEN:
    return false;
  }
  p->input_sequences[index] = input->sequence;
  p->input_ticks[index] = p->tick;
  return true;
}

static int pattern_reset_seat(pattern_state *p, uint32_t seat) {
  for (size_t index = 0; index < p->manifest.endpoint_count; index++) {
    const vt_endpoint *endpoint = &p->manifest.endpoints[index];
    if (endpoint->seat != seat) {
      continue;
    }
    p->input_sequences[index] = 0;
    switch (endpoint->device) {
    case VT_DEVICE_GAMEPAD:
      p->pad_buttons[index] = 0;
      break;
    case VT_DEVICE_KEYBOARD:
      memset(p->keys, 0, sizeof(p->keys));
      break;
    case VT_DEVICE_POINTER:
      memset(&p->pointer, 0, sizeof(p->pointer));
      break;
    case VT_DEVICE_TOUCH:
    case VT_DEVICE_PEN:
      break;
    }
  }
  return 0;
}

static int pattern_bind_media(pattern_state *p, vt_media_endpoint endpoint,
                              uint64_t lease) {
  switch (endpoint) {
  case VT_MEDIA_CAMERA:
    p->camera_lease = lease;
    p->camera_ready = false;
    return 0;
  case VT_MEDIA_MICROPHONE:
    p->microphone_lease = lease;
    p->microphone_ready = false;
    return 0;
  }
  return -1;
}

static bool pattern_media(pattern_state *p, uint64_t lease,
                          const vt_media_input *media) {
  if (lease == 0) {
    return false;
  }
  switch (media->endpoint) {
  case VT_MEDIA_CAMERA:
    if (lease != p->camera_lease) {
      return false;
    }
    p->camera_pixel = media->data.video.pixels[0];
    p->camera_ready = true;
    return true;
  case VT_MEDIA_MICROPHONE:
    if (lease != p->microphone_lease) {
      return false;
    }
    memcpy(p->microphone_samples, media->data.audio.samples,
           sizeof(p->microphone_samples));
    p->microphone_ready = true;
    return true;
  }
  return false;
}

static void paint_rect(pattern_state *p, uint32_t x, uint32_t y, uint32_t width,
                       uint32_t height, uint16_t color) {
  uint32_t pitch = p->manifest.width;
  for (uint32_t row = y; row < y + height && row < p->manifest.height; row++) {
    for (uint32_t col = x; col < x + width && col < pitch; col++) {
      p->pixels[(size_t)row * pitch + col] = color;
    }
  }
}

#define RGB565(rgb)                                                            \
  ((((rgb) >> 8) & 0xf800) | (((rgb) >> 5) & 0x07e0) | (((rgb) >> 3) & 0x001f))

static void paint_bars(pattern_state *p, uint32_t y, uint32_t height,
                       const uint16_t *colors, size_t count) {
  uint32_t width = p->manifest.width;
  for (size_t i = 0; i < count; i++) {
    uint32_t left = (uint32_t)(width * i / count);
    uint32_t right = (uint32_t)(width * (i + 1) / count);
    paint_rect(p, left, y, right - left, height, colors[i]);
  }
}

static void paint_test_card(pattern_state *p, uint32_t panel_top,
                            uint32_t scale) {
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
  uint32_t width = p->manifest.width;
  uint32_t bar_end = panel_top - 20 * scale;
  paint_bars(p, 0, bar_end, color_bars,
             sizeof(color_bars) / sizeof(*color_bars));
  paint_bars(p, bar_end, 10 * scale, reference_bars,
             sizeof(reference_bars) / sizeof(*reference_bars));
  paint_bars(p, bar_end + 10 * scale, 10 * scale, luma_bars,
             sizeof(luma_bars) / sizeof(*luma_bars));
  paint_rect(p, 0, panel_top, width, p->manifest.height - panel_top,
             RGB565(0x2e3440));

  /* moving marker makes repeated or frozen frames visible between flashes */
  uint32_t marker_width = 8 * scale;
  uint32_t marker_x =
      (uint32_t)((width - marker_width) * (p->tick % TICKS_PER_SECOND) /
                 (TICKS_PER_SECOND - 1));
  paint_rect(p, marker_x, bar_end - 5 * scale, marker_width, 5 * scale,
             RGB565(0x2e3440));
  paint_rect(p, marker_x + 2 * scale, bar_end - 4 * scale, 4 * scale, 3 * scale,
             RGB565(0xeceff4));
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

static void paint_text(pattern_state *p, uint32_t x, uint32_t y, uint32_t scale,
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
          paint_rect(p, x + col * scale, y + row * scale, scale, scale, color);
        }
      }
    }
  }
}

static void paint_centered(pattern_state *p, uint32_t y, uint32_t scale,
                           uint16_t color, const char *text) {
  size_t length = strlen(text);
  if (!length) {
    return;
  }
  uint32_t width = (uint32_t)(6 * length - 1) * scale;
  uint32_t x = width < p->manifest.width ? (p->manifest.width - width) / 2 : 0;
  paint_text(p, x, y, scale, color, text);
}

static void paint_clock(pattern_state *p, uint64_t pts_ns, uint32_t y,
                        uint32_t scale) {
  const char *label = "ELAPSED";
  uint64_t ms = (pts_ns - p->start_ns) / 1000000;
  if (!p->manual_clock) {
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
  paint_centered(p, y, scale, 0x9df3, label);
  paint_centered(p, y + 11 * scale, 2 * scale, 0xffff, clock);
}

static void paint_fps(pattern_state *p, uint32_t y, uint32_t scale) {
  char fps[24] = "--.- FPS";
  if (p->have_fps) {
    snprintf(fps, sizeof(fps), "%u.%u FPS", p->fps_tenths / 10,
             p->fps_tenths % 10);
  }
  uint32_t text_width = (6 * (uint32_t)strlen(fps) - 1) * scale;
  uint32_t x = p->manifest.width - 16 * scale - text_width;
  paint_text(p, x, y, scale, 0x9df3, fps);
}

static void paint_joypad(pattern_state *p, uint32_t x, uint32_t y,
                         uint32_t scale, uint16_t buttons, uint16_t accent) {
  /* bit order within the pattern controller mask */
  static const char labels[] = "ABCXYZUDLRSM";
  for (uint32_t bit = 0; bit < sizeof(labels) - 1; bit++) {
    bool pressed = (buttons & (1u << bit)) != 0;
    uint32_t gap = (bit >= 6 ? 3u : 0u) + (bit >= 10 ? 2u : 0u);
    uint32_t left = x + (8u * bit + gap) * scale;
    const char label[] = {labels[bit], '\0'};
    paint_rect(p, left, y, 7 * scale, 9 * scale, pressed ? accent : 0x31a8);
    paint_text(p, left + scale, y + scale, scale, pressed ? 0x0842 : 0xc638,
               label);
  }
}

static void paint_input(pattern_state *p, size_t index, uint32_t x, uint32_t y,
                        uint32_t scale, uint32_t card_width) {
  const vt_endpoint *endpoint = &p->manifest.endpoints[index];
  uint64_t sequence = p->input_sequences[index];
  bool recent = sequence && p->tick - p->input_ticks[index] < INPUT_FLASH_TICKS;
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
    snprintf(detail, sizeof(detail), "KEY %02X %s", (unsigned)p->last_key,
             p->keys[p->last_key] ? "DOWN" : "UP");
    break;
  case VT_DEVICE_POINTER:
    label = "POINTER";
    snprintf(detail, sizeof(detail), "X%03u Y%03u %04X", (unsigned)p->pointer.x,
             (unsigned)p->pointer.y, (unsigned)p->pointer.buttons);
    break;
  case VT_DEVICE_TOUCH:
  case VT_DEVICE_PEN:
    break;
  }

  paint_rect(p, x, y, card_width, 38 * scale, 0x10a4);
  paint_rect(p, x + 5 * scale, y + 5 * scale, 5 * scale, 7 * scale,
             recent ? accent : 0x39c7);
  paint_text(p, x + 14 * scale, y + 5 * scale, scale, accent, label);
  bool joypad = endpoint->device == VT_DEVICE_GAMEPAD;
  if (joypad) {
    uint16_t buttons = p->pad_buttons[index];
    char mask[5];
    snprintf(mask, sizeof(mask), "%04X", (unsigned)buttons);
    paint_text(p, x + card_width - 28 * scale, y + 5 * scale, scale, 0x9df3,
               mask);
    paint_joypad(p, x + 5 * scale, y + 15 * scale, scale, buttons, accent);
  } else if (sequence) {
    paint_text(p, x + 5 * scale, y + 16 * scale, scale, 0xffff, detail);
  }

  char receipt[18] = "WAITING";
  if (sequence) {
    snprintf(receipt, sizeof(receipt), "#%016" PRIX64, sequence);
  }
  paint_text(p, x + 5 * scale, y + 27 * scale, scale, 0x9df3, receipt);
}

static void paint_overlay(pattern_state *p, uint64_t pts_ns, uint32_t panel_top,
                          uint32_t scale) {
  uint32_t width = p->manifest.width;
  uint32_t margin = 8 * scale;
  uint32_t card_width = (width - 3 * margin) / 2;
  bool quad = p->manifest.endpoint_count > 2;
  uint32_t panel_height = (quad ? 122u : 82u) * scale;

  paint_rect(p, margin, panel_top, width - 2 * margin, panel_height, 0x0842);
  paint_clock(p, pts_ns, panel_top + 8 * scale, scale);
  paint_fps(p, panel_top + 8 * scale, scale);
  paint_input(p, 0, margin, panel_top + 42 * scale, scale, card_width);
  paint_input(p, 1, 2 * margin + card_width, panel_top + 42 * scale, scale,
              card_width);
  if (quad) {
    paint_input(p, 2, margin, panel_top + 82 * scale, scale, card_width);
    paint_input(p, 3, 2 * margin + card_width, panel_top + 82 * scale, scale,
                card_width);
  }
}

static void emit_video(pattern_state *p, uint64_t pts_ns, bool flash) {
  uint32_t width = p->manifest.width;
  uint32_t height = p->manifest.height;

  /* small network test card keeps input and tick indicators without overlay */
  bool overlay = width >= 256;
  uint32_t scale = overlay ? width / 256 : 1;
  bool quad = p->manifest.endpoint_count > 2;
  uint32_t panel_top =
      overlay ? height - (quad ? 133u : 93u) * scale - 12 : height;

  paint_test_card(p, panel_top, scale);
  if (flash) {
    paint_rect(p, 0, 16, width, 16, 0xffff);
  }
  if (p->manifest.endpoints[0].device == VT_DEVICE_GAMEPAD) {
    uint32_t cell = width / 32;
    if (quad) {
      for (uint32_t pad = 0; pad < p->manifest.endpoint_count; pad++) {
        uint32_t y = (pad / 2) * 8;
        for (uint32_t bit = 0; bit < 16; bit++) {
          uint16_t color = (p->pad_buttons[pad] & (1u << bit)) ? 0x07e0 : 0;
          paint_rect(p, ((pad % 2) * 16 + bit) * cell, y, cell, 8, color);
        }
      }
    } else {
      for (uint32_t pad = 0; pad < 2; pad++) {
        for (uint32_t bit = 0; bit < 16; bit++) {
          uint16_t color = (p->pad_buttons[pad] & (1u << bit)) ? 0x07e0 : 0;
          paint_rect(p, (pad * 16 + bit) * cell, 0, cell, 16, color);
        }
      }
    }
  } else {
    for (uint32_t key = 0; key < KEY_COUNT; key++) {
      uint16_t color = p->keys[key] ? 0x07e0 : 0;
      paint_rect(p, key % GRID_COLUMNS * 4, 32 + key / GRID_COLUMNS * 4, 4, 4,
                 color);
    }
  }
  if (overlay) {
    paint_overlay(p, pts_ns, panel_top, scale);
  }
  if (p->pointer.visible) {
    uint16_t color = p->pointer.buttons ? 0xf800 : 0xffe0;
    paint_rect(p, p->pointer.x, p->pointer.y, 5, 5, color);
  }
  /* show the low 32 bits of the tick as a row of binary indicators */
  for (uint32_t bit = 0; bit < 32; bit++) {
    uint16_t color = (p->tick & (UINT64_C(1) << bit)) ? 0xffff : 0;
    uint32_t cell = overlay ? 4 : 2;
    paint_rect(p, bit * cell, height - 4, cell, 4, color);
  }

  if (p->camera_ready) {
    p->pixels[(size_t)width * height - 1] = p->camera_pixel;
    p->camera_ready = false;
  }
  vt_video frame = {
      .pixels = p->pixels,
      .width = width,
      .height = height,
      .pitch_bytes = width * sizeof(*p->pixels),
      .index = p->tick,
      .pts_ns = pts_ns,
      .echo_count = p->manifest.endpoint_count,
  };
  for (size_t index = 0; index < frame.echo_count; index++) {
    frame.echoes[index] = (vt_input_echo){p->manifest.endpoints[index].endpoint,
                                          p->input_sequences[index]};
  }
  p->outputs.video(p->outputs.context, p->outputs.generation, &frame);
}

static void emit_audio(pattern_state *p, uint64_t pts_ns, bool flash) {
  int16_t samples[SAMPLES_PER_TICK * 2] = {0};
  if (flash) {
    for (size_t frame = 0; frame < 48; frame++) {
      int16_t click = frame < 24 ? 10000 : -10000;
      samples[frame * 2] = click;
      samples[frame * 2 + 1] = click;
    }
  }

  if (p->microphone_ready) {
    memcpy(samples, p->microphone_samples, sizeof(p->microphone_samples));
    p->microphone_ready = false;
  }
  vt_audio block = {samples, SAMPLES_PER_TICK, p->tick * SAMPLES_PER_TICK,
                    pts_ns};
  p->outputs.audio(p->outputs.context, p->outputs.generation, &block);
}

static void measure_fps(pattern_state *p, uint64_t now_ns) {
  if (now_ns <= p->fps_window_ns) {
    return;
  }
  uint64_t span_ns = now_ns - p->fps_window_ns;
  if (span_ns >= UINT64_C(1000000000)) {
    /* count produced frames over monotonic time, including producer stalls */
    double tenths = (double)(p->tick - p->fps_window_tick) * 10000000000.0 /
                    (double)span_ns;
    p->fps_tenths = tenths >= 9999.0 ? 9999 : (unsigned)(tenths + 0.5);
    p->fps_window_ns = now_ns;
    p->fps_window_tick = p->tick;
    p->have_fps = true;
  }
}

static int pattern_step(pattern_state *p, uint64_t now_ns,
                        uint64_t *next_wake_ns) {
  if (!p->started) {
    p->next_wake_ns = now_ns;
    p->start_ns = now_ns;
    p->fps_window_ns = now_ns;
    p->started = true;
  }

  if (now_ns >= p->next_wake_ns) {
    /* 60 Hz advances by 50 ms every three ticks without rounding drift */
    uint64_t interval_ns = 16666666 + (p->tick % 3 != 0);
    if (!p->manual_clock && now_ns > p->next_wake_ns + interval_ns) {
      p->next_wake_ns = now_ns;
    }
    if (p->next_wake_ns > UINT64_MAX - interval_ns) {
      return -1;
    }
    bool flash = p->tick % TICKS_PER_SECOND == 0;
    if (p->outputs.video) {
      measure_fps(p, now_ns);
      emit_video(p, p->next_wake_ns, flash);
    }
    if (p->manifest.audio_rate && p->outputs.audio) {
      emit_audio(p, p->next_wake_ns, flash);
    }
    p->tick++;
    p->next_wake_ns += interval_ns;
  }

  *next_wake_ns = p->next_wake_ns;
  return 0;
}

/* --- typed streams mode --- */

static bool streams_configure(streams_state *s, const char *text,
                              bool allow_default) {
  char mode[16];
  int st = config_kv_status(text, "mode", mode, sizeof(mode));
  if (st < 0) {
    return false;
  }
  if (st == 0) {
    if (!allow_default) {
      return false;
    }
    strcpy(mode, "both");
  }
  vt_stream_offer tracks[STREAM_TRACKS] = {
      [STREAM_SUMMARY] = {.name = "sensors/summary",
                          .stream = "telemetry/samples",
                          .type = QLINQ_CONTENT_DATA,
                          .delivery = QLINQ_DELIVERY_DATAGRAM,
                          .label = "Aggregated telemetry",
                          .purpose = "telemetry",
                          .aggregation = "combined",
                          .schema = "samples-v1"},
      [STREAM_FRONT_RAW] = {.name = "cam/1/raw",
                            .stream = "camera/front",
                            .label = "Forward camera",
                            .facing = "front",
                            .codec = "rgb565"},
      [STREAM_AFT_RAW] = {.name = "cam/2/raw",
                          .stream = "camera/aft",
                          .label = "Aft camera",
                          .facing = "aft",
                          .codec = "rgb565"}};
  tracks[STREAM_AFT_ZSTD] = tracks[STREAM_AFT_RAW];
  strcpy(tracks[STREAM_AFT_ZSTD].name, "cam/2/zstd");
  strcpy(tracks[STREAM_AFT_ZSTD].codec, "zstd");
  for (size_t i = STREAM_FRONT_RAW; i < STREAM_TRACKS; ++i) {
    tracks[i].type = QLINQ_CONTENT_VIDEO;
    tracks[i].delivery = QLINQ_DELIVERY_FIXEDRATE;
    strcpy(tracks[i].purpose, "camera");
    strcpy(tracks[i].schema, "video-v1");
    tracks[i].width = VT_TEST_STREAMS_WIDTH;
    tracks[i].height = VT_TEST_STREAMS_HEIGHT;
  }

  /* each mode exposes a prefix of the same sample slots */
  size_t count;
  if (!strcmp(mode, "both")) {
    count = s->compressed_size ? STREAM_TRACKS : STREAM_AFT_ZSTD;
  } else if (!strcmp(mode, "raw")) {
    count = STREAM_AFT_ZSTD;
  } else if (!strcmp(mode, "front")) {
    count = STREAM_AFT_RAW;
  } else if (!strcmp(mode, "renamed")) {
    count = STREAM_AFT_ZSTD;
    strcpy(tracks[STREAM_AFT_RAW].name, "camera/rear/raw");
  } else if (!strcmp(mode, "empty")) {
    count = 0;
  } else {
    return false;
  }
  if (!vt_stream_source_declare(s->streams, s->generation, tracks, count)) {
    return false;
  }
  s->count = count;
  return true;
}

static int streams_open(vt_app *app, const vt_config *config,
                        const vt_outputs *outputs) {
  if (!config->streams) {
    return -1;
  }
  streams_state *s = &app->u.streams;
  s->streams = config->streams;
  s->generation = outputs->generation;
  for (size_t i = 0; i < STREAM_FRAME_BYTES; i += 2) {
    vt_put16(s->front + i, 0x001f);
    vt_put16(s->aft + i, 0xf800);
  }
  if (vt_compact_available()) {
    vt_compact_encoder *encoder = NULL;
    s->compressed_size = vt_compact_encode(
        &encoder, s->compressed, sizeof(s->compressed), s->aft, sizeof(s->aft));
    vt_compact_close(encoder);
    if (!s->compressed_size) {
      return -1;
    }
  }
  if (!streams_configure(s, config->config_text, true)) {
    return -1;
  }
  return 0;
}

static int streams_step(streams_state *s, uint64_t now_ns,
                        uint64_t *next_wake_ns) {
  if (now_ns >= s->next_ns) {
    static const char json[] = "{\"speed_mm_s\":500,\"battery_mv\":12800}";
    const struct {
      const void *bytes;
      size_t size;
    } samples[STREAM_TRACKS] = {
        [STREAM_SUMMARY] = {json, sizeof(json) - 1},
        [STREAM_FRONT_RAW] = {s->front, sizeof(s->front)},
        [STREAM_AFT_RAW] = {s->aft, sizeof(s->aft)},
        [STREAM_AFT_ZSTD] = {s->compressed, s->compressed_size}};
    s->sequence++;
    for (size_t i = 0; i < s->count; i++) {
      if (!vt_stream_source_post(s->streams, s->generation, i, s->sequence,
                                 now_ns, i != STREAM_SUMMARY, samples[i].bytes,
                                 samples[i].size)) {
        return -1;
      }
    }
    s->next_ns = now_ns + UINT64_C(1000000000) / STREAM_HZ;
  }
  *next_wake_ns = s->next_ns;
  return 0;
}

/* --- dual-screen mode --- */

static int dual_open(vt_app *app, const vt_config *config,
                     const vt_outputs *outputs) {
  if (!config->streams || !outputs) {
    return -1;
  }
  dual_state *d = &app->u.dual;
  d->buf = calloc(3, DF_BYTES);
  if (!d->buf) {
    return -1;
  }
  d->streams = config->streams;
  d->config = config->options;
  d->outputs = *outputs;
  d->generation = outputs->generation;

  const vt_stream_offer raw[2] = {
      {.name = "screen/top/raw",
       .stream = "screen/top",
       .label = "Top display",
       .purpose = "display",
       .schema = "video-v1",
       .codec = "rgb565",
       .type = QLINQ_CONTENT_VIDEO,
       .delivery = QLINQ_DELIVERY_FIXEDRATE,
       .width = DF_W,
       .height = DF_H},
      {.name = "screen/bottom/raw",
       .stream = "screen/bottom",
       .label = "Bottom display",
       .purpose = "display",
       .schema = "video-v1",
       .codec = "rgb565",
       .type = QLINQ_CONTENT_VIDEO,
       .delivery = QLINQ_DELIVERY_FIXEDRATE,
       .width = DF_W,
       .height = DF_H},
  };
  const char *compact_names[] = {"screen/top/zstd", "screen/bottom/zstd"};
  vt_stream_offer offers[4];
  size_t count = 0;
  for (size_t i = 0; i < 2; ++i) {
    if (vt_compact_available()) {
      offers[count] = raw[i];
      strcpy(offers[count].name, compact_names[i]);
      strcpy(offers[count].codec, "zstd");
      ++count;
    }
    offers[count++] = raw[i];
  }
  if (!vt_stream_source_declare(d->streams, d->generation, offers, count)) {
    free(d->buf);
    d->buf = NULL;
    return -1;
  }
  return 0;
}

static bool dual_input(dual_state *d, const vt_input *input) {
  if (input->device == VT_DEVICE_GAMEPAD) {
    d->buttons = input->state.pad_buttons;
    return true;
  }
  if (input->device == VT_DEVICE_TOUCH) {
    d->touch_x = input->state.touch.x;
    d->touch_y = input->state.touch.y;
    d->touch_pressed = input->state.touch.pressed;
    return true;
  }
  return false;
}

static int dual_reset_seat(dual_state *d, uint32_t seat) {
  if (seat == 1) {
    d->buttons = 0;
    d->touch_pressed = false;
    d->touch_x = 0;
    d->touch_y = 0;
  }
  return 0;
}

static int dual_bind_media(dual_state *d, vt_media_endpoint ep,
                           uint64_t lease) {
  if (ep != VT_MEDIA_MICROPHONE) {
    return -1;
  }
  d->mic_lease = lease;
  if (!lease) {
    d->mic_peak = 0;
  }
  return 0;
}

static bool dual_media(dual_state *d, uint64_t lease,
                       const vt_media_input *input) {
  if (!input || input->endpoint != VT_MEDIA_MICROPHONE || !lease ||
      lease != d->mic_lease) {
    return false;
  }
  uint16_t peak = 0;
  for (size_t i = 0; i < input->data.audio.frame_count * 2; i++) {
    int32_t s = input->data.audio.samples[i];
    uint16_t a = (uint16_t)(s < 0 ? -s : s);
    if (a > peak) {
      peak = a;
    }
  }
  d->mic_peak = peak;
  d->mic_blocks++;
  return true;
}

static int dual_step(dual_state *d, uint64_t now_ns, uint64_t *next_wake_ns) {
  const uint64_t interval = UINT64_C(1000000000) / DF_FPS;
  if (!d->next_wake_ns || now_ns - d->next_wake_ns >= interval) {
    d->next_wake_ns = now_ns;
  }
  if (now_ns >= d->next_wake_ns) {
    d->next_wake_ns += interval;
    d->tick++;
    uint8_t *top = d->buf;
    uint8_t *bottom = d->buf + DF_BYTES;
    uint8_t *compressed = d->buf + 2 * DF_BYTES;
    memset(top, 0x22, DF_BYTES);
    memset(bottom, 0x44, DF_BYTES);
    vt_put16(top, d->buttons);
    vt_put16(top + 2, d->mic_peak);
    vt_put16(top + 4, (uint16_t)(d->mic_blocks & 0xffff));

    int px = (int)(((int32_t)d->touch_x + 32768) * (DF_W - 1) / 65535);
    int py = (int)(((int32_t)d->touch_y + 32768) * (DF_H - 1) / 65535);
    vt_put16(bottom, d->touch_pressed ? 0xffff : 0);
    vt_put16(bottom + 2, (uint16_t)px);
    vt_put16(bottom + 4, (uint16_t)py);

    const uint8_t *screens[] = {top, bottom};
    size_t count = d->config && atomic_load(&d->config->pause_bottom) ? 1 : 2;
    size_t slot = 0;
    for (size_t i = 0; i < count; ++i) {
      if (vt_compact_available()) {
        size_t size = vt_compact_encode(&d->encoder, compressed, DF_BYTES,
                                        screens[i], DF_BYTES);
        if (!size ||
            !vt_stream_source_post(d->streams, d->generation, slot++, d->tick,
                                   now_ns, true, compressed, size)) {
          return -1;
        }
      }
      if (!vt_stream_source_post(d->streams, d->generation, slot++, d->tick,
                                 now_ns, true, screens[i], DF_BYTES)) {
        return -1;
      }
    }
    if (d->outputs.audio) {
      vt_audio block = {d->pcm, DF_AUDIO_BLOCK, d->first_sample, now_ns};
      d->first_sample += DF_AUDIO_BLOCK;
      d->outputs.audio(d->outputs.context, d->generation, &block);
    }
  }
  *next_wake_ns = d->next_wake_ns;
  return 0;
}

/* --- unified vt_app_ops_v1 dispatch --- */

static int test_app_open(const vt_config *config, const vt_outputs *outputs,
                         vt_app **result) {
  *result = NULL;
  if (!config || !outputs) {
    return -1;
  }
  test_app_kind kind = TEST_KIND_PATTERN;
  char kind_name[32];
  int kstat = config_kv_status(config->config_text, "kind", kind_name,
                               sizeof(kind_name));
  if (kstat < 0) {
    return -1;
  }
  if (kstat == 1) {
    if (!strcmp(kind_name, "pattern")) {
      kind = TEST_KIND_PATTERN;
    } else if (!strcmp(kind_name, "streams")) {
      kind = TEST_KIND_STREAMS;
    } else if (!strcmp(kind_name, "dual-screen")) {
      kind = TEST_KIND_DUAL_SCREEN;
    } else {
      fprintf(stderr, "unsupported test app kind %s\n", kind_name);
      return -1;
    }
  }

  vt_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  app->kind = kind;
  int rc = -1;
  switch (kind) {
  case TEST_KIND_PATTERN:
    rc = pattern_open(app, config, outputs);
    break;
  case TEST_KIND_STREAMS:
    rc = streams_open(app, config, outputs);
    break;
  case TEST_KIND_DUAL_SCREEN:
    rc = dual_open(app, config, outputs);
    break;
  }
  if (rc != 0) {
    free(app);
    return -1;
  }
  *result = app;
  return 0;
}

static int test_app_describe(vt_app *app, vt_manifest *manifest) {
  switch (app->kind) {
  case TEST_KIND_PATTERN:
    *manifest = app->u.pattern.manifest;
    manifest->app_messages = true;
    return 0;
  case TEST_KIND_STREAMS:
    *manifest = (vt_manifest){.ticks_per_second = STREAM_HZ,
                              .reconfigure = true,
                              .profile = "telemetry-v1"};
    return 0;
  case TEST_KIND_DUAL_SCREEN:
    *manifest = (vt_manifest){
        .ticks_per_second = DF_FPS,
        .audio_rate = DF_AUDIO_RATE,
        .endpoint_count = 2,
        .endpoints =
            {
                {.seat = 1, .endpoint = 1, .device = VT_DEVICE_GAMEPAD},
                {.seat = 1, .endpoint = 2, .device = VT_DEVICE_TOUCH},
            },
        .microphone = true,
        .native_video_fps = DF_FPS,
        .profile = "dual-screen-v1",
    };
    return 0;
  }
  return -1;
}

static bool test_app_input(vt_app *app, const vt_input *input) {
  switch (app->kind) {
  case TEST_KIND_PATTERN:
    return pattern_input(&app->u.pattern, input);
  case TEST_KIND_STREAMS:
    return false;
  case TEST_KIND_DUAL_SCREEN:
    return dual_input(&app->u.dual, input);
  }
  return false;
}

static int test_app_reset_seat(vt_app *app, uint32_t seat) {
  switch (app->kind) {
  case TEST_KIND_PATTERN:
    return pattern_reset_seat(&app->u.pattern, seat);
  case TEST_KIND_STREAMS:
    return 0;
  case TEST_KIND_DUAL_SCREEN:
    return dual_reset_seat(&app->u.dual, seat);
  }
  return 0;
}

static int test_app_bind_media(vt_app *app, vt_media_endpoint endpoint,
                               uint64_t lease) {
  switch (app->kind) {
  case TEST_KIND_PATTERN:
    return pattern_bind_media(&app->u.pattern, endpoint, lease);
  case TEST_KIND_STREAMS:
    return -1;
  case TEST_KIND_DUAL_SCREEN:
    return dual_bind_media(&app->u.dual, endpoint, lease);
  }
  return -1;
}

static bool test_app_media(vt_app *app, uint64_t lease,
                           const vt_media_input *media) {
  switch (app->kind) {
  case TEST_KIND_PATTERN:
    return pattern_media(&app->u.pattern, lease, media);
  case TEST_KIND_STREAMS:
    return false;
  case TEST_KIND_DUAL_SCREEN:
    return dual_media(&app->u.dual, lease, media);
  }
  return false;
}

static int test_app_step(vt_app *app, uint64_t now_ns, uint64_t *next_wake_ns) {
  switch (app->kind) {
  case TEST_KIND_PATTERN:
    return pattern_step(&app->u.pattern, now_ns, next_wake_ns);
  case TEST_KIND_STREAMS:
    return streams_step(&app->u.streams, now_ns, next_wake_ns);
  case TEST_KIND_DUAL_SCREEN:
    return dual_step(&app->u.dual, now_ns, next_wake_ns);
  }
  return -1;
}

static bool test_app_reconfigure(vt_app *app, const char *text) {
  if (app->kind == TEST_KIND_STREAMS) {
    return streams_configure(&app->u.streams, text, false);
  }
  return false;
}

static bool test_app_message(vt_app *app, const uint8_t *req, size_t req_len,
                             uint8_t *reply, size_t *reply_len) {
  size_t cap = reply_len ? *reply_len : 0;
  if (reply_len) {
    *reply_len = 0;
  }
  if (!app || app->kind != TEST_KIND_PATTERN || !reply || !reply_len) {
    return false;
  }
  if (req_len == 4 && memcmp(req, "ping", 4) == 0) {
    if (cap >= 4) {
      memcpy(reply, "pong", 4);
      *reply_len = 4;
    }
    return true;
  }
  if (req_len > 6 && memcmp(req, "sleep:", 6) == 0) {
    char num[16];
    size_t nlen = req_len - 6;
    if (nlen < sizeof(num)) {
      memcpy(num, req + 6, nlen);
      num[nlen] = '\0';
      char *end = NULL;
      unsigned long ms = strtoul(num, &end, 10);
      if (end && *end == '\0' && ms <= 3000u) {
        struct timespec ts = {.tv_sec = (time_t)(ms / 1000u),
                              .tv_nsec = (long)((ms % 1000u) * 1000000u)};
        nanosleep(&ts, NULL);
        if (cap >= 5) {
          memcpy(reply, "slept", 5);
          *reply_len = 5;
        }
        return true;
      }
    }
  }
  if (req_len >= 5 && memcmp(req, "echo ", 5) == 0) {
    size_t n = req_len - 5;
    if (n > cap) {
      n = cap;
    }
    memcpy(reply, req + 5, n);
    *reply_len = n;
    return true;
  }
  if (req_len == 11 && memcmp(req, "input_state", 11) == 0) {
    int n = snprintf((char *)reply, cap, "%s|%" PRIu64 "|%u",
                     app->u.pattern.declared_val, app->u.pattern.declared_seq,
                     app->u.pattern.declared_resets);
    if (n > 0 && (size_t)n < cap) {
      *reply_len = (size_t)n;
      return true;
    }
    return false;
  }
  static const char unknown[] = "unknown command";
  size_t n = sizeof(unknown) - 1;
  if (n > cap) {
    n = cap;
  }
  memcpy(reply, unknown, n);
  *reply_len = n;
  return false;
}

static bool test_app_input_data(vt_app *app, const char *name, uint64_t binding,
                                uint64_t sequence, const uint8_t *data,
                                size_t size) {
  (void)binding;
  if (!app || app->kind != TEST_KIND_PATTERN || !name ||
      strcmp(name, "assist/hold") != 0 || !data || !size ||
      size >= sizeof(app->u.pattern.declared_val) ||
      (size == 6 && memcmp(data, "REJECT", 6) == 0)) {
    return false;
  }
  memcpy(app->u.pattern.declared_val, data, size);
  app->u.pattern.declared_val[size] = '\0';
  app->u.pattern.declared_seq = sequence;
  return true;
}

static void test_app_input_reset(vt_app *app, const char *name,
                                 uint64_t binding) {
  (void)binding;
  if (!app || app->kind != TEST_KIND_PATTERN || !name ||
      strcmp(name, "assist/hold") != 0) {
    return;
  }
  app->u.pattern.declared_val[0] = '\0';
  app->u.pattern.declared_resets++;
}

static void test_app_close(vt_app *app) {
  switch (app->kind) {
  case TEST_KIND_PATTERN:
    free(app->u.pattern.pixels);
    break;
  case TEST_KIND_STREAMS:
    break;
  case TEST_KIND_DUAL_SCREEN:
    vt_compact_close(app->u.dual.encoder);
    free(app->u.dual.buf);
    break;
  }
  free(app);
}

const vt_app_ops_v1 vt_test_app_ops = {
    .version = VT_APP_VERSION,
    .open = test_app_open,
    .describe = test_app_describe,
    .input = test_app_input,
    .reset_seat = test_app_reset_seat,
    .bind_media = test_app_bind_media,
    .media = test_app_media,
    .step = test_app_step,
    .close = test_app_close,
    .reconfigure = test_app_reconfigure,
    .message = test_app_message,
    .input_data = test_app_input_data,
    .input_reset = test_app_input_reset,
};
