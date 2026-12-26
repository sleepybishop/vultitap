#define _GNU_SOURCE

#include "client/prefs.h"
#include "client/runtime.h"
#include "client/sdl_common.h"
#include "client/ui_state.h"
#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "ipc/codec.h"
#include "platform/platform.h"

#include <SDL3/SDL.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  DS_SCREEN_W = 256,
  DS_SCREEN_H = 192,
  DS_DEFAULT_SCALE = 2,
  DS_MIC_CHUNK = 512,
  DS_MIC_DEFAULT_RATE = 32000,
};

typedef enum {
  DS_LAYOUT_VERTICAL = 0,
  DS_LAYOUT_HORIZONTAL,
  DS_LAYOUT_HYBRID,
  DS_LAYOUT_COUNT,
} ds_layout;

typedef enum {
  DS_SCREEN_BOTH = 0,
  DS_SCREEN_TOP,
  DS_SCREEN_BOTTOM,
} ds_screen_mode;

typedef enum {
  OVERLAY_NONE = 0,
  OVERLAY_MAIN,
  OVERLAY_PARTICIPANTS,
  OVERLAY_CONTROLLER,
  OVERLAY_AV,
  OVERLAY_STATS,
} overlay_screen;

typedef struct {
  SDL_Window *window;
  SDL_Renderer *renderer;
  SDL_Texture *texture;
  uint32_t tex_w, tex_h;
  bool dirty;
} ds_surface;

typedef struct {
  ds_surface main_surf;
  ds_surface bot_surf;
  SDL_Texture *bot_texture;
  uint32_t bot_tex_w, bot_tex_h;
  SDL_FRect top_rect;
  SDL_FRect bot_rect;

  vt_sdl_audio audio;
  SDL_AudioStream *mic;
  uint32_t mic_rate;
  uint64_t mic_blocks_sent;
  bool mic_open, mic_active, mic_blow, no_mic;
  uint64_t next_blow_ns;
  uint32_t rng_state;

  SDL_Gamepad *pad;
  vt_client_prefs prefs;
  vt_toast_queue toasts;
  vt_client_runtime *rt;

  overlay_screen overlay;
  int overlay_cursor;
  int rebind_slot;
  bool editing_nick;

  ds_layout layout;
  ds_screen_mode screen_mode;
  bool split_windows;
  bool pixel_art;
  bool stylus_down;
  bool stylus_is_finger;
  SDL_FingerID stylus_finger;

  uint64_t display_generation;
  vt_stream_offer top_offer;
  vt_stream_offer bot_offer;
  uint64_t top_frames, bot_frames;
  uint64_t fps_window_ns, fps_top_start, fps_bot_start;
  double top_fps, bot_fps;

  uint64_t frames_received;
  uint64_t frame_limit;
  uint64_t connect_deadline;
  uint64_t last_ui_tick_ns;
  bool dirty;
  bool quit;
} ds_client;

static volatile sig_atomic_t stop_requested;

static void stop_client(int signal_number) {
  (void)signal_number;
  stop_requested = 1;
}

static const char *layout_label(ds_layout layout) {
  switch (layout) {
  case DS_LAYOUT_VERTICAL:
    return "Vertical";
  case DS_LAYOUT_HORIZONTAL:
    return "Horizontal";
  case DS_LAYOUT_HYBRID:
    return "Hybrid";
  default:
    return "Vertical";
  }
}

static uint32_t next_rng(ds_client *ds) {
  uint32_t x = ds->rng_state ? ds->rng_state : 0x2468ace1u;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  ds->rng_state = x;
  return x;
}

static bool wants_top(const ds_client *ds) {
  return ds->screen_mode != DS_SCREEN_BOTTOM;
}

static bool wants_bottom(const ds_client *ds) {
  return ds->screen_mode != DS_SCREEN_TOP;
}

static bool gameplay_paused(const ds_client *ds) {
  return ds->overlay != OVERLAY_NONE;
}

static void push_toast(ds_client *ds, vt_toast_level level, const char *text) {
  vt_toasts_push(&ds->toasts, vt_ipc_now(), 0, level, text);
  ds->dirty = true;
}

static void save_prefs(const ds_client *ds) {
  if (!ds->frame_limit) {
    vt_client_prefs_save(&ds->prefs, NULL);
  }
}

static SDL_FRect fit_aspect(float x, float y, float w, float h, float aspect) {
  if (w <= 0.0f || h <= 0.0f || aspect <= 0.0f) {
    return (SDL_FRect){x, y, 0.0f, 0.0f};
  }
  float cur = w / h;
  if (cur > aspect) {
    float nw = h * aspect;
    return (SDL_FRect){x + (w - nw) * 0.5f, y, nw, h};
  }
  float nh = w / aspect;
  return (SDL_FRect){x, y + (h - nh) * 0.5f, w, nh};
}

static void compute_layout(ds_client *ds) {
  const float screen_aspect = (float)DS_SCREEN_W / (float)DS_SCREEN_H;
  if (ds->split_windows) {
    int tw = 0, th = 0, bw = 0, bh = 0;
    if (ds->main_surf.renderer) {
      SDL_GetCurrentRenderOutputSize(ds->main_surf.renderer, &tw, &th);
      ds->top_rect =
          fit_aspect(0.0f, 0.0f, (float)tw, (float)th, screen_aspect);
    }
    if (ds->bot_surf.renderer) {
      SDL_GetCurrentRenderOutputSize(ds->bot_surf.renderer, &bw, &bh);
      ds->bot_rect =
          fit_aspect(0.0f, 0.0f, (float)bw, (float)bh, screen_aspect);
    }
    return;
  }

  int rw = 0, rh = 0;
  SDL_GetCurrentRenderOutputSize(ds->main_surf.renderer, &rw, &rh);
  float fw = (float)rw;
  float fh = (float)rh;
  if (!wants_top(ds)) {
    ds->top_rect = (SDL_FRect){0};
    ds->bot_rect = fit_aspect(0.0f, 0.0f, fw, fh, screen_aspect);
    return;
  }
  if (!wants_bottom(ds)) {
    ds->top_rect = fit_aspect(0.0f, 0.0f, fw, fh, screen_aspect);
    ds->bot_rect = (SDL_FRect){0};
    return;
  }
  if (ds->layout == DS_LAYOUT_VERTICAL) {
    SDL_FRect box = fit_aspect(0.0f, 0.0f, fw, fh,
                               (float)DS_SCREEN_W / (float)(DS_SCREEN_H * 2));
    ds->top_rect = (SDL_FRect){box.x, box.y, box.w, box.h * 0.5f};
    ds->bot_rect =
        (SDL_FRect){box.x, box.y + box.h * 0.5f, box.w, box.h * 0.5f};
  } else if (ds->layout == DS_LAYOUT_HORIZONTAL) {
    SDL_FRect box = fit_aspect(0.0f, 0.0f, fw, fh,
                               (float)(DS_SCREEN_W * 2) / (float)DS_SCREEN_H);
    ds->top_rect = (SDL_FRect){box.x, box.y, box.w * 0.5f, box.h};
    ds->bot_rect =
        (SDL_FRect){box.x + box.w * 0.5f, box.y, box.w * 0.5f, box.h};
  } else {
    /* hybrid: large top screen on left, smaller bottom screen on right */
    float left_w = fw * 0.72f;
    float right_w = fw - left_w;
    ds->top_rect = fit_aspect(0.0f, 0.0f, left_w, fh, screen_aspect);
    ds->bot_rect = fit_aspect(left_w, 0.0f, right_w, fh, screen_aspect);
  }
}

static bool apply_all_texture_scales(ds_client *ds) {
  if (ds->main_surf.texture &&
      !vt_sdl_apply_texture_scale(ds->main_surf.texture, ds->main_surf.renderer,
                                  ds->pixel_art)) {
    return false;
  }
  if (ds->bot_texture &&
      !vt_sdl_apply_texture_scale(ds->bot_texture, ds->main_surf.renderer,
                                  ds->pixel_art)) {
    return false;
  }
  if (ds->bot_surf.texture &&
      !vt_sdl_apply_texture_scale(ds->bot_surf.texture, ds->bot_surf.renderer,
                                  ds->pixel_art)) {
    return false;
  }
  return true;
}

static bool ensure_texture(SDL_Renderer *renderer, SDL_Texture **tex,
                           uint32_t *tex_w, uint32_t *tex_h, uint32_t w,
                           uint32_t h, bool pixel_art) {
  if (*tex && *tex_w == w && *tex_h == h) {
    return true;
  }
  if (*tex) {
    SDL_DestroyTexture(*tex);
    *tex = NULL;
    *tex_w = *tex_h = 0;
  }
  *tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGB565,
                           SDL_TEXTUREACCESS_STREAMING, (int)w, (int)h);
  if (!*tex || !vt_sdl_apply_texture_scale(*tex, renderer, pixel_art)) {
    return false;
  }
  *tex_w = w;
  *tex_h = h;
  return true;
}

static void close_mic(ds_client *ds) {
  if (ds->mic) {
    SDL_DestroyAudioStream(ds->mic);
    ds->mic = NULL;
  }
  ds->mic_rate = 0;
  ds->mic_active = false;
}

static void sync_mic_device(ds_client *ds) {
  if (ds->no_mic || !ds->rt || !ds->rt->have_state ||
      !ds->rt->state.manifest.microphone || !ds->rt->grant.lease) {
    close_mic(ds);
    return;
  }
  uint32_t want_rate = ds->rt->state.manifest.audio_rate
                           ? ds->rt->state.manifest.audio_rate
                           : DS_MIC_DEFAULT_RATE;
  if (ds->mic && ds->mic_rate == want_rate) {
    return;
  }
  close_mic(ds);
  if (!vt_sdl_audio_prepare()) {
    return;
  }
  SDL_AudioSpec spec = {SDL_AUDIO_S16, 1, (int)want_rate};
  ds->mic = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &spec,
                                      NULL, NULL);
  if (!ds->mic) {
    return;
  }
  if (!SDL_ResumeAudioStreamDevice(ds->mic)) {
    close_mic(ds);
    return;
  }
  ds->mic_rate = want_rate;
}

static void service_microphone(ds_client *ds, uint64_t now_ns) {
  if (gameplay_paused(ds) || !ds->rt || !ds->rt->have_state ||
      !ds->rt->state.manifest.microphone || !ds->rt->grant.lease) {
    ds->mic_active = false;
    ds->mic_blow = false;
    close_mic(ds);
    return;
  }
  const bool *keys = SDL_GetKeyboardState(NULL);
  bool ptt = keys[SDL_SCANCODE_TAB] ||
             (ds->pad &&
              SDL_GetGamepadButton(ds->pad, SDL_GAMEPAD_BUTTON_RIGHT_STICK));
  bool blow =
      keys[SDL_SCANCODE_M] ||
      (ds->pad && SDL_GetGamepadButton(ds->pad, SDL_GAMEPAD_BUTTON_LEFT_STICK));
  bool live = !ds->no_mic && !blow && (ds->mic_open || ptt);
  if (live != ds->mic_active || blow != ds->mic_blow) {
    ds->mic_active = live;
    ds->mic_blow = blow;
    ds->dirty = true;
  }

  uint32_t rate = ds->rt->state.manifest.audio_rate
                      ? ds->rt->state.manifest.audio_rate
                      : DS_MIC_DEFAULT_RATE;
  if (blow) {
    close_mic(ds);
    /* synthetic mic blow burst at ~30 hz */
    if (!ds->next_blow_ns || now_ns >= ds->next_blow_ns) {
      int16_t noise[DS_MIC_CHUNK];
      for (size_t i = 0; i < DS_MIC_CHUNK; i++) {
        noise[i] = (int16_t)((int32_t)(next_rng(ds) & 0x7fffu) - 16384);
      }
      if (vt_client_send_microphone(ds->rt, noise, DS_MIC_CHUNK, rate)) {
        ds->mic_blocks_sent++;
      }
      ds->next_blow_ns =
          now_ns + (uint64_t)DS_MIC_CHUNK * UINT64_C(1000000000) / rate;
    }
    return;
  }
  ds->next_blow_ns = 0;

  if (!live) {
    close_mic(ds);
    return;
  }
  if (!ds->mic) {
    sync_mic_device(ds);
    if (!ds->mic) {
      return;
    }
  }
  int avail = SDL_GetAudioStreamAvailable(ds->mic);
  int16_t buf[DS_MIC_CHUNK];
  while (avail >= (int)sizeof(buf)) {
    int got = SDL_GetAudioStreamData(ds->mic, buf, (int)sizeof(buf));
    if (got <= 0) {
      break;
    }
    size_t frames = (size_t)got / sizeof(int16_t);
    if (frames &&
        vt_client_send_microphone(ds->rt, buf, frames, ds->mic_rate)) {
      ds->mic_blocks_sent++;
    }
    avail = SDL_GetAudioStreamAvailable(ds->mic);
  }
}

static int16_t norm_to_touch(float t) {
  if (t < 0.0f) {
    t = 0.0f;
  } else if (t > 1.0f) {
    t = 1.0f;
  }
  float v = t * 65534.0f - 32767.0f;
  if (v < -32767.0f) {
    return -32767;
  }
  if (v > 32767.0f) {
    return 32767;
  }
  return (int16_t)lroundf(v);
}

static bool map_bottom_point(const ds_client *ds, float rx, float ry,
                             bool require_inside, int16_t *out_x,
                             int16_t *out_y) {
  if (ds->bot_rect.w <= 0.0f || ds->bot_rect.h <= 0.0f) {
    return false;
  }
  float u = (rx - ds->bot_rect.x) / ds->bot_rect.w;
  float v = (ry - ds->bot_rect.y) / ds->bot_rect.h;
  if (require_inside && (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f)) {
    return false;
  }
  *out_x = norm_to_touch(u);
  *out_y = norm_to_touch(v);
  return true;
}

static SDL_Window *bottom_window(const ds_client *ds) {
  return ds->split_windows ? ds->bot_surf.window : ds->main_surf.window;
}

static SDL_Renderer *bottom_renderer(const ds_client *ds) {
  return ds->split_windows ? ds->bot_surf.renderer : ds->main_surf.renderer;
}

static void release_stylus(ds_client *ds) {
  if (ds->stylus_down) {
    ds->stylus_down = false;
    ds->stylus_is_finger = false;
    vt_client_set_touch(ds->rt, 0, 0, false);
  }
}

static void build_current_menu(const ds_client *ds,
                               vt_overlay_item items[VT_OVERLAY_MENU_MAX],
                               size_t *count) {
  const vt_client_runtime *rt = ds->rt;
  bool exists[VT_MAX_ENDPOINTS] = {0};
  bool occupied[VT_MAX_ENDPOINTS] = {0};
  if (rt->have_state && vt_client_wants_app(rt)) {
    for (uint32_t s = 1; s <= VT_MAX_ENDPOINTS; s++) {
      exists[s - 1] = vt_client_seat_exists(&rt->state, s);
      occupied[s - 1] = vt_client_seat_lease(&rt->state, s) != 0;
    }
  }
  *count =
      vt_overlay_build_menu(items, rt->can_play && vt_client_can_present(rt),
                            rt->grant.lease != 0, exists, occupied);
}

static void toggle_overlay(ds_client *ds) {
  if (ds->overlay == OVERLAY_NONE) {
    release_stylus(ds);
    vt_client_neutralize_input(ds->rt);
    ds->overlay = OVERLAY_MAIN;
    ds->overlay_cursor = 0;
    ds->rebind_slot = -1;
    ds->editing_nick = false;
  } else if (ds->editing_nick) {
    ds->editing_nick = false;
    SDL_StopTextInput(ds->main_surf.window);
  } else if (ds->rebind_slot >= 0) {
    ds->rebind_slot = -1;
  } else if (ds->overlay != OVERLAY_MAIN) {
    ds->overlay = OVERLAY_MAIN;
    ds->overlay_cursor = 0;
  } else {
    ds->overlay = OVERLAY_NONE;
  }
  vt_client_set_paused(ds->rt, gameplay_paused(ds));
  ds->dirty = true;
}

static void handle_av_adjust(ds_client *ds, int delta) {
  vt_client_runtime *rt = ds->rt;
  bool changed = false;
  switch (ds->overlay_cursor) {
  case 0: /* volume */
    ds->prefs.volume += delta * 5;
    if (ds->prefs.volume < 0) {
      ds->prefs.volume = 0;
    }
    if (ds->prefs.volume > 100) {
      ds->prefs.volume = 100;
    }
    if (ds->prefs.volume > 0 && rt->mute) {
      ds->prefs.mute = false;
      vt_client_set_mute(rt, false);
    }
    vt_sdl_audio_apply_gain(&ds->audio, ds->prefs.volume, rt->mute);
    changed = true;
    break;
  case 1: /* mute */
    ds->prefs.mute = !rt->mute;
    vt_client_set_mute(rt, ds->prefs.mute);
    vt_sdl_audio_apply_gain(&ds->audio, ds->prefs.volume, rt->mute);
    push_toast(ds, VT_TOAST_INFO, rt->mute ? "Audio muted" : "Audio unmuted");
    changed = true;
    break;
  case 2: /* layout */
    if (!ds->split_windows && ds->screen_mode == DS_SCREEN_BOTH) {
      ds->layout =
          (ds_layout)((ds->layout + DS_LAYOUT_COUNT + delta) % DS_LAYOUT_COUNT);
      char msg[64];
      snprintf(msg, sizeof(msg), "Layout: %s", layout_label(ds->layout));
      push_toast(ds, VT_TOAST_INFO, msg);
    }
    break;
  case 3: /* mic mode */
    if (ds->no_mic) {
      ds->no_mic = false;
      ds->mic_open = false;
      close_mic(ds);
      push_toast(ds, VT_TOAST_INFO, "Mic: Push-to-talk (Tab / R3)");
    } else if (!ds->mic_open) {
      ds->mic_open = true;
      sync_mic_device(ds);
      push_toast(ds, VT_TOAST_INFO, "Mic: Open");
    } else {
      ds->mic_open = false;
      ds->no_mic = true;
      close_mic(ds);
      push_toast(ds, VT_TOAST_INFO, "Mic: Disabled");
    }
    break;
  case 4: /* fullscreen */
    ds->prefs.fullscreen = !ds->prefs.fullscreen;
    SDL_SetWindowFullscreen(ds->main_surf.window, ds->prefs.fullscreen);
    changed = true;
    break;
  case 5: { /* pixel art */
#if SDL_VERSION_ATLEAST(3, 4, 0)
    if (SDL_GetVersion() >= SDL_VERSIONNUM(3, 4, 0)) {
      bool prev = ds->pixel_art;
      ds->pixel_art = !prev;
      if (!apply_all_texture_scales(ds)) {
        push_toast(ds, VT_TOAST_WARN,
                   "Renderer does not support PixelArt scaling");
        ds->pixel_art = prev;
        SDL_ClearError();
      } else {
        ds->prefs.pixel_art = ds->pixel_art;
        changed = true;
      }
    } else
#endif
    {
      push_toast(ds, VT_TOAST_WARN, "PixelArt requires SDL 3.4 or newer");
    }
    break;
  }
  case 6: /* perf hud */
    ds->prefs.perf_hud = !ds->prefs.perf_hud;
    changed = true;
    break;
  case 7: /* nickname */
    ds->editing_nick = !ds->editing_nick;
    if (ds->editing_nick) {
      SDL_StartTextInput(ds->main_surf.window);
    } else {
      SDL_StopTextInput(ds->main_surf.window);
      vt_client_set_nickname(rt, ds->prefs.nickname);
      changed = true;
    }
    break;
  default:
    break;
  }
  if (changed) {
    save_prefs(ds);
  }
  ds->dirty = true;
}

static void handle_menu_nav(ds_client *ds, int dir, bool confirm, bool back) {
  vt_client_runtime *rt = ds->rt;
  if (ds->overlay == OVERLAY_MAIN) {
    vt_overlay_item items[VT_OVERLAY_MENU_MAX];
    size_t count = 0;
    build_current_menu(ds, items, &count);
    if (back) {
      ds->overlay = OVERLAY_NONE;
      vt_client_set_paused(rt, false);
      ds->dirty = true;
      return;
    }
    if (dir != 0 && count) {
      ds->overlay_cursor = (ds->overlay_cursor + (int)count + dir) % (int)count;
      ds->dirty = true;
    } else if (confirm && count) {
      if (ds->overlay_cursor >= (int)count) {
        ds->overlay_cursor = 0;
      }
      vt_overlay_action action = items[ds->overlay_cursor].action;
      switch (action) {
      case VT_OVERLAY_RESUME:
        ds->overlay = OVERLAY_NONE;
        vt_client_set_paused(rt, false);
        break;
      case VT_OVERLAY_PARTICIPANTS:
        ds->overlay = OVERLAY_PARTICIPANTS;
        ds->overlay_cursor = 0;
        break;
      case VT_OVERLAY_RELEASE_SEAT:
        vt_client_release_seat(rt);
        ds->overlay = OVERLAY_NONE;
        vt_client_set_paused(rt, false);
        push_toast(ds, VT_TOAST_INFO, "Controller released - now watching");
        break;
      case VT_OVERLAY_CLAIM_SEAT_1:
      case VT_OVERLAY_CLAIM_SEAT_2:
      case VT_OVERLAY_CLAIM_SEAT_3:
      case VT_OVERLAY_CLAIM_SEAT_4: {
        uint32_t target = (uint32_t)(action - VT_OVERLAY_CLAIM_SEAT_1) + 1;
        vt_client_request_seat(rt, target);
        ds->overlay = OVERLAY_NONE;
        vt_client_set_paused(rt, false);
        if (vt_client_seat_lease(&rt->state, target)) {
          char msg[96];
          snprintf(msg, sizeof(msg),
                   "Player %u is occupied - will claim when free", target);
          push_toast(ds, VT_TOAST_WARN, msg);
        }
        break;
      }
      case VT_OVERLAY_CONTROLLER:
        ds->overlay = OVERLAY_CONTROLLER;
        ds->overlay_cursor = 0;
        ds->rebind_slot = -1;
        break;
      case VT_OVERLAY_AUDIO_VIDEO:
        ds->overlay = OVERLAY_AV;
        ds->overlay_cursor = 0;
        break;
      case VT_OVERLAY_STATS:
        ds->overlay = OVERLAY_STATS;
        ds->overlay_cursor = 0;
        break;
      case VT_OVERLAY_LEAVE:
        ds->quit = true;
        break;
      }
      ds->dirty = true;
    }
    return;
  }

  if (ds->overlay == OVERLAY_AV) {
    enum { AV_ITEMS = 9 };
    if (back) {
      ds->overlay = OVERLAY_MAIN;
      ds->overlay_cursor = 0;
      ds->dirty = true;
      return;
    }
    if (dir != 0) {
      ds->overlay_cursor = (ds->overlay_cursor + AV_ITEMS + dir) % AV_ITEMS;
      ds->dirty = true;
    } else if (confirm) {
      if (ds->overlay_cursor == 8) {
        ds->overlay = OVERLAY_MAIN;
        ds->overlay_cursor = 0;
        ds->dirty = true;
      } else {
        handle_av_adjust(ds, 1);
      }
    }
    return;
  }

  if (ds->overlay == OVERLAY_CONTROLLER) {
    enum { CTRL_ITEMS = VT_PAD_BUTTON_COUNT + 2 };
    if (back) {
      ds->overlay = OVERLAY_MAIN;
      ds->overlay_cursor = 0;
      ds->dirty = true;
      return;
    }
    if (dir != 0) {
      ds->overlay_cursor = (ds->overlay_cursor + CTRL_ITEMS + dir) % CTRL_ITEMS;
      ds->dirty = true;
    } else if (confirm) {
      if (ds->overlay_cursor < VT_PAD_BUTTON_COUNT) {
        ds->rebind_slot = ds->overlay_cursor;
      } else if (ds->overlay_cursor == VT_PAD_BUTTON_COUNT) {
        vt_client_prefs_reset_bindings(&ds->prefs);
        save_prefs(ds);
        push_toast(ds, VT_TOAST_INFO, "Controller bindings reset");
      } else {
        ds->overlay = OVERLAY_MAIN;
        ds->overlay_cursor = 0;
      }
      ds->dirty = true;
    }
    return;
  }

  if (ds->overlay == OVERLAY_PARTICIPANTS || ds->overlay == OVERLAY_STATS) {
    if (back || confirm) {
      ds->overlay = OVERLAY_MAIN;
      ds->overlay_cursor = 0;
      ds->dirty = true;
    }
  }
}

static void on_rt_connected(void *opaque, bool reconnected) {
  ds_client *ds = opaque;
  puts("QLINQ connected");
  if (reconnected) {
    push_toast(ds, VT_TOAST_INFO, "Reconnected");
  }
  ds->dirty = true;
}

static void clear_displays(ds_client *ds) {
  if (ds->main_surf.texture)
    SDL_DestroyTexture(ds->main_surf.texture);
  if (ds->bot_texture)
    SDL_DestroyTexture(ds->bot_texture);
  if (ds->bot_surf.texture)
    SDL_DestroyTexture(ds->bot_surf.texture);
  ds->main_surf.texture = ds->bot_texture = ds->bot_surf.texture = NULL;
  ds->display_generation = 0;
  ds->dirty = true;
}

static void on_rt_reconnecting(void *opaque) {
  ds_client *ds = opaque;
  release_stylus(ds);
  close_mic(ds);
  clear_displays(ds);
  ds->connect_deadline = ds->rt->reconnect_since_ns + UINT64_C(15000000000);
  push_toast(ds, VT_TOAST_WARN, "Connection interrupted - reconnecting");
  ds->dirty = true;
  puts("QLINQ reconnecting");
}

static bool on_rt_disconnected(void *opaque, const char *friendly,
                               const char *detail) {
  (void)opaque;
  fprintf(stderr, "%s%s%s\n", friendly, detail && detail[0] ? ": " : "",
          detail ? detail : "");
  return false;
}

static void on_rt_seat_claimed(void *opaque, const vt_grant *grant) {
  ds_client *ds = opaque;
  printf("Claimed seat %u in generation %" PRIu64 "\n", grant->seat,
         grant->generation);
  char msg[64];
  snprintf(msg, sizeof(msg), "Playing as Player %u", grant->seat);
  push_toast(ds, VT_TOAST_INFO, msg);
  if (ds->mic_open) {
    sync_mic_device(ds);
  }
}

static void on_rt_roster(void *opaque, const vt_net_roster *prev,
                         bool have_prev, const vt_net_roster *next) {
  ds_client *ds = opaque;
  if (have_prev) {
    vt_roster_diff_notify(&ds->toasts, prev, next, vt_ipc_now());
    ds->dirty = true;
  }
}

static void on_rt_toast(void *opaque, vt_toast_level level, const char *text) {
  push_toast(opaque, level, text);
}

static void on_rt_state(void *opaque, const vt_net_state *state,
                        bool app_changed) {
  ds_client *ds = opaque;
  if (app_changed || !state->app_id[0]) {
    release_stylus(ds);
    if (ds->mic_open) {
      sync_mic_device(ds);
    } else {
      close_mic(ds);
    }
  }
  ds->dirty = true;
}

static void on_rt_discovery(void *opaque, vt_discovery_status status,
                            const vt_stream_catalog *catalog,
                            const vt_stream_selection *selections,
                            size_t count) {
  ds_client *ds = opaque;
  vt_stream_offer old_top = ds->top_offer, old_bot = ds->bot_offer;
  ds->top_offer = (vt_stream_offer){0};
  ds->bot_offer = (vt_stream_offer){0};
  if (status == VT_DISCOVERY_READY && catalog) {
    for (size_t i = 0; i < count; i++) {
      if (selections[i].count == 1 &&
          selections[i].tracks[0] < catalog->count) {
        const vt_stream_offer *o = &catalog->tracks[selections[i].tracks[0]];
        if (!strcmp(o->stream, "screen/top")) {
          ds->top_offer = *o;
        } else if (!strcmp(o->stream, "screen/bottom")) {
          ds->bot_offer = *o;
        }
      }
    }
  }
  if ((catalog && ds->display_generation != catalog->generation) ||
      old_top.binding != ds->top_offer.binding ||
      old_bot.binding != ds->bot_offer.binding ||
      status != VT_DISCOVERY_READY) {
    clear_displays(ds);
  }
  ds->display_generation = catalog ? catalog->generation : 0;
  ds->dirty = true;
}

static bool on_rt_stream_video(void *opaque, const vt_stream_offer *offer,
                               const vt_video *frame, uint64_t sequence) {
  (void)sequence;
  ds_client *ds = opaque;
  if (!offer || !frame) {
    return true;
  }
  if (!strcmp(offer->stream, "screen/top")) {
    if (!ds->main_surf.renderer) {
      return true;
    }
    if (!ensure_texture(ds->main_surf.renderer, &ds->main_surf.texture,
                        &ds->main_surf.tex_w, &ds->main_surf.tex_h,
                        frame->width, frame->height, ds->pixel_art) ||
        !SDL_UpdateTexture(ds->main_surf.texture, NULL, frame->pixels,
                           (int)frame->pitch_bytes)) {
      return false;
    }
    ds->top_offer = *offer;
    ds->top_frames++;
    ds->main_surf.dirty = ds->dirty = true;
    ds->frames_received++;
  } else if (!strcmp(offer->stream, "screen/bottom")) {
    SDL_Renderer *r = bottom_renderer(ds);
    if (!r) {
      return true;
    }
    SDL_Texture **tex =
        ds->split_windows ? &ds->bot_surf.texture : &ds->bot_texture;
    uint32_t *tw = ds->split_windows ? &ds->bot_surf.tex_w : &ds->bot_tex_w;
    uint32_t *th = ds->split_windows ? &ds->bot_surf.tex_h : &ds->bot_tex_h;
    if (!ensure_texture(r, tex, tw, th, frame->width, frame->height,
                        ds->pixel_art) ||
        !SDL_UpdateTexture(*tex, NULL, frame->pixels,
                           (int)frame->pitch_bytes)) {
      return false;
    }
    ds->bot_offer = *offer;
    ds->bot_frames++;
    if (ds->split_windows) {
      ds->bot_surf.dirty = true;
    } else {
      ds->main_surf.dirty = true;
    }
    ds->dirty = true;
    ds->frames_received++;
  }
  return true;
}

static bool on_rt_audio_prepare(void *opaque) {
  (void)opaque;
  return vt_sdl_audio_prepare();
}

static void on_rt_audio_reset(void *opaque) {
  ds_client *ds = opaque;
  vt_sdl_audio_reset(&ds->audio);
}

static bool on_rt_audio_block(void *opaque, const vt_audio *block,
                              uint32_t sample_rate, bool opus,
                              bool protected_audio, bool concealed,
                              uint64_t missing_samples, size_t wire_bytes) {
  (void)wire_bytes;
  ds_client *ds = opaque;
  return vt_sdl_audio_push(&ds->audio, block, sample_rate, opus,
                           protected_audio, concealed, missing_samples,
                           ds->prefs.volume, ds->rt->mute, NULL,
                           ds->rt->state.generation);
}

static void on_rt_dirty(void *opaque) {
  ds_client *ds = opaque;
  ds->dirty = true;
}

static bool begin_ui_layer(SDL_Renderer *r) {
  return SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND) &&
         SDL_SetRenderLogicalPresentation(r, VT_SDL_UI_CANVAS_W,
                                          VT_SDL_UI_CANVAS_H,
                                          SDL_LOGICAL_PRESENTATION_LETTERBOX) &&
         SDL_SetRenderScale(r, 2.0f, 2.0f);
}

static void end_ui_layer(SDL_Renderer *r) {
  SDL_SetRenderScale(r, 1.0f, 1.0f);
  SDL_SetRenderLogicalPresentation(r, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
}

static const char *mic_status_label(const ds_client *ds) {
  if (ds->no_mic) {
    return "Off";
  }
  if (ds->mic_blow) {
    return "Blow";
  }
  if (ds->mic_active) {
    return ds->mic_open ? "Open (live)" : "PTT (live)";
  }
  return ds->mic_open ? "Open" : "PTT";
}

static void paint_overlay(ds_client *ds, SDL_Renderer *r) {
  const vt_client_runtime *rt = ds->rt;
  SDL_FRect backdrop = {0, 0, VT_SDL_UI_CANVAS_W / 2.0f,
                        VT_SDL_UI_CANVAS_H / 2.0f};
  SDL_SetRenderDrawColor(r, 18, 22, 28, 165);
  SDL_RenderFillRect(r, &backdrop);

  SDL_FRect card = {36, 24, 312, 288};
  vt_sdl_ui_box(r, card, 42, 48, 60, 245);

  SDL_SetRenderDrawColor(r, 236, 239, 244, 255);
  SDL_RenderDebugText(r, 50, 36, "VULTITAP DS");
  SDL_SetRenderDrawColor(r, rt->ready ? 163 : 235, rt->ready ? 190 : 203,
                         rt->ready ? 140 : 139, 255);
  SDL_RenderDebugText(r, 242, 36, rt->ready ? "* Connected" : "* Reconnecting");

  if (ds->overlay == OVERLAY_MAIN) {
    SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
    SDL_RenderDebugTextFormat(r, 50, 56, "%.28s",
                              rt->state.app_id[0] ? rt->state.app_id
                                                  : "Session idle");
    SDL_SetRenderDrawColor(r, 180, 188, 200, 255);
    if (rt->grant.lease) {
      SDL_RenderDebugTextFormat(r, 50, 70, "Playing as Player %u",
                                rt->grant.seat);
    } else if (rt->seat) {
      SDL_RenderDebugTextFormat(r, 50, 70, "Watching (Player %u)", rt->seat);
    } else {
      SDL_RenderDebugText(r, 50, 70, "Spectating");
    }

    vt_overlay_item items[VT_OVERLAY_MENU_MAX];
    size_t count = 0;
    build_current_menu(ds, items, &count);
    for (size_t i = 0; i < count; i++) {
      float y = 94.0f + (float)i * 20.0f;
      if ((int)i == ds->overlay_cursor) {
        SDL_FRect hi = {46, y - 3, 292, 16};
        SDL_SetRenderDrawColor(r, 67, 76, 94, 255);
        SDL_RenderFillRect(r, &hi);
        SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
      } else {
        SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
      }
      SDL_RenderDebugText(r, 56, y, items[i].label);
    }
    SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
    SDL_RenderDebugText(r, 50, 290, "Esc/; Menu  F2 Layout  F3 HUD");
  } else if (ds->overlay == OVERLAY_PARTICIPANTS) {
    vt_sdl_ui_paint_participants(r, &rt->roster);
  } else if (ds->overlay == OVERLAY_CONTROLLER) {
    vt_sdl_ui_paint_controller(r, ds->pad, &ds->prefs, ds->overlay_cursor,
                               ds->rebind_slot);
  } else if (ds->overlay == OVERLAY_AV) {
    SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
    SDL_RenderDebugText(r, 50, 56, "Audio, video & DS settings");
    char rows[9][48];
    snprintf(rows[0], sizeof(rows[0]), "Volume          < %3d%% >",
             ds->prefs.volume);
    snprintf(rows[1], sizeof(rows[1]), "Mute            %s",
             rt->mute ? "On" : "Off");
    snprintf(rows[2], sizeof(rows[2]), "Layout          %s",
             ds->split_windows                   ? "Split windows"
             : ds->screen_mode != DS_SCREEN_BOTH ? "Single screen"
                                                 : layout_label(ds->layout));
    snprintf(rows[3], sizeof(rows[3]), "Microphone      %s",
             ds->no_mic ? "Disabled"
                        : (ds->mic_open ? "Open" : "PTT (Tab/R3)"));
    snprintf(rows[4], sizeof(rows[4]), "Fullscreen      %s",
             ds->prefs.fullscreen ? "On" : "Off");
    snprintf(rows[5], sizeof(rows[5]), "PixelArt scale  %s",
             ds->pixel_art ? "On" : "Off");
    snprintf(rows[6], sizeof(rows[6]), "Perf overlay    %s",
             ds->prefs.perf_hud ? "On" : "Off");
    snprintf(rows[7], sizeof(rows[7]), "Nickname        %.16s%s",
             ds->prefs.nickname[0] ? ds->prefs.nickname : "(none)",
             ds->editing_nick ? "_" : "");
    snprintf(rows[8], sizeof(rows[8]), "Back");
    for (int i = 0; i < 9; i++) {
      float y = 80.0f + (float)i * 21.0f;
      if (i == ds->overlay_cursor) {
        SDL_FRect hi = {46, y - 3, 292, 16};
        SDL_SetRenderDrawColor(r, 67, 76, 94, 255);
        SDL_RenderFillRect(r, &hi);
        SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
      } else {
        SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
      }
      SDL_RenderDebugText(r, 54, y, rows[i]);
    }
    SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
    SDL_RenderDebugText(r, 50, 290,
                        ds->editing_nick ? "Type name, Enter to save"
                                         : "Left/Right/Enter  Esc: Back");
  } else if (ds->overlay == OVERLAY_STATS) {
    SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
    SDL_RenderDebugText(r, 50, 56, "DS connection & debug stats");
    int32_t rtt_ms = vt_client_get_rtt_ms(rt);
    SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
    SDL_RenderDebugTextFormat(r, 54, 78, "Top track     %.18s",
                              ds->top_offer.name[0] ? ds->top_offer.name : "-");
    SDL_RenderDebugTextFormat(r, 54, 93,
                              "Top rate      %.1f FPS (#%" PRIu64 ")",
                              ds->top_fps, ds->top_frames);
    SDL_RenderDebugTextFormat(r, 54, 108, "Bot track     %.18s",
                              ds->bot_offer.name[0] ? ds->bot_offer.name : "-");
    SDL_RenderDebugTextFormat(r, 54, 123,
                              "Bot rate      %.1f FPS (#%" PRIu64 ")",
                              ds->bot_fps, ds->bot_frames);
    if (rtt_ms >= 0) {
      SDL_RenderDebugTextFormat(r, 54, 138, "Path RTT      %" PRId32 " ms",
                                rtt_ms);
    } else {
      SDL_RenderDebugText(r, 54, 138, "Path RTT      -");
    }
    SDL_RenderDebugTextFormat(r, 54, 153, "Audio blocks  %" PRIu64 " (%s %uHz)",
                              rt->blocks,
                              vt_client_uses_opus(rt) ? "Opus" : "PCM",
                              rt->state.manifest.audio_rate);
    SDL_RenderDebugTextFormat(r, 54, 168,
                              "Audio gaps    %" PRIu64 " (clr:%" PRIu64 ")",
                              rt->audio_gaps, ds->audio.clears);
    SDL_RenderDebugTextFormat(r, 54, 183, "Microphone    %s (#%" PRIu64 ")",
                              mic_status_label(ds), ds->mic_blocks_sent);
    vt_net_delivery_stats dstats = {0};
    vt_client_get_delivery_stats(rt, &dstats);
    const char *delivery = !rt->multicast                      ? "Unicast"
                           : dstats.group_packets_received > 0 ? "Native SSM"
                           : dstats.group_fallbacks > 0 ? "Fallback (unicast)"
                                                        : "Multicast pending";
    SDL_RenderDebugTextFormat(r, 54, 198, "Delivery      %s", delivery);
    SDL_RenderDebugTextFormat(
        r, 54, 213, "Session       gen %" PRIu64 " seat %u",
        rt->state.generation, rt->grant.lease ? rt->grant.seat : 0u);
    SDL_RenderDebugTextFormat(r, 54, 228, "Host          %.22s",
                              rt->remote_host[0] ? rt->remote_host : "-");
    vt_client_display_health health[2];
    size_t count = vt_client_get_display_health(rt, health, 2);
    for (size_t i = 0; i < count && i < 2; i++) {
      const char *name =
          !strcmp(health[i].stream, "screen/top") ? "Top" : "Bot";
      SDL_RenderDebugTextFormat(r, 54, 243 + (float)i * 15,
                                "%s frame age %" PRIu64 " ms", name,
                                health[i].age_ms);
    }
    if (count == 2 && health[0].have_skew)
      SDL_RenderDebugTextFormat(r, 54, 273, "Screen skew   %" PRIu64 " ms",
                                health[0].skew_ms);
    else
      SDL_RenderDebugText(r, 54, 273, "Screen skew   -");
    SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
    SDL_RenderDebugText(r, 50, 290, "Esc / B to return");
  }
}

static void paint_ui_layers(ds_client *ds, SDL_Renderer *r, uint64_t now_ns) {
  vt_toasts_prune(&ds->toasts, now_ns);
  bool show_perf = ds->prefs.perf_hud && ds->overlay == OVERLAY_NONE;
  bool show_reconn = ds->rt->reconnecting && ds->overlay == OVERLAY_NONE;
  if (ds->overlay == OVERLAY_NONE && !show_perf && !show_reconn &&
      !ds->toasts.count) {
    return;
  }
  if (!begin_ui_layer(r)) {
    return;
  }
  if (show_reconn) {
    SDL_FRect card = {62, 116, 260, 86};
    vt_sdl_ui_box(r, card, 38, 43, 54, 225);
    uint64_t secs =
        (now_ns - ds->rt->reconnect_since_ns) / UINT64_C(1000000000);
    SDL_SetRenderDrawColor(r, 235, 203, 139, 255);
    SDL_RenderDebugText(r, 84, 132, "Connection interrupted");
    SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
    SDL_RenderDebugTextFormat(r, 84, 152, "Reconnecting... (%" PRIu64 "s)",
                              secs);
    SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
    SDL_RenderDebugText(r, 84, 178, "Esc or ; for menu");
  }
  if (ds->overlay != OVERLAY_NONE) {
    paint_overlay(ds, r);
  }
  if (show_perf) {
    SDL_FRect pill = {8, 8, 286, 20};
    SDL_SetRenderDrawColor(r, 24, 28, 36, 195);
    SDL_RenderFillRect(r, &pill);
    SDL_SetRenderDrawColor(r, 163, 190, 140, 255);
    const char *codec = ds->top_offer.codec[0]   ? ds->top_offer.codec
                        : ds->bot_offer.codec[0] ? ds->bot_offer.codec
                                                 : "wait";
    int32_t rtt = vt_client_get_rtt_ms(ds->rt);
    double fps = wants_top(ds) ? ds->top_fps : ds->bot_fps;
    if (rtt >= 0) {
      SDL_RenderDebugTextFormat(
          r, 14, 14, "%.6s %.0fFPS %" PRId32 "ms T:%" PRIu64 " B:%" PRIu64,
          codec, fps, rtt, ds->top_frames, ds->bot_frames);
    } else {
      SDL_RenderDebugTextFormat(r, 14, 14,
                                "%.6s %.0fFPS T:%" PRIu64 " B:%" PRIu64, codec,
                                fps, ds->top_frames, ds->bot_frames);
    }
  }
  vt_sdl_ui_paint_toasts(r, &ds->toasts, now_ns);
  end_ui_layer(r);
}

static void render_mic_badge(SDL_Renderer *renderer, const ds_client *ds) {
  if (!ds->mic_active && !ds->mic_blow) {
    return;
  }
  int rw = 0, rh = 0;
  SDL_GetCurrentRenderOutputSize(renderer, &rw, &rh);
  if (rw < 24 || rh < 24) {
    return;
  }
  if (ds->mic_blow) {
    SDL_SetRenderDrawColor(renderer, 240, 175, 45, 255);
  } else {
    SDL_SetRenderDrawColor(renderer, 64, 214, 112, 255);
  }
  SDL_FRect dot = {(float)rw - 18.0f, 8.0f, 10.0f, 10.0f};
  SDL_RenderFillRect(renderer, &dot);
}

static void render_all(ds_client *ds) {
  uint64_t now_ns = vt_ipc_now();
  compute_layout(ds);
  if (ds->split_windows) {
    if (ds->main_surf.renderer) {
      SDL_SetRenderDrawColor(ds->main_surf.renderer, 16, 18, 22, 255);
      SDL_RenderClear(ds->main_surf.renderer);
      if (ds->main_surf.texture) {
        SDL_RenderTexture(ds->main_surf.renderer, ds->main_surf.texture, NULL,
                          &ds->top_rect);
      }
      render_mic_badge(ds->main_surf.renderer, ds);
      paint_ui_layers(ds, ds->main_surf.renderer, now_ns);
      SDL_RenderPresent(ds->main_surf.renderer);
      ds->main_surf.dirty = false;
    }
    if (ds->bot_surf.renderer) {
      SDL_SetRenderDrawColor(ds->bot_surf.renderer, 16, 18, 22, 255);
      SDL_RenderClear(ds->bot_surf.renderer);
      if (ds->bot_surf.texture) {
        SDL_RenderTexture(ds->bot_surf.renderer, ds->bot_surf.texture, NULL,
                          &ds->bot_rect);
      }
      SDL_RenderPresent(ds->bot_surf.renderer);
      ds->bot_surf.dirty = false;
    }
  } else if (ds->main_surf.renderer) {
    SDL_SetRenderDrawColor(ds->main_surf.renderer, 16, 18, 22, 255);
    SDL_RenderClear(ds->main_surf.renderer);
    if (wants_top(ds) && ds->main_surf.texture) {
      SDL_RenderTexture(ds->main_surf.renderer, ds->main_surf.texture, NULL,
                        &ds->top_rect);
    }
    if (wants_bottom(ds) && ds->bot_texture) {
      SDL_RenderTexture(ds->main_surf.renderer, ds->bot_texture, NULL,
                        &ds->bot_rect);
    }
    render_mic_badge(ds->main_surf.renderer, ds);
    paint_ui_layers(ds, ds->main_surf.renderer, now_ns);
    SDL_RenderPresent(ds->main_surf.renderer);
    ds->main_surf.dirty = false;
  }
  ds->dirty = false;
}

static void update_focus(ds_client *ds) {
  bool focused = false;
  if (ds->main_surf.window &&
      (SDL_GetWindowFlags(ds->main_surf.window) & SDL_WINDOW_INPUT_FOCUS)) {
    focused = true;
  }
  if (ds->bot_surf.window &&
      (SDL_GetWindowFlags(ds->bot_surf.window) & SDL_WINDOW_INPUT_FOCUS)) {
    focused = true;
  }
  bool was_focused = ds->rt->focused;
  vt_client_set_focused(ds->rt, focused);
  if (!focused && was_focused) {
    release_stylus(ds);
    vt_client_suspend_seat(ds->rt);
  }
}

static void update_fps_window(ds_client *ds, uint64_t now_ns) {
  if (!ds->fps_window_ns) {
    ds->fps_window_ns = now_ns;
    ds->fps_top_start = ds->top_frames;
    ds->fps_bot_start = ds->bot_frames;
    return;
  }
  uint64_t span = now_ns - ds->fps_window_ns;
  if (span >= UINT64_C(1000000000)) {
    double secs = (double)span / 1000000000.0;
    ds->top_fps = (double)(ds->top_frames - ds->fps_top_start) / secs;
    ds->bot_fps = (double)(ds->bot_frames - ds->fps_bot_start) / secs;
    ds->fps_window_ns = now_ns;
    ds->fps_top_start = ds->top_frames;
    ds->fps_bot_start = ds->bot_frames;
    if (ds->overlay == OVERLAY_STATS || ds->prefs.perf_hud) {
      ds->dirty = true;
    }
  }
}

static void handle_events(ds_client *ds) {
  SDL_Window *bot_win = bottom_window(ds);
  SDL_WindowID bot_id = bot_win ? SDL_GetWindowID(bot_win) : 0;
  SDL_Renderer *bot_ren = bottom_renderer(ds);
  bool focus_changed = false;

  SDL_Event event;
  while (SDL_PollEvent(&event)) {
    switch (event.type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
      ds->quit = true;
      break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      focus_changed = true;
      break;
    case SDL_EVENT_WINDOW_EXPOSED:
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
      ds->dirty = true;
      break;
    case SDL_EVENT_GAMEPAD_ADDED:
      if (!ds->pad) {
        ds->pad = SDL_OpenGamepad(event.gdevice.which);
        if (ds->pad) {
          char msg[128];
          const char *name = SDL_GetGamepadName(ds->pad);
          snprintf(msg, sizeof(msg), "Controller connected: %s",
                   name ? name : "Gamepad");
          push_toast(ds, VT_TOAST_INFO, msg);
        }
      }
      break;
    case SDL_EVENT_GAMEPAD_REMOVED:
      if (ds->pad && SDL_GetGamepadID(ds->pad) == event.gdevice.which) {
        SDL_CloseGamepad(ds->pad);
        ds->pad = NULL;
        push_toast(ds, VT_TOAST_WARN, "Controller disconnected");
      }
      break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
      if (!ds->pad || SDL_GetGamepadID(ds->pad) != event.gbutton.which) {
        break;
      }
      {
        SDL_GamepadButton btn = (SDL_GamepadButton)event.gbutton.button;
        if (ds->editing_nick) {
          if (btn == SDL_GAMEPAD_BUTTON_SOUTH ||
              btn == SDL_GAMEPAD_BUTTON_EAST) {
            ds->editing_nick = false;
            SDL_StopTextInput(ds->main_surf.window);
            if (btn == SDL_GAMEPAD_BUTTON_SOUTH) {
              save_prefs(ds);
              vt_client_set_nickname(ds->rt, ds->prefs.nickname);
            }
            ds->dirty = true;
          }
          break;
        }
        if (ds->rebind_slot >= 0) {
          if (btn >= 0 && btn < 32) {
            ds->prefs.pad_buttons[ds->rebind_slot] = (int8_t)btn;
            save_prefs(ds);
            push_toast(ds, VT_TOAST_INFO, "Button rebound");
          }
          ds->rebind_slot = -1;
          ds->dirty = true;
          break;
        }
        if (btn == SDL_GAMEPAD_BUTTON_GUIDE) {
          toggle_overlay(ds);
          break;
        }
        if (ds->overlay != OVERLAY_NONE) {
          if (btn == SDL_GAMEPAD_BUTTON_DPAD_UP) {
            handle_menu_nav(ds, -1, false, false);
          } else if (btn == SDL_GAMEPAD_BUTTON_DPAD_DOWN) {
            handle_menu_nav(ds, 1, false, false);
          } else if (btn == SDL_GAMEPAD_BUTTON_DPAD_LEFT &&
                     ds->overlay == OVERLAY_AV) {
            handle_av_adjust(ds, -1);
          } else if (btn == SDL_GAMEPAD_BUTTON_DPAD_RIGHT &&
                     ds->overlay == OVERLAY_AV) {
            handle_av_adjust(ds, 1);
          } else if (btn == SDL_GAMEPAD_BUTTON_SOUTH) {
            handle_menu_nav(ds, 0, true, false);
          } else if (btn == SDL_GAMEPAD_BUTTON_EAST) {
            handle_menu_nav(ds, 0, false, true);
          }
          break;
        }
        vt_sdl_pad_latch_press(ds->rt, &ds->prefs, SDL_SCANCODE_UNKNOWN, btn);
      }
      break;
    case SDL_EVENT_TEXT_INPUT:
      if (ds->editing_nick && event.text.text) {
        size_t len = strlen(ds->prefs.nickname);
        for (const char *p = event.text.text; *p && len < VT_NET_NICK_MAX;
             p++) {
          unsigned char c = (unsigned char)*p;
          if (c >= 32 && c <= 126) {
            ds->prefs.nickname[len++] = (char)c;
          }
        }
        ds->prefs.nickname[len] = '\0';
        ds->dirty = true;
      }
      break;
    case SDL_EVENT_KEY_DOWN: {
      SDL_Scancode sc = event.key.scancode;
      if (ds->editing_nick) {
        if (sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_KP_ENTER ||
            sc == SDL_SCANCODE_ESCAPE) {
          ds->editing_nick = false;
          SDL_StopTextInput(ds->main_surf.window);
          if (sc != SDL_SCANCODE_ESCAPE) {
            save_prefs(ds);
            vt_client_set_nickname(ds->rt, ds->prefs.nickname);
          }
          ds->dirty = true;
        } else if (sc == SDL_SCANCODE_BACKSPACE) {
          size_t len = strlen(ds->prefs.nickname);
          if (len) {
            ds->prefs.nickname[len - 1] = '\0';
            ds->dirty = true;
          }
        }
        break;
      }
      if (event.key.repeat) {
        break;
      }
      if (ds->rebind_slot >= 0) {
        if (sc == SDL_SCANCODE_ESCAPE) {
          ds->rebind_slot = -1;
        } else if (sc != SDL_SCANCODE_UNKNOWN && sc != SDL_SCANCODE_SEMICOLON) {
          ds->prefs.pad_keys[ds->rebind_slot] = (uint16_t)sc;
          save_prefs(ds);
          push_toast(ds, VT_TOAST_INFO, "Key rebound");
          ds->rebind_slot = -1;
        }
        ds->dirty = true;
        break;
      }
      if (sc == SDL_SCANCODE_Q && (event.key.mod & SDL_KMOD_CTRL)) {
        ds->quit = true;
        break;
      }
      if (sc == SDL_SCANCODE_ESCAPE || sc == SDL_SCANCODE_SEMICOLON) {
        toggle_overlay(ds);
        break;
      }
      if (sc == SDL_SCANCODE_F3) {
        ds->prefs.perf_hud = !ds->prefs.perf_hud;
        save_prefs(ds);
        ds->dirty = true;
        break;
      }
      if (sc == SDL_SCANCODE_F2 && !ds->split_windows &&
          ds->screen_mode == DS_SCREEN_BOTH) {
        ds->layout = (ds_layout)((ds->layout + 1) % DS_LAYOUT_COUNT);
        char msg[64];
        snprintf(msg, sizeof(msg), "Layout: %s", layout_label(ds->layout));
        push_toast(ds, VT_TOAST_INFO, msg);
        break;
      }
      if (sc == SDL_SCANCODE_F6) {
        if (ds->no_mic) {
          ds->no_mic = false;
          ds->mic_open = true;
          sync_mic_device(ds);
        } else {
          ds->mic_open = !ds->mic_open;
          if (ds->mic_open) {
            sync_mic_device(ds);
          }
        }
        push_toast(ds, VT_TOAST_INFO,
                   ds->mic_open ? "Mic: Open" : "Mic: Push-to-talk");
        break;
      }
      if (sc == SDL_SCANCODE_F11) {
        SDL_Window *win = SDL_GetWindowFromID(event.key.windowID);
        if (win) {
          bool full = (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) != 0;
          SDL_SetWindowFullscreen(win, !full);
          if (win == ds->main_surf.window) {
            ds->prefs.fullscreen = !full;
            save_prefs(ds);
          }
          ds->dirty = true;
        }
        break;
      }
      if (ds->overlay != OVERLAY_NONE) {
        if (sc == SDL_SCANCODE_UP) {
          handle_menu_nav(ds, -1, false, false);
        } else if (sc == SDL_SCANCODE_DOWN) {
          handle_menu_nav(ds, 1, false, false);
        } else if (sc == SDL_SCANCODE_LEFT && ds->overlay == OVERLAY_AV) {
          handle_av_adjust(ds, -1);
        } else if (sc == SDL_SCANCODE_RIGHT && ds->overlay == OVERLAY_AV) {
          handle_av_adjust(ds, 1);
        } else if (sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_KP_ENTER ||
                   sc == SDL_SCANCODE_SPACE) {
          handle_menu_nav(ds, 0, true, false);
        }
        break;
      }
      vt_sdl_pad_latch_press(ds->rt, &ds->prefs, sc,
                             SDL_GAMEPAD_BUTTON_INVALID);
      break;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
      if (!gameplay_paused(ds) && event.button.button == SDL_BUTTON_LEFT &&
          bot_ren && event.button.windowID == bot_id && wants_bottom(ds)) {
        compute_layout(ds);
        float rx = 0.0f, ry = 0.0f;
        int16_t tx = 0, ty = 0;
        if (SDL_RenderCoordinatesFromWindow(bot_ren, event.button.x,
                                            event.button.y, &rx, &ry) &&
            map_bottom_point(ds, rx, ry, true, &tx, &ty)) {
          ds->stylus_down = true;
          ds->stylus_is_finger = false;
          vt_client_set_touch(ds->rt, tx, ty, true);
        }
      }
      break;
    case SDL_EVENT_MOUSE_MOTION:
      if (!gameplay_paused(ds) && ds->stylus_down && !ds->stylus_is_finger &&
          bot_ren && event.motion.windowID == bot_id) {
        float rx = 0.0f, ry = 0.0f;
        int16_t tx = 0, ty = 0;
        if (SDL_RenderCoordinatesFromWindow(bot_ren, event.motion.x,
                                            event.motion.y, &rx, &ry) &&
            map_bottom_point(ds, rx, ry, false, &tx, &ty)) {
          vt_client_set_touch(ds->rt, tx, ty, true);
        }
      }
      break;
    case SDL_EVENT_MOUSE_BUTTON_UP:
      if (event.button.button == SDL_BUTTON_LEFT && ds->stylus_down &&
          !ds->stylus_is_finger) {
        release_stylus(ds);
      }
      break;
    case SDL_EVENT_FINGER_DOWN:
      if (!gameplay_paused(ds) && !ds->stylus_down && bot_ren &&
          event.tfinger.windowID == bot_id && wants_bottom(ds)) {
        compute_layout(ds);
        int rw = 0, rh = 0;
        SDL_GetCurrentRenderOutputSize(bot_ren, &rw, &rh);
        int16_t tx = 0, ty = 0;
        if (map_bottom_point(ds, event.tfinger.x * (float)rw,
                             event.tfinger.y * (float)rh, true, &tx, &ty)) {
          ds->stylus_down = true;
          ds->stylus_is_finger = true;
          ds->stylus_finger = event.tfinger.fingerID;
          vt_client_set_touch(ds->rt, tx, ty, true);
        }
      }
      break;
    case SDL_EVENT_FINGER_MOTION:
      if (!gameplay_paused(ds) && ds->stylus_down && ds->stylus_is_finger &&
          event.tfinger.fingerID == ds->stylus_finger && bot_ren) {
        int rw = 0, rh = 0;
        SDL_GetCurrentRenderOutputSize(bot_ren, &rw, &rh);
        int16_t tx = 0, ty = 0;
        if (map_bottom_point(ds, event.tfinger.x * (float)rw,
                             event.tfinger.y * (float)rh, false, &tx, &ty)) {
          vt_client_set_touch(ds->rt, tx, ty, true);
        }
      }
      break;
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED:
      if (ds->stylus_down && ds->stylus_is_finger &&
          event.tfinger.fingerID == ds->stylus_finger) {
        release_stylus(ds);
      }
      break;
    default:
      break;
    }
  }
  if (focus_changed) {
    update_focus(ds);
  }
}

static bool parse_u64(const char *text, uint64_t *out) {
  if (!text || !*text || text[0] == '-') {
    return false;
  }
  char *end = NULL;
  unsigned long long v = strtoull(text, &end, 10);
  if (!end || *end) {
    return false;
  }
  *out = (uint64_t)v;
  return true;
}

static void init_screen_intent(vt_stream_intent *intent, const char *stream) {
  *intent = (vt_stream_intent){
      .type = QLINQ_CONTENT_VIDEO,
      .all = false,
      .purpose = "display",
      .schema = "video-v1",
      .codecs = {"zstd", "rgb565"},
  };
  snprintf(intent->stream, sizeof(intent->stream), "%s", stream);
}

static void print_usage(const char *prog) {
  fprintf(stderr,
          "usage: %s [VT1-... | <file.vti> | --invite-file <path>] "
          "[--name <nick>] [--layout vertical|horizontal|hybrid] "
          "[--split-windows] [--screen both|top|bottom] [--seat 1..4] "
          "[--mute] [--no-mic] [--pixel-art] [--follow] [--bind <ip>] "
          "[--multicast] [--multicast-interface <ip>] [--frames N]\n"
          "controls: Esc/; menu, F2 cycle layout, F3 perf HUD, F6 toggle open "
          "mic, hold Tab/R3 push-to-talk, hold M/L3 blow into mic, F11 "
          "fullscreen, Ctrl+Q quit\n"
          "legacy: set VULTITAP_SESSION_SECRET and run %s <host> <port> "
          "<cert> <key> <trust> [options]\n",
          prog, prog);
}

int main(int argc, char **argv) {
  ds_client *ds = calloc(1, sizeof(*ds));
  if (!ds) {
    return EXIT_FAILURE;
  }
  ds->rebind_slot = -1;
  vt_client_prefs_defaults(&ds->prefs);
  vt_client_prefs_load(&ds->prefs, NULL);

  const char *invite_arg = NULL;
  bool force_invite_file = false;
  const char *cli_name = NULL;
  const char *bind_address = NULL;
  const char *multicast_iface = NULL;
  uint32_t seat = 1;
  bool mute = false, cli_mute = false;
  bool pixel_art = false, cli_pixel = false;
  bool follow = false, multicast = false;
  const char *pos[5] = {0};
  int npos = 0;

  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
      print_usage(argv[0]);
      free(ds);
      return EXIT_SUCCESS;
    } else if (!strcmp(argv[i], "--invite-file") && i + 1 < argc) {
      invite_arg = argv[++i];
      force_invite_file = true;
    } else if (!strcmp(argv[i], "--name") && i + 1 < argc) {
      cli_name = argv[++i];
    } else if (!strcmp(argv[i], "--layout") && i + 1 < argc) {
      const char *val = argv[++i];
      if (!strcmp(val, "vertical")) {
        ds->layout = DS_LAYOUT_VERTICAL;
      } else if (!strcmp(val, "horizontal")) {
        ds->layout = DS_LAYOUT_HORIZONTAL;
      } else if (!strcmp(val, "hybrid")) {
        ds->layout = DS_LAYOUT_HYBRID;
      } else {
        fprintf(stderr, "Unknown layout: %s\n", val);
        goto usage;
      }
    } else if (!strcmp(argv[i], "--split-windows")) {
      ds->split_windows = true;
    } else if (!strcmp(argv[i], "--screen") && i + 1 < argc) {
      const char *val = argv[++i];
      if (!strcmp(val, "both")) {
        ds->screen_mode = DS_SCREEN_BOTH;
      } else if (!strcmp(val, "top")) {
        ds->screen_mode = DS_SCREEN_TOP;
      } else if (!strcmp(val, "bottom")) {
        ds->screen_mode = DS_SCREEN_BOTTOM;
      } else {
        fprintf(stderr, "Unknown screen mode: %s\n", val);
        goto usage;
      }
    } else if (!strcmp(argv[i], "--seat") && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64(argv[++i], &v) || v < 1 || v > 4) {
        goto usage;
      }
      seat = (uint32_t)v;
    } else if (!strcmp(argv[i], "--mute")) {
      mute = cli_mute = true;
    } else if (!strcmp(argv[i], "--no-mic")) {
      ds->no_mic = true;
    } else if (!strcmp(argv[i], "--pixel-art")) {
      pixel_art = cli_pixel = true;
    } else if (!strcmp(argv[i], "--follow")) {
      follow = true;
    } else if (!strcmp(argv[i], "--bind") && i + 1 < argc) {
      bind_address = argv[++i];
    } else if (!strcmp(argv[i], "--multicast")) {
      multicast = true;
    } else if (!strcmp(argv[i], "--multicast-interface") && i + 1 < argc) {
      multicast = true;
      multicast_iface = argv[++i];
    } else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
      if (!parse_u64(argv[++i], &ds->frame_limit)) {
        goto usage;
      }
    } else if (argv[i][0] == '-') {
      fprintf(stderr, "Unknown option: %s\n", argv[i]);
      goto usage;
    } else if (npos < 5) {
      pos[npos++] = argv[i];
    } else {
      goto usage;
    }
  }

  vt_invite invite = {0};
  qlinq_endpoint_config_t legacy_cfg = {0};
  bool invited = false;
  if (invite_arg || npos == 1) {
    char err[160] = {0};
    if (!vt_sdl_load_invite_arg(invite_arg ? invite_arg : pos[0],
                                force_invite_file, &invite, err, sizeof(err))) {
      fprintf(stderr, "%s\n", err[0] ? err : "Invalid invite");
      free(ds);
      return EXIT_FAILURE;
    }
    invited = true;
  } else if (npos == 5) {
    uint64_t port = 0;
    const char *secret = getenv("VULTITAP_SESSION_SECRET");
    const char *server_name = getenv("VULTITAP_TLS_SERVER_NAME");
    if (!parse_u64(pos[1], &port) || !port || port > 65535 || !secret ||
        !*secret) {
      goto usage;
    }
    const char *bind =
        bind_address && *bind_address
            ? bind_address
            : (vt_net_same_address_family(pos[0], "::1") ? "::" : "0.0.0.0");
    legacy_cfg = (qlinq_endpoint_config_t){
        .bind_addresses = {bind},
        .bind_address_count = 1,
        .remote_addresses = {pos[0]},
        .remote_address_count = 1,
        .port = (uint16_t)port,
        .security =
            {
                .certificate_file = pos[2],
                .private_key_file = pos[3],
                .trust_store_file = pos[4],
                .verify_peer = true,
                .tls_server_name =
                    server_name && *server_name ? server_name : NULL,
                .shared_secret = secret,
                .shared_secret_size = strlen(secret),
            },
    };
    if (multicast) {
      legacy_cfg.group_delivery.enabled = true;
      if (multicast_iface && *multicast_iface) {
        legacy_cfg.group_delivery.interface_address = multicast_iface;
      } else if (bind_address && *bind_address &&
                 vt_net_valid_interface_address(bind_address)) {
        legacy_cfg.group_delivery.interface_address = bind_address;
      }
    }
  } else {
    goto usage;
  }

  if (invited && !follow && invite.app_id[0] &&
      strcmp(invite.app_id, "nds") != 0 &&
      strcmp(invite.app_id, "nds-test") != 0) {
    fprintf(stderr,
            "This invitation targets %s, which does not expose DS screens. "
            "Open it with vultitap-client (or pass --follow).\n",
            invite.app_id);
    vt_secure_zero(&invite, sizeof(invite));
    free(ds);
    return EXIT_FAILURE;
  }

  if (cli_name) {
    snprintf(ds->prefs.nickname, sizeof(ds->prefs.nickname), "%s", cli_name);
  }
  if (!cli_mute && !ds->frame_limit) {
    mute = ds->prefs.mute;
  }
  if (!cli_pixel && !ds->frame_limit && SDL_VERSION_ATLEAST(3, 4, 0) &&
      SDL_GetVersion() >= SDL_VERSIONNUM(3, 4, 0)) {
    pixel_art = ds->prefs.pixel_art;
  }
  ds->pixel_art = pixel_art;
  if (ds->screen_mode != DS_SCREEN_BOTH) {
    ds->split_windows = false;
  }

  vt_stream_intent intents[2];
  size_t intent_count = 0;
  if (wants_top(ds)) {
    init_screen_intent(&intents[intent_count++], "screen/top");
  }
  if (wants_bottom(ds)) {
    init_screen_intent(&intents[intent_count++], "screen/bottom");
  }

  vt_client_config rt_cfg = {
      .discover = true,
      .allow_play = true,
      .intent_count = intent_count,
      .intents = intents,
      .follow = follow,
      .mute = mute,
      .multicast = multicast,
      .seat = seat,
      .callbacks =
          {
              .opaque = ds,
              .on_connected = on_rt_connected,
              .on_reconnecting = on_rt_reconnecting,
              .on_disconnected = on_rt_disconnected,
              .on_state = on_rt_state,
              .on_roster = on_rt_roster,
              .on_toast = on_rt_toast,
              .on_seat_claimed = on_rt_seat_claimed,
              .on_discovery = on_rt_discovery,
              .on_stream_video = on_rt_stream_video,
              .on_audio_prepare = on_rt_audio_prepare,
              .on_audio_block = on_rt_audio_block,
              .on_audio_reset = on_rt_audio_reset,
              .on_dirty = on_rt_dirty,
          },
  };
  snprintf(rt_cfg.nickname, sizeof(rt_cfg.nickname), "%s", ds->prefs.nickname);
  if (bind_address && *bind_address) {
    snprintf(rt_cfg.bind_address, sizeof(rt_cfg.bind_address), "%s",
             bind_address);
  }
  if (multicast_iface && *multicast_iface) {
    snprintf(rt_cfg.multicast_interface, sizeof(rt_cfg.multicast_interface),
             "%s", multicast_iface);
  }

  setvbuf(stdout, NULL, _IOLBF, 0);
  struct sigaction action = {.sa_handler = stop_client};
  ds->rt = vt_client_create(&rt_cfg);
  bool ok = ds->rt != NULL && sigemptyset(&action.sa_mask) == 0 &&
            sigaction(SIGINT, &action, NULL) == 0 &&
            sigaction(SIGTERM, &action, NULL) == 0 &&
            SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD |
                     ((mute && ds->no_mic) ? 0 : SDL_INIT_AUDIO));

  if (ok) {
    if (ds->split_windows) {
      ok = SDL_CreateWindowAndRenderer(
               "Vultitap DS - Top", DS_SCREEN_W * DS_DEFAULT_SCALE,
               DS_SCREEN_H * DS_DEFAULT_SCALE, SDL_WINDOW_RESIZABLE,
               &ds->main_surf.window, &ds->main_surf.renderer) &&
           SDL_CreateWindowAndRenderer(
               "Vultitap DS - Bottom", DS_SCREEN_W * DS_DEFAULT_SCALE,
               DS_SCREEN_H * DS_DEFAULT_SCALE, SDL_WINDOW_RESIZABLE,
               &ds->bot_surf.window, &ds->bot_surf.renderer);
    } else {
      int win_w = DS_SCREEN_W * DS_DEFAULT_SCALE;
      int win_h = DS_SCREEN_H * DS_DEFAULT_SCALE;
      if (ds->screen_mode == DS_SCREEN_BOTH) {
        if (ds->layout == DS_LAYOUT_VERTICAL) {
          win_h *= 2;
        } else if (ds->layout == DS_LAYOUT_HORIZONTAL) {
          win_w *= 2;
        } else {
          win_w = 896;
          win_h = 576;
        }
      }
      ok = SDL_CreateWindowAndRenderer(
          "Vultitap DS", win_w, win_h, SDL_WINDOW_RESIZABLE,
          &ds->main_surf.window, &ds->main_surf.renderer);
    }
  }
  if (ok) {
    if (ds->prefs.fullscreen && !ds->frame_limit && ds->main_surf.window) {
      SDL_SetWindowFullscreen(ds->main_surf.window, true);
    }
    ds->pad = vt_sdl_pad_open_first();
    update_focus(ds);
    char err[160] = {0};
    if (invited) {
      ok = vt_client_connect_invite(ds->rt, &invite, err, sizeof(err));
    } else {
      ok = vt_client_connect_config(ds->rt, &legacy_cfg, NULL, false, seat,
                                    false, err, sizeof(err));
    }
    if (!ok && err[0]) {
      fprintf(stderr, "%s\n", err);
    }
  }
  vt_secure_zero(&invite, sizeof(invite));

  if (ok) {
    ds->connect_deadline = vt_ipc_now() + UINT64_C(15000000000);
    ds->dirty = true;
    while (!stop_requested && !ds->quit) {
      handle_events(ds);
      vt_client_set_pad_held(
          ds->rt,
          gameplay_paused(ds) ? 0 : vt_sdl_pad_poll_held(ds->pad, &ds->prefs));
      uint64_t now = vt_ipc_now();
      service_microphone(ds, now);
      update_fps_window(ds, now);
      if (!vt_client_step(ds->rt, 4)) {
        ok = false;
        break;
      }
      if (!ds->rt->ready && ds->connect_deadline &&
          vt_ipc_now() >= ds->connect_deadline) {
        fprintf(stderr, "Timed out connecting to Vultitap host.\n");
        ok = false;
        break;
      }
      if ((ds->toasts.count || ds->rt->reconnecting ||
           ds->overlay == OVERLAY_STATS) &&
          now - ds->last_ui_tick_ns >= UINT64_C(100000000)) {
        ds->last_ui_tick_ns = now;
        ds->dirty = true;
      }
      if (ds->dirty || ds->main_surf.dirty || ds->bot_surf.dirty) {
        render_all(ds);
      }
      if (ds->frame_limit &&
          (!wants_top(ds) || ds->top_frames >= ds->frame_limit) &&
          (!wants_bottom(ds) || ds->bot_frames >= ds->frame_limit)) {
        vt_net_delivery_stats dstats = {0};
        vt_client_get_delivery_stats(ds->rt, &dstats);
        if (ds->rt->multicast) {
          printf("Presented %" PRIu64 " top, %" PRIu64
                 " bottom frames and %" PRIu64
                 " audio blocks (group_rx=%" PRIu64 " fb=%" PRIu64
                 " fec_rec=%" PRIu64 " fec_lost=%" PRIu64 ").\n",
                 ds->top_frames, ds->bot_frames, ds->rt->blocks,
                 dstats.group_packets_received, dstats.group_fallbacks,
                 dstats.fec_objects_recovered, dstats.fec_objects_lost);
        } else {
          printf("Presented %" PRIu64 " top, %" PRIu64
                 " bottom frames and %" PRIu64 " audio blocks.\n",
                 ds->top_frames, ds->bot_frames, ds->rt->blocks);
        }
        fflush(stdout);
        break;
      }
    }
  }

  close_mic(ds);
  vt_sdl_audio_reset(&ds->audio);
  if (ds->rt) {
    vt_client_disconnect(ds->rt);
    vt_client_destroy(ds->rt);
  }
  if (ds->pad) {
    SDL_CloseGamepad(ds->pad);
  }
  clear_displays(ds);
  if (ds->bot_surf.renderer) {
    SDL_DestroyRenderer(ds->bot_surf.renderer);
  }
  if (ds->bot_surf.window) {
    SDL_DestroyWindow(ds->bot_surf.window);
  }
  if (ds->main_surf.renderer) {
    SDL_DestroyRenderer(ds->main_surf.renderer);
  }
  if (ds->main_surf.window) {
    SDL_DestroyWindow(ds->main_surf.window);
  }
  SDL_Quit();
  free(ds);
  return ok ? EXIT_SUCCESS : EXIT_FAILURE;

usage:
  print_usage(argv[0]);
  free(ds);
  return EXIT_FAILURE;
}
