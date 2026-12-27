#define _GNU_SOURCE

#include "host/tui.h"
#include "host/catalog_store.h"
#include "ipc/wire.h"
#include "platform/platform.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

extern char **environ;

enum {
  TUI_BUF_SIZE = 32768,
  TUI_INPUT_MAX = 220,
};
static const uint64_t tui_refresh_ns = UINT64_C(250000000);
static const uint64_t tui_toast_ns = UINT64_C(4500000000);

typedef enum {
  VIEW_MAIN,
  VIEW_INVITE,
  VIEW_TOKEN,
  VIEW_APPS,
  VIEW_PLAYERS,
  VIEW_PROMPT,
} tui_view;

typedef enum {
  PROMPT_SAVE_STATE,
  PROMPT_LOAD_STATE,
  PROMPT_SAVE_INVITE,
  PROMPT_NICKNAME,
} prompt_kind;

struct vt_host_tui {
  vt_host_tui_config config;
  struct termios saved_termios;
  struct sigaction saved_winch;
  bool active;
  bool dirty;
  uint64_t last_draw_ns;
  int rows, cols;

  tui_view view;
  int cursor;
  char toast[160];
  bool toast_error;
  uint64_t toast_until_ns;

  /* invite wizard state */
  bool inv_player;
  int inv_app_index; /* 0 = current app, 1 = any app, 2+ = catalog[i-2] */
  int inv_seat;      /* 0 = any, 1..4 = player 1..4 */
  int inv_ttl_index; /* 0=5m, 1=15m, 2=30m, 3=60m */
  char inv_nick[VT_INVITE_NICK_SIZE];
  char inv_token[VT_INVITE_TEXT_SIZE];
  uint32_t inv_created_id;
  bool inv_shared;

  /* prompt state */
  prompt_kind prompt;
  tui_view prompt_return;
  uint32_t prompt_member_id;
  char prompt_title[64];
  char prompt_buf[TUI_INPUT_MAX];
  char last_state_path[TUI_INPUT_MAX];
};

static volatile sig_atomic_t tui_resized;

static void handle_winch(int sig) {
  (void)sig;
  tui_resized = 1;
}

static const unsigned ttl_minutes[] = {5, 15, 30, 60};
enum { TTL_COUNT = (int)(sizeof(ttl_minutes) / sizeof(*ttl_minutes)) };

typedef struct {
  char data[TUI_BUF_SIZE];
  size_t len;
} screen_buf;

static void sb_append(screen_buf *sb, const char *text) {
  size_t n = strlen(text);
  if (sb->len + n >= sizeof(sb->data)) {
    n = sizeof(sb->data) - 1 - sb->len;
  }
  if (n) {
    memcpy(sb->data + sb->len, text, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
  }
}

static void sb_printf(screen_buf *sb, const char *fmt, ...) {
  if (sb->len >= sizeof(sb->data) - 1) {
    return;
  }
  va_list args;
  va_start(args, fmt);
  int written =
      vsnprintf(sb->data + sb->len, sizeof(sb->data) - sb->len, fmt, args);
  va_end(args);
  if (written > 0) {
    size_t avail = sizeof(sb->data) - 1 - sb->len;
    sb->len += (size_t)written < avail ? (size_t)written : avail;
  }
}

static void sb_rule(screen_buf *sb, int width) {
  if (width > 72) {
    width = 72;
  }
  if (width < 20) {
    width = 20;
  }
  sb_append(sb, " \033[2m");
  for (int i = 0; i < width; i++) {
    sb_append(sb, "\xe2\x94\x80");
  }
  sb_append(sb, "\033[0m\r\n");
}

static void write_all(int fd, const char *data, size_t len) {
  size_t offset = 0;
  while (offset < len) {
    ssize_t n = write(fd, data + offset, len - offset);
    if (n > 0) {
      offset += (size_t)n;
    } else if (n < 0 && errno != EINTR) {
      break;
    }
  }
}

static void update_size(vt_host_tui *tui) {
  struct winsize ws;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 &&
      ws.ws_row > 0) {
    tui->cols = ws.ws_col;
    tui->rows = ws.ws_row;
  } else {
    tui->cols = 80;
    tui->rows = 24;
  }
}

static void sanitize_text(const char *src, char *dst, size_t cap) {
  if (!cap) {
    return;
  }
  size_t out = 0;
  if (src) {
    for (const unsigned char *p = (const unsigned char *)src;
         *p && out + 1 < cap; p++) {
      if (*p >= 32 && *p <= 126) {
        dst[out++] = (char)*p;
      }
    }
  }
  dst[out] = '\0';
}

static void clear_invite_token(vt_host_tui *tui, bool revoke_unshared,
                               uint64_t now_ns) {
  if (revoke_unshared && tui->inv_created_id && !tui->inv_shared &&
      tui->config.invites) {
    vt_invites_revoke_id(tui->config.invites, tui->inv_created_id, now_ns);
  }
  vt_secure_zero(tui->inv_token, sizeof(tui->inv_token));
  tui->inv_created_id = 0;
  tui->inv_shared = false;
}

static bool pipe_to_command(const char *const argv[], const char *data,
                            size_t len) {
  int fds[2];
  if (!vt_pipe_cloexec(fds)) {
    return false;
  }
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0) {
    close(fds[0]);
    close(fds[1]);
    return false;
  }
  int rc = posix_spawn_file_actions_adddup2(&actions, fds[0], STDIN_FILENO);
  if (rc == 0) {
    rc = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null",
                                          O_WRONLY, 0);
  }
  if (rc == 0) {
    rc = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null",
                                          O_WRONLY, 0);
  }
  pid_t pid = -1;
  if (rc == 0) {
    rc = posix_spawnp(&pid, argv[0], &actions, NULL, (char *const *)argv,
                      environ);
  }
  posix_spawn_file_actions_destroy(&actions);
  close(fds[0]);
  if (rc != 0) {
    close(fds[1]);
    return false;
  }
  write_all(fds[1], data, len);
  close(fds[1]);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static size_t base64_encode(const uint8_t *src, size_t len, char *out,
                            size_t cap) {
  static const char table[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t pos = 0;
  for (size_t i = 0; i < len && pos + 4 < cap; i += 3) {
    uint32_t v = (uint32_t)src[i] << 16;
    if (i + 1 < len) {
      v |= (uint32_t)src[i + 1] << 8;
    }
    if (i + 2 < len) {
      v |= (uint32_t)src[i + 2];
    }
    out[pos++] = table[(v >> 18) & 63];
    out[pos++] = table[(v >> 12) & 63];
    out[pos++] = (i + 1 < len) ? table[(v >> 6) & 63] : '=';
    out[pos++] = (i + 2 < len) ? table[v & 63] : '=';
  }
  out[pos] = '\0';
  return pos;
}

static bool copy_to_clipboard(const char *text) {
  size_t len = strlen(text);
  const char *const wl[] = {"wl-copy", NULL};
  const char *const xclip[] = {"xclip", "-selection", "clipboard", NULL};
  const char *const xsel[] = {"xsel", "--clipboard", "--input", NULL};
  const char *const pb[] = {"pbcopy", NULL};
  bool copied =
      pipe_to_command(wl, text, len) || pipe_to_command(xclip, text, len) ||
      pipe_to_command(xsel, text, len) || pipe_to_command(pb, text, len);
  /* fall back to OSC 52 only when no local clipboard utility succeeded */
  if (!copied) {
    size_t b64_cap = 4 * ((len + 2) / 3) + 1;
    char *b64 = malloc(b64_cap);
    if (b64) {
      size_t b64_len = base64_encode((const uint8_t *)text, len, b64, b64_cap);
      write_all(STDOUT_FILENO, "\033]52;c;", 7);
      write_all(STDOUT_FILENO, b64, b64_len);
      write_all(STDOUT_FILENO, "\007", 1);
      vt_secure_zero(b64, b64_cap);
      free(b64);
    }
  }
  return copied;
}

vt_host_tui *vt_host_tui_open(const vt_host_tui_config *config) {
  if (!config || !config->session || !isatty(STDIN_FILENO) ||
      !isatty(STDOUT_FILENO)) {
    return NULL;
  }
  vt_host_tui *tui = calloc(1, sizeof(*tui));
  if (!tui) {
    return NULL;
  }
  tui->config = *config;
  tui->inv_player = true;
  tui->inv_ttl_index = 1; /* 15 minutes */
  strcpy(tui->last_state_path, "vultitap.state");
  if (tcgetattr(STDIN_FILENO, &tui->saved_termios) != 0) {
    free(tui);
    return NULL;
  }
  struct termios raw = tui->saved_termios;
  raw.c_lflag &= (tcflag_t) ~(ICANON | ECHO);
  raw.c_iflag &= (tcflag_t) ~(IXON | ICRNL);
  raw.c_cc[VMIN] = 0;
  raw.c_cc[VTIME] = 0;
  if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
    free(tui);
    return NULL;
  }
  struct sigaction sa = {.sa_handler = handle_winch};
  sigemptyset(&sa.sa_mask);
  sigaction(SIGWINCH, &sa, &tui->saved_winch);
  tui->active = true;
  tui->dirty = true;
  update_size(tui);
  const char enter[] = "\033[?1049h\033[?25l\033[2J\033[H";
  write_all(STDOUT_FILENO, enter, sizeof(enter) - 1);
  return tui;
}

void vt_host_tui_close(vt_host_tui *tui) {
  if (!tui) {
    return;
  }
  clear_invite_token(tui, true, vt_ipc_now());
  if (tui->active) {
    const char leave[] = "\033[0m\033[?25h\033[?1049l";
    write_all(STDOUT_FILENO, leave, sizeof(leave) - 1);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &tui->saved_termios);
    sigaction(SIGWINCH, &tui->saved_winch, NULL);
    tui->active = false;
  }
  free(tui);
}

void vt_host_tui_toast(vt_host_tui *tui, bool error, const char *message) {
  if (!tui || !message) {
    return;
  }
  snprintf(tui->toast, sizeof(tui->toast), "%s", message);
  tui->toast_error = error;
  tui->toast_until_ns = vt_ipc_now() + tui_toast_ns;
  tui->dirty = true;
}

static bool ensure_invite_created(vt_host_tui *tui, uint64_t now_ns) {
  if (tui->inv_token[0]) {
    return true;
  }
  if (!tui->config.invite_mode || !tui->config.invites) {
    vt_host_tui_toast(tui, true, "Invitations require --listen-invites mode.");
    return false;
  }
  const char *app_id = "";
  if (tui->inv_app_index == 0) {
    const char *active = vt_session_status(tui->config.session).app_id;
    app_id = active ? active : "";
  } else if (tui->inv_app_index >= 2) {
    size_t count = 0;
    const vt_catalog_entry *entries =
        vt_session_catalog(tui->config.session, &count);
    size_t idx = (size_t)(tui->inv_app_index - 2);
    if (idx < count && entries[idx].id) {
      app_id = entries[idx].id;
    }
  }
  uint8_t seat = tui->inv_player ? (uint8_t)tui->inv_seat : 0;
  uint64_t ttl_ns =
      (uint64_t)ttl_minutes[tui->inv_ttl_index] * UINT64_C(60000000000);
  if (!vt_invites_create(tui->config.invites, app_id, tui->inv_player, seat,
                         tui->inv_nick, ttl_ns, now_ns, tui->inv_token,
                         &tui->inv_created_id)) {
    vt_host_tui_toast(
        tui, true,
        "Could not create invitation (slot limit or invalid nickname).");
    return false;
  }
  return true;
}

static void start_prompt(vt_host_tui *tui, prompt_kind kind, tui_view ret,
                         const char *title, const char *initial) {
  tui->prompt = kind;
  tui->prompt_return = ret;
  snprintf(tui->prompt_title, sizeof(tui->prompt_title), "%s", title);
  snprintf(tui->prompt_buf, sizeof(tui->prompt_buf), "%s",
           initial ? initial : "");
  tui->view = VIEW_PROMPT;
  tui->dirty = true;
}

static void handle_prompt_submit(vt_host_tui *tui, uint64_t now_ns) {
  if (tui->prompt == PROMPT_SAVE_STATE || tui->prompt == PROMPT_LOAD_STATE) {
    bool load = tui->prompt == PROMPT_LOAD_STATE;
    if (tui->prompt_buf[0] && tui->config.start_checkpoint) {
      snprintf(tui->last_state_path, sizeof(tui->last_state_path), "%s",
               tui->prompt_buf);
      tui->config.start_checkpoint(tui->config.context, tui->prompt_buf, load);
    }
    tui->view = VIEW_MAIN;
  } else if (tui->prompt == PROMPT_SAVE_INVITE) {
    if (!tui->prompt_buf[0]) {
      vt_host_tui_toast(tui, true,
                        "Provide a new file path to save the invitation.");
      tui->view = VIEW_INVITE;
      return;
    }
    bool newly_created = tui->inv_created_id == 0;
    if (ensure_invite_created(tui, now_ns)) {
      if (vt_invite_write_file(tui->prompt_buf, tui->inv_token)) {
        char msg[160];
        snprintf(msg, sizeof(msg), "Saved invitation #%02" PRIu32 " to %.110s",
                 tui->inv_created_id, tui->prompt_buf);
        vt_host_tui_toast(tui, false, msg);
        tui->inv_shared = true;
        clear_invite_token(tui, false, now_ns);
        tui->view = VIEW_MAIN;
      } else {
        if (newly_created) {
          clear_invite_token(tui, true, now_ns);
        }
        vt_host_tui_toast(
            tui, true,
            "Could not write file (already exists or path invalid).");
        tui->view = VIEW_INVITE;
      }
    }
  } else if (tui->prompt == PROMPT_NICKNAME) {
    if (vt_net_host_set_nickname(tui->config.network, tui->prompt_member_id,
                                 tui->prompt_buf)) {
      vt_host_tui_toast(tui, false, "Updated participant nickname.");
    } else {
      vt_host_tui_toast(tui, true, "Could not update nickname.");
    }
    tui->view = VIEW_PLAYERS;
  }
  tui->dirty = true;
}

static int players_item_count(const vt_host_tui *tui, uint64_t now_ns,
                              size_t *member_count_out) {
  vt_net_host_info info;
  vt_net_host_get_info(tui->config.network, &info);
  size_t members = info.roster.count;
  if (member_count_out) {
    *member_count_out = members;
  }
  size_t invites = 0;
  if (tui->config.invite_mode && tui->config.invites) {
    for (size_t i = 0; i < VT_INVITE_CAPACITY; i++) {
      if (tui->config.invites->entries[i].expires_ns > now_ns) {
        invites++;
      }
    }
  }
  return (int)(members + invites);
}

enum {
  KEY_NONE = 0,
  KEY_UP = 256,
  KEY_DOWN,
  KEY_LEFT,
  KEY_RIGHT,
  KEY_ESC,
  KEY_ENTER,
  KEY_BACKSPACE
};

static int next_key(const unsigned char *buf, size_t len, size_t *pos) {
  if (*pos >= len) {
    return KEY_NONE;
  }
  unsigned char c = buf[(*pos)++];
  if (c == '\033') {
    if (*pos < len && (buf[*pos] == '[' || buf[*pos] == 'O')) {
      unsigned char lead = buf[(*pos)++];
      if (lead == 'O' && *pos < len) {
        unsigned char code = buf[(*pos)++];
        switch (code) {
        case 'A':
          return KEY_UP;
        case 'B':
          return KEY_DOWN;
        case 'C':
          return KEY_RIGHT;
        case 'D':
          return KEY_LEFT;
        default:
          return KEY_NONE;
        }
      }
      /* consume full CSI sequence through final byte 0x40..0x7E */
      size_t start = *pos;
      while (*pos < len && (buf[*pos] < 0x40 || buf[*pos] > 0x7E)) {
        (*pos)++;
      }
      if (*pos >= len) {
        return KEY_NONE;
      }
      unsigned char final_byte = buf[(*pos)++];
      if (*pos - start == 1) {
        switch (final_byte) {
        case 'A':
          return KEY_UP;
        case 'B':
          return KEY_DOWN;
        case 'C':
          return KEY_RIGHT;
        case 'D':
          return KEY_LEFT;
        default:
          return KEY_NONE;
        }
      }
      return KEY_NONE;
    }
    return KEY_ESC;
  }
  if (c == '\r' || c == '\n') {
    return KEY_ENTER;
  }
  if (c == 127 || c == '\b') {
    return KEY_BACKSPACE;
  }
  return c;
}

static bool handle_key(vt_host_tui *tui, int key, uint64_t now_ns) {
  if (key == 3) { /* ctrl-c */
    return false;
  }
  tui->dirty = true;

  if (tui->view == VIEW_PROMPT) {
    if (key == KEY_ESC) {
      tui->view = tui->prompt_return;
    } else if (key == KEY_ENTER) {
      handle_prompt_submit(tui, now_ns);
    } else if (key == KEY_BACKSPACE) {
      size_t len = strlen(tui->prompt_buf);
      if (len) {
        tui->prompt_buf[len - 1] = '\0';
      }
    } else if (key >= 32 && key < 127) {
      size_t limit =
          tui->prompt == PROMPT_NICKNAME ? VT_NET_NICK_MAX : TUI_INPUT_MAX - 1;
      size_t len = strlen(tui->prompt_buf);
      if (len < limit) {
        tui->prompt_buf[len] = (char)key;
        tui->prompt_buf[len + 1] = '\0';
      }
    }
    return true;
  }

  if (tui->view == VIEW_TOKEN) {
    if (key == KEY_ESC || key == KEY_ENTER || key == 'q' || key == 'Q') {
      clear_invite_token(tui, false, now_ns);
      tui->view = VIEW_MAIN;
    } else if (key == 'c' || key == 'C') {
      bool ok = copy_to_clipboard(tui->inv_token);
      vt_host_tui_toast(
          tui, false,
          ok ? "Copied invitation token to clipboard."
             : "Sent invitation token to terminal clipboard (OSC 52).");
    }
    return true;
  }

  if (tui->view == VIEW_MAIN) {
    if (key == 'q' || key == 'Q' || key == 4) {
      return false;
    } else if (key == 'i' || key == 'I') {
      if (!tui->config.invite_mode || !tui->config.invites) {
        vt_host_tui_toast(
            tui, true,
            "Start host with --listen-invites to create invitations.");
      } else {
        clear_invite_token(tui, true, now_ns);
        tui->inv_nick[0] = '\0';
        tui->inv_app_index = 0;
        tui->cursor = 0;
        tui->view = VIEW_INVITE;
      }
    } else if (key == 'a' || key == 'A') {
      tui->cursor = 0;
      tui->view = VIEW_APPS;
    } else if (key == 'p' || key == 'P') {
      tui->cursor = 0;
      tui->view = VIEW_PLAYERS;
    } else if (key == 's' || key == 'S') {
      if (vt_session_status(tui->config.session).switching) {
        vt_host_tui_toast(tui, true, "Cannot save state while switching apps.");
      } else {
        start_prompt(tui, PROMPT_SAVE_STATE, VIEW_MAIN,
                     "Save state to file:", tui->last_state_path);
      }
    } else if (key == 'l' || key == 'L') {
      if (vt_session_status(tui->config.session).switching) {
        vt_host_tui_toast(tui, true, "Cannot load state while switching apps.");
      } else {
        start_prompt(tui, PROMPT_LOAD_STATE, VIEW_MAIN,
                     "Load state from file:", tui->last_state_path);
      }
    }
    return true;
  }

  if (tui->view == VIEW_INVITE) {
    size_t app_count = 0;
    vt_session_catalog(tui->config.session, &app_count);
    int max_app_choice = (int)app_count + 2;
    if (key == KEY_ESC) {
      clear_invite_token(tui, true, now_ns);
      tui->view = VIEW_MAIN;
      return true;
    }
    if (key == KEY_UP) {
      tui->cursor = (tui->cursor + 4) % 5;
      return true;
    }
    if (key == KEY_DOWN || key == '\t') {
      tui->cursor = (tui->cursor + 1) % 5;
      return true;
    }
    if (tui->cursor == 4) {
      if (key == KEY_BACKSPACE) {
        size_t len = strlen(tui->inv_nick);
        if (len) {
          tui->inv_nick[len - 1] = '\0';
          clear_invite_token(tui, true, now_ns);
        }
        return true;
      }
      if (key >= 32 && key < 127) {
        size_t len = strlen(tui->inv_nick);
        if (len < VT_NET_NICK_MAX) {
          tui->inv_nick[len] = (char)key;
          tui->inv_nick[len + 1] = '\0';
          clear_invite_token(tui, true, now_ns);
        }
        return true;
      }
      if (key == KEY_ENTER) {
        tui->cursor = 0;
        return true;
      }
    }
    if (key == KEY_LEFT || key == KEY_RIGHT || key == ' ') {
      int delta = key == KEY_LEFT ? -1 : 1;
      clear_invite_token(tui, true, now_ns);
      if (tui->cursor == 0) {
        tui->inv_player = !tui->inv_player;
        if (!tui->inv_player) {
          tui->inv_seat = 0;
        }
      } else if (tui->cursor == 1) {
        tui->inv_app_index =
            (tui->inv_app_index + max_app_choice + delta) % max_app_choice;
      } else if (tui->cursor == 2 && tui->inv_player) {
        int seat_choices = VT_MAX_ENDPOINTS + 1;
        tui->inv_seat = (tui->inv_seat + seat_choices + delta) % seat_choices;
      } else if (tui->cursor == 3) {
        tui->inv_ttl_index =
            (tui->inv_ttl_index + TTL_COUNT + delta) % TTL_COUNT;
      }
      return true;
    }
    if (key == 'c' || key == 'C' || key == KEY_ENTER) {
      if (ensure_invite_created(tui, now_ns)) {
        bool ok = copy_to_clipboard(tui->inv_token);
        tui->inv_shared = true;
        char msg[160];
        snprintf(msg, sizeof(msg),
                 ok ? "Created #%02" PRIu32
                      " and copied VT1 token to clipboard."
                    : "Created #%02" PRIu32
                      " (sent to terminal clipboard; press [T] to view).",
                 tui->inv_created_id);
        vt_host_tui_toast(tui, false, msg);
        if (ok) {
          clear_invite_token(tui, false, now_ns);
          tui->view = VIEW_MAIN;
        }
      }
      return true;
    }
    if (key == 't' || key == 'T') {
      if (ensure_invite_created(tui, now_ns)) {
        tui->inv_shared = true;
        tui->view = VIEW_TOKEN;
      }
      return true;
    }
    if (key == 'f' || key == 'F') {
      char def_path[64];
      uint32_t next_id = tui->inv_created_id
                             ? tui->inv_created_id
                             : (tui->config.invites->next_invite + 1);
      snprintf(def_path, sizeof(def_path), "vultitap-invite-%02" PRIu32 ".vti",
               next_id);
      start_prompt(tui, PROMPT_SAVE_INVITE, VIEW_INVITE,
                   "Save invitation file:", def_path);
      return true;
    }
    return true;
  }

  if (tui->view == VIEW_APPS) {
    size_t count = 0;
    const vt_catalog_entry *entries =
        vt_session_catalog(tui->config.session, &count);
    if (key == KEY_ESC || key == 'q' || key == 'Q') {
      tui->view = VIEW_MAIN;
    } else if (key == KEY_UP || key == 'k') {
      if (count) {
        tui->cursor = (tui->cursor + (int)count - 1) % (int)count;
      }
    } else if (key == KEY_DOWN || key == 'j') {
      if (count) {
        tui->cursor = (tui->cursor + 1) % (int)count;
      }
    } else if (key == KEY_ENTER && count) {
      if ((size_t)tui->cursor >= count)
        tui->cursor = 0;
      const char *id = entries[tui->cursor].id;
      vt_select_result res = vt_session_select_begin(tui->config.session, id);
      if (res == VT_SELECT_OK || res == VT_SELECT_PENDING) {
        if (tui->config.on_select_started)
          tui->config.on_select_started(tui->config.context, id, NULL);
        char msg[128];
        snprintf(msg, sizeof(msg),
                 res == VT_SELECT_OK ? "Now playing %s" : "Switching to %s",
                 id);
        vt_host_tui_toast(tui, false, msg);
        tui->view = VIEW_MAIN;
      } else if (res == VT_SELECT_VERIFYING) {
        vt_host_tui_toast(tui, false,
                          "Verifying app. Press Enter again shortly.");
      } else if (res == VT_SELECT_BUSY) {
        vt_host_tui_toast(tui, true,
                          "A checkpoint or app switch is in progress.");
      } else {
        vt_host_tui_toast(tui, true, "Could not start the selected app.");
      }
    }
    return true;
  }

  if (tui->view == VIEW_PLAYERS) {
    size_t member_count = 0;
    int total = players_item_count(tui, now_ns, &member_count);
    if (tui->cursor >= total && total > 0) {
      tui->cursor = total - 1;
    }
    if (key == KEY_ESC || key == 'q' || key == 'Q') {
      tui->view = VIEW_MAIN;
    } else if ((key == KEY_UP || key == 'k') && total > 0) {
      tui->cursor = (tui->cursor + total - 1) % total;
    } else if ((key == KEY_DOWN || key == 'j') && total > 0) {
      tui->cursor = (tui->cursor + 1) % total;
    } else if (total > 0 && (size_t)tui->cursor < member_count) {
      vt_net_host_info info;
      vt_net_host_get_info(tui->config.network, &info);
      const vt_net_participant *p = &info.roster.entries[tui->cursor];
      if (key == 'r' || key == 'R') {
        if (vt_net_host_release_member_seat(tui->config.network,
                                            p->member_id)) {
          vt_host_tui_toast(tui, false,
                            "Released participant controller seat.");
        } else {
          vt_host_tui_toast(tui, true,
                            "Participant does not currently hold a seat.");
        }
      } else if (key == 'n' || key == 'N') {
        tui->prompt_member_id = p->member_id;
        start_prompt(tui, PROMPT_NICKNAME, VIEW_PLAYERS,
                     "Participant nickname:", p->nickname);
      } else if (key == 'x' || key == 'X') {
        if (tui->config.invite_mode &&
            vt_net_host_remove_member(tui->config.network, p->member_id)) {
          vt_host_tui_toast(tui, false, "Removed participant.");
        } else {
          vt_host_tui_toast(tui, true,
                            "Removing members requires --listen-invites mode.");
        }
      }
    } else if (total > 0 && (key == 'x' || key == 'X') &&
               tui->config.invite_mode && tui->config.invites) {
      size_t target = (size_t)tui->cursor - member_count;
      size_t seen = 0;
      for (size_t i = 0; i < VT_INVITE_CAPACITY; i++) {
        const vt_invite_entry *entry = &tui->config.invites->entries[i];
        if (entry->expires_ns > now_ns) {
          if (seen++ == target) {
            uint32_t id = entry->id;
            vt_invites_revoke_id(tui->config.invites, id, now_ns);
            char msg[64];
            snprintf(msg, sizeof(msg), "Revoked invitation #%02" PRIu32 ".",
                     id);
            vt_host_tui_toast(tui, false, msg);
            break;
          }
        }
      }
    }
    return true;
  }

  return true;
}

bool vt_host_tui_input(vt_host_tui *tui, uint64_t now_ns) {
  if (!tui || !tui->active) {
    return true;
  }
  unsigned char buf[64];
  ssize_t count = read(STDIN_FILENO, buf, sizeof(buf));
  if (count < 0) {
    return errno == EINTR || errno == EAGAIN;
  }
  if (count == 0) {
    return false;
  }
  size_t pos = 0;
  while (pos < (size_t)count) {
    int key = next_key(buf, (size_t)count, &pos);
    if (key != KEY_NONE && !handle_key(tui, key, now_ns)) {
      return false;
    }
  }
  return true;
}

static void format_role(const vt_net_participant *p, char out[16]) {
  if (p->seat) {
    snprintf(out, 16, "Player %u", (unsigned)p->seat);
  } else if (p->observer) {
    snprintf(out, 16, "Observer");
  } else if (p->player) {
    snprintf(out, 16, "Player");
  } else {
    snprintf(out, 16, "Spectator");
  }
}

static void format_name(const vt_net_participant *p,
                        char out[VT_INVITE_NICK_SIZE]) {
  if (p->nickname[0]) {
    sanitize_text(p->nickname, out, VT_INVITE_NICK_SIZE);
    if (out[0]) {
      return;
    }
  }
  if (p->observer) {
    snprintf(out, VT_INVITE_NICK_SIZE, "Observer #%" PRIu32, p->member_id);
  } else {
    snprintf(out, VT_INVITE_NICK_SIZE, "Guest #%" PRIu32, p->member_id);
  }
}

static void draw_header(screen_buf *sb, int width,
                        const vt_session_view *view) {
  int pad = width - 17;
  if (pad < 4) {
    pad = 4;
  }
  const char *badge = view->app_id      ? "\033[32m\xe2\x97\x8f LIVE\033[0m"
                      : view->switching ? "\033[36m\xe2\x97\x8f SWITCH\033[0m"
                                        : "\033[33m\xe2\x97\x8f IDLE\033[0m";
  sb_printf(sb, "\r\n \033[1mVULTITAP\033[0m%*s%s\r\n\r\n", pad, "", badge);
}

static void draw_toast(const vt_host_tui *tui, screen_buf *sb,
                       uint64_t now_ns) {
  if (tui->toast[0] && now_ns < tui->toast_until_ns) {
    char safe[sizeof(tui->toast)];
    sanitize_text(tui->toast, safe, sizeof(safe));
    sb_printf(sb, "\r\n %s%s\033[0m\r\n",
              tui->toast_error ? "\033[31m" : "\033[36m", safe);
  }
}

static void draw_main(const vt_host_tui *tui, screen_buf *sb, uint64_t now_ns) {
  int width = tui->cols > 74 ? 72 : (tui->cols > 24 ? tui->cols - 2 : 52);
  vt_session_view view = vt_session_status(tui->config.session);
  vt_net_host_info info;
  vt_net_host_get_info(tui->config.network, &info);

  draw_header(sb, width, &view);

  if (view.app_id && view.manifest) {
    if (view.manifest->width && view.manifest->height) {
      sb_printf(
          sb,
          " \033[2mNow playing\033[0m     \033[1m%s\033[0m  \033[2m(%ux%u "
          "· %u Hz)\033[0m\r\n",
          view.app_id, view.manifest->width, view.manifest->height,
          view.manifest->ticks_per_second);
    } else if (view.manifest->native_video_fps) {
      sb_printf(sb,
                " \033[2mNow playing\033[0m     \033[1m%s\033[0m  "
                "\033[2m(named displays · %u FPS)\033[0m\r\n",
                view.app_id, view.manifest->native_video_fps);
    } else if (view.manifest->ticks_per_second) {
      sb_printf(sb,
                " \033[2mNow playing\033[0m     \033[1m%s\033[0m  \033[2m(no "
                "video · %u Hz)\033[0m\r\n",
                view.app_id, view.manifest->ticks_per_second);
    } else {
      sb_printf(sb,
                " \033[2mNow playing\033[0m     \033[1m%s\033[0m  \033[2m(no "
                "video)\033[0m\r\n",
                view.app_id);
    }
  } else if (view.switching) {
    sb_append(sb, " \033[2mNow playing\033[0m     \033[36mSwitching...\033[0m  "
                  "\033[2m(loading selected app)\033[0m\r\n");
  } else {
    sb_append(sb, " \033[2mNow playing\033[0m     Idle  \033[2m(press [A] to "
                  "pick an app)\033[0m\r\n");
  }
  const char *addr = tui->config.address ? tui->config.address : "127.0.0.1";
  const char *bound =
      tui->config.bind_address ? tui->config.bind_address : addr;
  bool loopback = vt_net_is_loopback_address(bound);
  sb_printf(sb,
            " \033[2mSession\033[0m         %s:%u  \033[2m(%s%s)\033[0m\r\n",
            addr, (unsigned)tui->config.port,
            tui->config.invite_mode ? "VT1 invites" : "shared secret",
            loopback ? " · loopback only" : "");
  if (info.video_fps_cap) {
    sb_printf(sb,
              " \033[2mStreaming\033[0m       %s \xc2\xb7 %.0f FPS (cap %u%s) "
              "\xc2\xb7 %.2f Mbps\r\n",
              info.codec, info.video_fps, info.video_fps_cap,
              info.adapt_level ? ", adapted" : "", info.bitrate_mbps);
  } else {
    sb_printf(sb,
              " \033[2mStreaming\033[0m       %s \xc2\xb7 %.0f FPS \xc2\xb7 "
              "%.2f Mbps\r\n",
              info.codec, info.video_fps, info.bitrate_mbps);
  }
  if (info.delivery.multicast_enabled) {
    sb_printf(sb,
              " \033[2mDelivery\033[0m        SSM %s:%u \xc2\xb7 %zu native "
              "members \xc2\xb7 %" PRIu64 " pkts",
              info.delivery.group_address, (unsigned)info.delivery.group_port,
              info.delivery.active_group_members,
              info.delivery.group_native_packets_sent);
    if (info.delivery.group_fallbacks || info.delivery.group_rekeys) {
      sb_printf(sb,
                " \033[2m(%" PRIu64 " fallbacks, %" PRIu64 " rekeys)\033[0m",
                info.delivery.group_fallbacks, info.delivery.group_rekeys);
    }
    sb_append(sb, "\r\n");
  }

  sb_append(sb, "\r\n \033[1mPARTICIPANTS\033[0m\r\n");
  sb_rule(sb, width);
  if (!info.roster.count) {
    sb_append(sb, "   \033[2mNo participants yet. Press [I] to create an "
                  "invitation.\033[0m\r\n");
  } else {
    if (width >= 70) {
      sb_append(sb, "   \033[2mRole        Name          RTT    FPS  Frz  "
                    "Audio  Quality\033[0m\r\n");
    }
    for (size_t i = 0; i < info.roster.count; i++) {
      const vt_net_participant *p = &info.roster.entries[i];
      char role[16], name[VT_INVITE_NICK_SIZE], rtt[16], fps[12], frz[12];
      format_role(p, role);
      format_name(p, name);
      if (p->rtt_ms >= 0) {
        snprintf(rtt, sizeof(rtt), "%" PRId32 "ms", p->rtt_ms);
      } else {
        strcpy(rtt, "-");
      }
      if (width >= 70 && p->online && p->has_quality) {
        snprintf(fps, sizeof(fps), "%3.0f", (double)p->fps_tenths / 10.0);
        snprintf(frz, sizeof(frz), "%3u", (unsigned)p->freeze_count);
        const char *audio =
            p->audio_gaps ? "\033[33mGaps \033[0m" : "\033[32mOK   \033[0m";
        const char *q = vt_net_quality_label(p);
        const char *qcolor = !strcmp(q, "Poor")   ? "\033[31m"
                             : !strcmp(q, "Fair") ? "\033[33m"
                                                  : "\033[32m";
        sb_printf(sb, "   %-10s  %-12.12s %5s  %4s  %3s  %s  %s%-9s\033[0m\r\n",
                  role, name, rtt, fps, frz, audio, qcolor, q);
      } else {
        const char *status = !p->online ? "\033[2mOffline  \033[0m"
                             : p->seat  ? "\033[32m\xe2\x97\x8f Playing\033[0m"
                                        : "\033[36mWatching \033[0m";
        sb_printf(sb, "   %-12s  %-16.16s  %s   %6s\r\n", role, name, status,
                  rtt);
      }
    }
  }

  if (tui->config.invite_mode && tui->config.invites) {
    sb_append(sb, "\r\n \033[1mINVITATIONS\033[0m\r\n");
    sb_rule(sb, width);
    size_t active_invites = 0;
    for (size_t i = 0; i < VT_INVITE_CAPACITY; i++) {
      const vt_invite_entry *entry = &tui->config.invites->entries[i];
      if (entry->expires_ns <= now_ns) {
        continue;
      }
      active_invites++;
      uint64_t rem_sec = (entry->expires_ns - now_ns) / UINT64_C(1000000000);
      char role[24];
      if (entry->player && entry->seat_hint) {
        snprintf(role, sizeof(role), "Player (P%u)",
                 (unsigned)entry->seat_hint);
      } else {
        snprintf(role, sizeof(role), "%s",
                 entry->player ? "Player" : "Spectator");
      }
      char safe_nick[VT_INVITE_NICK_SIZE];
      sanitize_text(entry->nickname, safe_nick, sizeof(safe_nick));
      sb_printf(sb,
                "   #%02" PRIu32
                "           %-14s  %-14.14s  Expires in %02" PRIu64
                ":%02" PRIu64 "\r\n",
                entry->id, role, safe_nick, rem_sec / 60, rem_sec % 60);
    }
    if (!active_invites) {
      sb_append(sb, "   \033[2mNo pending invitations.\033[0m\r\n");
    }
  }

  draw_toast(tui, sb, now_ns);
  sb_append(sb, "\r\n \033[1m[I]\033[0m Invite    \033[1m[A]\033[0m Switch app "
                "   \033[1m[S]\033[0m Save state\r\n");
  sb_append(sb, " \033[1m[P]\033[0m Players   \033[1m[L]\033[0m Load state    "
                "\033[1m[Q]\033[0m Stop\r\n");
}

static void draw_invite(const vt_host_tui *tui, screen_buf *sb,
                        uint64_t now_ns) {
  int width = tui->cols > 74 ? 72 : (tui->cols > 24 ? tui->cols - 2 : 52);
  vt_session_view view = vt_session_status(tui->config.session);
  size_t app_count = 0;
  const vt_catalog_entry *entries =
      vt_session_catalog(tui->config.session, &app_count);

  draw_header(sb, width, &view);
  sb_append(sb, " \033[1mCreate invitation\033[0m\r\n");
  sb_rule(sb, width);

  const char *perm =
      tui->inv_player
          ? "\033[32m\xe2\x97\x89 Player\033[0m    \xe2\x97\x8b Spectator"
          : "\xe2\x97\x8b Player    \033[36m\xe2\x97\x89 Spectator\033[0m";
  char app_label[80];
  if (tui->inv_app_index == 0) {
    snprintf(app_label, sizeof(app_label), "Current app (%s)",
             view.app_id ? view.app_id : "none");
  } else if (tui->inv_app_index == 1) {
    strcpy(app_label, "Any app");
  } else {
    size_t idx = (size_t)(tui->inv_app_index - 2);
    snprintf(app_label, sizeof(app_label), "%s",
             idx < app_count ? entries[idx].id : "Current app");
  }
  char seat_buf[32];
  const char *seat_label = "\033[2mN/A (spectator)\033[0m";
  if (tui->inv_player) {
    if (tui->inv_seat >= 1 && tui->inv_seat <= VT_MAX_ENDPOINTS) {
      snprintf(seat_buf, sizeof(seat_buf), "Player %d", tui->inv_seat);
      seat_label = seat_buf;
    } else {
      seat_label = "Any open seat";
    }
  }

  sb_printf(sb, " %s \033[2mPermission\033[0m       %s\r\n",
            tui->cursor == 0 ? "\033[36m>\033[0m" : " ", perm);
  sb_printf(sb, " %s \033[2mStarting app\033[0m     %s\r\n",
            tui->cursor == 1 ? "\033[36m>\033[0m" : " ", app_label);
  sb_printf(sb, " %s \033[2mPreferred seat\033[0m   %s\r\n",
            tui->cursor == 2 ? "\033[36m>\033[0m" : " ", seat_label);
  sb_printf(sb, " %s \033[2mExpires\033[0m          %u minutes\r\n",
            tui->cursor == 3 ? "\033[36m>\033[0m" : " ",
            ttl_minutes[tui->inv_ttl_index]);
  sb_printf(sb, " %s \033[2mNickname\033[0m         %s%s\r\n",
            tui->cursor == 4 ? "\033[36m>\033[0m" : " ",
            tui->inv_nick[0] ? tui->inv_nick : "\033[2m(optional)\033[0m",
            tui->cursor == 4 ? "_" : "");

  draw_toast(tui, sb, now_ns);
  sb_append(
      sb, "\r\n \033[1m[C / Enter]\033[0m Copy token   \033[1m[T]\033[0m Show "
          "token   \033[1m[F]\033[0m Save file   \033[1m[Esc]\033[0m Back\r\n");
  sb_append(
      sb,
      " \033[2mUse Up/Down to move, Left/Right to change values.\033[0m\r\n");
}

static void draw_token(const vt_host_tui *tui, screen_buf *sb,
                       uint64_t now_ns) {
  int width = tui->cols > 74 ? 72 : (tui->cols > 24 ? tui->cols - 2 : 52);
  vt_session_view view = vt_session_status(tui->config.session);
  draw_header(sb, width, &view);
  sb_printf(sb,
            " \033[1mInvitation #%02" PRIu32
            " token\033[0m  \033[2m(single-use VT1)\033[0m\r\n",
            tui->inv_created_id);
  sb_rule(sb, width);
  size_t len = strlen(tui->inv_token);
  int wrap = tui->cols > 10 ? tui->cols - 4 : 60;
  if (wrap > 120) {
    wrap = 120;
  }
  int max_lines = tui->rows > 12 ? tui->rows - 11 : 10;
  int lines = 0;
  for (size_t i = 0; i < len && lines < max_lines; i += (size_t)wrap, lines++) {
    size_t chunk = len - i < (size_t)wrap ? len - i : (size_t)wrap;
    sb_printf(sb, " %.*s\r\n", (int)chunk, tui->inv_token + i);
  }
  if ((size_t)(lines * wrap) < len) {
    sb_append(sb, " \033[2m... (truncated to fit terminal; use [C] Copy or [F] "
                  "Save file)\033[0m\r\n");
  }
  draw_toast(tui, sb, now_ns);
  sb_append(sb, "\r\n \033[1m[C]\033[0m Copy token   \033[1m[Enter / "
                "Esc]\033[0m Done\r\n");
}

static void draw_apps(const vt_host_tui *tui, screen_buf *sb, uint64_t now_ns) {
  int width = tui->cols > 74 ? 72 : (tui->cols > 24 ? tui->cols - 2 : 52);
  vt_session_view view = vt_session_status(tui->config.session);
  size_t count = 0;
  const vt_catalog_entry *entries =
      vt_session_catalog(tui->config.session, &count);

  draw_header(sb, width, &view);
  sb_append(sb, " \033[1mSwitch app\033[0m\r\n");
  sb_rule(sb, width);
  for (size_t i = 0; i < count; i++) {
    bool active =
        vt_catalog_store_app_active(tui->config.catalog, &view, entries[i].id);
    sb_printf(sb, " %s %-24s %s\r\n",
              (int)i == tui->cursor ? "\033[36m>\033[0m" : " ", entries[i].id,
              active ? "\033[32m(active)\033[0m" : "");
  }
  draw_toast(tui, sb, now_ns);
  sb_append(sb,
            "\r\n \033[1m[Enter]\033[0m Switch   \033[1m[Esc]\033[0m Back\r\n");
}

static void draw_players(const vt_host_tui *tui, screen_buf *sb,
                         uint64_t now_ns) {
  int width = tui->cols > 74 ? 72 : (tui->cols > 24 ? tui->cols - 2 : 52);
  vt_session_view view = vt_session_status(tui->config.session);
  vt_net_host_info info;
  vt_net_host_get_info(tui->config.network, &info);

  draw_header(sb, width, &view);
  sb_append(sb, " \033[1mManage players & invitations\033[0m\r\n");
  sb_rule(sb, width);

  int row = 0;
  for (size_t i = 0; i < info.roster.count; i++, row++) {
    const vt_net_participant *p = &info.roster.entries[i];
    char role[16], name[VT_INVITE_NICK_SIZE];
    format_role(p, role);
    format_name(p, name);
    sb_printf(sb, " %s #%" PRIu32 "  %-10s  %-16.16s  %s\r\n",
              row == tui->cursor ? "\033[36m>\033[0m" : " ", p->member_id, role,
              name,
              !p->online ? "\033[2mOffline\033[0m"
              : p->seat  ? "\033[32mPlaying\033[0m"
                         : "\033[36mWatching\033[0m");
  }
  if (tui->config.invite_mode && tui->config.invites) {
    for (size_t i = 0; i < VT_INVITE_CAPACITY; i++) {
      const vt_invite_entry *entry = &tui->config.invites->entries[i];
      if (entry->expires_ns <= now_ns) {
        continue;
      }
      uint64_t rem_sec = (entry->expires_ns - now_ns) / UINT64_C(1000000000);
      sb_printf(sb,
                " %s Invite #%02" PRIu32 "  %-10s  Expires in %02" PRIu64
                ":%02" PRIu64 "\r\n",
                row == tui->cursor ? "\033[36m>\033[0m" : " ", entry->id,
                entry->player ? "Player" : "Spectator", rem_sec / 60,
                rem_sec % 60);
      row++;
    }
  }
  if (!row) {
    sb_append(
        sb,
        "   \033[2mNo active participants or pending invitations.\033[0m\r\n");
  }

  draw_toast(tui, sb, now_ns);
  sb_append(sb,
            "\r\n \033[1m[R]\033[0m Release seat   \033[1m[N]\033[0m Nickname  "
            " \033[1m[X]\033[0m Remove/Revoke   \033[1m[Esc]\033[0m Back\r\n");
}

static void draw_prompt(const vt_host_tui *tui, screen_buf *sb,
                        uint64_t now_ns) {
  int width = tui->cols > 74 ? 72 : (tui->cols > 24 ? tui->cols - 2 : 52);
  vt_session_view view = vt_session_status(tui->config.session);
  draw_header(sb, width, &view);
  sb_printf(sb, " \033[1m%s\033[0m\r\n", tui->prompt_title);
  sb_rule(sb, width);
  char safe_prompt[sizeof(tui->prompt_buf)];
  sanitize_text(tui->prompt_buf, safe_prompt, sizeof(safe_prompt));
  sb_printf(sb, " > %s_\r\n", safe_prompt);
  draw_toast(tui, sb, now_ns);
  sb_append(
      sb,
      "\r\n \033[1m[Enter]\033[0m Confirm   \033[1m[Esc]\033[0m Cancel\r\n");
}

uint64_t vt_host_tui_draw(vt_host_tui *tui, uint64_t now_ns) {
  if (!tui || !tui->active) {
    return UINT64_MAX;
  }
  if (tui_resized) {
    tui_resized = 0;
    update_size(tui);
    tui->dirty = true;
  }
  bool due = !tui->last_draw_ns || now_ns - tui->last_draw_ns >= tui_refresh_ns;
  if (!tui->dirty && !due) {
    return tui->last_draw_ns + tui_refresh_ns;
  }
  screen_buf sb;
  sb.len = 0;
  sb.data[0] = '\0';
  sb_append(&sb, "\033[H\033[J");
  switch (tui->view) {
  case VIEW_MAIN:
    draw_main(tui, &sb, now_ns);
    break;
  case VIEW_INVITE:
    draw_invite(tui, &sb, now_ns);
    break;
  case VIEW_TOKEN:
    draw_token(tui, &sb, now_ns);
    break;
  case VIEW_APPS:
    draw_apps(tui, &sb, now_ns);
    break;
  case VIEW_PLAYERS:
    draw_players(tui, &sb, now_ns);
    break;
  case VIEW_PROMPT:
    draw_prompt(tui, &sb, now_ns);
    break;
  }
  write_all(STDOUT_FILENO, sb.data, sb.len);
  if (tui->view == VIEW_TOKEN) {
    vt_secure_zero(sb.data, sb.len);
  }
  tui->dirty = false;
  tui->last_draw_ns = now_ns;
  return now_ns + tui_refresh_ns;
}
