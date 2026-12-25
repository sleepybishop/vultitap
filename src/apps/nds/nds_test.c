#define _POSIX_C_SOURCE 200809L

#include "apps/nds/nds_test.h"
#include "fabric/outputs.h"
#include "ipc/wire.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zstd.h>

enum {
  NDS_W = 256,
  NDS_H = 192,
  NDS_PIXEL_BYTES = NDS_W * NDS_H * 2,
  NDS_FPS = 30,
  NDS_AUDIO_RATE = 32000,
  NDS_AUDIO_BLOCK = NDS_AUDIO_RATE / NDS_FPS,
  INPUT_FLASH_TICKS = 6,
  TRAIL_LEN = 32,
};

enum {
  SLOT_TOP_ZSTD = 0,
  SLOT_TOP_RAW,
  SLOT_BOT_ZSTD,
  SLOT_BOT_RAW,
  SLOT_COUNT,
};

#define RGB565(rgb)                                                            \
  ((uint16_t)((((rgb) >> 8) & 0xf800) | (((rgb) >> 5) & 0x07e0) |              \
              (((rgb) >> 3) & 0x001f)))

typedef struct {
  int16_t x;
  int16_t y;
  uint8_t age;
} trail_dot;

struct vt_app {
  vt_stream_source *streams;
  const vt_nds_test_config *config;
  vt_outputs outputs;
  uint64_t generation, tick, next_wake_ns, start_ns, first_sample;
  uint64_t fps_window_ns, fps_window_tick;
  unsigned fps_tenths;
  bool have_fps;

  uint16_t buttons;
  uint64_t pad_seq, pad_tick;
  int16_t touch_x, touch_y;
  bool touch_pressed;
  uint64_t touch_seq, touch_tick;
  trail_dot trail[TRAIL_LEN];
  size_t trail_head;

  uint64_t mic_lease;
  uint16_t mic_peak;
  uint64_t mic_blocks, mic_tick;

  uint8_t top[NDS_PIXEL_BYTES];
  uint8_t bottom[NDS_PIXEL_BYTES];
  uint8_t compressed[ZSTD_COMPRESSBOUND(NDS_PIXEL_BYTES)];
  int16_t pcm[NDS_AUDIO_BLOCK * 2];
};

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
    ['G'] = {14, 17, 16, 23, 17, 17, 15}, ['H'] = {17, 17, 17, 31, 17, 17, 17},
    ['I'] = {14, 4, 4, 4, 4, 4, 14},      ['K'] = {17, 18, 20, 24, 20, 18, 17},
    ['L'] = {16, 16, 16, 16, 16, 16, 31}, ['M'] = {17, 27, 21, 21, 17, 17, 17},
    ['N'] = {17, 25, 21, 19, 17, 17, 17}, ['O'] = {14, 17, 17, 17, 17, 17, 14},
    ['P'] = {30, 17, 17, 30, 16, 16, 16}, ['R'] = {30, 17, 17, 30, 20, 18, 17},
    ['S'] = {15, 16, 16, 14, 1, 1, 30},   ['T'] = {31, 4, 4, 4, 4, 4, 4},
    ['U'] = {17, 17, 17, 17, 17, 17, 14}, ['V'] = {17, 17, 17, 17, 17, 10, 4},
    ['W'] = {17, 17, 17, 21, 21, 27, 17}, ['X'] = {17, 17, 10, 4, 10, 17, 17},
    ['Y'] = {17, 17, 10, 4, 4, 4, 4},     ['Z'] = {31, 1, 2, 4, 8, 16, 31},
    [':'] = {0, 4, 4, 0, 4, 4, 0},        ['.'] = {0, 0, 0, 0, 0, 4, 4},
    ['-'] = {0, 0, 0, 14, 0, 0, 0},       ['#'] = {10, 10, 31, 10, 31, 10, 10},
};

static void put_px(uint8_t *fb, int x, int y, uint16_t rgb565) {
  if (x >= 0 && x < NDS_W && y >= 0 && y < NDS_H) {
    vt_put16(fb + 2 * (y * NDS_W + x), rgb565);
  }
}

static void fill_rect(uint8_t *fb, int x0, int y0, int w, int h,
                      uint16_t rgb565) {
  for (int y = y0; y < y0 + h; y++) {
    for (int x = x0; x < x0 + w; x++) {
      put_px(fb, x, y, rgb565);
    }
  }
}

static void paint_bars(uint8_t *fb, int y, int h, const uint16_t *colors,
                       size_t count) {
  for (size_t i = 0; i < count; i++) {
    int left = (int)(NDS_W * i / count);
    int right = (int)(NDS_W * (i + 1) / count);
    fill_rect(fb, left, y, right - left, h, colors[i]);
  }
}

static void paint_text(uint8_t *fb, int x, int y, int scale, uint16_t color,
                       const char *text) {
  for (; *text; text++, x += 6 * scale) {
    unsigned char ch = (unsigned char)*text;
    if (ch >= sizeof(glyphs) / sizeof(*glyphs)) {
      continue;
    }
    const uint8_t *glyph = glyphs[ch];
    for (int row = 0; row < 7; row++) {
      for (int col = 0; col < 5; col++) {
        if (glyph[row] & (16u >> col)) {
          fill_rect(fb, x + col * scale, y + row * scale, scale, scale, color);
        }
      }
    }
  }
}

static void paint_centered(uint8_t *fb, int y, int scale, uint16_t color,
                           const char *text) {
  size_t len = strlen(text);
  if (!len) {
    return;
  }
  int width = (int)(6 * len - 1) * scale;
  int x = width < NDS_W ? (NDS_W - width) / 2 : 0;
  paint_text(fb, x, y, scale, color, text);
}

static void paint_tick_bar(uint8_t *fb, uint64_t tick) {
  /* low 32 bits of tick as binary sync indicators on both screens */
  for (int bit = 0; bit < 32; bit++) {
    uint16_t color = (tick & (UINT64_C(1) << bit)) ? 0xffff : 0x0000;
    fill_rect(fb, bit * 4, NDS_H - 4, 4, 4, color);
  }
}

static void paint_top_screen(vt_app *app, uint64_t pts_ns, bool flash) {
  /* nord snow storm, aurora and frost in classic SMPTE color-bar order */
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

  paint_bars(app->top, 0, 56, color_bars,
             sizeof(color_bars) / sizeof(*color_bars));
  if (flash) {
    fill_rect(app->top, 0, 12, NDS_W, 12, 0xffff);
  }
  /* moving marker makes repeated or frozen frames visible between flashes */
  int marker_x = (int)((NDS_W - 8) * (app->tick % NDS_FPS) / (NDS_FPS - 1));
  fill_rect(app->top, marker_x, 51, 8, 5, RGB565(0x2e3440));
  fill_rect(app->top, marker_x + 2, 52, 4, 3, RGB565(0xeceff4));

  paint_bars(app->top, 56, 8, reference_bars,
             sizeof(reference_bars) / sizeof(*reference_bars));
  paint_bars(app->top, 64, 8, luma_bars,
             sizeof(luma_bars) / sizeof(*luma_bars));
  fill_rect(app->top, 0, 72, NDS_W, NDS_H - 72, RGB565(0x2e3440));

  /* dark dashboard panel */
  fill_rect(app->top, 6, 76, NDS_W - 12, 108, 0x0842);

  /* header: TOP badge, UTC clock, live FPS */
  paint_text(app->top, 12, 81, 1, RGB565(0x88c0d0), "DS TOP");
  const char *clock_label = "ELAPSED";
  uint64_t ms = (pts_ns - app->start_ns) / 1000000;
  struct timespec now_rt;
  if (clock_gettime(CLOCK_REALTIME, &now_rt) == 0 && now_rt.tv_sec >= 0) {
    clock_label = "UTC";
    ms = (uint64_t)(now_rt.tv_sec % 86400) * 1000 +
         (uint64_t)now_rt.tv_nsec / 1000000;
  }
  paint_centered(app->top, 81, 1, 0x9df3, clock_label);

  char fps[24] = "--.- FPS";
  if (app->have_fps) {
    snprintf(fps, sizeof(fps), "%u.%u FPS", app->fps_tenths / 10,
             app->fps_tenths % 10);
  }
  int fps_w = (int)(6 * strlen(fps) - 1);
  paint_text(app->top, NDS_W - 12 - fps_w, 81, 1, 0x9df3, fps);

  char clock_str[16];
  snprintf(clock_str, sizeof(clock_str), "%02u:%02u:%02u.%03u",
           (unsigned)(ms / 3600000 % 24), (unsigned)(ms / 60000 % 60),
           (unsigned)(ms / 1000 % 60), (unsigned)(ms % 1000));
  paint_centered(app->top, 92, 2, 0xffff, clock_str);

  /* PAD 1 card */
  fill_rect(app->top, 10, 111, NDS_W - 20, 38, 0x10a4);
  bool pad_recent =
      app->pad_seq && (app->tick - app->pad_tick < INPUT_FLASH_TICKS);
  uint16_t pad_accent = 0x07ec;
  fill_rect(app->top, 15, 116, 5, 7, pad_recent ? pad_accent : 0x39c7);
  paint_text(app->top, 24, 116, 1, pad_accent, "PAD 1");
  char mask_hex[8];
  snprintf(mask_hex, sizeof(mask_hex), "%04X", (unsigned)app->buttons);
  paint_text(app->top, NDS_W - 40, 116, 1, 0x9df3, mask_hex);

  /* Vultitap button order: B A R Y X L | U D L R | S M */
  static const char pad_labels[] = "BARYXLUDLRSM";
  for (int bit = 0; bit < 12; bit++) {
    bool pressed = (app->buttons & (1u << bit)) != 0;
    int gap = (bit >= 6 ? 6 : 0) + (bit >= 10 ? 6 : 0);
    int bx = 15 + bit * 16 + gap;
    char ch[2] = {pad_labels[bit], '\0'};
    fill_rect(app->top, bx, 126, 13, 9, pressed ? pad_accent : 0x31a8);
    paint_text(app->top, bx + 4, 127, 1, pressed ? 0x0842 : 0xc638, ch);
  }
  char pad_receipt[24] = "WAITING";
  if (app->pad_seq) {
    snprintf(pad_receipt, sizeof(pad_receipt), "#%016" PRIX64, app->pad_seq);
  }
  paint_text(app->top, 15, 139, 1, 0x9df3, pad_receipt);

  /* MIC card */
  fill_rect(app->top, 10, 153, NDS_W - 20, 27, 0x10a4);
  bool mic_recent =
      app->mic_blocks && (app->tick - app->mic_tick < INPUT_FLASH_TICKS);
  uint16_t mic_accent = RGB565(0xa3be8c);
  fill_rect(app->top, 15, 158, 5, 7, mic_recent ? mic_accent : 0x39c7);
  paint_text(app->top, 24, 158, 1, mic_accent, "MIC");
  char mic_info[24] = "IDLE";
  if (app->mic_blocks) {
    snprintf(mic_info, sizeof(mic_info), "#%04X PK:%05u",
             (unsigned)(app->mic_blocks & 0xffffu), (unsigned)app->mic_peak);
  }
  int mic_w = (int)(6 * strlen(mic_info) - 1);
  paint_text(app->top, NDS_W - 15 - mic_w, 158, 1, 0x9df3, mic_info);

  int meter_x = 15, meter_w = NDS_W - 30;
  fill_rect(app->top, meter_x, 168, meter_w, 8, 0x2104);
  int bar_w = (int)((uint32_t)app->mic_peak * (uint32_t)meter_w / 32767u);
  if (bar_w > 0) {
    uint16_t bar_col = app->mic_peak > 24000   ? RGB565(0xbf616a)
                       : app->mic_peak > 12000 ? RGB565(0xebcb8b)
                                               : RGB565(0xa3be8c);
    fill_rect(app->top, meter_x, 168, bar_w, 8, bar_col);
  }

  paint_tick_bar(app->top, app->tick);

  /* encode buttons and mic peak in top-left pixels for automated tests */
  put_px(app->top, 0, 0, app->buttons);
  put_px(app->top, 1, 0, app->mic_peak);
  put_px(app->top, 2, 0, (uint16_t)(app->mic_blocks & 0xffffu));
}

static void paint_target(uint8_t *fb, int cx, int cy, uint16_t color) {
  fill_rect(fb, cx - 6, cy, 13, 1, color);
  fill_rect(fb, cx, cy - 6, 1, 13, color);
  put_px(fb, cx - 3, cy - 3, color);
  put_px(fb, cx + 3, cy - 3, color);
  put_px(fb, cx - 3, cy + 3, color);
  put_px(fb, cx + 3, cy + 3, color);
}

static void paint_bottom_screen(vt_app *app) {
  /* nord polar night calibration grid */
  fill_rect(app->bottom, 0, 0, NDS_W, NDS_H, RGB565(0x2e3440));
  for (int x = 16; x < NDS_W; x += 16) {
    uint16_t col = (x % 32 == 0) ? RGB565(0x434c5e) : RGB565(0x3b4252);
    fill_rect(app->bottom, x, 0, 1, NDS_H - 4, col);
  }
  for (int y = 16; y < NDS_H - 4; y += 16) {
    uint16_t col = (y % 32 == 0) ? RGB565(0x434c5e) : RGB565(0x3b4252);
    fill_rect(app->bottom, 0, y, NDS_W, 1, col);
  }

  /* outer calibration border */
  uint16_t border = RGB565(0x5e81ac);
  fill_rect(app->bottom, 0, 0, NDS_W, 1, border);
  fill_rect(app->bottom, 0, NDS_H - 5, NDS_W, 1, border);
  fill_rect(app->bottom, 0, 0, 1, NDS_H - 4, border);
  fill_rect(app->bottom, NDS_W - 1, 0, 1, NDS_H - 4, border);

  /* calibration targets at corners and center */
  uint16_t target_col = RGB565(0x88c0d0);
  paint_target(app->bottom, 24, 52, target_col);
  paint_target(app->bottom, NDS_W - 25, 52, target_col);
  paint_target(app->bottom, NDS_W / 2, 110, target_col);
  paint_target(app->bottom, 24, NDS_H - 24, target_col);
  paint_target(app->bottom, NDS_W - 25, NDS_H - 24, target_col);

  /* top status banner */
  fill_rect(app->bottom, 6, 4, NDS_W - 12, 32, 0x0842);
  bool touch_recent =
      app->touch_pressed ||
      (app->touch_seq && app->tick - app->touch_tick < INPUT_FLASH_TICKS);
  uint16_t touch_accent = RGB565(0xebcb8b);
  fill_rect(app->bottom, 12, 9, 5, 7, touch_recent ? touch_accent : 0x39c7);
  paint_text(app->bottom, 21, 9, 1, touch_accent, "DS BOTTOM TOUCH");

  int px = (int)(((int32_t)app->touch_x + 32767) * (NDS_W - 1) / 65534);
  int py = (int)(((int32_t)app->touch_y + 32767) * (NDS_H - 1) / 65534);
  char coord[24];
  snprintf(coord, sizeof(coord), "X:%03d Y:%03d %s", px, py,
           app->touch_pressed ? "DN" : "UP");
  int cw = (int)(6 * strlen(coord) - 1);
  paint_text(app->bottom, NDS_W - 12 - cw, 9, 1,
             app->touch_pressed ? 0xffff : 0x9df3, coord);

  char receipt[24] = "DRAG OR CLICK GRID";
  if (app->touch_seq) {
    snprintf(receipt, sizeof(receipt), "#%016" PRIX64, app->touch_seq);
  }
  paint_text(app->bottom, 12, 22, 1, 0x9df3, receipt);

  /* draw fading stylus trail */
  for (size_t i = 0; i < TRAIL_LEN; i++) {
    if (!app->trail[i].age) {
      continue;
    }
    uint16_t col = app->trail[i].age > 20   ? RGB565(0xebcb8b)
                   : app->trail[i].age > 10 ? RGB565(0x88c0d0)
                                            : RGB565(0x5e81ac);
    fill_rect(app->bottom, app->trail[i].x - 1, app->trail[i].y - 1, 3, 3, col);
    app->trail[i].age--;
  }

  /* active stylus crosshair */
  if (app->touch_pressed) {
    fill_rect(app->bottom, px - 10, py, 21, 1, 0xffe0);
    fill_rect(app->bottom, px, py - 10, 1, 21, 0xffe0);
    fill_rect(app->bottom, px - 2, py - 2, 5, 5, 0xf800);
  }

  paint_tick_bar(app->bottom, app->tick);

  /* encode stylus state in top-left pixels for automated tests */
  put_px(app->bottom, 0, 0, app->touch_pressed ? 0xffff : 0x0000);
  put_px(app->bottom, 1, 0, (uint16_t)px);
  put_px(app->bottom, 2, 0, (uint16_t)py);
}

#undef RGB565

static bool declare_screens(vt_app *app) {
  vt_stream_offer tracks[SLOT_COUNT] = {
      [SLOT_TOP_ZSTD] = {.name = "screen/top/zstd",
                         .stream = "screen/top",
                         .type = QLINQ_CONTENT_VIDEO,
                         .delivery = QLINQ_DELIVERY_FIXEDRATE,
                         .label = "Top screen",
                         .purpose = "display",
                         .facing = "top",
                         .schema = "video-v1",
                         .codec = "zstd",
                         .width = NDS_W,
                         .height = NDS_H},
      [SLOT_TOP_RAW] = {.name = "screen/top/raw",
                        .stream = "screen/top",
                        .type = QLINQ_CONTENT_VIDEO,
                        .delivery = QLINQ_DELIVERY_FIXEDRATE,
                        .label = "Top screen",
                        .purpose = "display",
                        .facing = "top",
                        .schema = "video-v1",
                        .codec = "rgb565",
                        .width = NDS_W,
                        .height = NDS_H},
      [SLOT_BOT_ZSTD] = {.name = "screen/bottom/zstd",
                         .stream = "screen/bottom",
                         .type = QLINQ_CONTENT_VIDEO,
                         .delivery = QLINQ_DELIVERY_FIXEDRATE,
                         .label = "Bottom screen",
                         .purpose = "display",
                         .facing = "bottom",
                         .schema = "video-v1",
                         .codec = "zstd",
                         .width = NDS_W,
                         .height = NDS_H},
      [SLOT_BOT_RAW] = {.name = "screen/bottom/raw",
                        .stream = "screen/bottom",
                        .type = QLINQ_CONTENT_VIDEO,
                        .delivery = QLINQ_DELIVERY_FIXEDRATE,
                        .label = "Bottom screen",
                        .purpose = "display",
                        .facing = "bottom",
                        .schema = "video-v1",
                        .codec = "rgb565",
                        .width = NDS_W,
                        .height = NDS_H},
  };
  return vt_stream_source_declare(app->streams, app->generation, tracks,
                                  SLOT_COUNT);
}

static int nds_test_open(const vt_config *config, const vt_outputs *outputs,
                         vt_app **result) {
  *result = NULL;
  if (!config || !config->streams || !outputs) {
    return -1;
  }
  vt_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  app->streams = config->streams;
  app->config = config->options;
  app->outputs = *outputs;
  app->generation = outputs->generation;
  if (!declare_screens(app)) {
    free(app);
    return -1;
  }
  *result = app;
  return 0;
}

static int nds_test_describe(vt_app *app, vt_manifest *manifest) {
  (void)app;
  *manifest = (vt_manifest){
      .ticks_per_second = NDS_FPS,
      .native_video_fps = NDS_FPS,
      .audio_rate = NDS_AUDIO_RATE,
      .endpoint_count = 2,
      .endpoints =
          {
              {.seat = 1, .endpoint = 1, .device = VT_DEVICE_GAMEPAD},
              {.seat = 1, .endpoint = 2, .device = VT_DEVICE_TOUCH},
          },
      .microphone = true,
  };
  return 0;
}

static bool nds_test_input(vt_app *app, const vt_input *input) {
  if (!app || !input || input->seat != 1) {
    return false;
  }
  if (input->device == VT_DEVICE_GAMEPAD && input->endpoint == 1) {
    app->buttons = input->state.pad_buttons;
    app->pad_seq = input->sequence;
    app->pad_tick = app->tick;
    return true;
  }
  if (input->device == VT_DEVICE_TOUCH && input->endpoint == 2) {
    app->touch_x = input->state.touch.x;
    app->touch_y = input->state.touch.y;
    app->touch_pressed = input->state.touch.pressed;
    app->touch_seq = input->sequence;
    app->touch_tick = app->tick;
    if (app->touch_pressed) {
      int px = (int)(((int32_t)app->touch_x + 32767) * (NDS_W - 1) / 65534);
      int py = (int)(((int32_t)app->touch_y + 32767) * (NDS_H - 1) / 65534);
      app->trail[app->trail_head] = (trail_dot){(int16_t)px, (int16_t)py, 30};
      app->trail_head = (app->trail_head + 1) % TRAIL_LEN;
    }
    return true;
  }
  return false;
}

static int nds_test_reset_seat(vt_app *app, uint32_t seat) {
  if (app && seat == 1) {
    app->buttons = 0;
    app->touch_x = app->touch_y = 0;
    app->touch_pressed = false;
  }
  return 0;
}

static int nds_test_bind_media(vt_app *app, vt_media_endpoint endpoint,
                               uint64_t lease) {
  if (!app || endpoint != VT_MEDIA_MICROPHONE) {
    return -1;
  }
  app->mic_lease = lease;
  if (!lease) {
    app->mic_peak = 0;
  }
  return 0;
}

static bool nds_test_media(vt_app *app, uint64_t lease,
                           const vt_media_input *media) {
  if (!app || !lease || lease != app->mic_lease || !media ||
      media->endpoint != VT_MEDIA_MICROPHONE) {
    return false;
  }
  const vt_audio *audio = &media->data.audio;
  uint16_t peak = 0;
  for (size_t i = 0; i < audio->frame_count * 2; i++) {
    int32_t s = audio->samples[i];
    uint16_t mag = (uint16_t)(s < 0 ? -s : s);
    if (mag > peak) {
      peak = mag;
    }
  }
  app->mic_peak = peak;
  app->mic_blocks++;
  app->mic_tick = app->tick;
  return true;
}

static bool post_screen(vt_app *app, size_t zstd_slot, size_t raw_slot,
                        const uint8_t *pixels, uint64_t now_ns) {
  size_t csize = ZSTD_compress(app->compressed, sizeof(app->compressed), pixels,
                               NDS_PIXEL_BYTES, 1);
  if (ZSTD_isError(csize)) {
    return false;
  }
  return vt_stream_source_post(app->streams, app->generation, zstd_slot,
                               app->tick + 1, now_ns, true, app->compressed,
                               csize) &&
         vt_stream_source_post(app->streams, app->generation, raw_slot,
                               app->tick + 1, now_ns, true, pixels,
                               NDS_PIXEL_BYTES);
}

static void measure_fps(vt_app *app, uint64_t now_ns) {
  if (now_ns <= app->fps_window_ns) {
    return;
  }
  uint64_t span_ns = now_ns - app->fps_window_ns;
  if (span_ns >= UINT64_C(1000000000)) {
    double tenths = (double)(app->tick - app->fps_window_tick) * 10000000000.0 /
                    (double)span_ns;
    app->fps_tenths = tenths >= 9999.0 ? 9999 : (unsigned)(tenths + 0.5);
    app->fps_window_ns = now_ns;
    app->fps_window_tick = app->tick;
    app->have_fps = true;
  }
}

static int nds_test_step(vt_app *app, uint64_t now_ns, uint64_t *next_wake_ns) {
  const uint64_t interval = UINT64_C(1000000000) / NDS_FPS;
  if (!app->start_ns) {
    app->start_ns = app->next_wake_ns = app->fps_window_ns = now_ns;
  }
  if (now_ns >= app->next_wake_ns) {
    if (now_ns - app->next_wake_ns >= interval) {
      app->next_wake_ns = now_ns;
    }
    bool flash = (app->tick % NDS_FPS) == 0;
    measure_fps(app, now_ns);
    paint_top_screen(app, now_ns, flash);
    paint_bottom_screen(app);
    if (!post_screen(app, SLOT_TOP_ZSTD, SLOT_TOP_RAW, app->top, now_ns) ||
        ((!app->config || !atomic_load(&app->config->pause_bottom)) &&
         !post_screen(app, SLOT_BOT_ZSTD, SLOT_BOT_RAW, app->bottom, now_ns))) {
      return -1;
    }
    if (app->outputs.audio) {
      memset(app->pcm, 0, sizeof(app->pcm));
      if (flash) {
        /* 1 hz A/V sync click matching pattern test card */
        for (size_t i = 0; i < 32 && i < NDS_AUDIO_BLOCK; i++) {
          int16_t click = i < 16 ? 10000 : -10000;
          app->pcm[i * 2] = click;
          app->pcm[i * 2 + 1] = click;
        }
      }
      vt_audio block = {
          .samples = app->pcm,
          .frame_count = NDS_AUDIO_BLOCK,
          .first_sample = app->first_sample,
          .pts_ns = now_ns,
      };
      app->outputs.audio(app->outputs.context, app->generation, &block);
      app->first_sample += NDS_AUDIO_BLOCK;
    }
    /* decay mic peak smoothly between bursts */
    app->mic_peak = (uint16_t)(app->mic_peak * 3 / 4);
    app->tick++;
    app->next_wake_ns += interval;
  }
  *next_wake_ns = app->next_wake_ns;
  return 0;
}

static void nds_test_close(vt_app *app) { free(app); }

const vt_app_ops_v1 vt_nds_test_ops = {
    .version = VT_APP_VERSION,
    .open = nds_test_open,
    .describe = nds_test_describe,
    .input = nds_test_input,
    .reset_seat = nds_test_reset_seat,
    .bind_media = nds_test_bind_media,
    .media = nds_test_media,
    .step = nds_test_step,
    .close = nds_test_close,
};
