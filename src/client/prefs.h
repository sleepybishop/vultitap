#ifndef VULTITAP_CLIENT_PREFS_H
#define VULTITAP_CLIENT_PREFS_H

#include "fabric/invite.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { VT_PAD_BUTTON_COUNT = 12 };

typedef struct {
  char nickname[VT_INVITE_NICK_SIZE];
  int volume; /* 0..100 */
  bool mute;
  bool fullscreen;
  bool integer_scale;
  bool pixel_art;
  bool perf_hud;
  /* SDL_Scancode values for the 12 gamepad buttons */
  uint16_t pad_keys[VT_PAD_BUTTON_COUNT];
  /* SDL_GamepadButton values for the 12 gamepad buttons */
  int8_t pad_buttons[VT_PAD_BUTTON_COUNT];
} vt_client_prefs;

void vt_client_prefs_defaults(vt_client_prefs *prefs);
void vt_client_prefs_reset_bindings(vt_client_prefs *prefs);
const char *vt_pad_button_label(size_t index);
bool vt_client_prefs_default_path(char *buffer, size_t capacity);
bool vt_client_prefs_load(vt_client_prefs *prefs, const char *path_override);
bool vt_client_prefs_save(const vt_client_prefs *prefs,
                          const char *path_override);

#endif
