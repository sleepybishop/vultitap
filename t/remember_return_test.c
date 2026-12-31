/* exercise viewer callbacks without opening SDL or a network */
#define main viewer_program_main
#define vt_client_export_return stub_vt_client_export_return
#include "../src/client/main.c"
#undef main
#undef vt_client_export_return
#include <assert.h>

static vt_return_record exported;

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

  assert(vt_return_record_remove(path));
  assert(rmdir(dir) == 0);
  return 0;
}
