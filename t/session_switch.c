#include "host/session.h"
#include "ipc/adapter.h"
#include "ipc/codec.h"
#include "platform/platform.h"
#include "test_app.h"
#include "test_catalog.h"

#include <poll.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);          \
      exit(EXIT_FAILURE);                                                      \
    }                                                                          \
  } while (0)

/* observe the old adapter's reset and keep its sink token for late delivery */
static vt_outputs old_outputs;
static bool old_button_held;
static bool reset_held_button;
static bool old_app_closed;
static bool fail_next_step;
static int describe_failure_mode;
static bool bad_describe_closed;

typedef struct {
  vt_outputs outputs;
  uint16_t *pixels;
  bool emitted;
} hires_app;

static int hires_open(const vt_config *config, const vt_outputs *outputs,
                      vt_app **app) {
  (void)config;
  hires_app *h = calloc(1, sizeof(*h));
  if (!h) {
    return -1;
  }
  h->pixels = calloc(1920u * 1080u, sizeof(*h->pixels));
  if (!h->pixels) {
    free(h);
    return -1;
  }
  h->pixels[0] = 0x1234;
  h->pixels[1920u * 1080u - 1] = 0x5678;
  h->outputs = *outputs;
  *app = (vt_app *)h;
  return 0;
}

static int hires_describe(vt_app *app, vt_manifest *manifest) {
  (void)app;
  *manifest = (vt_manifest){
      .width = 1920,
      .height = 1080,
      .ticks_per_second = 60,
  };
  return 0;
}

static bool hires_input(vt_app *app, const vt_input *input) {
  (void)app;
  (void)input;
  return false;
}

static int hires_reset(vt_app *app, uint32_t seat) {
  (void)app;
  (void)seat;
  return 0;
}

static int hires_step(vt_app *app, uint64_t now, uint64_t *wake) {
  hires_app *h = (hires_app *)app;
  if (!h->emitted) {
    vt_video frame = {
        .pixels = h->pixels,
        .width = 1920,
        .height = 1080,
        .pitch_bytes = 1920u * 2u,
        .index = 1,
        .pts_ns = now,
    };
    h->outputs.video(h->outputs.context, h->outputs.generation, &frame);
    h->emitted = true;
  }
  *wake = now + 16000000;
  return 0;
}

static void hires_close(vt_app *app) {
  hires_app *h = (hires_app *)app;
  if (h) {
    free(h->pixels);
    free(h);
  }
}

static const vt_app_ops_v1 hires_ops = {
    .version = VT_APP_VERSION,
    .open = hires_open,
    .describe = hires_describe,
    .input = hires_input,
    .reset_seat = hires_reset,
    .step = hires_step,
    .close = hires_close,
};

static int record_open(const vt_config *config, const vt_outputs *outputs,
                       vt_app **app) {
  old_outputs = *outputs;
  return vt_test_app_ops.open(config, outputs, app);
}

static int record_step(vt_app *app, uint64_t now_ns, uint64_t *next_wake_ns) {
  if (fail_next_step) {
    fail_next_step = false;
    return -1;
  }
  return vt_test_app_ops.step(app, now_ns, next_wake_ns);
}

static vt_outputs headless_outputs;
static vt_wake headless_wake;

static int headless_open(const vt_config *config, const vt_outputs *outputs,
                         vt_app **app) {
  (void)config;
  CHECK(vt_wake_open(&headless_wake));
  headless_outputs = *outputs;
  *app = (vt_app *)&headless_outputs;
  return 0;
}

static int headless_wait_fd(vt_app *app) {
  CHECK(app == (vt_app *)&headless_outputs);
  return headless_wake.read_fd;
}

static int headless_describe(vt_app *app, vt_manifest *manifest) {
  (void)app;
  *manifest = (vt_manifest){0};
  return 0;
}

static bool headless_input(vt_app *app, const vt_input *input) {
  (void)app;
  (void)input;
  return false;
}

static int headless_reset(vt_app *app, uint32_t seat) {
  (void)app;
  (void)seat;
  return 0;
}

static int headless_step(vt_app *app, uint64_t now_ns, uint64_t *next_wake_ns) {
  (void)app;
  (void)now_ns;
  vt_wake_drain(headless_wake.read_fd);
  /* stray video/audio from a media-less app must be ignored by the host */
  uint16_t pixel = 0x1234;
  int16_t pcm[2] = {100, -100};
  vt_video frame = {
      .pixels = &pixel, .width = 1, .height = 1, .pitch_bytes = 2, .index = 0};
  vt_audio block = {.samples = pcm, .frame_count = 1, .first_sample = 0};
  headless_outputs.video(headless_outputs.context, headless_outputs.generation,
                         &frame);
  headless_outputs.audio(headless_outputs.context, headless_outputs.generation,
                         &block);
  *next_wake_ns = UINT64_MAX;
  return 0;
}

static bool emit_close_notice;
static void headless_close(vt_app *app) {
  (void)app;
  vt_wake_close(&headless_wake);
  if (emit_close_notice && headless_outputs.notice)
    headless_outputs.notice(headless_outputs.context,
                            headless_outputs.generation, VT_NOTICE_ERROR,
                            "save failed during close");
}

static const vt_app_ops_v1 headless_ops = {
    .version = VT_APP_VERSION,
    .open = headless_open,
    .describe = headless_describe,
    .input = headless_input,
    .reset_seat = headless_reset,
    .step = headless_step,
    .close = headless_close,
    .wait_fd = headless_wait_fd,
};

static int bad_describe(vt_app *app, vt_manifest *manifest) {
  if (describe_failure_mode == 1) {
    return -1;
  }
  if (vt_test_app_ops.describe(app, manifest) != 0) {
    return -1;
  }
  if (describe_failure_mode == 3) {
    /* camera without video dimensions must be rejected */
    manifest->width = 0;
    manifest->height = 0;
    manifest->camera = true;
    return 0;
  }
  if (describe_failure_mode == 4) {
    /* microphone without audio rate must be rejected */
    manifest->audio_rate = 0;
    manifest->microphone = true;
    return 0;
  }
  /* duplicate endpoint id should be rejected by valid_manifest */
  manifest->endpoints[1].endpoint = manifest->endpoints[0].endpoint;
  return 0;
}

static void bad_describe_close(vt_app *app) {
  bad_describe_closed = true;
  vt_test_app_ops.close(app);
}

static bool record_input(vt_app *app, const vt_input *input) {
  if (input->seat == 1 && input->device == VT_DEVICE_GAMEPAD) {
    old_button_held = input->state.pad_buttons != 0;
  }
  return vt_test_app_ops.input(app, input);
}

static int record_reset(vt_app *app, uint32_t seat) {
  if (seat == 1 && old_button_held) {
    reset_held_button = true;
    old_button_held = false;
  }
  return vt_test_app_ops.reset_seat(app, seat);
}

static void record_close(vt_app *app) {
  CHECK(reset_held_button && !old_button_held);
  old_app_closed = true;
  vt_test_app_ops.close(app);
}

static void submit_late_output(void) {
  static const uint16_t pixels[256 * 224] = {0x07e0};
  const int16_t samples[] = {1234, 1234};
  const vt_video frame = {
      .pixels = pixels,
      .width = 256,
      .height = 224,
      .pitch_bytes = 512,
      .index = 99,
  };
  const vt_audio block = {
      .samples = samples, .frame_count = 1, .first_sample = 99};
  old_outputs.video(old_outputs.context, old_outputs.generation, &frame);
  old_outputs.audio(old_outputs.context, old_outputs.generation, &block);
}

static void check_view(vt_session *session, const char *app_id,
                       uint64_t generation) {
  vt_session_view view = vt_session_status(session);
  CHECK(view.generation == generation);
  if (app_id) {
    CHECK(view.app_id && strcmp(view.app_id, app_id) == 0 && view.manifest);
  } else {
    CHECK(!view.app_id && !view.manifest);
  }
}

int main(void) {
  vt_app_ops_v1 tracked = vt_test_app_ops;
  tracked.open = record_open;
  tracked.input = record_input;
  tracked.reset_seat = record_reset;
  tracked.step = record_step;
  tracked.close = record_close;

  vt_app_ops_v1 broken_describe = vt_test_app_ops;
  broken_describe.describe = bad_describe;
  broken_describe.close = bad_describe_close;

  vt_session_destroy(NULL);

  CHECK(vt_test_catalog_count >= 1);
  vt_catalog_entry catalog[] = {
      vt_test_catalog[0],
      {"keyboard-pointer",
       &vt_test_app_ops,
       {.width = 256,
        .height = 224,
        .config_text = "layout=keyboard-pointer\n"}},
      {"invalid", &vt_test_app_ops, {.width = 0, .height = 224}},
      {"failed-open", &vt_test_app_ops, {.width = 320, .height = 224}},
      {"failed-describe", &broken_describe, {.width = 256, .height = 224}},
      {"headless", &headless_ops, {.width = 0, .height = 0}},
  };
  catalog[0].ops = &tracked;
  vt_session *session =
      vt_session_create(catalog, sizeof(catalog) / sizeof(*catalog));
  CHECK(session);

  const uint64_t player = 1;
  const uint64_t other = 2;
  vt_grant old, fresh, unused;
  uint64_t next, generation;
  vt_input pad = {.seat = 1,
                  .endpoint = 1,
                  .device = VT_DEVICE_GAMEPAD,
                  .sequence = 1,
                  .state.pad_buttons = 1};
  vt_input key = {.seat = 1,
                  .endpoint = 1,
                  .device = VT_DEVICE_KEYBOARD,
                  .sequence = 1,
                  .state.key = {.code = 1, .pressed = true}};

  check_view(session, NULL, 0);
  CHECK(!vt_session_claim(session, player, 1, &unused));
  CHECK(vt_session_select(session, "dual-pad") == VT_SELECT_OK);
  check_view(session, "dual-pad", 1);
  CHECK(vt_session_claim(session, player, 1, &old));
  CHECK(!vt_session_claim(session, other, 1, &unused));
  CHECK(!vt_session_input(session, other, &old, &pad));
  CHECK(!vt_session_input(session, player, &old, &key));
  CHECK(vt_session_input(session, player, &old, &pad));
  CHECK(!vt_session_input(session, player, &old, &pad));
  CHECK(vt_session_step(session, 0, &next) == 0);
  const vt_video *video = vt_session_take_video(session, &generation);
  CHECK(video && generation == 1 && video->pixels[0] == 0x07e0);
  CHECK(video->echoes[0].sequence == 1);
  const vt_audio *audio = vt_session_take_audio(session, &generation);
  CHECK(audio && generation == 1 && audio->first_sample == 0);
  /* two callbacks within one inline tick retain their sample order */
  int16_t paired_pcm[2] = {123, 456};
  vt_audio paired = {
      .samples = paired_pcm, .frame_count = 1, .first_sample = 100};
  old_outputs.audio(old_outputs.context, old_outputs.generation, &paired);
  paired.first_sample++;
  paired_pcm[0] = 789;
  old_outputs.audio(old_outputs.context, old_outputs.generation, &paired);
  CHECK(vt_session_audio_pending(session));
  audio = vt_session_take_audio(session, &generation);
  CHECK(audio && audio->first_sample == 100 && audio->samples[0] == 123);
  audio = vt_session_take_audio(session, &generation);
  CHECK(audio && audio->first_sample == 101 && audio->samples[0] == 789);
  CHECK(!vt_session_audio_pending(session));

  CHECK(vt_session_select(session, "missing") == VT_SELECT_UNKNOWN);
  CHECK(vt_session_select(session, "invalid") == VT_SELECT_INVALID);
  check_view(session, "dual-pad", 1);
  CHECK(old_button_held && !old_app_closed);
  pad.sequence = 2;
  CHECK(vt_session_input(session, player, &old, &pad));
  CHECK(vt_session_step(session, next, &next) == 0);
  /* this tick leaves both streams queued at the switch */

  CHECK(vt_session_select(session, "keyboard-pointer") == VT_SELECT_OK);
  check_view(session, "keyboard-pointer", 2);
  CHECK(reset_held_button && old_app_closed);
  CHECK(!vt_session_take_video(session, &generation));
  CHECK(!vt_session_take_audio(session, &generation));
  CHECK(!vt_session_input(session, player, &old, &key));
  CHECK(!vt_session_release(session, player, &old));
  CHECK(!vt_session_claim(session, player, 2, &unused));

  submit_late_output();
  CHECK(!vt_session_take_video(session, &generation));
  CHECK(!vt_session_take_audio(session, &generation));
  CHECK(vt_session_step(session, next, &next) == 0);
  submit_late_output();
  video = vt_session_take_video(session, &generation);
  CHECK(video && generation == 2 && video->index == 0);
  size_t key_pixel = 32 * video->width + 4;
  CHECK(video->pixels[key_pixel] == 0 && video->echoes[0].sequence == 0);
  audio = vt_session_take_audio(session, &generation);
  CHECK(audio && generation == 2 && audio->first_sample == 0 &&
        audio->frame_count == 800);
  CHECK(audio->samples[0] == 10000 && audio->samples[1] == 10000);

  vt_input ptr = {.seat = 1,
                  .endpoint = 2,
                  .device = VT_DEVICE_POINTER,
                  .sequence = 1,
                  .state.pointer = {.dx = 10, .dy = 20, .buttons = 1}};
  CHECK(vt_session_claim(session, player, 1, &fresh));
  CHECK(fresh.generation == 2);
  CHECK(!vt_session_input(session, player, &old, &key));
  CHECK(vt_session_input(session, player, &fresh, &key));
  CHECK(vt_session_input(session, player, &fresh, &ptr));
  CHECK(vt_session_step(session, next, &next) == 0);
  video = vt_session_take_video(session, &generation);
  CHECK(video && generation == 2 && video->pixels[key_pixel] == 0x07e0);
  CHECK(video->echoes[0].sequence == 1 && video->echoes[1].sequence == 1);

  CHECK(!vt_session_release(session, other, &fresh));
  CHECK(vt_session_release(session, player, &fresh));
  CHECK(vt_session_claim(session, player, 1, &unused));
  CHECK(unused.lease != fresh.lease);
  CHECK(!vt_session_input(session, player, &fresh, &key));
  CHECK(vt_session_step(session, next, &next) == 0);
  video = vt_session_take_video(session, &generation);
  CHECK(video && video->pixels[key_pixel] == 0);
  CHECK(video->echoes[0].sequence == 0 && video->echoes[1].sequence == 0);
  /* fresh lease can restart sequence numbers on both endpoints of seat 1 */
  CHECK(vt_session_input(session, player, &unused, &key));
  CHECK(vt_session_input(session, player, &unused, &ptr));

  /* re-selecting the active app starts a fresh generation and revokes grants */
  CHECK(vt_session_select(session, "keyboard-pointer") == VT_SELECT_OK);
  check_view(session, "keyboard-pointer", 3);
  CHECK(!vt_session_input(session, player, &unused, &key));

  CHECK(vt_session_select(session, "failed-open") == VT_SELECT_FAILED);
  check_view(session, NULL, 4);
  CHECK(!vt_session_take_audio(session, &generation));
  CHECK(!vt_session_claim(session, player, 1, &fresh));
  CHECK(vt_session_step(session, next, &next) == 0 && next == UINT64_MAX);

  /* describe failure and invalid manifest both close the app and stay idle */
  describe_failure_mode = 1;
  bad_describe_closed = false;
  CHECK(vt_session_select(session, "failed-describe") == VT_SELECT_FAILED);
  CHECK(bad_describe_closed);
  check_view(session, NULL, 5);

  describe_failure_mode = 2;
  bad_describe_closed = false;
  CHECK(vt_session_select(session, "failed-describe") == VT_SELECT_FAILED);
  CHECK(bad_describe_closed);
  check_view(session, NULL, 6);

  /* step failure retires the app, resets held seats and allows recovery */
  old_button_held = false;
  reset_held_button = false;
  old_app_closed = false;
  CHECK(vt_session_select(session, "dual-pad") == VT_SELECT_OK);
  check_view(session, "dual-pad", 7);
  CHECK(vt_session_claim(session, player, 1, &fresh));
  pad.sequence = 1;
  CHECK(vt_session_input(session, player, &fresh, &pad));
  CHECK(vt_session_step(session, 0, &next) == 0);
  fail_next_step = true;
  CHECK(vt_session_step(session, next, &next) != 0);
  CHECK(next == UINT64_MAX && reset_held_button && old_app_closed);
  check_view(session, NULL, 8);
  CHECK(!vt_session_take_video(session, &generation));
  CHECK(!vt_session_take_audio(session, &generation));
  CHECK(!vt_session_claim(session, player, 1, &unused));

  CHECK(vt_session_select(session, "keyboard-pointer") == VT_SELECT_OK);
  check_view(session, "keyboard-pointer", 9);
  CHECK(vt_session_wait_fd(session) == -1);

  /* apps without video or audio are valid; stray media output is ignored */
  CHECK(vt_session_select(session, "headless") == VT_SELECT_OK);
  check_view(session, "headless", 10);
  struct pollfd media = {.fd = vt_session_wait_fd(session), .events = POLLIN};
  CHECK(media.fd == headless_wake.read_fd);
  vt_wake_signal(headless_wake.write_fd);
  CHECK(poll(&media, 1, 0) == 1 && (media.revents & POLLIN));
  CHECK(vt_session_step(session, 0, &next) == 0 && next == UINT64_MAX);
  CHECK(poll(&media, 1, 0) == 0);
  CHECK(!vt_session_take_video(session, &generation));
  CHECK(!vt_session_take_audio(session, &generation));

  /* camera without video or microphone without audio is still rejected */
  describe_failure_mode = 3;
  bad_describe_closed = false;
  CHECK(vt_session_select(session, "failed-describe") == VT_SELECT_FAILED);
  CHECK(bad_describe_closed);
  CHECK(vt_session_wait_fd(session) == -1);
  describe_failure_mode = 4;
  bad_describe_closed = false;
  CHECK(vt_session_select(session, "failed-describe") == VT_SELECT_FAILED);
  CHECK(bad_describe_closed);

  vt_session_destroy(session);
  /* an asynchronous startup failure must publish idle, clear busy state
   * and leave the session safe to switch again or destroy in flight */
  vt_wake wake;
  CHECK(vt_wake_open(&wake));
  session = vt_session_create(catalog, sizeof(catalog) / sizeof(*catalog));
  CHECK(session);
  vt_session_use_app_thread(session, wake.write_fd);
  CHECK(vt_session_select_begin(session, "failed-open") == VT_SELECT_PENDING);
  CHECK(vt_session_select_begin(session, "headless") == VT_SELECT_BUSY);
  CHECK(!strcmp(vt_session_selection_status(session).result, "pending"));
  CHECK(!strcmp(vt_session_selection_status(session).app_id, "failed-open"));
  const char *id;
  vt_select_result result;
  struct pollfd fd = {.fd = wake.read_fd, .events = POLLIN};
  while (!vt_session_select_take(session, &id, &result)) {
    CHECK(poll(&fd, 1, 3000) == 1);
    vt_wake_drain(wake.read_fd);
  }
  CHECK(!strcmp(id, "failed-open") && result == VT_SELECT_FAILED);
  vt_selection_status selected = vt_session_selection_status(session);
  CHECK(!strcmp(selected.app_id, "failed-open"));
  CHECK(selected.generation == 1 && !strcmp(selected.result, "failed"));
  CHECK(selected.error[0] && !strchr(selected.error, '/'));
  CHECK(vt_session_unload(session));
  CHECK(!strcmp(vt_session_selection_status(session).result, "none"));
  CHECK(vt_session_select(session, "/private/path") == VT_SELECT_UNKNOWN);
  CHECK(!vt_session_selection_status(session).app_id[0]);
  CHECK(!vt_session_selection_status(session).generation);
  CHECK(!vt_session_status(session).switching);
  check_view(session, NULL, 1);
  CHECK(vt_session_select_begin(session, "headless") == VT_SELECT_PENDING);
  vt_session_destroy(session);
  vt_wake_close(&wake);
  /* closing diagnostics survive unloading and switching to another worker */
  emit_close_notice = true;
  vt_notice_level level;
  char notice[VT_NOTICE_MAX + 1];
  session = vt_session_create(catalog, sizeof(catalog) / sizeof(*catalog));
  CHECK(vt_session_select(session, "headless") == VT_SELECT_OK);
  CHECK(vt_session_unload(session));
  CHECK(vt_session_take_notice(session, &level, notice, sizeof(notice)));
  CHECK(level == VT_NOTICE_ERROR &&
        !strcmp(notice, "[headless] save failed during close"));
  vt_session_destroy(session);

  CHECK(vt_wake_open(&wake));
  session = vt_session_create(catalog, sizeof(catalog) / sizeof(*catalog));
  vt_session_use_app_thread(session, wake.write_fd);
  CHECK(vt_session_select(session, "headless") == VT_SELECT_OK);
  CHECK(vt_session_wait_fd(session) == -1);
  CHECK(vt_session_select_begin(session, "dual-pad") == VT_SELECT_PENDING);
  fd = (struct pollfd){.fd = wake.read_fd, .events = POLLIN};
  while (!vt_session_select_take(session, &id, &result)) {
    CHECK(poll(&fd, 1, 3000) == 1);
    vt_wake_drain(wake.read_fd);
  }
  CHECK(result == VT_SELECT_OK);
  CHECK(vt_session_take_notice(session, &level, notice, sizeof(notice)));
  CHECK(level == VT_NOTICE_ERROR &&
        !strcmp(notice, "[headless] save failed during close"));
  vt_session_destroy(session);
  vt_wake_close(&wake);
  /* selecting an offline helper must not retire the active app or its seat */
  const vt_catalog_entry offline_catalog[] = {
      vt_test_catalog[0],
      {"offline-helper",
       &vt_uds_ops,
       {.helper_path = "/nonexistent/vultitap-offline-helper"}},
  };
  session = vt_session_create(offline_catalog, 2);
  CHECK(vt_session_select(session, "dual-pad") == VT_SELECT_OK);
  vt_grant held = {0};
  CHECK(vt_session_claim(session, 99, 1, &held));
  uint64_t gen_before = vt_session_status(session).generation;
  CHECK(vt_session_select(session, "offline-helper") == VT_SELECT_INVALID);
  CHECK(!strcmp(vt_session_selection_status(session).app_id, "offline-helper"));
  CHECK(!strcmp(vt_session_selection_status(session).result, "invalid"));
  CHECK(vt_session_status(session).app_id &&
        !strcmp(vt_session_status(session).app_id, "dual-pad") &&
        vt_session_status(session).generation == gen_before &&
        vt_session_status(session).leases[0] == held.lease);
  /* selection error strings are owned by the session, not caller stack */
  char temp_err[64];
  snprintf(temp_err, sizeof(temp_err), "temporary artifact error");
  vt_session_selection_rejected(session, "offline-helper", VT_SELECT_INVALID,
                                temp_err);
  memset(temp_err, 'X', sizeof(temp_err) - 1);
  CHECK(!strcmp(vt_session_selection_status(session).error,
                "temporary artifact error"));
  /* advertised raw wire max fits inside 1 MiB FEC object with framing, while
   * decoded picture limits and dynamic buffers scale up to 4K UHD */
  CHECK(1024u * 512u > VT_VIDEO_PIXELS);
  CHECK(1024u * 511u <= VT_VIDEO_PIXELS);
  CHECK(3840u * 2160u <= VT_VIDEO_MAX_PIXELS);
  vt_session_destroy(session);

  /* verify dynamic host pixel buffers deliver 1080p frames cleanly */
  const vt_catalog_entry hires_catalog[] = {
      {.id = "hd-1080p",
       .ops = &hires_ops,
       .config = {.width = 1920, .height = 1080}}};
  vt_session *hd = vt_session_create(hires_catalog, 1);
  CHECK(hd != NULL);
  CHECK(vt_session_select(hd, "hd-1080p") == VT_SELECT_OK);
  uint64_t hd_wake = 0;
  CHECK(vt_session_step(hd, 1000, &hd_wake) == 0);
  uint64_t hd_gen = 0;
  const vt_video *hd_frame = vt_session_take_video(hd, &hd_gen);
  CHECK(hd_frame != NULL);
  CHECK(hd_frame->width == 1920 && hd_frame->height == 1080);
  CHECK(hd_frame->pixels[0] == 0x1234 &&
        hd_frame->pixels[1920u * 1080u - 1] == 0x5678);
  vt_session_destroy(hd);

  /* verify IPC manifest encoded_video flag and VT_IPC_VIDEO_H264 round-trip */
  vt_manifest enc_in = {
      .width = 1920,
      .height = 1080,
      .ticks_per_second = 60,
      .audio_rate = 48000,
      .native_video_fps = 60,
      .reconfigure = true,
      .encoded_video = true,
  };
  snprintf(enc_in.profile, sizeof(enc_in.profile), "av-v1");
  uint8_t mbuf[VT_IPC_MANIFEST_MAX];
  size_t mlen = vt_ipc_encode_manifest(mbuf, sizeof(mbuf), &enc_in, false);
  CHECK(mlen > 0);
  vt_manifest enc_out = {0};
  CHECK(vt_ipc_decode_manifest(mbuf, mlen, &enc_out, NULL));
  CHECK(enc_out.width == 1920 && enc_out.height == 1080 &&
        enc_out.encoded_video && enc_out.reconfigure);

  static const uint8_t fake_au[] = {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x99};
  vt_video h264_in = {
      .width = 1920,
      .height = 1080,
      .index = 42,
      .pts_ns = 123456789,
      .format = VT_PIXFMT_H264,
      .encoded = fake_au,
      .encoded_size = sizeof(fake_au),
      .keyframe = true,
  };
  uint8_t vbuf[256];
  vt_ipc_tx vtx = {.bytes = vbuf, .capacity = sizeof(vbuf)};
  CHECK(vt_ipc_encode_video(&vtx, 7, 0, &h264_in));
  vt_ipc_rx vrx = {
      .header = {.kind = (vt_ipc_kind)vt_get16(vbuf + 6),
                 .length = vt_get32(vbuf),
                 .generation = vt_get64(vbuf + 8),
                 .request = vt_get64(vbuf + 16)},
      .payload = vbuf + VT_IPC_HEADER,
  };
  CHECK(vrx.header.kind == VT_IPC_VIDEO_H264);
  vt_video h264_out = {0};
  CHECK(vt_ipc_decode_video_h264(&vrx, &enc_out, &h264_out));
  CHECK(h264_out.format == VT_PIXFMT_H264 && h264_out.keyframe &&
        h264_out.index == 42 && h264_out.pts_ns == 123456789 &&
        h264_out.encoded_size == sizeof(fake_au) &&
        memcmp(h264_out.encoded, fake_au, sizeof(fake_au)) == 0);

  /* verify manifest video_shm capability bit and VT_IPC_VIDEO_SHM / YUV */
  vt_manifest yuv_m = {
      .width = 16,
      .height = 16,
      .ticks_per_second = 60,
      .audio_rate = 48000,
      .endpoint_count = 1,
      .endpoints = {{1, 1, VT_DEVICE_GAMEPAD}},
  };
  size_t shm_mlen = vt_ipc_encode_manifest(mbuf, sizeof(mbuf), &yuv_m, true);
  CHECK(shm_mlen > 0);
  vt_manifest shm_out = {0};
  bool has_shm = false;
  CHECK(vt_ipc_decode_manifest(mbuf, shm_mlen, &shm_out, &has_shm));
  CHECK(has_shm && shm_out.width == 16 && shm_out.height == 16);

  uint8_t y_plane[16 * 16];
  uint8_t u_plane[8 * 8];
  uint8_t v_plane[8 * 8];
  memset(y_plane, 0x77, sizeof(y_plane));
  memset(u_plane, 0x55, sizeof(u_plane));
  memset(v_plane, 0xaa, sizeof(v_plane));
  vt_video yuv_in = {
      .width = 16,
      .height = 16,
      .index = 9,
      .pts_ns = 987654,
      .echo_count = 1,
      .echoes = {{1, 77}},
      .format = VT_PIXFMT_YUV420P,
      .planes = {y_plane, u_plane, v_plane},
      .plane_pitch = {16, 8, 8},
  };
  uint8_t shm_buf[128];
  vt_ipc_tx stx = {.bytes = shm_buf, .capacity = sizeof(shm_buf)};
  CHECK(vt_ipc_encode_video_shm(&stx, 5, 2, &yuv_in));
  vt_ipc_rx srx = {
      .header = {.kind = (vt_ipc_kind)vt_get16(shm_buf + 6),
                 .length = vt_get32(shm_buf),
                 .generation = vt_get64(shm_buf + 8),
                 .request = vt_get64(shm_buf + 16)},
      .payload = shm_buf + VT_IPC_HEADER,
  };
  uint32_t out_slot = 99;
  vt_video shm_vid = {0};
  CHECK(vt_ipc_decode_video_shm(&srx, &yuv_m, VT_IPC_SHM_SLOTS, &out_slot,
                                &shm_vid));
  CHECK(out_slot == 2 && shm_vid.format == VT_PIXFMT_YUV420P &&
        shm_vid.index == 9 && shm_vid.echoes[0].sequence == 77);
  srx.header.length--;
  CHECK(!vt_ipc_decode_video_shm(&srx, &yuv_m, VT_IPC_SHM_SLOTS, &out_slot,
                                 &shm_vid));
  srx.header.length++;
  CHECK(!vt_ipc_decode_video_shm(&srx, &yuv_m, 2, &out_slot, &shm_vid));

  uint8_t yuv_wire[1024];
  vt_ipc_tx ytx = {.bytes = yuv_wire, .capacity = sizeof(yuv_wire)};
  CHECK(vt_ipc_encode_video(&ytx, 5, 0, &yuv_in));
  vt_ipc_rx yrx = {
      .header = {.kind = (vt_ipc_kind)vt_get16(yuv_wire + 6),
                 .length = vt_get32(yuv_wire),
                 .generation = vt_get64(yuv_wire + 8),
                 .request = vt_get64(yuv_wire + 16)},
      .payload = yuv_wire + VT_IPC_HEADER,
  };
  uint8_t yuv_dec[16 * 16 + 2 * 8 * 8];
  vt_video yuv_out = {0};
  CHECK(vt_ipc_decode_video_yuv(&yrx, &yuv_m, yuv_dec, sizeof(yuv_dec),
                                &yuv_out));
  CHECK(yuv_out.format == VT_PIXFMT_YUV420P && yuv_out.planes[0][0] == 0x77 &&
        yuv_out.planes[1][0] == 0x55 && yuv_out.planes[2][0] == 0xaa &&
        yuv_out.echoes[0].sequence == 77);
  CHECK(!vt_ipc_decode_video_yuv(&yrx, &yuv_m, yuv_dec, sizeof(yuv_dec) - 1,
                                 &yuv_out));
  vt_manifest wrong_endpoint = yuv_m;
  wrong_endpoint.endpoints[0].endpoint++;
  CHECK(!vt_ipc_decode_video_yuv(&yrx, &wrong_endpoint, yuv_dec,
                                 sizeof(yuv_dec), &yuv_out));
  CHECK(!vt_ipc_decode_video_shm(&srx, &wrong_endpoint, VT_IPC_SHM_SLOTS,
                                 &out_slot, &shm_vid));

  /* verify HEVC manifest cap bit and VT_IPC_VIDEO_HEVC multi-slice round-trip
   */
  vt_manifest hevc_in = {
      .width = 3840,
      .height = 2160,
      .ticks_per_second = 60,
      .audio_rate = 48000,
      .native_video_fps = 60,
      .reconfigure = true,
      .encoded_video = true,
      .encoded_format = VT_PIXFMT_HEVC,
  };
  size_t hmlen = vt_ipc_encode_manifest(mbuf, sizeof(mbuf), &hevc_in, false);
  CHECK(hmlen > 0);
  vt_manifest hevc_out = {0};
  CHECK(vt_ipc_decode_manifest(mbuf, hmlen, &hevc_out, NULL));
  CHECK(hevc_out.width == 3840 && hevc_out.height == 2160 &&
        hevc_out.encoded_video && hevc_out.encoded_format == VT_PIXFMT_HEVC);

  static const uint8_t fake_hevc[] = {0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xaf};
  vt_video hevc_vid_in = {
      .width = 3840,
      .height = 2160,
      .index = 7,
      .pts_ns = 33333333,
      .format = VT_PIXFMT_HEVC,
      .encoded = fake_hevc,
      .encoded_size = sizeof(fake_hevc),
      .keyframe = true,
      .slice_more = true,
  };
  vt_ipc_tx htx = {.bytes = vbuf, .capacity = sizeof(vbuf)};
  CHECK(vt_ipc_encode_video(&htx, 9, 0, &hevc_vid_in));
  vt_ipc_rx hrx = {
      .header = {.kind = (vt_ipc_kind)vt_get16(vbuf + 6),
                 .length = vt_get32(vbuf),
                 .generation = vt_get64(vbuf + 8),
                 .request = vt_get64(vbuf + 16)},
      .payload = vbuf + VT_IPC_HEADER,
  };
  CHECK(hrx.header.kind == VT_IPC_VIDEO_HEVC);
  vt_video hevc_vid_out = {0};
  CHECK(vt_ipc_decode_video_h264(&hrx, &hevc_out, &hevc_vid_out));
  CHECK(hevc_vid_out.format == VT_PIXFMT_HEVC && hevc_vid_out.keyframe &&
        hevc_vid_out.slice_more &&
        hevc_vid_out.encoded_size == sizeof(fake_hevc) &&
        memcmp(hevc_vid_out.encoded, fake_hevc, sizeof(fake_hevc)) == 0);

  /* mid-session resolution change: decode resized frame against smaller
   * manifest */
  vt_manifest small_m = {.width = 320, .height = 240, .ticks_per_second = 60};
  vt_video resized_hevc = hevc_vid_in;
  resized_hevc.width = 1920;
  resized_hevc.height = 1080;
  vt_ipc_tx rtx = {.bytes = vbuf, .capacity = sizeof(vbuf)};
  CHECK(vt_ipc_encode_video(&rtx, 9, 0, &resized_hevc));
  vt_ipc_rx rrx = {
      .header = {.kind = (vt_ipc_kind)vt_get16(vbuf + 6),
                 .length = vt_get32(vbuf),
                 .generation = vt_get64(vbuf + 8),
                 .request = vt_get64(vbuf + 16)},
      .payload = vbuf + VT_IPC_HEADER,
  };
  vt_video resized_out = {0};
  CHECK(vt_ipc_decode_video_h264(&rrx, &small_m, &resized_out));
  CHECK(resized_out.width == 1920 && resized_out.height == 1080);

  puts("Native session switch passed with held input, stale output and failed "
       "startup.");
  return EXIT_SUCCESS;
}
