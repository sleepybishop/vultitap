#define _POSIX_C_SOURCE 200809L

#include "client/prefs.h"
#include "platform/base.h"
#include "platform/file.h"
#include "platform/ini.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* SDL3 scancode and gamepad button numeric values matching pad_bindings */
static const uint16_t default_pad_keys[VT_PAD_BUTTON_COUNT] = {
    29, /* Z */
    27, /* X */
    6,  /* C */
    4,  /* A */
    22, /* S */
    7,  /* D */
    82, /* UP */
    81, /* DOWN */
    80, /* LEFT */
    79, /* RIGHT */
    40, /* RETURN */
    229 /* RSHIFT */
};

static const int8_t default_pad_buttons[VT_PAD_BUTTON_COUNT] = {
    0,  /* SOUTH */
    1,  /* EAST */
    10, /* RIGHT_SHOULDER */
    2,  /* WEST */
    3,  /* NORTH */
    9,  /* LEFT_SHOULDER */
    11, /* DPAD_UP */
    12, /* DPAD_DOWN */
    13, /* DPAD_LEFT */
    14, /* DPAD_RIGHT */
    6,  /* START */
    4   /* BACK */
};

static const char *const button_labels[VT_PAD_BUTTON_COUNT] = {
    "South",      "East",        "R Shoulder", "West",
    "North",      "L Shoulder",  "D-Pad Up",   "D-Pad Down",
    "D-Pad Left", "D-Pad Right", "Start",      "Back",
};

const char *vt_pad_button_label(size_t index) {
  return index < VT_PAD_BUTTON_COUNT ? button_labels[index] : "";
}

void vt_client_prefs_reset_bindings(vt_client_prefs *prefs) {
  memcpy(prefs->pad_keys, default_pad_keys, sizeof(prefs->pad_keys));
  memcpy(prefs->pad_buttons, default_pad_buttons, sizeof(prefs->pad_buttons));
}

void vt_client_prefs_defaults(vt_client_prefs *prefs) {
  *prefs = (vt_client_prefs){
      .volume = 100,
  };
  vt_client_prefs_reset_bindings(prefs);
}

static bool vt_client_prefs_default_path(char *buffer, size_t capacity) {
  return vt_config_path(buffer, capacity, "client.conf");
}

static bool parse_long(const char *text, long min_val, long max_val,
                       long *out) {
  if (!text || !*text) {
    return false;
  }
  char *end;
  long value = strtol(text, &end, 10);
  if (end == text || *end || value < min_val || value > max_val) {
    return false;
  }
  *out = value;
  return true;
}

static void clean_nickname(char dest[VT_INVITE_NICK_SIZE], const char *src) {
  dest[0] = '\0';
  if (!src) {
    return;
  }
  while (*src == ' ' || *src == '\t') {
    src++;
  }
  size_t out = 0;
  for (const unsigned char *p = (const unsigned char *)src;
       *p && out < VT_INVITE_NICK_SIZE - 1; p++) {
    if (*p >= 32 && *p <= 126) {
      dest[out++] = (char)*p;
    }
  }
  while (out && dest[out - 1] == ' ') {
    out--;
  }
  dest[out] = '\0';
}

static bool prefs_ini_cb(void *ctx, unsigned line_no, vt_ini_event ev,
                         const char *section, const char *key,
                         const char *val) {
  (void)line_no;
  (void)section;
  if (ev != VT_INI_KV) {
    return true;
  }
  vt_client_prefs *prefs = ctx;
  long num;
  if (!strcmp(key, "nickname")) {
    clean_nickname(prefs->nickname, val);
  } else if (!strcmp(key, "volume") && parse_long(val, 0, 100, &num)) {
    prefs->volume = (int)num;
  } else if (!strcmp(key, "mute") && parse_long(val, 0, 1, &num)) {
    prefs->mute = num != 0;
  } else if (!strcmp(key, "fullscreen") && parse_long(val, 0, 1, &num)) {
    prefs->fullscreen = num != 0;
  } else if (!strcmp(key, "abs_pointer") && parse_long(val, 0, 1, &num)) {
    prefs->abs_pointer = num != 0;
  } else if (!strcmp(key, "capture_keyboard") && parse_long(val, 0, 1, &num)) {
    prefs->capture_keyboard = num != 0;
  } else if (!strcmp(key, "integer_scale") && parse_long(val, 0, 1, &num)) {
    prefs->integer_scale = num != 0;
  } else if (!strcmp(key, "pixel_art") && parse_long(val, 0, 1, &num)) {
    prefs->pixel_art = num != 0;
  } else if (!strcmp(key, "perf_hud") && parse_long(val, 0, 1, &num)) {
    prefs->perf_hud = num != 0;
  } else if (!strncmp(key, "pad_key_", 8)) {
    long idx;
    if (parse_long(key + 8, 0, VT_PAD_BUTTON_COUNT - 1, &idx) &&
        parse_long(val, 0, 511, &num)) {
      prefs->pad_keys[idx] = (uint16_t)num;
    }
  } else if (!strncmp(key, "pad_btn_", 8)) {
    long idx;
    if (parse_long(key + 8, 0, VT_PAD_BUTTON_COUNT - 1, &idx) &&
        parse_long(val, -1, 31, &num)) {
      prefs->pad_buttons[idx] = (int8_t)num;
    }
  }
  return true;
}

bool vt_client_prefs_load(vt_client_prefs *prefs, const char *path_override) {
  vt_client_prefs_defaults(prefs);
  char path_buf[512];
  const char *path = path_override;
  if (!path) {
    if (!vt_client_prefs_default_path(path_buf, sizeof(path_buf))) {
      return false;
    }
    path = path_buf;
  }
  return vt_ini_parse_file(path, 65536, prefs_ini_cb, prefs, NULL);
}

bool vt_client_prefs_save(const vt_client_prefs *prefs,
                          const char *path_override) {
  if (!prefs) {
    return false;
  }
  char path_buf[512];
  const char *path = path_override;
  if (!path) {
    if (!vt_client_prefs_default_path(path_buf, sizeof(path_buf))) {
      return false;
    }
    path = path_buf;
  } else if (!*path) {
    return false;
  }
  if (!vt_file_ensure_parent_dirs(path)) {
    return false;
  }
  char nick[VT_INVITE_NICK_SIZE];
  clean_nickname(nick, prefs->nickname);
  char buf[2048];
  int n = snprintf(buf, sizeof(buf),
                   "# vultitap client preferences\n"
                   "nickname=%s\n"
                   "volume=%d\n"
                   "mute=%d\n"
                   "fullscreen=%d\n"
                   "integer_scale=%d\n"
                   "pixel_art=%d\n"
                   "perf_hud=%d\n",
                   nick, prefs->volume, prefs->mute ? 1 : 0,
                   prefs->fullscreen ? 1 : 0, prefs->integer_scale ? 1 : 0,
                   prefs->pixel_art ? 1 : 0, prefs->perf_hud ? 1 : 0);
  if (n < 0 || (size_t)n >= sizeof(buf)) {
    return false;
  }
  size_t pos = (size_t)n;
  for (size_t i = 0; i < VT_PAD_BUTTON_COUNT; i++) {
    n = snprintf(buf + pos, sizeof(buf) - pos,
                 "pad_key_%zu=%u\npad_btn_%zu=%d\n", i,
                 (unsigned)prefs->pad_keys[i], i, (int)prefs->pad_buttons[i]);
    if (n < 0 || pos + (size_t)n >= sizeof(buf)) {
      return false;
    }
    pos += (size_t)n;
  }
  /* input capture is scoped to explicitly selected preference files */
  if (path_override) {
    n = snprintf(buf + pos, sizeof(buf) - pos,
                 "abs_pointer=%d\ncapture_keyboard=%d\n",
                 prefs->abs_pointer ? 1 : 0, prefs->capture_keyboard ? 1 : 0);
    if (n < 0 || (size_t)n >= sizeof(buf) - pos) {
      return false;
    }
    pos += (size_t)n;
  }
  return vt_file_write(path, buf, pos);
}
