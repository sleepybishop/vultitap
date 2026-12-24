#define _POSIX_C_SOURCE 200809L

#include "client/prefs.h"
#include "client/ui_state.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
  /* spectator sees no claim/release or controller settings */
  size_t spec_n =
      vt_overlay_build_menu(items, false, false, true, true, false, false);
  for (size_t i = 0; i < spec_n; i++) {
    CHECK(items[i].action != VT_OVERLAY_RELEASE_SEAT &&
          items[i].action != VT_OVERLAY_CLAIM_SEAT_1 &&
          items[i].action != VT_OVERLAY_CLAIM_SEAT_2 &&
          items[i].action != VT_OVERLAY_CONTROLLER);
  }
  /* player holding seat sees Release controller */
  size_t play_n =
      vt_overlay_build_menu(items, true, true, true, true, true, false);
  bool saw_release = false;
  for (size_t i = 0; i < play_n; i++) {
    if (items[i].action == VT_OVERLAY_RELEASE_SEAT) {
      saw_release = true;
    }
    CHECK(items[i].action != VT_OVERLAY_CLAIM_SEAT_1);
  }
  CHECK(saw_release);

  char err[160];
  vt_friendly_disconnect_error(true, false, false, 0, NULL, NULL, err,
                               sizeof(err));
  CHECK(strstr(err, "expired") != NULL);
  vt_friendly_disconnect_error(true, true, false, 0, "membership removed", NULL,
                               err, sizeof(err));
  CHECK(strstr(err, "Removed") != NULL);
  vt_friendly_disconnect_error(true, true, true, VT_NET_ERR_MEMBERSHIP_REMOVED,
                               NULL, NULL, err, sizeof(err));
  CHECK(strstr(err, "Removed") != NULL);
  vt_friendly_disconnect_error(true, true, true,
                               VT_NET_ERR_MEMBERSHIP_REATTACHED, NULL, NULL,
                               err, sizeof(err));
  CHECK(strstr(err, "another client") != NULL);
  vt_friendly_disconnect_error(true, true, true, VT_NET_ERR_HOST_SHUTDOWN, NULL,
                               NULL, err, sizeof(err));
  CHECK(strstr(err, "ended the session") != NULL);

  vt_client_perf perf = {0};
  uint64_t t = UINT64_C(1000000000);
  for (int i = 0; i < 60; i++) {
    vt_client_perf_note_video(&perf, t + (uint64_t)i * 16666667, 2000, 1.5);
  }
  vt_client_perf_tick(&perf, t + UINT64_C(1000000000));
  CHECK(perf.fps >= 55.0 && perf.fps <= 65.0 && perf.bitrate_mbps > 0.5 &&
        perf.decode_ms > 1.0);

  /* open-seat selection */
  vt_net_state state = {0};
  CHECK(vt_find_open_seat(&state) == 0);
  strcpy(state.app_id, "dual-pad");
  state.manifest.endpoint_count = 2;
  state.manifest.endpoints[0] =
      (vt_endpoint){.seat = 1, .endpoint = 1, .device = VT_DEVICE_GAMEPAD};
  state.manifest.endpoints[1] =
      (vt_endpoint){.seat = 2, .endpoint = 2, .device = VT_DEVICE_GAMEPAD};
  CHECK(vt_find_open_seat(&state) == 1);
  state.leases[0] = 100;
  CHECK(vt_find_open_seat(&state) == 2);
  state.leases[1] = 200;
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
