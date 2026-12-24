#define _POSIX_C_SOURCE 200809L

#include "client/prefs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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
    "B (South)",  "A (East)",    "R Shoulder", "Y (West)",
    "X (North)",  "L Shoulder",  "D-Pad Up",   "D-Pad Down",
    "D-Pad Left", "D-Pad Right", "Start",      "Select",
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

bool vt_client_prefs_default_path(char *buffer, size_t capacity) {
  if (!buffer || !capacity) {
    return false;
  }
  const char *xdg = getenv("XDG_CONFIG_HOME");
  int written;
  if (xdg && xdg[0] == '/') {
    written = snprintf(buffer, capacity, "%s/vultitap/client.conf", xdg);
  } else {
    const char *home = getenv("HOME");
    if (!home || !*home) {
      return false;
    }
    written =
        snprintf(buffer, capacity, "%s/.config/vultitap/client.conf", home);
  }
  return written > 0 && (size_t)written < capacity;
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
  FILE *file = fopen(path, "r");
  if (!file) {
    return false;
  }
  char line[256];
  while (fgets(line, sizeof(line), file)) {
    size_t len = strlen(line);
    if (len == sizeof(line) - 1 && line[len - 1] != '\n') {
      /* discard overlong line instead of parsing its tail as a new directive */
      int ch;
      while ((ch = fgetc(file)) != EOF && ch != '\n') {
      }
      continue;
    }
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
      line[--len] = '\0';
    }
    if (!len || line[0] == '#') {
      continue;
    }
    char *eq = strchr(line, '=');
    if (!eq) {
      continue;
    }
    *eq = '\0';
    const char *key = line;
    const char *val = eq + 1;
    long num;
    if (!strcmp(key, "nickname")) {
      clean_nickname(prefs->nickname, val);
    } else if (!strcmp(key, "volume") && parse_long(val, 0, 100, &num)) {
      prefs->volume = (int)num;
    } else if (!strcmp(key, "mute") && parse_long(val, 0, 1, &num)) {
      prefs->mute = num != 0;
    } else if (!strcmp(key, "fullscreen") && parse_long(val, 0, 1, &num)) {
      prefs->fullscreen = num != 0;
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
  }
  fclose(file);
  return true;
}

static bool ensure_parent_dirs(const char *path) {
  if (!path || !*path) {
    return false;
  }
  size_t len = strlen(path);
  char *copy = malloc(len + 1);
  if (!copy) {
    return false;
  }
  memcpy(copy, path, len + 1);
  bool ok = true;
  for (char *slash = strchr(copy + 1, '/'); slash;
       slash = strchr(slash + 1, '/')) {
    *slash = '\0';
    if (mkdir(copy, 0700) != 0 && errno != EEXIST) {
      ok = false;
      break;
    }
    *slash = '/';
  }
  free(copy);
  return ok;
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
  if (!ensure_parent_dirs(path)) {
    return false;
  }
  static const char suffix[] = ".tmp.XXXXXX";
  size_t len = strlen(path);
  char *temp = malloc(len + sizeof(suffix));
  if (!temp) {
    return false;
  }
  memcpy(temp, path, len);
  memcpy(temp + len, suffix, sizeof(suffix));
  int fd = mkstemp(temp);
  if (fd < 0) {
    free(temp);
    return false;
  }
  FILE *file = fdopen(fd, "w");
  bool saved = false;
  if (file) {
    char nick[VT_INVITE_NICK_SIZE];
    clean_nickname(nick, prefs->nickname);
    fprintf(file, "# vultitap client preferences\n");
    fprintf(file, "nickname=%s\n", nick);
    fprintf(file, "volume=%d\n", prefs->volume);
    fprintf(file, "mute=%d\n", prefs->mute ? 1 : 0);
    fprintf(file, "fullscreen=%d\n", prefs->fullscreen ? 1 : 0);
    fprintf(file, "integer_scale=%d\n", prefs->integer_scale ? 1 : 0);
    fprintf(file, "pixel_art=%d\n", prefs->pixel_art ? 1 : 0);
    fprintf(file, "perf_hud=%d\n", prefs->perf_hud ? 1 : 0);
    for (size_t i = 0; i < VT_PAD_BUTTON_COUNT; i++) {
      fprintf(file, "pad_key_%zu=%u\n", i, (unsigned)prefs->pad_keys[i]);
      fprintf(file, "pad_btn_%zu=%d\n", i, (int)prefs->pad_buttons[i]);
    }
    bool write_ok = !ferror(file) && fflush(file) == 0 && fsync(fd) == 0;
    saved = fclose(file) == 0 && write_ok && rename(temp, path) == 0;
  } else {
    close(fd);
  }
  if (!saved) {
    unlink(temp);
  }
  free(temp);
  return saved;
}
