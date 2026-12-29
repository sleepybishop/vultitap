#define _POSIX_C_SOURCE 200809L

#include "client/prefs.h"
#include "client/ui_state.h"
#include "platform/base.h"
#include "platform/json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);          \
      exit(EXIT_FAILURE);                                                      \
    }                                                                          \
  } while (0)

static void test_prefs(void) {
  char dir_tpl[] = "/tmp/vt-prefs-XXXXXX";
  char *dir = mkdtemp(dir_tpl);
  CHECK(dir != NULL);
  char path[256];
  snprintf(path, sizeof(path), "%s/nested/client.conf", dir);

  vt_client_prefs saved;
  vt_client_prefs_defaults(&saved);
  CHECK(saved.volume == 100 && !saved.mute && !saved.fullscreen &&
        !saved.integer_scale && !saved.pixel_art && !saved.perf_hud);
  snprintf(saved.nickname, sizeof(saved.nickname), "  Joe  ");
  saved.volume = 65;
  saved.mute = true;
  saved.fullscreen = true;
  saved.integer_scale = true;
  saved.pixel_art = true;
  saved.perf_hud = true;
  saved.pad_keys[0] = 44;
  saved.pad_buttons[0] = 3;
  CHECK(vt_client_prefs_save(&saved, path));

  vt_client_prefs loaded;
  CHECK(vt_client_prefs_load(&loaded, path));
  CHECK(!strcmp(loaded.nickname, "Joe"));
  CHECK(loaded.volume == 65 && loaded.mute && loaded.fullscreen &&
        loaded.integer_scale && loaded.pixel_art && loaded.perf_hud);
  CHECK(loaded.pad_keys[0] == 44 && loaded.pad_buttons[0] == 3);
  CHECK(vt_pad_button_label(0)[0] != '\0');
  CHECK(vt_pad_button_label(VT_PAD_BUTTON_COUNT)[0] == '\0');

  /* reject directories and fifos without blocking */
  CHECK(!vt_client_prefs_load(&loaded, dir));
  char fifo[256];
  snprintf(fifo, sizeof(fifo), "%s/prefs.fifo", dir);
  CHECK(mkfifo(fifo, 0600) == 0);
  CHECK(!vt_client_prefs_load(&loaded, fifo));
  unlink(fifo);

  char buf[5];
  CHECK(vt_str_copy(buf, sizeof(buf), "abcd") && !strcmp(buf, "abcd"));
  CHECK(!vt_str_copy(buf, sizeof(buf), "abcde") && !strcmp(buf, "abcd"));
  CHECK(vt_str_copy(buf, sizeof(buf), buf + 2) && !strcmp(buf, "cd"));
  CHECK(!vt_str_copy(buf, sizeof(buf), NULL) && buf[0] == '\0');
  CHECK(!vt_str_copy(buf, 0, "a"));

  char esc[7];
  CHECK(vt_json_escape_byte('"', esc) == 2 && !memcmp(esc, "\\\"", 2));
  CHECK(vt_json_escape_byte('\n', esc) == 2 && !memcmp(esc, "\\n", 2));
  CHECK(vt_json_escape_byte(0x01, esc) == 6 && !memcmp(esc, "\\u0001", 6));
  CHECK(vt_json_escape_byte(0x7f, esc) == 6 && !memcmp(esc, "\\u007f", 6));
  CHECK(vt_json_escape_byte('A', esc) == 1 && esc[0] == 'A');

  /* UTF-8 strings pass through valid multibyte sequences and replace bad bytes
   */
  size_t consumed = 0;
  const unsigned char utf8_2[] = {0xc3, 0xa9, 0};
  const unsigned char utf8_3[] = {0xe2, 0x82, 0xac, 0};
  const unsigned char utf8_4[] = {0xf0, 0x9f, 0x98, 0x80, 0};
  const unsigned char bad_overlong[] = {0xc0, 0xaf, 0};
  const unsigned char bad_surrogate[] = {0xed, 0xa0, 0x80, 0};
  const unsigned char bad_trunc[] = {0xc3, 0};
  CHECK(vt_json_escape_next(utf8_2, &consumed, esc) == 2 && consumed == 2 &&
        !memcmp(esc, utf8_2, 2));
  CHECK(vt_json_escape_next(utf8_3, &consumed, esc) == 3 && consumed == 3 &&
        !memcmp(esc, utf8_3, 3));
  CHECK(vt_json_escape_next(utf8_4, &consumed, esc) == 4 && consumed == 4 &&
        !memcmp(esc, utf8_4, 4));
  CHECK(vt_json_escape_next(bad_overlong, &consumed, esc) == 6 &&
        consumed == 1 && !memcmp(esc, "\\ufffd", 6));
  CHECK(vt_json_escape_next(bad_surrogate, &consumed, esc) == 6 &&
        consumed == 1 && !memcmp(esc, "\\ufffd", 6));
  CHECK(vt_json_escape_next(bad_trunc, &consumed, esc) == 6 && consumed == 1 &&
        !memcmp(esc, "\\ufffd", 6));

  FILE *jf = tmpfile();
  CHECK(jf != NULL);
  CHECK(vt_json_fputs(jf, "caf\xc3\xa9-\xf0\x9f\x98\x80-\xff"));
  rewind(jf);
  char jbuf[64] = {0};
  size_t jn = fread(jbuf, 1, sizeof(jbuf) - 1, jf);
  fclose(jf);
  CHECK(jn == strlen("\"caf\xc3\xa9-\xf0\x9f\x98\x80-\\ufffd\"") &&
        !strcmp(jbuf, "\"caf\xc3\xa9-\xf0\x9f\x98\x80-\\ufffd\""));

  unlink(path);
  char nested[256];
  snprintf(nested, sizeof(nested), "%s/nested", dir);
  rmdir(nested);
  rmdir(dir);
}

static void test_toasts_and_roster(void) {
  vt_toast_queue q = {0};
  uint64_t t0 = UINT64_C(10000000000);
  vt_toasts_push(&q, t0, UINT64_C(2000000000), VT_TOAST_INFO, "first");
  CHECK(q.count == 1 && vt_toast_alpha(&q.items[0], t0) == 255);
  CHECK(vt_toast_alpha(&q.items[0], t0 + UINT64_C(1650000000)) > 0 &&
        vt_toast_alpha(&q.items[0], t0 + UINT64_C(1650000000)) < 255);
  CHECK(vt_toast_alpha(&q.items[0], t0 + UINT64_C(2000000000)) == 0);
  vt_toasts_prune(&q, t0 + UINT64_C(2000000000));
  CHECK(q.count == 0);

  vt_net_roster prev = {.count = 1,
                        .entries = {{.member_id = 1,
                                     .online = true,
                                     .player = true,
                                     .seat = 1,
                                     .nickname = "Joe"}}};
  vt_net_roster next = {
      .count = 2,
      .entries = {{.member_id = 1,
                   .online = true,
                   .player = true,
                   .seat = 0,
                   .nickname = "Joe"},
                  {.member_id = 2,
                   .online = true,
                   .player = true,
                   .seat = 2,
                   .nickname = "Mike"}},
  };
  vt_roster_diff_notify(&q, &prev, &next, t0);
  CHECK(q.count == 2);
  CHECK(!strcmp(q.items[0].text, "Player 1 is now available"));
  CHECK(!strcmp(q.items[1].text, "Mike joined"));

  vt_net_roster after_leave = {
      .count = 1,
      .entries = {{.member_id = 1,
                   .online = true,
                   .player = true,
                   .seat = 0,
                   .nickname = "Joe"}},
  };
  q.count = 0;
  vt_roster_diff_notify(&q, &next, &after_leave, t0);
  CHECK(q.count == 1 && !strcmp(q.items[0].text, "Mike left"));
}

static void test_overlay_and_errors(void) {
  vt_overlay_item items[VT_OVERLAY_MENU_MAX];
  const bool two_seats[VT_MAX_ENDPOINTS] = {true, true, false, false};
  const bool four_seats[VT_MAX_ENDPOINTS] = {true, true, true, true};
  const bool none_occ[VT_MAX_ENDPOINTS] = {false, false, false, false};
  const bool p1_p3_occ[VT_MAX_ENDPOINTS] = {true, false, true, false};
  /* spectator sees no claim/release or controller settings */
  size_t spec_n =
      vt_overlay_build_menu(items, false, false, two_seats, none_occ);
  for (size_t i = 0; i < spec_n; i++) {
    CHECK(items[i].action != VT_OVERLAY_RELEASE_SEAT &&
          items[i].action != VT_OVERLAY_CLAIM_SEAT_1 &&
          items[i].action != VT_OVERLAY_CLAIM_SEAT_2 &&
          items[i].action != VT_OVERLAY_CLAIM_SEAT_3 &&
          items[i].action != VT_OVERLAY_CLAIM_SEAT_4 &&
          items[i].action != VT_OVERLAY_CONTROLLER);
  }
  /* player holding seat sees Release controller */
  size_t play_n =
      vt_overlay_build_menu(items, true, true, two_seats, p1_p3_occ);
  bool saw_release = false;
  for (size_t i = 0; i < play_n; i++) {
    if (items[i].action == VT_OVERLAY_RELEASE_SEAT) {
      saw_release = true;
    }
    CHECK(items[i].action != VT_OVERLAY_CLAIM_SEAT_1);
  }
  CHECK(saw_release);

  /* 4-player menu exposes seats 1..4 with occupied indicators */
  size_t quad_n =
      vt_overlay_build_menu(items, true, false, four_seats, p1_p3_occ);
  bool saw_seat[VT_MAX_ENDPOINTS] = {false};
  for (size_t i = 0; i < quad_n; i++) {
    if (items[i].action >= VT_OVERLAY_CLAIM_SEAT_1 &&
        items[i].action <= VT_OVERLAY_CLAIM_SEAT_4) {
      size_t idx = (size_t)(items[i].action - VT_OVERLAY_CLAIM_SEAT_1);
      saw_seat[idx] = true;
      CHECK((strstr(items[i].label, "occupied") != NULL) == p1_p3_occ[idx]);
    }
  }
  for (size_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
    CHECK(saw_seat[i]);
  }

  char err[160];
  vt_friendly_disconnect_error(true, false, false, false, 0,
                               "authentication failed: authentication failed",
                               NULL, err, sizeof(err));
  CHECK(strstr(err, "Ask for a new one") != NULL);
  vt_friendly_disconnect_error(false, false, false, false, 0,
                               "authentication failed", NULL, err, sizeof(err));
  CHECK(strstr(err, "rejected credentials") != NULL);

  /* rejected invite reports expired/revoked; timeout reports unreachable */
  vt_friendly_disconnect_error(true, false, true, false, 0, NULL, NULL, err,
                               sizeof(err));
  CHECK(strstr(err, "expired") != NULL);
  vt_friendly_disconnect_error(true, false, false, false, 0, "unspecified",
                               NULL, err, sizeof(err));
  CHECK(strstr(err, "Could not reach host") != NULL);
  vt_friendly_disconnect_error(true, false, false, false, 0, "tls verify", NULL,
                               err, sizeof(err));
  CHECK(strstr(err, "tls verify") != NULL);
  vt_friendly_disconnect_error(false, false, true, false, 0, NULL, NULL, err,
                               sizeof(err));
  CHECK(strstr(err, "credentials") != NULL);
  vt_friendly_disconnect_error(true, true, false, false, 0,
                               "membership removed", NULL, err, sizeof(err));
  CHECK(strstr(err, "Removed") != NULL);
  vt_friendly_disconnect_error(true, true, false, true,
                               VT_NET_ERR_MEMBERSHIP_REMOVED, NULL, NULL, err,
                               sizeof(err));
  CHECK(strstr(err, "Removed") != NULL);
  vt_friendly_disconnect_error(true, true, false, true,
                               VT_NET_ERR_MEMBERSHIP_REATTACHED, NULL, NULL,
                               err, sizeof(err));
  CHECK(strstr(err, "another client") != NULL);
  vt_friendly_disconnect_error(true, true, false, true,
                               VT_NET_ERR_HOST_SHUTDOWN, NULL, NULL, err,
                               sizeof(err));
  CHECK(strstr(err, "ended the session") != NULL);

  vt_client_perf perf = {0};
  uint64_t t = UINT64_C(1000000000);
  for (int i = 0; i < 60; i++) {
    vt_client_perf_note_video(&perf, t + (uint64_t)i * 16666667, 2000, 1.5);
  }
  vt_client_perf_tick(&perf, t + UINT64_C(1000000000));
  CHECK(perf.fps >= 55.0 && perf.fps <= 65.0 && perf.bitrate_mbps > 0.5 &&
        perf.decode_ms > 1.0);

  /* open-seat selection across 4 seats */
  vt_net_state state = {0};
  CHECK(vt_find_open_seat(&state) == 0);
  strcpy(state.app_id, "quad-pad");
  state.manifest.endpoint_count = 4;
  for (uint32_t i = 0; i < 4; i++) {
    state.manifest.endpoints[i] = (vt_endpoint){
        .seat = i + 1, .endpoint = i + 1, .device = VT_DEVICE_GAMEPAD};
  }
  CHECK(vt_find_open_seat(&state) == 1);
  state.leases[0] = 100;
  CHECK(vt_find_open_seat(&state) == 2);
  state.leases[1] = 200;
  CHECK(vt_find_open_seat(&state) == 3);
  state.leases[2] = 300;
  CHECK(vt_find_open_seat(&state) == 4);
  state.leases[3] = 400;
  CHECK(vt_find_open_seat(&state) == 0);

  /* multi-endpoint seat (keyboard + pointer on seat 1) */
  vt_net_state desk = {0};
  strcpy(desk.app_id, "keyboard-pointer");
  desk.manifest.endpoint_count = 2;
  desk.manifest.endpoints[0] =
      (vt_endpoint){.seat = 1, .endpoint = 1, .device = VT_DEVICE_KEYBOARD};
  desk.manifest.endpoints[1] =
      (vt_endpoint){.seat = 1, .endpoint = 2, .device = VT_DEVICE_POINTER};
  CHECK(vt_find_open_seat(&desk) == 1);
  desk.leases[0] = 99;
  CHECK(vt_find_open_seat(&desk) == 0);
}

int main(void) {
  test_prefs();
  test_toasts_and_roster();
  test_overlay_and_errors();
  puts("Client preferences, toasts, overlay menu and friendly error tests "
       "passed.");
  return 0;
}
