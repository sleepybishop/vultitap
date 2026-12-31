#ifndef VULTITAP_CLIENT_SDL_COMMON_H
#define VULTITAP_CLIENT_SDL_COMMON_H

#include "client/prefs.h"
#include "client/runtime.h"
#include "client/ui_state.h"

#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

enum {
  VT_SDL_UI_CANVAS_W = 768,
  VT_SDL_UI_CANVAS_H = 672,
};

typedef struct {
  SDL_AudioStream *stream;
  bool started;
  bool have_clock;
  uint32_t sample_rate;
  uint64_t pushed_end_ns;
  uint64_t clears;
} vt_sdl_audio;

enum { VT_SDL_MIXER_SLOTS = 8 };

typedef struct {
  SDL_AudioStream *stream;
  uint64_t binding;
  uint32_t sample_rate;
  uint64_t last_ns;
} vt_sdl_mixer_slot;

typedef struct {
  SDL_AudioDeviceID dev;
  vt_sdl_mixer_slot slots[VT_SDL_MIXER_SLOTS];
} vt_sdl_mixer;

bool vt_sdl_audio_prepare(void);
void vt_sdl_audio_warmup(void);
void vt_sdl_audio_reset(vt_sdl_audio *audio);
void vt_sdl_audio_apply_gain(vt_sdl_audio *audio, int volume_pct, bool muted);
bool vt_sdl_audio_clock_ns(const vt_sdl_audio *audio, uint64_t *clock_ns);
bool vt_sdl_audio_push(vt_sdl_audio *audio, const vt_audio *block,
                       uint32_t sample_rate, bool opus, bool protected_audio,
                       bool concealed, uint64_t missing_samples, int volume_pct,
                       bool muted, FILE *trace, uint64_t generation);

void vt_sdl_mixer_reset(vt_sdl_mixer *mixer);
void vt_sdl_mixer_apply_gain(vt_sdl_mixer *mixer, int volume_pct, bool muted);
bool vt_sdl_mixer_push(vt_sdl_mixer *mixer, uint64_t binding,
                       const vt_audio *block, uint32_t sample_rate,
                       int volume_pct, bool muted);

uint16_t vt_sdl_pad_poll_held(SDL_Gamepad *pad, const vt_client_prefs *prefs);
vt_pad_axes vt_sdl_pad_poll_axes(SDL_Gamepad *pad);
uint16_t vt_sdl_pen_flags(SDL_PenInputFlags pen_state);
void vt_sdl_pen_apply_axis(vt_pen_state *pen, SDL_PenAxis axis, float value);

bool vt_sdl_apply_texture_scale(SDL_Texture *texture, SDL_Renderer *renderer,
                                bool pixel_art);

bool vt_sdl_ui_box(SDL_Renderer *r, SDL_FRect rect, uint8_t br, uint8_t bg,
                   uint8_t bb, uint8_t ba);
void vt_sdl_ui_message(SDL_Renderer *r, float x, float y, const char *text,
                       size_t columns);
void vt_sdl_ui_paint_toasts(SDL_Renderer *r, const vt_toast_queue *toasts,
                            uint64_t now_ns);
void vt_sdl_ui_paint_participants(SDL_Renderer *r, const vt_net_roster *roster,
                                  bool use_player_labels);
void vt_sdl_ui_paint_controller(SDL_Renderer *r, SDL_Gamepad *pad,
                                const vt_client_prefs *prefs, int cursor,
                                int rebind_slot);

/* signal display handoff readiness to VULTITAP_READY_FD (once per process) */
void vt_sdl_signal_ready(void);

#endif
