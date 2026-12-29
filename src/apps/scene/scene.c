#define _POSIX_C_SOURCE 200809L

#include "apps/scene/scene.h"
#include "ipc/helper.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  SCENE_DEFAULT_WIDTH = 1280,
  SCENE_DEFAULT_HEIGHT = 720,
  SCENE_DEFAULT_FPS = 60,
  SCENE_AUDIO_RATE = 48000,
  TILE_W = 512,
  TILE_H = 256,
  KEY_COUNT = 256,
};

/* pad button bit positions matching pattern.c: ABCXYZUDLRSM */
enum {
  PAD_UP = 1u << 6,
  PAD_DOWN = 1u << 7,
  PAD_LEFT = 1u << 8,
  PAD_RIGHT = 1u << 9,
};

typedef struct {
  uint8_t y, u, v;
  uint16_t rgb;
} scene_color;

static scene_color make_color(uint8_t r, uint8_t g, uint8_t b) {
  int y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
  int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
  int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
  if (y < 16)
    y = 16;
  if (y > 235)
    y = 235;
  if (u < 16)
    u = 16;
  if (u > 240)
    u = 240;
  if (v < 16)
    v = 16;
  if (v > 240)
    v = 240;
  uint16_t rgb = (uint16_t)((((unsigned)r >> 3) << 11) |
                            (((unsigned)g >> 2) << 5) | ((unsigned)b >> 3));
  return (scene_color){(uint8_t)y, (uint8_t)u, (uint8_t)v, rgb};
}

static uint32_t hash32(uint32_t x) {
  x ^= x >> 16;
  x *= UINT32_C(0x7feb352d);
  x ^= x >> 15;
  x *= UINT32_C(0x846ca68b);
  x ^= x >> 16;
  return x;
}

struct vt_app {
  vt_manifest manifest;
  vt_outputs outputs;
  vt_video_format format;
  uint32_t fps;
  uint32_t detail;
  bool auto_scroll;
  bool manual_clock;
  bool started;
  uint64_t tick;
  uint64_t next_wake_ns;
  uint64_t audio_samples_emitted;
  uint32_t audio_phase;
  uint32_t click_samples;

  /* camera and player state */
  int64_t cam_x;
  int64_t cam_y;
  int32_t ship_x;
  int32_t ship_y;
  uint16_t pad_buttons[VT_MAX_ENDPOINTS];
  uint16_t prev_buttons[VT_MAX_ENDPOINTS];
  uint64_t input_sequences[VT_MAX_ENDPOINTS];
  bool keys[KEY_COUNT];
  int32_t pointer_x;
  int32_t pointer_y;
  uint16_t pointer_buttons;
  bool pointer_visible;

  /* output buffers */
  uint16_t *rgb;
  uint8_t *yuv;
  size_t y_size;
  size_t uv_size;

  /* pre-baked parallax tile textures for sub-millisecond rendering */
  uint8_t *sky_y, *sky_u, *sky_v;
  uint8_t *mid_y, *mid_u, *mid_v;
  uint8_t *gnd_y, *gnd_u, *gnd_v;
  uint16_t *sky_rgb, *mid_rgb, *gnd_rgb;

  /* scratch audio block */
  int16_t samples[VT_AUDIO_FRAMES * 2];
};

static void bake_textures(vt_app *app) {
  size_t n = (size_t)TILE_W * TILE_H;
  size_t uv_n = (size_t)(TILE_W / 2) * (TILE_H / 2);
  for (uint32_t y = 0; y < TILE_H; y++) {
    for (uint32_t x = 0; x < TILE_W; x++) {
      size_t idx = (size_t)y * TILE_W + x;
      uint32_t h = hash32(x * 1973u + y * 9277u + 17u);

      /* sky layer: deep twilight gradient + soft procedural star/cloud flecks
       */
      uint8_t sr = (uint8_t)(18 + (y * 34) / TILE_H);
      uint8_t sg = (uint8_t)(28 + (y * 56) / TILE_H);
      uint8_t sb = (uint8_t)(58 + (y * 74) / TILE_H);
      uint32_t wave = ((x + (y >> 1)) ^ (x >> 2)) & 63u;
      if (wave < 14 && y > 32 && y < 192) {
        uint8_t lift = (uint8_t)((14 - wave) * 3);
        sr = (uint8_t)(sr + lift);
        sg = (uint8_t)(sg + lift);
        sb = (uint8_t)(sb + lift / 2);
      }
      if ((h & 0x3ffu) == 0 && y < 140) {
        sr = 235;
        sg = 240;
        sb = 250;
      }
      scene_color sc = make_color(sr, sg, sb);

      /* midground layer: architectural grid towers + lit window details */
      uint32_t col_blk = x / 32;
      uint32_t tower_h = 64 + (hash32(col_blk * 313u + 9u) % 140);
      scene_color mc;
      if (y < TILE_H - tower_h) {
        mc = sc;
      } else {
        uint32_t lx = x % 32;
        uint32_t ly = y % 16;
        uint8_t mr = 42, mg = 52, mb = 72;
        if (lx >= 4 && lx < 28 && (lx % 6) < 3 && ly >= 3 && ly < 11) {
          uint32_t wh = hash32((x / 6) * 911u + (y / 16) * 353u);
          if ((wh & 3u) == 0) {
            mr = 235;
            mg = 200;
            mb = 120;
          } else {
            mr = 78;
            mg = 104;
            mb = 136;
          }
        } else if (lx == 0 || lx == 31) {
          mr = 26;
          mg = 32;
          mb = 44;
        }
        mc = make_color(mr, mg, mb);
      }

      /* foreground layer: textured stone/circuit tiles with micro-detail */
      uint32_t tx = x & 31u;
      uint32_t ty = y & 31u;
      bool checker = (((x >> 5) ^ (y >> 5)) & 1u) != 0;
      uint8_t base_r = checker ? 64 : 46;
      uint8_t base_g = checker ? 94 : 74;
      uint8_t base_b = checker ? 112 : 96;
      if (tx == 0 || ty == 0) {
        base_r = 120;
        base_g = 165;
        base_b = 185;
      } else if (tx == 15 || ty == 15) {
        base_r = (uint8_t)(base_r + 18);
        base_g = (uint8_t)(base_g + 24);
        base_b = (uint8_t)(base_b + 20);
      }
      int jitter = (int)(h & 31u) - 16;
      int gr = (int)base_r + jitter;
      int gg = (int)base_g + jitter;
      int gb = (int)base_b + jitter;
      if (gr < 0)
        gr = 0;
      if (gr > 255)
        gr = 255;
      if (gg < 0)
        gg = 0;
      if (gg > 255)
        gg = 255;
      if (gb < 0)
        gb = 0;
      if (gb > 255)
        gb = 255;
      scene_color gc = make_color((uint8_t)gr, (uint8_t)gg, (uint8_t)gb);

      if (app->format == VT_PIXFMT_YUV420P) {
        app->sky_y[idx] = sc.y;
        app->mid_y[idx] = mc.y;
        app->gnd_y[idx] = gc.y;
        if ((x & 1u) == 0 && (y & 1u) == 0) {
          size_t cidx = (size_t)(y >> 1) * (TILE_W / 2) + (x >> 1);
          app->sky_u[cidx] = sc.u;
          app->sky_v[cidx] = sc.v;
          app->mid_u[cidx] = mc.u;
          app->mid_v[cidx] = mc.v;
          app->gnd_u[cidx] = gc.u;
          app->gnd_v[cidx] = gc.v;
        }
      } else {
        app->sky_rgb[idx] = sc.rgb;
        app->mid_rgb[idx] = mc.rgb;
        app->gnd_rgb[idx] = gc.rgb;
      }
    }
  }
  (void)n;
  (void)uv_n;
}

static void fill_rect(vt_app *app, uint32_t x, uint32_t y, uint32_t w,
                      uint32_t h, scene_color c) {
  uint32_t fw = app->manifest.width;
  uint32_t fh = app->manifest.height;
  if (x >= fw || y >= fh || !w || !h) {
    return;
  }
  if (w > fw - x) {
    w = fw - x;
  }
  if (h > fh - y) {
    h = fh - y;
  }
  if (app->format == VT_PIXFMT_YUV420P) {
    uint8_t *yp = app->yuv;
    uint8_t *up = yp + app->y_size;
    uint8_t *vp = up + app->uv_size;
    for (uint32_t row = y; row < y + h; row++) {
      memset(yp + (size_t)row * fw + x, c.y, w);
    }
    uint32_t cx0 = x >> 1;
    uint32_t cx1 = (x + w + 1u) >> 1;
    uint32_t cy0 = y >> 1;
    uint32_t cy1 = (y + h + 1u) >> 1;
    uint32_t cw = fw >> 1;
    uint32_t ch = fh >> 1;
    if (cx1 > cw)
      cx1 = cw;
    if (cy1 > ch)
      cy1 = ch;
    for (uint32_t row = cy0; row < cy1; row++) {
      memset(up + (size_t)row * cw + cx0, c.u, cx1 - cx0);
      memset(vp + (size_t)row * cw + cx0, c.v, cx1 - cx0);
    }
  } else {
    for (uint32_t row = y; row < y + h; row++) {
      uint16_t *dst = app->rgb + (size_t)row * fw + x;
      for (uint32_t col = 0; col < w; col++) {
        dst[col] = c.rgb;
      }
    }
  }
}

static void blit_tiled_row_u8(uint8_t *dst, uint32_t dst_w, const uint8_t *src,
                              uint32_t tile_w, uint32_t src_x) {
  uint32_t x = src_x % tile_w;
  uint32_t rem = dst_w;
  while (rem) {
    uint32_t chunk = tile_w - x;
    if (chunk > rem) {
      chunk = rem;
    }
    memcpy(dst, src + x, chunk);
    dst += chunk;
    rem -= chunk;
    x = 0;
  }
}

static void blit_tiled_row_u16(uint16_t *dst, uint32_t dst_w,
                               const uint16_t *src, uint32_t tile_w,
                               uint32_t src_x) {
  uint32_t x = src_x % tile_w;
  uint32_t rem = dst_w;
  while (rem) {
    uint32_t chunk = tile_w - x;
    if (chunk > rem) {
      chunk = rem;
    }
    memcpy(dst, src + x, (size_t)chunk * sizeof(*dst));
    dst += chunk;
    rem -= chunk;
    x = 0;
  }
}

static void render_parallax_band(vt_app *app, uint32_t y0, uint32_t y1,
                                 uint32_t scroll_x, uint32_t scroll_y,
                                 const uint8_t *ty, const uint8_t *tu,
                                 const uint8_t *tv, const uint16_t *trgb,
                                 bool smooth_only) {
  uint32_t w = app->manifest.width;
  if (y0 >= y1 || y1 > app->manifest.height) {
    return;
  }
  if (app->format == VT_PIXFMT_YUV420P) {
    uint8_t *yp = app->yuv;
    uint8_t *up = yp + app->y_size;
    uint8_t *vp = up + app->uv_size;
    uint32_t cw = w >> 1;
    uint32_t sx = scroll_x & ~1u;
    uint32_t sy = scroll_y & ~1u;
    for (uint32_t y = y0; y < y1; y++) {
      uint32_t src_row = (y - y0 + sy) % TILE_H;
      if (smooth_only) {
        memset(yp + (size_t)y * w, ty[(size_t)src_row * TILE_W], w);
      } else {
        blit_tiled_row_u8(yp + (size_t)y * w, w, ty + (size_t)src_row * TILE_W,
                          TILE_W, sx);
      }
      if ((y & 1u) == 0) {
        uint32_t cy = y >> 1;
        uint32_t csrow = src_row >> 1;
        if (smooth_only) {
          memset(up + (size_t)cy * cw, tu[(size_t)csrow * (TILE_W / 2)], cw);
          memset(vp + (size_t)cy * cw, tv[(size_t)csrow * (TILE_W / 2)], cw);
        } else {
          blit_tiled_row_u8(up + (size_t)cy * cw, cw,
                            tu + (size_t)csrow * (TILE_W / 2), TILE_W / 2,
                            sx >> 1);
          blit_tiled_row_u8(vp + (size_t)cy * cw, cw,
                            tv + (size_t)csrow * (TILE_W / 2), TILE_W / 2,
                            sx >> 1);
        }
      }
    }
  } else {
    for (uint32_t y = y0; y < y1; y++) {
      uint32_t src_row = (y - y0 + scroll_y) % TILE_H;
      if (smooth_only) {
        uint16_t c = trgb[(size_t)src_row * TILE_W];
        uint16_t *dst = app->rgb + (size_t)y * w;
        for (uint32_t x = 0; x < w; x++) {
          dst[x] = c;
        }
      } else {
        blit_tiled_row_u16(app->rgb + (size_t)y * w, w,
                           trgb + (size_t)src_row * TILE_W, TILE_W, scroll_x);
      }
    }
  }
}

static void apply_detail_grain(vt_app *app) {
  uint32_t w = app->manifest.width;
  uint32_t h = app->manifest.height;
  uint32_t seed = (uint32_t)(app->tick * 2654435761u + 1u);
  if (app->format == VT_PIXFMT_YUV420P) {
    uint8_t *yp = app->yuv;
    for (uint32_t y = 24; y + 8 < h; y += 2) {
      uint8_t *row = yp + (size_t)y * w;
      uint32_t s = seed ^ (y * 747796405u);
      for (uint32_t x = 0; x < w; x += 4) {
        s = s * 1664525u + 1013904223u;
        int d = (int)((s >> 26) & 31u) - 16;
        int v = (int)row[x] + d;
        row[x] = (uint8_t)(v < 16 ? 16 : v > 235 ? 235 : v);
      }
    }
  } else {
    for (uint32_t y = 24; y + 8 < h; y += 2) {
      uint16_t *row = app->rgb + (size_t)y * w;
      uint32_t s = seed ^ (y * 747796405u);
      for (uint32_t x = 0; x < w; x += 4) {
        s = s * 1664525u + 1013904223u;
        row[x] ^= (uint16_t)((s >> 27) & 0x0841u);
      }
    }
  }
}

static void render_frame(vt_app *app, uint64_t pts_ns) {
  uint32_t w = app->manifest.width;
  uint32_t h = app->manifest.height;

  /* update camera & player position from live input + continuous scroll */
  int32_t vx = app->auto_scroll ? 6 : 0;
  int32_t vy = 0;
  uint16_t p1 = app->pad_buttons[0];
  if (p1 & PAD_LEFT)
    vx -= 14;
  if (p1 & PAD_RIGHT)
    vx += 14;
  if (p1 & PAD_UP)
    vy -= 10;
  if (p1 & PAD_DOWN)
    vy += 10;
  if (app->keys['A'] || app->keys['a'])
    vx -= 14;
  if (app->keys['D'] || app->keys['d'])
    vx += 14;
  if (app->keys['W'] || app->keys['w'])
    vy -= 10;
  if (app->keys['S'] || app->keys['s'])
    vy += 10;

  app->cam_x += vx;
  app->cam_y += vy;
  if (app->cam_x < 0)
    app->cam_x += (int64_t)TILE_W * 16;
  if (app->cam_y < 0)
    app->cam_y += (int64_t)TILE_H * 16;

  app->ship_x += (p1 & PAD_RIGHT ? 12 : 0) - (p1 & PAD_LEFT ? 12 : 0);
  app->ship_y += (p1 & PAD_DOWN ? 10 : 0) - (p1 & PAD_UP ? 10 : 0);
  if (app->ship_x < (int32_t)(w / 10))
    app->ship_x = (int32_t)(w / 10);
  if (app->ship_x > (int32_t)(w - w / 10))
    app->ship_x = (int32_t)(w - w / 10);
  if (app->ship_y < (int32_t)(h / 6))
    app->ship_y = (int32_t)(h / 6);
  if (app->ship_y > (int32_t)(h - h / 6))
    app->ship_y = (int32_t)(h - h / 6);

  uint32_t horizon = (h * 45u / 100u) & ~1u;
  uint32_t mid_end = (h * 72u / 100u) & ~1u;
  uint32_t sky_sx = (uint32_t)((app->cam_x >> 2) % TILE_W);
  uint32_t mid_sx = (uint32_t)(((app->cam_x * 3) >> 2) % TILE_W);
  uint32_t gnd_sx = (uint32_t)(app->cam_x % TILE_W);
  uint32_t gnd_sy = (uint32_t)(app->cam_y % TILE_H);
  bool smooth = app->detail == 0;

  render_parallax_band(app, 0, horizon, sky_sx, 0, app->sky_y, app->sky_u,
                       app->sky_v, app->sky_rgb, smooth);
  render_parallax_band(app, horizon, mid_end, mid_sx, 0, app->mid_y, app->mid_u,
                       app->mid_v, app->mid_rgb, smooth);
  render_parallax_band(app, mid_end, h, gnd_sx, gnd_sy, app->gnd_y, app->gnd_u,
                       app->gnd_v, app->gnd_rgb, smooth);

  if (app->detail >= 2) {
    apply_detail_grain(app);
  }

  /* moving dynamic foreground actors (multi-speed parallax targets) */
  scene_color orb_a = make_color(235, 195, 95);
  scene_color orb_b = make_color(110, 210, 235);
  scene_color orb_c = make_color(220, 95, 115);
  uint32_t orb_sz = w >= 1920 ? 48 : w >= 1280 ? 32 : 20;
  for (uint32_t i = 0; i < 6; i++) {
    uint32_t ox =
        (uint32_t)((app->tick * (7 + i * 3) + i * 211) % (w - orb_sz));
    uint32_t span = mid_end > orb_sz + 40 ? mid_end - orb_sz - 40 : 16;
    uint32_t phase = (uint32_t)((app->tick * (3 + i) + i * 73) % (span * 2));
    uint32_t oy = 32 + (phase < span ? phase : (span * 2 - phase));
    scene_color col = (i % 3 == 0) ? orb_a : (i % 3 == 1 ? orb_b : orb_c);
    fill_rect(app, ox, oy, orb_sz, orb_sz, col);
    fill_rect(app, ox + 4, oy + 4, orb_sz - 8, orb_sz - 8,
              make_color(245, 248, 255));
  }

  /* player ship sprite reacts immediately to action buttons */
  uint32_t ship_w = w >= 1920 ? 96 : w >= 1280 ? 64 : 36;
  uint32_t ship_h = ship_w / 2;
  uint32_t sx = app->ship_x > (int32_t)(ship_w / 2)
                    ? (uint32_t)(app->ship_x - (int32_t)(ship_w / 2))
                    : 0;
  uint32_t sy = app->ship_y > (int32_t)(ship_h / 2)
                    ? (uint32_t)(app->ship_y - (int32_t)(ship_h / 2))
                    : 0;
  bool boost = (p1 & 0x3fu) != 0 || app->pointer_buttons != 0;
  scene_color hull =
      boost ? make_color(80, 245, 140) : make_color(136, 192, 208);
  fill_rect(app, sx, sy, ship_w, ship_h, make_color(20, 26, 36));
  fill_rect(app, sx + 4, sy + 4, ship_w - 8, ship_h - 8, hull);
  fill_rect(app, sx + ship_w / 2, sy + ship_h / 3, ship_w / 3, ship_h / 3,
            make_color(240, 244, 248));

  if (app->pointer_visible) {
    scene_color pcol = app->pointer_buttons ? make_color(245, 70, 70)
                                            : make_color(245, 235, 80);
    fill_rect(app, (uint32_t)app->pointer_x, (uint32_t)app->pointer_y, 12, 12,
              pcol);
  }

  /* deterministic top-row input latency indicators matching network_bench:
   * pad 1 button bits across y=0..15, cell width = w / 32 */
  uint32_t cell = w / 32;
  if (cell < 2)
    cell = 2;
  scene_color ind_on = make_color(0, 252, 0);
  scene_color ind_off = make_color(0, 0, 0);
  for (uint32_t pad = 0; pad < 2 && pad < app->manifest.endpoint_count; pad++) {
    uint16_t mask = app->pad_buttons[pad];
    if (pad == 0 && app->pointer_buttons) {
      mask |= 1u;
    }
    for (uint32_t bit = 0; bit < 16; bit++) {
      fill_rect(app, (pad * 16 + bit) * cell, 0, cell, 16,
                (mask & (1u << bit)) ? ind_on : ind_off);
    }
  }

  /* smooth sweep marker at bottom edge to make frame pacing visually obvious */
  uint32_t bar_h = 8;
  uint32_t bar_w = w / 24;
  if (bar_w < 8)
    bar_w = 8;
  uint32_t bar_x = (uint32_t)(((w - bar_w) * (app->tick % app->fps)) /
                              (app->fps > 1 ? app->fps - 1 : 1));
  fill_rect(app, 0, h - bar_h, w, bar_h, make_color(24, 28, 36));
  fill_rect(app, bar_x, h - bar_h, bar_w, bar_h, make_color(240, 245, 250));

  vt_video frame = {
      .width = w,
      .height = h,
      .index = app->tick,
      .pts_ns = pts_ns,
      .echo_count = app->manifest.endpoint_count,
      .format = app->format,
  };
  if (app->format == VT_PIXFMT_YUV420P) {
    frame.planes[0] = app->yuv;
    frame.planes[1] = app->yuv + app->y_size;
    frame.planes[2] = app->yuv + app->y_size + app->uv_size;
    frame.plane_pitch[0] = w;
    frame.plane_pitch[1] = w / 2;
    frame.plane_pitch[2] = w / 2;
  } else {
    frame.pixels = app->rgb;
    frame.pitch_bytes = (size_t)w * sizeof(*app->rgb);
  }
  for (size_t i = 0; i < frame.echo_count; i++) {
    frame.echoes[i] = (vt_input_echo){app->manifest.endpoints[i].endpoint,
                                      app->input_sequences[i]};
  }
  app->outputs.video(app->outputs.context, app->outputs.generation, &frame);
}

static void emit_audio(vt_app *app, uint64_t pts_ns) {
  uint64_t target =
      ((app->tick + 1) * (uint64_t)SCENE_AUDIO_RATE) / (uint64_t)app->fps;
  size_t count = target > app->audio_samples_emitted
                     ? (size_t)(target - app->audio_samples_emitted)
                     : 0;
  if (!count) {
    return;
  }
  if (count > VT_AUDIO_FRAMES) {
    count = VT_AUDIO_FRAMES;
  }
  bool beat = (app->tick % app->fps) == 0;
  if (beat && app->click_samples < 120) {
    app->click_samples = 120;
  }
  for (size_t i = 0; i < count; i++) {
    int16_t s = 0;
    if (app->click_samples) {
      s = ((app->audio_phase / 12u) & 1u) ? 4500 : -4500;
      app->click_samples--;
    }
    app->samples[i * 2] = s;
    app->samples[i * 2 + 1] = s;
    app->audio_phase++;
  }
  vt_audio block = {
      .samples = app->samples,
      .frame_count = count,
      .first_sample = app->audio_samples_emitted,
      .pts_ns = pts_ns,
  };
  app->audio_samples_emitted += count;
  app->outputs.audio(app->outputs.context, app->outputs.generation, &block);
}

static void free_app(vt_app *app) {
  if (!app) {
    return;
  }
  free(app->rgb);
  free(app->yuv);
  free(app->sky_y);
  free(app->sky_u);
  free(app->sky_v);
  free(app->mid_y);
  free(app->mid_u);
  free(app->mid_v);
  free(app->gnd_y);
  free(app->gnd_u);
  free(app->gnd_v);
  free(app->sky_rgb);
  free(app->mid_rgb);
  free(app->gnd_rgb);
  free(app);
}

static int scene_open(const vt_config *config, const vt_outputs *outputs,
                      vt_app **result) {
  *result = NULL;
  if (!config || !outputs) {
    return -1;
  }
  uint32_t w = config->width ? config->width : SCENE_DEFAULT_WIDTH;
  uint32_t h = config->height ? config->height : SCENE_DEFAULT_HEIGHT;
  uint32_t fps = SCENE_DEFAULT_FPS;
  uint32_t detail = 1;
  bool auto_scroll = true;
  char fmt_str[32] = "auto";
  if (config->config_text) {
    uint32_t v = 0;
    if (vt_app_config_u32(config->config_text, "width", &v) && v) {
      w = v;
    }
    if (vt_app_config_u32(config->config_text, "height", &v) && v) {
      h = v;
    }
    if (vt_app_config_u32(config->config_text, "fps", &v) && v >= 1 &&
        v <= 120) {
      fps = v;
    }
    if (vt_app_config_u32(config->config_text, "detail", &v) && v <= 2) {
      detail = v;
    }
    auto_scroll = vt_app_config_bool(config->config_text, "scroll", true);
    (void)vt_app_config_get(config->config_text, "format", fmt_str,
                            sizeof(fmt_str));
  }
  if (w < 64 || h < 64 || (w & 1u) != 0 || (h & 1u) != 0 ||
      w > VT_VIDEO_MAX_WIDTH || h > VT_VIDEO_MAX_HEIGHT ||
      w > VT_VIDEO_MAX_PIXELS / h) {
    fprintf(stderr, "unsupported scene size %ux%u\n", w, h);
    return -1;
  }
  vt_video_format format;
  if (!strcmp(fmt_str, "rgb565")) {
    format = VT_PIXFMT_RGB565;
  } else if (!strcmp(fmt_str, "yuv420p")) {
    format = VT_PIXFMT_YUV420P;
  } else if (!strcmp(fmt_str, "auto")) {
    format = w > VT_VIDEO_PIXELS / h ? VT_PIXFMT_YUV420P : VT_PIXFMT_RGB565;
  } else {
    fprintf(stderr, "unsupported scene format '%s'\n", fmt_str);
    return -1;
  }

  vt_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  app->format = format;
  app->fps = fps;
  app->detail = detail;
  app->auto_scroll = auto_scroll;
  app->manual_clock = config->manual_clock;
  app->outputs = *outputs;
  app->ship_x = (int32_t)(w / 3);
  app->ship_y = (int32_t)(h / 2);

  size_t tile_pixels = (size_t)TILE_W * TILE_H;
  size_t tile_uv = (size_t)(TILE_W / 2) * (TILE_H / 2);
  if (format == VT_PIXFMT_YUV420P) {
    app->y_size = (size_t)w * h;
    app->uv_size = (size_t)(w / 2) * (h / 2);
    app->yuv = malloc(app->y_size + 2 * app->uv_size);
    app->sky_y = malloc(tile_pixels);
    app->sky_u = malloc(tile_uv);
    app->sky_v = malloc(tile_uv);
    app->mid_y = malloc(tile_pixels);
    app->mid_u = malloc(tile_uv);
    app->mid_v = malloc(tile_uv);
    app->gnd_y = malloc(tile_pixels);
    app->gnd_u = malloc(tile_uv);
    app->gnd_v = malloc(tile_uv);
    if (!app->yuv || !app->sky_y || !app->sky_u || !app->sky_v || !app->mid_y ||
        !app->mid_u || !app->mid_v || !app->gnd_y || !app->gnd_u ||
        !app->gnd_v) {
      free_app(app);
      return -1;
    }
  } else {
    app->rgb = malloc((size_t)w * h * sizeof(*app->rgb));
    app->sky_rgb = malloc(tile_pixels * sizeof(*app->sky_rgb));
    app->mid_rgb = malloc(tile_pixels * sizeof(*app->mid_rgb));
    app->gnd_rgb = malloc(tile_pixels * sizeof(*app->gnd_rgb));
    if (!app->rgb || !app->sky_rgb || !app->mid_rgb || !app->gnd_rgb) {
      free_app(app);
      return -1;
    }
  }

  bake_textures(app);

  app->manifest = (vt_manifest){
      .width = w,
      .height = h,
      .ticks_per_second = fps,
      .audio_rate = SCENE_AUDIO_RATE,
      .endpoint_count = 2,
      .native_video_fps = fps,
      .reconfigure = true,
      .endpoints = {{1, 1, VT_DEVICE_GAMEPAD}, {2, 2, VT_DEVICE_GAMEPAD}},
  };
  if (config->layout == VT_LAYOUT_KEYBOARD_POINTER) {
    app->manifest.endpoints[0] = (vt_endpoint){1, 1, VT_DEVICE_KEYBOARD};
    app->manifest.endpoints[1] = (vt_endpoint){1, 2, VT_DEVICE_POINTER};
  }
  *result = app;
  return 0;
}

static int scene_describe(vt_app *app, vt_manifest *manifest) {
  *manifest = app->manifest;
  return 0;
}

static bool scene_input(vt_app *app, const vt_input *input) {
  if (!input || input->endpoint == 0 ||
      input->endpoint > app->manifest.endpoint_count || input->sequence == 0) {
    return false;
  }
  size_t index = input->endpoint - 1;
  const vt_endpoint *ep = &app->manifest.endpoints[index];
  if (input->seat != ep->seat || input->device != ep->device) {
    return false;
  }
  switch (input->device) {
  case VT_DEVICE_GAMEPAD: {
    uint16_t newly_pressed =
        (uint16_t)(input->state.pad_buttons & ~app->prev_buttons[index]);
    if (newly_pressed) {
      app->click_samples = 240;
    }
    app->prev_buttons[index] = app->pad_buttons[index];
    app->pad_buttons[index] = input->state.pad_buttons;
    break;
  }
  case VT_DEVICE_KEYBOARD:
    if (input->state.key.pressed && !app->keys[input->state.key.code]) {
      app->click_samples = 240;
    }
    app->keys[input->state.key.code] = input->state.key.pressed;
    break;
  case VT_DEVICE_POINTER: {
    int64_t nx = (int64_t)app->pointer_x + input->state.pointer.dx;
    int64_t ny = (int64_t)app->pointer_y + input->state.pointer.dy;
    if (nx < 0)
      nx = 0;
    if (ny < 0)
      ny = 0;
    if (nx >= (int64_t)app->manifest.width)
      nx = (int64_t)app->manifest.width - 1;
    if (ny >= (int64_t)app->manifest.height)
      ny = (int64_t)app->manifest.height - 1;
    app->pointer_x = (int32_t)nx;
    app->pointer_y = (int32_t)ny;
    if (input->state.pointer.buttons & ~app->pointer_buttons) {
      app->click_samples = 240;
    }
    app->pointer_buttons = input->state.pointer.buttons;
    app->pointer_visible = true;
    break;
  }
  case VT_DEVICE_TOUCH:
    return false;
  }
  app->input_sequences[index] = input->sequence;
  return true;
}

static int scene_reset_seat(vt_app *app, uint32_t seat) {
  for (size_t i = 0; i < app->manifest.endpoint_count; i++) {
    if (app->manifest.endpoints[i].seat != seat) {
      continue;
    }
    app->input_sequences[i] = 0;
    app->pad_buttons[i] = 0;
    app->prev_buttons[i] = 0;
    if (app->manifest.endpoints[i].device == VT_DEVICE_KEYBOARD) {
      memset(app->keys, 0, sizeof(app->keys));
    } else if (app->manifest.endpoints[i].device == VT_DEVICE_POINTER) {
      app->pointer_buttons = 0;
    }
  }
  return 0;
}

static int scene_step(vt_app *app, uint64_t now_ns, uint64_t *next_wake_ns) {
  if (!app->started) {
    app->next_wake_ns = now_ns;
    app->started = true;
    if (app->outputs.notice) {
      char msg[128];
      snprintf(msg, sizeof(msg), "scene %ux%u @ %uHz (%s detail=%u)",
               app->manifest.width, app->manifest.height, app->fps,
               app->format == VT_PIXFMT_YUV420P ? "yuv420p" : "rgb565",
               app->detail);
      app->outputs.notice(app->outputs.context, app->outputs.generation,
                          VT_NOTICE_INFO, msg);
    }
  }
  if (now_ns >= app->next_wake_ns) {
    uint64_t interval_ns = UINT64_C(1000000000) / app->fps;
    if (app->fps == 60) {
      interval_ns = 16666666 + (app->tick % 3 != 0);
    }
    if (!app->manual_clock && now_ns > app->next_wake_ns + interval_ns) {
      app->next_wake_ns = now_ns;
    }
    if (app->next_wake_ns > UINT64_MAX - interval_ns) {
      return -1;
    }
    if (app->outputs.video) {
      render_frame(app, app->next_wake_ns);
    }
    if (app->outputs.audio) {
      emit_audio(app, app->next_wake_ns);
    }
    app->tick++;
    app->next_wake_ns += interval_ns;
  }
  *next_wake_ns = app->next_wake_ns;
  return 0;
}

static bool scene_reconfigure(vt_app *app, const char *config_text) {
  if (!app || !config_text) {
    return false;
  }
  uint32_t v = 0;
  if (vt_app_config_u32(config_text, "detail", &v) && v <= 2) {
    app->detail = v;
  }
  app->auto_scroll =
      vt_app_config_bool(config_text, "scroll", app->auto_scroll);
  if (strstr(config_text, "reset")) {
    app->cam_x = 0;
    app->cam_y = 0;
    app->ship_x = (int32_t)(app->manifest.width / 3);
    app->ship_y = (int32_t)(app->manifest.height / 2);
  }
  return true;
}

static void scene_close(vt_app *app) { free_app(app); }

const vt_app_ops_v1 vt_scene_ops = {
    .version = VT_APP_VERSION,
    .open = scene_open,
    .describe = scene_describe,
    .input = scene_input,
    .reset_seat = scene_reset_seat,
    .step = scene_step,
    .close = scene_close,
    .reconfigure = scene_reconfigure,
};
