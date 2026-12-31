#include "client/sdl_common.h"

#include "ipc/record.h"
#include "platform/base.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
  AUDIO_QUEUE_MS = 100,
  PROTECTED_AUDIO_START_MS = 80,
  PROTECTED_AUDIO_MAX_QUEUE_MS = 160,
  PROTECTED_AUDIO_LOW_MS = 45,
  PROTECTED_AUDIO_HIGH_MS = 75,
};

bool vt_sdl_audio_prepare(void) {
  if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO)) {
    return SDL_InitSubSystem(SDL_INIT_AUDIO);
  }
  return true;
}

/* open and close a paused playback stream before connecting so daemons like
 * PulseAudio finish autospawn before media streams start flowing */
void vt_sdl_audio_warmup(void) {
  if (!vt_sdl_audio_prepare()) {
    return;
  }
  SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, 48000};
  SDL_AudioStream *stream = SDL_OpenAudioDeviceStream(
      SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
  if (stream) {
    SDL_DestroyAudioStream(stream);
  }
}

void vt_sdl_audio_reset(vt_sdl_audio *audio) {
  if (!audio) {
    return;
  }
  if (audio->stream) {
    SDL_DestroyAudioStream(audio->stream);
    audio->stream = NULL;
  }
  audio->started = false;
  audio->have_clock = false;
  audio->sample_rate = 0;
  audio->pushed_end_ns = 0;
}

static uint64_t samples_to_ns(uint64_t samples, uint32_t rate) {
  if (!rate) {
    return 0;
  }
  return (samples / rate) * UINT64_C(1000000000) +
         ((samples % rate) * UINT64_C(1000000000)) / rate;
}

bool vt_sdl_audio_clock_ns(const vt_sdl_audio *audio, uint64_t *clock_ns) {
  if (!audio || !clock_ns || !audio->stream || !audio->started ||
      !audio->have_clock || !audio->sample_rate) {
    return false;
  }
  int queued = SDL_GetAudioStreamQueued(audio->stream);
  if (queued <= 0) {
    /* The local playout clock continues from the last audio anchor. */
    return false;
  }
  uint64_t queued_samples = (uint64_t)queued / 4u;
  uint64_t queued_ns = samples_to_ns(queued_samples, audio->sample_rate);
  *clock_ns =
      audio->pushed_end_ns > queued_ns ? audio->pushed_end_ns - queued_ns : 0;
  return true;
}

void vt_sdl_audio_apply_gain(vt_sdl_audio *audio, int volume_pct, bool muted) {
  if (audio && audio->stream) {
    float gain = muted ? 0.0f : (float)volume_pct / 100.0f;
    SDL_SetAudioStreamGain(audio->stream, gain);
  }
}

bool vt_sdl_audio_push(vt_sdl_audio *audio, const vt_audio *block,
                       uint32_t sample_rate, bool opus, bool protected_audio,
                       bool concealed, uint64_t missing_samples, int volume_pct,
                       bool muted, FILE *trace, uint64_t generation) {
  bool buffered = protected_audio && opus;
  if (!audio->stream) {
    SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, (int)sample_rate};
    audio->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                              &spec, NULL, NULL);
    if (!audio->stream) {
      return false;
    }
    if (!buffered && !SDL_ResumeAudioStreamDevice(audio->stream)) {
      SDL_DestroyAudioStream(audio->stream);
      audio->stream = NULL;
      return false;
    }
    audio->started = !buffered;
    vt_sdl_audio_apply_gain(audio, volume_pct, muted);
  }
  int queued = SDL_GetAudioStreamQueued(audio->stream);
  if (!concealed) {
    unsigned max_queue_ms =
        buffered ? PROTECTED_AUDIO_MAX_QUEUE_MS : AUDIO_QUEUE_MS;
    uint64_t max_queued = (uint64_t)sample_rate * 4 * max_queue_ms / 1000;
    if (queued > 0 && (uint64_t)queued > max_queued) {
      audio->clears++;
      SDL_ClearAudioStream(audio->stream);
      queued = 0;
    }
    if (buffered && audio->started && queued >= 0) {
      int queued_ms = queued / (VT_OPUS_RATE * 4 / 1000);
      /* keep a reserve for repaired packets and absorb small clock drift */
      float ratio = queued_ms < PROTECTED_AUDIO_LOW_MS    ? 0.98f
                    : queued_ms > PROTECTED_AUDIO_HIGH_MS ? 1.02f
                                                          : 1.0f;
      if (!SDL_SetAudioStreamFrequencyRatio(audio->stream, ratio)) {
        return false;
      }
    }
  }
  if (!SDL_PutAudioStreamData(audio->stream, block->samples,
                              (int)(block->frame_count * 4))) {
    return false;
  }
  if (!concealed && sample_rate) {
    audio->sample_rate = sample_rate;
    audio->pushed_end_ns =
        block->pts_ns
            ? block->pts_ns + samples_to_ns(block->frame_count, sample_rate)
            : samples_to_ns(block->first_sample + block->frame_count,
                            sample_rate);
    audio->have_clock = true;
  }
  if (!concealed && buffered && !audio->started &&
      SDL_GetAudioStreamQueued(audio->stream) >=
          VT_OPUS_RATE * 4 * PROTECTED_AUDIO_START_MS / 1000) {
    if (!SDL_ResumeAudioStreamDevice(audio->stream)) {
      return false;
    }
    audio->started = true;
  }
  if (!concealed && trace) {
    fprintf(trace,
            "{\"event\":\"audio_rx\",\"generation\":%" PRIu64
            ",\"at_ns\":%" PRIu64 ",\"codec\":\"%s\",\"sample_rate\":%u"
            ",\"first_sample\":%" PRIu64 ",\"pts_ns\":%" PRIu64
            ",\"pushed_end_ns\":%" PRIu64
            ",\"samples\":%zu,\"missing_samples\":%" PRIu64
            ",\"queued_bytes_before\":%d,\"queue_clears\":%" PRIu64 "}\n",
            generation, vt_ipc_now(), opus ? "opus" : "pcm", sample_rate,
            block->first_sample, block->pts_ns, audio->pushed_end_ns,
            block->frame_count, missing_samples, queued, audio->clears);
  }
  return true;
}

void vt_sdl_mixer_reset(vt_sdl_mixer *mixer) {
  if (!mixer) {
    return;
  }
  for (size_t i = 0; i < VT_SDL_MIXER_SLOTS; i++) {
    if (mixer->slots[i].stream) {
      SDL_DestroyAudioStream(mixer->slots[i].stream);
    }
    mixer->slots[i] = (vt_sdl_mixer_slot){0};
  }
  if (mixer->dev) {
    SDL_CloseAudioDevice(mixer->dev);
    mixer->dev = 0;
  }
}

void vt_sdl_mixer_apply_gain(vt_sdl_mixer *mixer, int volume_pct, bool muted) {
  if (!mixer) {
    return;
  }
  float gain = muted ? 0.0f : (float)volume_pct / 100.0f;
  for (size_t i = 0; i < VT_SDL_MIXER_SLOTS; i++) {
    if (mixer->slots[i].stream) {
      SDL_SetAudioStreamGain(mixer->slots[i].stream, gain);
    }
  }
}

bool vt_sdl_mixer_push(vt_sdl_mixer *mixer, uint64_t binding,
                       const vt_audio *block, uint32_t sample_rate,
                       int volume_pct, bool muted) {
  if (!mixer || !binding || !block || !block->samples || !block->frame_count ||
      !sample_rate) {
    return true;
  }
  if (!mixer->dev) {
    SDL_AudioSpec dev_spec = {SDL_AUDIO_S16, 2, (int)sample_rate};
    mixer->dev =
        SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &dev_spec);
    if (!mixer->dev) {
      return false;
    }
  }
  uint64_t now = vt_ipc_now();
  size_t slot = VT_SDL_MIXER_SLOTS;
  size_t oldest = 0;
  for (size_t i = 0; i < VT_SDL_MIXER_SLOTS; i++) {
    if (mixer->slots[i].binding == binding) {
      slot = i;
      break;
    }
    if (!mixer->slots[i].stream && slot == VT_SDL_MIXER_SLOTS) {
      slot = i;
    }
    if (mixer->slots[i].last_ns < mixer->slots[oldest].last_ns) {
      oldest = i;
    }
  }
  if (slot == VT_SDL_MIXER_SLOTS) {
    slot = oldest;
  }
  vt_sdl_mixer_slot *s = &mixer->slots[slot];
  if (!s->stream || s->sample_rate != sample_rate || s->binding != binding) {
    if (s->stream) {
      SDL_DestroyAudioStream(s->stream);
      s->stream = NULL;
    }
    SDL_AudioSpec src_spec = {SDL_AUDIO_S16, 2, (int)sample_rate};
    s->stream = SDL_CreateAudioStream(&src_spec, NULL);
    if (!s->stream) {
      return false;
    }
    if (!SDL_BindAudioStream(mixer->dev, s->stream)) {
      SDL_DestroyAudioStream(s->stream);
      s->stream = NULL;
      return false;
    }
    s->binding = binding;
    s->sample_rate = sample_rate;
    float gain = muted ? 0.0f : (float)volume_pct / 100.0f;
    SDL_SetAudioStreamGain(s->stream, gain);
  }
  s->last_ns = now;
  int queued = SDL_GetAudioStreamQueued(s->stream);
  uint64_t max_queued = (uint64_t)sample_rate * 4u * AUDIO_QUEUE_MS / 1000u;
  if (queued > 0 && (uint64_t)queued > max_queued) {
    SDL_ClearAudioStream(s->stream);
  }
  return SDL_PutAudioStreamData(s->stream, block->samples,
                                (int)(block->frame_count * 4u));
}

uint16_t vt_sdl_pad_poll_held(SDL_Gamepad *pad, const vt_client_prefs *prefs) {
  const bool *keyboard = SDL_GetKeyboardState(NULL);
  uint16_t held = 0;
  for (size_t i = 0; i < VT_PAD_BUTTON_COUNT; i++) {
    uint16_t key = prefs->pad_keys[i];
    int8_t btn = prefs->pad_buttons[i];
    if ((key && key != SDL_SCANCODE_SEMICOLON && key < SDL_SCANCODE_COUNT &&
         keyboard[key]) ||
        (pad && btn >= 0 &&
         SDL_GetGamepadButton(pad, (SDL_GamepadButton)btn))) {
      held |= (uint16_t)(1u << i);
    }
  }
  return held;
}

static int16_t filter_stick_axis(int16_t raw) {
  const int32_t deadzone = 4096;
  int32_t v = raw;
  if (v > -deadzone && v < deadzone) {
    return 0;
  }
  if (v == -32768 || v == 32767) {
    return raw;
  }
  return (int16_t)((v / 256) * 256);
}

static uint16_t filter_trigger_axis(int16_t raw) {
  if (raw <= 2048) {
    return 0;
  }
  if (raw >= 32512) {
    return 32767;
  }
  return (uint16_t)((raw / 256) * 256);
}

vt_pad_axes vt_sdl_pad_poll_axes(SDL_Gamepad *pad) {
  vt_pad_axes axes = {0};
  if (!pad) {
    return axes;
  }
  axes.left_x =
      filter_stick_axis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX));
  axes.left_y =
      filter_stick_axis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY));
  axes.right_x =
      filter_stick_axis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX));
  axes.right_y =
      filter_stick_axis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY));
  axes.left_trigger = filter_trigger_axis(
      SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
  axes.right_trigger = filter_trigger_axis(
      SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
  return axes;
}

static uint16_t pen_unit_axis(float value) {
  if (!(value == value)) {
    return 0;
  }
  return (uint16_t)SDL_lroundf(SDL_clamp(value, 0.0f, 1.0f) * 65535.0f);
}

static int16_t pen_angle_axis(float value, float limit) {
  if (!(value == value)) {
    return 0;
  }
  return (int16_t)SDL_lroundf(SDL_clamp(value, -limit, limit) * 100.0f);
}

uint16_t vt_sdl_pen_flags(SDL_PenInputFlags pen_state) {
  uint16_t flags = VT_PEN_IN_PROXIMITY;
  if (pen_state & SDL_PEN_INPUT_DOWN) {
    flags |= VT_PEN_DOWN;
  }
  if (pen_state & SDL_PEN_INPUT_BUTTON_1) {
    flags |= VT_PEN_BUTTON_1;
  }
  if (pen_state & SDL_PEN_INPUT_BUTTON_2) {
    flags |= VT_PEN_BUTTON_2;
  }
  if (pen_state & SDL_PEN_INPUT_BUTTON_3) {
    flags |= VT_PEN_BUTTON_3;
  }
  if (pen_state & SDL_PEN_INPUT_BUTTON_4) {
    flags |= VT_PEN_BUTTON_4;
  }
  if (pen_state & SDL_PEN_INPUT_BUTTON_5) {
    flags |= VT_PEN_BUTTON_5;
  }
  if (pen_state & SDL_PEN_INPUT_ERASER_TIP) {
    flags |= VT_PEN_ERASER;
  }
  return flags;
}

void vt_sdl_pen_apply_axis(vt_pen_state *pen, SDL_PenAxis axis, float value) {
  if (!pen) {
    return;
  }
  switch (axis) {
  case SDL_PEN_AXIS_PRESSURE:
    pen->pressure = pen_unit_axis(value);
    break;
  case SDL_PEN_AXIS_XTILT:
    pen->tilt_x = pen_angle_axis(value, 90.0f);
    break;
  case SDL_PEN_AXIS_YTILT:
    pen->tilt_y = pen_angle_axis(value, 90.0f);
    break;
  case SDL_PEN_AXIS_DISTANCE:
    pen->distance = pen_unit_axis(value);
    break;
  case SDL_PEN_AXIS_ROTATION:
    pen->rotation = pen_angle_axis(value, 180.0f);
    break;
  case SDL_PEN_AXIS_SLIDER:
    pen->slider = pen_unit_axis(value);
    break;
  case SDL_PEN_AXIS_TANGENTIAL_PRESSURE:
    pen->tangential_pressure = pen_unit_axis(value);
    break;
  default:
    break;
  }
}

bool vt_sdl_apply_texture_scale(SDL_Texture *texture, SDL_Renderer *renderer,
                                bool pixel_art) {
  SDL_ScaleMode mode = SDL_SCALEMODE_NEAREST;
#if SDL_VERSION_ATLEAST(3, 4, 0)
  if (pixel_art) {
    mode = SDL_SCALEMODE_PIXELART;
  }
#endif
  if (!SDL_SetTextureScaleMode(texture, mode)) {
    return false;
  }
  if (pixel_art) {
    SDL_ScaleMode actual;
    if (!SDL_GetTextureScaleMode(texture, &actual) || actual != mode) {
      return SDL_SetError("The renderer did not accept PixelArt scaling");
    }
    printf("SDL PixelArt scaling enabled (%s)\n",
           SDL_GetRendererName(renderer));
    fflush(stdout);
  }
  return true;
}

bool vt_sdl_ui_box(SDL_Renderer *r, SDL_FRect rect, uint8_t br, uint8_t bg,
                   uint8_t bb, uint8_t ba) {
  SDL_SetRenderDrawColor(r, br, bg, bb, ba);
  if (!SDL_RenderFillRect(r, &rect)) {
    return false;
  }
  SDL_SetRenderDrawColor(r, 94, 129, 172, ba);
  return SDL_RenderRect(r, &rect);
}

/* debug text is eight pixels wide; wrap within each message card */
void vt_sdl_ui_message(SDL_Renderer *r, float x, float y, const char *text,
                       size_t columns) {
  while (*text) {
    size_t length = strlen(text);
    if (length > columns) {
      length = columns;
    }
    SDL_RenderDebugTextFormat(r, x, y, "%.*s", (int)length, text);
    text += length;
    y += 10.0f;
  }
}

void vt_sdl_ui_paint_toasts(SDL_Renderer *r, const vt_toast_queue *toasts,
                            uint64_t now_ns) {
  float toast_y = 8.0f;
  for (size_t i = 0; i < toasts->count; i++) {
    const vt_toast *t = &toasts->items[i];
    uint8_t alpha = vt_toast_alpha(t, now_ns);
    if (!alpha) {
      continue;
    }
    float y = toast_y;
    float w = (float)strlen(t->text) * 8.0f + 16.0f;
    if (w > 340.0f) {
      w = 340.0f;
    }
    float x = (VT_SDL_UI_CANVAS_W / 2.0f) - w - 8.0f;
    size_t lines = (strlen(t->text) + 39) / 40;
    float height = 8.0f + (float)lines * 10.0f;
    toast_y += height + 4.0f;
    SDL_FRect bg = {x, y, w, height};
    uint8_t bg_a = (uint8_t)((alpha * 215) / 255);
    SDL_SetRenderDrawColor(r, 34, 40, 52, bg_a);
    SDL_RenderFillRect(r, &bg);
    SDL_FRect accent = {x, y, 3, height};
    if (t->level == VT_TOAST_ERROR) {
      SDL_SetRenderDrawColor(r, 191, 97, 106, alpha);
    } else if (t->level == VT_TOAST_WARN) {
      SDL_SetRenderDrawColor(r, 235, 203, 139, alpha);
    } else {
      SDL_SetRenderDrawColor(r, 136, 192, 208, alpha);
    }
    SDL_RenderFillRect(r, &accent);
    SDL_SetRenderDrawColor(r, 236, 239, 244, alpha);
    vt_sdl_ui_message(r, x + 8.0f, y + 5.0f, t->text, 40);
  }
}

void vt_sdl_ui_paint_participants(SDL_Renderer *r, const vt_net_roster *roster,
                                  bool use_player_labels) {
  SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
  SDL_RenderDebugText(r, 50, 56, "Participants");
  if (!roster->count) {
    SDL_SetRenderDrawColor(r, 180, 188, 200, 255);
    SDL_RenderDebugText(r, 54, 84, "No participant list received yet.");
  } else {
    for (size_t i = 0; i < roster->count && i < 10; i++) {
      const vt_net_participant *p = &roster->entries[i];
      float y = 80.0f + (float)i * 18.0f;
      char role[12];
      if (p->seat) {
        snprintf(role, sizeof(role), "%c%u", use_player_labels ? 'P' : 'S',
                 (unsigned)p->seat);
      } else if (p->observer) {
        vt_str_copy(role, sizeof(role), "Obs");
      } else {
        vt_str_copy(role, sizeof(role), "Watch");
      }
      char name[20];
      if (p->nickname[0]) {
        snprintf(name, sizeof(name), "%.16s", p->nickname);
      } else {
        snprintf(name, sizeof(name), "Guest #%" PRIu32, p->member_id);
      }
      SDL_SetRenderDrawColor(r, p->online ? 216 : 130, p->online ? 222 : 135,
                             p->online ? 233 : 145, 255);
      const char *status =
          !p->online ? "Offline"
                     : (p->seat ? (use_player_labels ? "Playing" : "Active")
                                : "Watching");
      SDL_RenderDebugTextFormat(r, 52, y, "%-5s %-16s %s", role, name, status);
    }
  }
  SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
  SDL_RenderDebugText(r, 50, 290, "Esc / B to return");
}

void vt_sdl_ui_paint_controller(SDL_Renderer *r, SDL_Gamepad *pad,
                                const vt_client_prefs *prefs, int cursor,
                                int rebind_slot) {
  SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
  SDL_RenderDebugText(r, 50, 52, "Controller settings");
  const char *pad_name = pad ? SDL_GetGamepadName(pad) : "None (keyboard)";
  SDL_SetRenderDrawColor(r, 163, 190, 140, 255);
  SDL_RenderDebugTextFormat(r, 50, 66, "Pad: %.28s",
                            pad_name ? pad_name : "Gamepad");
  int total = VT_PAD_BUTTON_COUNT + 2;
  int start = cursor > 7 ? cursor - 7 : 0;
  for (int i = start; i < total && i < start + 10; i++) {
    float y = 86.0f + (float)(i - start) * 18.0f;
    if (i == cursor) {
      SDL_FRect hi = {46, y - 3, 292, 15};
      SDL_SetRenderDrawColor(r, 67, 76, 94, 255);
      SDL_RenderFillRect(r, &hi);
      SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
    } else {
      SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
    }
    if (i < VT_PAD_BUTTON_COUNT) {
      if (rebind_slot == i) {
        SDL_SetRenderDrawColor(r, 235, 203, 139, 255);
        SDL_RenderDebugTextFormat(r, 52, y, "%-11s Press key or button...",
                                  vt_pad_button_label((size_t)i));
      } else {
        const char *kname =
            SDL_GetScancodeName((SDL_Scancode)prefs->pad_keys[i]);
        const char *bname = prefs->pad_buttons[i] >= 0
                                ? SDL_GetGamepadStringForButton(
                                      (SDL_GamepadButton)prefs->pad_buttons[i])
                                : "-";
        SDL_RenderDebugTextFormat(
            r, 52, y, "%-11s %-8.8s / %-10.10s", vt_pad_button_label((size_t)i),
            kname && *kname ? kname : "-", bname && *bname ? bname : "-");
      }
    } else if (i == VT_PAD_BUTTON_COUNT) {
      SDL_RenderDebugText(r, 52, y, "Reset default bindings");
    } else {
      SDL_RenderDebugText(r, 52, y, "Back");
    }
  }
  SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
  SDL_RenderDebugText(r, 50, 290, "Enter/A: Rebind   Esc/B: Back");
}

void vt_sdl_signal_ready(void) {
  static bool signaled = false;
  if (signaled) {
    return;
  }
  signaled = true;
  const char *env = getenv("VULTITAP_READY_FD");
  if (!env || !*env) {
    return;
  }
  char *end = NULL;
  long fd = strtol(env, &end, 10);
  if (!end || *end || fd < 0 || fd > 1024) {
    return;
  }
  static const char msg[] = "READY\n";
  ssize_t ignored = write((int)fd, msg, sizeof(msg) - 1);
  (void)ignored;
  close((int)fd);
}
