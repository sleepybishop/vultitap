/* exercise viewer callbacks without opening SDL or a network */
#define main viewer_program_main
#define vt_client_export_return stub_vt_client_export_return
#define vt_client_can_present stub_vt_client_can_present
#include "../src/client/main.c"
#undef main
#undef vt_client_export_return
#undef vt_client_can_present
#include <assert.h>

static vt_return_record exported;
static bool stub_present;

bool stub_vt_client_can_present(const vt_client_runtime *rt) {
  (void)rt;
  return stub_present;
}

bool stub_vt_client_export_return(const vt_client_runtime *rt,
                                  vt_return_record *rec) {
  (void)rt;
  *rec = exported;
  return true;
}

static void check_saved(const char *path, const vt_return_record *expected) {
  vt_return_record rec;
  assert(vt_return_record_load(path, &rec));
  assert(rec.port == expected->port && !strcmp(rec.address, expected->address));
  assert(!strcmp(rec.tls_name, expected->tls_name));
  assert(rec.trust_size == expected->trust_size &&
         !memcmp(rec.trust, expected->trust, rec.trust_size));
  assert(!strcmp(rec.app_id, expected->app_id));
  assert(!strcmp(rec.app_profile, expected->app_profile));
  assert(!memcmp(rec.credential, expected->credential, sizeof(rec.credential)));
  vt_return_record_cleanse(&rec);
}

int main(void) {
  char dir[] = "/tmp/vt-remember-XXXXXX";
  assert(mkdtemp(dir));
  char path[128];
  snprintf(path, sizeof(path), "%s/return.vtr", dir);
  exported.participant = 1;
  exported.credential[0] = 1;
  exported.trust_size = 2;
  vt_client_runtime rt = {.have_welcome = true, .have_state = true};
  client viewer = {.rt = &rt, .remember_path = path};
  snprintf(exported.address, sizeof(exported.address), "127.0.0.1");
  exported.port = 1234;
  snprintf(exported.tls_name, sizeof(exported.tls_name), "first.local");
  snprintf(exported.app_id, sizeof(exported.app_id), "same-app");
  snprintf(exported.app_profile, sizeof(exported.app_profile), "same-profile");
  on_rt_connected(&viewer, false);
  maybe_save_return(&viewer, false);
  check_saved(path, &exported);
  strcpy(exported.app_id, "second-app");
  maybe_save_return(&viewer, false);
  check_saved(path, &exported);
  /* forget-return removes a record during the live session */
  assert(vt_return_record_remove(path));
  maybe_save_return(&viewer, false);
  on_rt_connected(&viewer, true);
  maybe_save_return(&viewer, false);
  assert(access(path, F_OK) < 0 && errno == ENOENT);
  strcpy(exported.app_id, "third-app");
  maybe_save_return(&viewer, false);
  strcpy(exported.app_profile, "third-profile");
  maybe_save_return(&viewer, true);
  assert(access(path, F_OK) < 0 && errno == ENOENT);
  /* a different host with identical app/profile needs its own record */
  exported.port++;
  maybe_save_return(&viewer, false);
  check_saved(path, &exported);
  snprintf(exported.address, sizeof(exported.address), "127.0.0.2");
  maybe_save_return(&viewer, false);
  check_saved(path, &exported);
  snprintf(exported.tls_name, sizeof(exported.tls_name), "second.local");
  maybe_save_return(&viewer, false);
  check_saved(path, &exported);
  exported.trust_size = 1;
  exported.trust[0] = 7;
  maybe_save_return(&viewer, false);
  check_saved(path, &exported);
  exported.trust[0] = 8;
  maybe_save_return(&viewer, false);
  check_saved(path, &exported);
  /* a concurrent explicit save supersedes the old viewer */
  vt_return_record other = exported;
  other.credential[0]++;
  assert(vt_return_record_save(path, &other));
  strcpy(exported.app_id, "fourth-app");
  maybe_save_return(&viewer, false);
  check_saved(path, &other);
  /* stale rejection cleanup must not erase the newer membership */
  bool removed = true;
  assert(vt_return_record_remove_if_match(path, &exported, &removed) &&
         !removed);
  check_saved(path, &other);
  assert(vt_return_record_remove_if_match(path, &other, &removed) && removed);
  assert(access(path, F_OK) < 0 && errno == ENOENT);
  on_rt_connected(&viewer, false);
  maybe_save_return(&viewer, false);
  check_saved(path, &exported);
  /* observer sampling re-anchors when PTS rewinds (e.g. checkpoint restore) */
  uint16_t px[4] = {0};
  vt_video f1 = {.width = 2,
                 .height = 2,
                 .pitch_bytes = 4,
                 .format = VT_PIXFMT_RGB565,
                 .pixels = px,
                 .index = 1,
                 .pts_ns = UINT64_C(5000000000)};
  viewer.sample_interval = UINT64_C(1000000000);
  viewer.next_sample = 0;
  viewer.has_sample_pts = false;
  assert(sample_frame(&viewer, &f1));
  assert(viewer.next_sample == UINT64_C(6000000000));
  vt_video f_rewind = f1;
  f_rewind.index = 2;
  f_rewind.pts_ns = UINT64_C(1000000000);
  viewer.observe_limit = 0;
  viewer.frame_count = 0;
  assert(observe_frame(&viewer, &f_rewind, 2));
  assert(viewer.frame_count == 1 && viewer.next_sample == UINT64_C(2000000000));

  /* owned placeholder tokens never erase pre-existing empty files or a
   * subsequent launch's reservation */
  char empty_path[128], ph_path[128];
  snprintf(empty_path, sizeof(empty_path), "%s/user-empty.vtr", dir);
  snprintf(ph_path, sizeof(ph_path), "%s/reserved.vtr", dir);
  int efd = open(empty_path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  assert(efd >= 0 && close(efd) == 0);
  uint8_t tok_a[VT_RETURN_PLACEHOLDER_SIZE] = {0};
  uint8_t tok_b[VT_RETURN_PLACEHOLDER_SIZE] = {0};
  assert(!vt_return_record_read_placeholder(empty_path, tok_a));
  assert(vt_return_record_create_placeholder(ph_path, tok_a));
  assert(!vt_return_record_create_placeholder(ph_path, tok_b) &&
         errno == EEXIST);
  assert(vt_return_record_read_placeholder(ph_path, tok_b) &&
         memcmp(tok_a, tok_b, sizeof(tok_a)) == 0);
  vt_return_record_release_placeholder(empty_path, tok_a);
  assert(access(empty_path, F_OK) == 0);
  /* release tok_a, re-reserve with tok_b, verify stale tok_a cannot delete */
  vt_return_record_release_placeholder(ph_path, tok_a);
  assert(access(ph_path, F_OK) < 0 && errno == ENOENT);
  assert(vt_return_record_create_placeholder(ph_path, tok_b));
  vt_return_record_release_placeholder(ph_path, tok_a);
  assert(access(ph_path, F_OK) == 0);
  vt_return_record_release_placeholder(ph_path, tok_b);
  assert(access(ph_path, F_OK) < 0 && errno == ENOENT);
  assert(unlink(empty_path) == 0);

  /* --observe must not emit false gap events on healthy multi-slice video */
  char obs_path[128];
  snprintf(obs_path, sizeof(obs_path), "%s/observe.log", dir);
  int saved_out = dup(STDOUT_FILENO);
  assert(saved_out >= 0);
  FILE *cap = freopen(obs_path, "w", stdout);
  assert(cap != NULL);
  rt.observe = true;
  rt.have_video = true;
  rt.video_index = 1;
  rt.video_record_sequence = 2;   /* 2-slice frame 1 ended at wire seq 2 */
  rt.video_delivery_sequence = 1; /* assembled picture 1 */
  viewer.sample_interval = 0;
  viewer.next_sample = 0;
  viewer.has_sample_pts = false;
  vt_client_video_timing t_ok = {
      .frame = 2, .sequence = 4, .delivery_sequence = 2};
  assert(on_rt_video_frame(&viewer, &f_rewind, &t_ok));
  rt.video_index = 2;
  rt.video_record_sequence = 4;
  rt.video_delivery_sequence = 2;
  vt_client_video_timing t_gap = {
      .frame = 4, .sequence = 8, .delivery_sequence = 4};
  assert(on_rt_video_frame(&viewer, &f_rewind, &t_gap));
  fflush(stdout);
  assert(dup2(saved_out, STDOUT_FILENO) >= 0);
  close(saved_out);
  FILE *rf = fopen(obs_path, "r");
  assert(rf != NULL);
  char logbuf[2048] = {0};
  size_t rlen = fread(logbuf, 1, sizeof(logbuf) - 1, rf);
  fclose(rf);
  assert(rlen > 0);
  assert(strstr(logbuf, "\"after\":1") == NULL);
  assert(strstr(logbuf, "\"event\":\"gap\"") != NULL &&
         strstr(logbuf, "\"after\":2") != NULL);
  assert(unlink(obs_path) == 0);

  /* --playout-ms with windowed --intent routes frames through av_sync */
  rt.observe = false;
  rt.state.generation = 1;
  viewer.discover = true;
  viewer.discovery_count = 0;
  viewer.discovery_limit = 0;
  viewer.av_sync = vt_av_sync_create(60);
  assert(viewer.av_sync != NULL);
  vt_stream_offer voffer = {.name = "video/main",
                            .stream = "video/main",
                            .codec = "rgb565",
                            .type = QLINQ_CONTENT_VIDEO,
                            .width = 2,
                            .height = 2,
                            .binding = 7};
  assert(on_rt_stream_video(&viewer, &voffer, &f1, 1));
  assert(vt_av_sync_get_stats(viewer.av_sync).queue_depth == 1);
  assert(viewer.discovery_count == 0);
  vt_av_sync_destroy(viewer.av_sync);
  viewer.av_sync = NULL;

  /* suspended held desktop seat while menu is open must still offer leave seat,
   * whereas waiting for an occupied seat must still list free seats */
  vt_client_runtime *rt2 = vt_client_create(NULL);
  assert(rt2);
  rt2->have_state = true;
  rt2->can_play = true;
  snprintf(rt2->state.app_id, sizeof(rt2->state.app_id), "desktop");
  rt2->state.manifest.width = 640;
  rt2->state.manifest.height = 360;
  rt2->state.manifest.endpoint_count = 4;
  rt2->state.manifest.endpoints[0] = (vt_endpoint){1, 1, VT_DEVICE_KEYBOARD};
  rt2->state.manifest.endpoints[1] = (vt_endpoint){1, 2, VT_DEVICE_POINTER};
  rt2->state.manifest.endpoints[2] = (vt_endpoint){2, 3, VT_DEVICE_KEYBOARD};
  rt2->state.manifest.endpoints[3] = (vt_endpoint){2, 4, VT_DEVICE_POINTER};
  rt2->state.leases[0] = 42;
  rt2->state.leases[1] = 42;
  rt2->seat = 1;
  rt2->grant = (vt_grant){.seat = 1, .lease = 42};
  vt_client_set_paused(rt2, true);
  assert(rt2->seat_suspended);
  rt2->grant.lease = 0; /* host acknowledged the pause release */
  client menu_viewer = {.rt = rt2};
  stub_present = true;
  vt_overlay_item items[VT_OVERLAY_MENU_MAX];
  size_t item_count = 0;
  assert(build_current_menu(&menu_viewer, items, &item_count));
  bool found_leave_seat = false;
  for (size_t i = 0; i < item_count; i++) {
    if (items[i].action == VT_OVERLAY_RELEASE_SEAT) {
      found_leave_seat = true;
      assert(!strcmp(items[i].label, "Leave seat"));
    }
  }
  assert(found_leave_seat);

  /* waiting for occupied seat 1 while seat 2 is free must keep seat 2 visible
   */
  vt_client_set_paused(rt2, false);
  assert(!rt2->seat_suspended);
  rt2->grant = (vt_grant){0};
  rt2->seat = 1;
  rt2->state.leases[0] = 99;
  rt2->state.leases[1] = 99;
  rt2->state.leases[2] = 0;
  rt2->state.leases[3] = 0;
  vt_client_set_paused(rt2, true);
  assert(!rt2->seat_suspended);
  item_count = 0;
  assert(build_current_menu(&menu_viewer, items, &item_count));
  found_leave_seat = false;
  bool found_join_seat_2 = false;
  for (size_t i = 0; i < item_count; i++) {
    if (items[i].action == VT_OVERLAY_RELEASE_SEAT) {
      found_leave_seat = true;
    }
    if (items[i].action == VT_OVERLAY_CLAIM_SEAT_2) {
      found_join_seat_2 = true;
      assert(!strcmp(items[i].label, "Join Seat 2"));
    }
  }
  assert(!found_leave_seat && found_join_seat_2);

  /* opening the menu while switching from held seat 1 to seat 2 must not mark
   * seat 2 as suspended */
  vt_client_set_paused(rt2, false);
  rt2->seat = 1;
  rt2->grant = (vt_grant){.seat = 1, .lease = 42};
  rt2->state.leases[0] = 42;
  rt2->state.leases[1] = 42;
  rt2->state.leases[2] = 0;
  rt2->state.leases[3] = 0;
  vt_client_request_seat(rt2, 2);
  assert(rt2->seat == 2 && rt2->grant.seat == 1 && rt2->grant.lease == 42);
  vt_client_set_paused(rt2, true);
  assert(!rt2->seat_suspended);
  rt2->grant = (vt_grant){0};
  item_count = 0;
  assert(build_current_menu(&menu_viewer, items, &item_count));
  found_leave_seat = false;
  found_join_seat_2 = false;
  for (size_t i = 0; i < item_count; i++) {
    if (items[i].action == VT_OVERLAY_RELEASE_SEAT) {
      found_leave_seat = true;
    }
    if (items[i].action == VT_OVERLAY_CLAIM_SEAT_2) {
      found_join_seat_2 = true;
    }
  }
  assert(!found_leave_seat && found_join_seat_2);

  /* keyboard grab overrides an inherited env hint and restores on disconnect */
  assert(setenv(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED, "1", 1) == 0);
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
  assert(SDL_Init(SDL_INIT_VIDEO));
  SDL_Window *win = SDL_CreateWindow("grab-test", 64, 64, 0);
  assert(win != NULL);
  menu_viewer.window = win;
  const char *h = SDL_GetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED);
  assert(h && !strcmp(h, "1"));
  set_keyboard_grab(&menu_viewer, true);
  assert(menu_viewer.keyboard_grabbed);
  h = SDL_GetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED);
  assert(h && !strcmp(h, "0"));
  disconnect_session(&menu_viewer);
  assert(!menu_viewer.keyboard_grabbed);
  assert(!SDL_GetWindowKeyboardGrab(win));
  h = SDL_GetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED);
  assert(h && !strcmp(h, "1"));
  SDL_DestroyWindow(win);
  SDL_Quit();

  /* programmatic normal-priority hint and unset hint without inherited env */
  assert(unsetenv(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED) == 0);
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
  assert(SDL_Init(SDL_INIT_VIDEO));
  win = SDL_CreateWindow("grab-test", 64, 64, 0);
  assert(win != NULL);
  menu_viewer.window = win;
  SDL_SetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED, "1");
  set_keyboard_grab(&menu_viewer, true);
  h = SDL_GetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED);
  assert(h && !strcmp(h, "0"));
  set_keyboard_grab(&menu_viewer, false);
  h = SDL_GetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED);
  assert(h && !strcmp(h, "1"));

  /* also verify hint is cleared when it was originally unset */
  SDL_ResetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED);
  set_keyboard_grab(&menu_viewer, true);
  h = SDL_GetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED);
  assert(h && !strcmp(h, "0"));
  set_keyboard_grab(&menu_viewer, false);
  assert(SDL_GetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED) == NULL);
  SDL_DestroyWindow(win);
  SDL_Quit();
  vt_client_destroy(rt2);

  assert(vt_return_record_remove(path));
  assert(rmdir(dir) == 0);
  return 0;
}
