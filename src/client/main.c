#define _GNU_SOURCE

#include "client/pad_latch.h"
#include "client/prefs.h"
#include "client/ui_state.h"
#include "fabric/frame_worker.h"
#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "ipc/codec.h"
#include "media/codecs.h"

#include <SDL3/SDL.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

enum {
  INPUT_QUEUE = 64,
  AUDIO_QUEUE_MS = 100,
  PROTECTED_AUDIO_QUEUE = 16,
  PROTECTED_AUDIO_START_MS = 80,
  PROTECTED_AUDIO_WAIT_MS = 30,
  PROTECTED_AUDIO_MAX_QUEUE_MS = 160,
  PROTECTED_AUDIO_LOW_MS = 45,
  PROTECTED_AUDIO_HIGH_MS = 75,
  PREDICTIVE_QUEUE = 8,
  UI_CANVAS_W = 768,
  UI_CANVAS_H = 672,
};

typedef enum {
  OVERLAY_NONE = 0,
  OVERLAY_MAIN,
  OVERLAY_PARTICIPANTS,
  OVERLAY_CONTROLLER,
  OVERLAY_AV,
  OVERLAY_STATS,
} overlay_screen;

typedef struct {
  uint64_t first_sample, received_at;
  size_t length;
  uint8_t bytes[VT_IPC_HEADER + 8 + VT_OPUS_PACKET_MAX];
} pending_audio;

typedef struct {
  vt_net_state state;
  vt_video_codec codec_mode;
  uint64_t epoch, sequence, arrival_ns;
  size_t length;
  uint8_t bytes[VT_IPC_HEADER + VT_NET_VIDEO_PAYLOAD_MAX];
} video_record;

typedef struct {
  vt_net_state state;
  vt_video_codec codec_mode;
  uint64_t epoch, sequence, arrival_ns;
  size_t length;
  uint8_t *bytes;
} queued_predictive;

typedef struct {
  uint64_t frame, sequence, arrival_ns, decode_start_ns, decode_end_ns;
  size_t payload_bytes;
  vt_video_codec codec_mode;
  bool keyframe;
} video_timing;

typedef struct {
  uint64_t epoch;
  video_timing timing;
  bool waiting_for_keyframe;
  vt_video frame;
  uint16_t pixels[VT_VIDEO_PIXELS];
} decoded_video;

typedef struct {
  SDL_Mutex *lock;
  char *path;
  bool ready;
  bool cancelled;
  int refs;
} dialog_state;

typedef struct {
  SDL_Window *window;
  SDL_Renderer *renderer;
  SDL_Texture *texture;
  uint32_t texture_w, texture_h;
  SDL_AudioStream *audio;
  SDL_Gamepad *pad;
  dialog_state *dialog;

  qlinq_context_t *context;
  qlinq_endpoint_t *endpoint;
  qlinq_stream_t *requests, *pad_stream, *events_stream;
  qlinq_stream_t *video_stream, *audio_stream;

  vt_net_state state;
  vt_net_roster roster;
  bool have_roster;
  char target_app[VT_INVITE_APP_SIZE];
  char remote_host[64];
  uint16_t remote_port;

  vt_grant grant;
  vt_net_request pending;
  uint64_t id, request_id, send_id, sequence;
  uint64_t retry_at, claim_at, connect_deadline, frame_deadline, pad_at;
  uint64_t video_index, video_epoch, video_record_sequence, frames, blocks;
  uint64_t last_received_sequence, video_missing, video_received;
  uint64_t next_audio_sample, audio_missing_samples, audio_clears;
  bool have_audio_sample, protected_audio, audio_started;
  pending_audio audio_reorder[PROTECTED_AUDIO_QUEUE];
  size_t audio_reorder_count;
  FILE *trace;
  video_timing presentation;
  uint64_t echo[VT_MAX_ENDPOINTS];
  struct {
    uint64_t sequence, queued_ns;
    bool changed;
  } samples[INPUT_QUEUE];
  double latency_ms;

  bool have_latency, have_video, new_frame, have_state, dirty, ready, focused,
      release;
  bool invited, joined;
  bool reconnecting, can_play, have_welcome, hello_dirty, want_any_seat,
      occupied_notified;
  uint32_t member_id;
  uint64_t hello_retry_at;
  uint64_t reconnect_since_ns, last_ui_tick_ns;
  uint32_t seat;
  bool observe, follow, mute, compact_video, pixel_art, multicast;
  char multicast_interface[64];
  bool from_launch, in_launch, launch_settings, return_to_launch;
  bool cli_mute_override, cli_pixel_override;
  char launch_error[160];
  int launch_cursor;

  overlay_screen overlay;
  int overlay_cursor;
  int rebind_slot; /* -1 when not capturing */
  bool editing_nick;

  vt_client_prefs prefs;
  vt_toast_queue toasts;
  vt_client_perf perf;

  vt_video_codec codec_mode;
  uint64_t last_key_request, predictive_epoch, predictive_last_decoded;
  vt_predictive *predictive_decoder;
  vt_opus *opus_decoder;
  const char *sample_file;
  uint64_t sample_interval, next_sample, played_generation;
  vt_input inputs[INPUT_QUEUE];
  size_t head, count;
  uint64_t desktop_at;
  vt_pad_latch pad_latch;
  uint8_t keys[VT_NET_KEY_BYTES];
  uint16_t pad_mask, pointer_buttons;
  vt_frame_worker *decoder;
  queued_predictive predictive_queue[PREDICTIVE_QUEUE];
  size_t predictive_head, predictive_count;
  uint8_t video_scratch[VT_NET_VIDEO_PAYLOAD_MAX];
  int16_t pcm[VT_AUDIO_FRAMES * 2];
} client;

static volatile sig_atomic_t stop_requested;

static void stop_client(int signal_number) {
  (void)signal_number;
  stop_requested = 1;
}

static bool uses_predictive(const client *viewer) {
  const vt_manifest *manifest = &viewer->state.manifest;
  return vt_predictive_dimensions_supported(viewer->codec_mode, manifest->width,
                                            manifest->height);
}

static const qlinq_stream_config_t *video_stream_config(const client *viewer) {
  if (uses_predictive(viewer)) {
    return viewer->codec_mode == VT_VIDEO_ZMBV ? &vt_net_zmbv_stream
                                               : &vt_net_h264_stream;
  }
  return viewer->compact_video ? &vt_net_compact_video_stream
                               : &vt_net_video_stream;
}

static const char *active_codec_label(const client *viewer) {
  if (uses_predictive(viewer)) {
    if (viewer->codec_mode == VT_VIDEO_ZMBV) {
      return "ZMBV";
    }
    return viewer->codec_mode == VT_VIDEO_H264_444 ? "H.264 4:4:4" : "H.264";
  }
  return viewer->compact_video ? "Zstd" : "Raw";
}

static bool uses_opus(const client *viewer) {
  unsigned rate = viewer->state.manifest.audio_rate;
  return (viewer->codec_mode != VT_VIDEO_RAW || viewer->protected_audio) &&
         rate >= 8000 && rate <= 192000;
}

static bool wants_app(const client *viewer) {
  return viewer->state.app_id[0] &&
         (!viewer->target_app[0] ||
          !strcmp(viewer->target_app, viewer->state.app_id));
}

static bool gameplay_paused(const client *viewer) {
  return viewer->in_launch || viewer->overlay != OVERLAY_NONE;
}

static void push_toast(client *viewer, vt_toast_level level, const char *text) {
  if (!viewer->observe) {
    vt_toasts_push(&viewer->toasts, vt_ipc_now(), 0, level, text);
    viewer->dirty = true;
  }
}

static void save_prefs(const client *viewer) {
  if (!viewer->observe) {
    vt_client_prefs_save(&viewer->prefs, NULL);
  }
}

static void apply_audio_gain(client *viewer) {
  if (viewer->audio) {
    float gain = viewer->mute ? 0.0f : (float)viewer->prefs.volume / 100.0f;
    SDL_SetAudioStreamGain(viewer->audio, gain);
  }
}

static bool apply_logical_presentation(client *viewer, int w, int h) {
  SDL_RendererLogicalPresentation mode =
      viewer->prefs.integer_scale ? SDL_LOGICAL_PRESENTATION_INTEGER_SCALE
                                  : SDL_LOGICAL_PRESENTATION_LETTERBOX;
  return SDL_SetRenderLogicalPresentation(viewer->renderer, w, h, mode);
}

static void json_string(const char *value) {
  putchar('"');
  for (const unsigned char *c = (const unsigned char *)value; *c; c++) {
    if (*c == '"' || *c == '\\') {
      putchar('\\');
    }
    if (*c < 32 || *c > 126) {
      printf("\\u%04x", *c);
    } else {
      putchar(*c);
    }
  }
  putchar('"');
}

static bool save_sample(const char *path, const vt_video *frame) {
  size_t size = strlen(path) + sizeof(".XXXXXX");
  char *temp = malloc(size);
  if (!temp) {
    return false;
  }
  snprintf(temp, size, "%s.XXXXXX", path);
  int fd = mkstemp(temp);
  FILE *file = fd >= 0 ? fdopen(fd, "wb") : NULL;
  bool ok = false;
  if (file) {
    fprintf(file, "P6\n%u %u\n255\n", frame->width, frame->height);
    for (size_t i = 0; i < (size_t)frame->width * frame->height; i++) {
      uint16_t pixel = frame->pixels[i];
      fputc((pixel >> 11) * 255 / 31, file);
      fputc(((pixel >> 5) & 63) * 255 / 63, file);
      fputc((pixel & 31) * 255 / 31, file);
    }
    bool write_ok = !ferror(file);
    ok = fclose(file) == 0 && write_ok && rename(temp, path) == 0;
  } else if (fd >= 0) {
    close(fd);
  }
  if (!ok && fd >= 0) {
    unlink(temp);
  }
  free(temp);
  return ok;
}

static void observe_state(const vt_net_state *state) {
  printf("{\"v\":1,\"event\":\"state\",\"generation\":%" PRIu64
         ",\"revision\":%" PRIu64
         ",\"occupied\":%u,\"width\":%u,\"height\":%u,\"app\":",
         state->generation, state->revision, state->occupied_endpoints,
         state->manifest.width, state->manifest.height);
  json_string(state->app_id);
  puts("}");
}

static bool observe_frame(client *viewer, const vt_video *frame,
                          uint64_t sequence) {
  if (viewer->have_video && sequence > viewer->video_record_sequence + 1) {
    printf("{\"v\":1,\"event\":\"gap\",\"generation\":%" PRIu64
           ",\"after\":%" PRIu64 ",\"before\":%" PRIu64 "}\n",
           viewer->state.generation, viewer->video_index, frame->index);
  }
  viewer->video_index = frame->index;
  viewer->video_record_sequence = sequence;
  viewer->have_video = true;
  viewer->frames++;
  if (frame->pts_ns < viewer->next_sample) {
    return true;
  }
  viewer->next_sample = frame->pts_ns > UINT64_MAX - viewer->sample_interval
                            ? UINT64_MAX
                            : frame->pts_ns + viewer->sample_interval;
  if (viewer->sample_file && !save_sample(viewer->sample_file, frame)) {
    perror("Write observer image");
    return false;
  }
  printf("{\"v\":1,\"event\":\"frame\",\"generation\":%" PRIu64
         ",\"frame\":%" PRIu64 ",\"pts_us\":%" PRIu64,
         viewer->state.generation, frame->index, frame->pts_ns / 1000);
  printf(",\"stream\":\"%s\",\"app\":", video_stream_config(viewer)->name);
  json_string(viewer->state.app_id);
  if (viewer->sample_file) {
    printf(",\"image\":");
    json_string(viewer->sample_file);
  }
  if (viewer->multicast) {
    vt_net_delivery_stats dstats = {0};
    vt_net_delivery_stats_snapshot(viewer->endpoint, &dstats);
    const char *mode = dstats.group_packets_received > 0 ? "native"
                       : dstats.group_fallbacks > 0      ? "fallback"
                                                         : "unicast";
    printf(",\"delivery\":\"%s\",\"group_packets_received\":%" PRIu64
           ",\"group_fallbacks\":%" PRIu64 ",\"active_group_flows\":%zu",
           mode, dstats.group_packets_received, dstats.group_fallbacks,
           dstats.active_group_flows);
  }
  puts("}");
  return true;
}

static bool subscribe_video(client *viewer) {
  viewer->video_stream =
      qlinq_subscribe(viewer->endpoint, video_stream_config(viewer));
  return viewer->video_stream != NULL;
}

static bool subscribe_audio_if_needed(client *viewer) {
  if (viewer->observe || viewer->mute || viewer->audio_stream ||
      !viewer->endpoint || !wants_app(viewer)) {
    return true;
  }
  if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO)) {
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
      return false;
    }
  }
  const qlinq_stream_config_t *config = &vt_net_audio_stream;
  if (uses_opus(viewer)) {
    config = viewer->protected_audio ? &vt_net_protected_audio_stream
                                     : &vt_net_opus_stream;
  }
  viewer->audio_stream = qlinq_subscribe(viewer->endpoint, config);
  return viewer->audio_stream != NULL;
}

static bool apply_texture_scale(client *viewer) {
  SDL_ScaleMode mode = SDL_SCALEMODE_NEAREST;
#if SDL_VERSION_ATLEAST(3, 4, 0)
  if (viewer->pixel_art) {
    mode = SDL_SCALEMODE_PIXELART;
  }
#endif
  if (!SDL_SetTextureScaleMode(viewer->texture, mode)) {
    return false;
  }
  if (viewer->pixel_art) {
    SDL_ScaleMode actual;
    if (!SDL_GetTextureScaleMode(viewer->texture, &actual) || actual != mode) {
      return SDL_SetError("The renderer did not accept PixelArt scaling");
    }
    printf("SDL PixelArt scaling enabled (%s)\n",
           SDL_GetRendererName(viewer->renderer));
    fflush(stdout);
  }
  return true;
}

static void clear_predictive_queue(client *viewer) {
  for (size_t i = 0; i < viewer->predictive_count; i++) {
    size_t slot = (viewer->predictive_head + i) % PREDICTIVE_QUEUE;
    free(viewer->predictive_queue[slot].bytes);
    viewer->predictive_queue[slot].bytes = NULL;
  }
  viewer->predictive_head = viewer->predictive_count = 0;
}

static bool refresh_playback(client *viewer) {
  viewer->have_latency = viewer->new_frame = false;
  if (!viewer->reconnecting) {
    viewer->have_video = false;
  }
  viewer->video_epoch++;
  clear_predictive_queue(viewer);
  viewer->last_received_sequence = 0;
  viewer->have_audio_sample = false;
  viewer->audio_reorder_count = 0;
  viewer->audio_started = false;
  viewer->last_key_request = 0;
  vt_opus_close(&viewer->opus_decoder);
  if (viewer->observe) {
    viewer->next_sample = 0;
    return viewer->video_stream || subscribe_video(viewer);
  }
  memset(viewer->echo, 0, sizeof(viewer->echo));
  if (!viewer->reconnecting && viewer->texture) {
    SDL_DestroyTexture(viewer->texture);
    viewer->texture = NULL;
    viewer->texture_w = viewer->texture_h = 0;
  }
  if (viewer->audio) {
    SDL_DestroyAudioStream(viewer->audio);
    viewer->audio = NULL;
  }
  viewer->dirty = true;
  if (!wants_app(viewer)) {
    if (viewer->video_stream) {
      qlinq_stream_close(viewer->video_stream);
      viewer->video_stream = NULL;
    }
    if (viewer->audio_stream) {
      qlinq_stream_close(viewer->audio_stream);
      viewer->audio_stream = NULL;
    }
    if (!viewer->reconnecting) {
      return SDL_SetRenderLogicalPresentation(
          viewer->renderer, UI_CANVAS_W, UI_CANVAS_H,
          SDL_LOGICAL_PRESENTATION_LETTERBOX);
    }
    return true;
  }
  if (viewer->texture) {
    SDL_DestroyTexture(viewer->texture);
    viewer->texture = NULL;
    viewer->texture_w = viewer->texture_h = 0;
  }
  viewer->have_video = false;
  if (!viewer->video_stream && !subscribe_video(viewer)) {
    return false;
  }
  if (!subscribe_audio_if_needed(viewer)) {
    return false;
  }
  const vt_manifest *manifest = &viewer->state.manifest;
  if (!apply_logical_presentation(viewer, (int)manifest->width,
                                  (int)manifest->height)) {
    return false;
  }
  viewer->texture = SDL_CreateTexture(
      viewer->renderer, SDL_PIXELFORMAT_RGB565, SDL_TEXTUREACCESS_STREAMING,
      (int)manifest->width, (int)manifest->height);
  if (!viewer->texture || !apply_texture_scale(viewer)) {
    return false;
  }
  viewer->texture_w = manifest->width;
  viewer->texture_h = manifest->height;
  return true;
}

static const vt_endpoint *input_endpoint(const client *viewer,
                                         vt_device_type device) {
  for (size_t i = 0; i < viewer->state.manifest.endpoint_count; i++) {
    const vt_endpoint *endpoint = &viewer->state.manifest.endpoints[i];
    if (endpoint->seat == viewer->seat && endpoint->device == device) {
      return endpoint;
    }
  }
  return NULL;
}

static bool seat_exists(const vt_net_state *state, uint32_t seat) {
  for (size_t i = 0; i < state->manifest.endpoint_count; i++) {
    if (state->manifest.endpoints[i].seat == seat) {
      return true;
    }
  }
  return false;
}

static uint64_t seat_lease(const vt_net_state *state, uint32_t seat) {
  for (size_t i = 0; i < state->manifest.endpoint_count; i++) {
    if (state->manifest.endpoints[i].seat == seat) {
      return state->leases[i];
    }
  }
  return 0;
}

static void queue_input(client *viewer, vt_input input) {
  if (gameplay_paused(viewer)) {
    return;
  }
  const vt_endpoint *endpoint = input_endpoint(viewer, input.device);
  if (!endpoint || !viewer->grant.lease || !viewer->focused ||
      viewer->release) {
    return;
  }
  if (input.device == VT_DEVICE_POINTER && viewer->count) {
    size_t last = (viewer->head + viewer->count - 1) % INPUT_QUEUE;
    vt_input *tail = &viewer->inputs[last];
    if (tail->device == VT_DEVICE_POINTER &&
        tail->state.pointer.buttons == input.state.pointer.buttons) {
      int64_t dx = (int64_t)tail->state.pointer.dx + input.state.pointer.dx;
      int64_t dy = (int64_t)tail->state.pointer.dy + input.state.pointer.dy;
      tail->state.pointer.dx = (int32_t)SDL_clamp(dx, INT32_MIN, INT32_MAX);
      tail->state.pointer.dy = (int32_t)SDL_clamp(dy, INT32_MIN, INT32_MAX);
      return;
    }
  }
  if (viewer->count == INPUT_QUEUE) {
    /* recover to neutral rather than losing a key-up or button-up event */
    viewer->count = 0;
    viewer->release = true;
    return;
  }
  input.endpoint = endpoint->endpoint;
  input.seat = endpoint->seat;
  input.sequence = ++viewer->sequence;
  size_t slot = (viewer->head + viewer->count++) % INPUT_QUEUE;
  viewer->inputs[slot] = input;
  slot = input.sequence % INPUT_QUEUE;
  viewer->samples[slot].sequence = input.sequence;
  viewer->samples[slot].queued_ns = vt_ipc_now();
  viewer->samples[slot].changed = true;
}

static uint16_t gamepad_mask(const client *viewer, uint64_t now) {
  if (gameplay_paused(viewer)) {
    return 0;
  }
  const bool *keyboard = SDL_GetKeyboardState(NULL);
  uint16_t held = 0;
  for (size_t i = 0; i < VT_PAD_BUTTON_COUNT; i++) {
    uint16_t key = viewer->prefs.pad_keys[i];
    int8_t btn = viewer->prefs.pad_buttons[i];
    if ((key && key != SDL_SCANCODE_SEMICOLON && key < SDL_SCANCODE_COUNT &&
         keyboard[key]) ||
        (viewer->pad && btn >= 0 &&
         SDL_GetGamepadButton(viewer->pad, (SDL_GamepadButton)btn))) {
      held |= (uint16_t)(1u << i);
    }
  }
  return vt_pad_latch_mask(&viewer->pad_latch, held, now);
}

static void latch_pad_press(client *viewer, SDL_Scancode key,
                            SDL_GamepadButton button) {
  if (gameplay_paused(viewer) || !viewer->focused || !viewer->grant.lease ||
      viewer->release) {
    return;
  }
  for (size_t i = 0; i < VT_PAD_BUTTON_COUNT; i++) {
    bool key_match = key != SDL_SCANCODE_UNKNOWN &&
                     (uint16_t)key == viewer->prefs.pad_keys[i];
    bool btn_match = button != SDL_GAMEPAD_BUTTON_INVALID &&
                     viewer->prefs.pad_buttons[i] >= 0 &&
                     (int)button == (int)viewer->prefs.pad_buttons[i];
    if (key_match || btn_match) {
      viewer->pad_latch.pressed |= (uint16_t)(1u << i);
      break;
    }
  }
}

static void clear_grant(client *viewer) {
  viewer->grant = (vt_grant){0};
  viewer->release = false;
  viewer->count = 0;
  viewer->pointer_buttons = 0;
  viewer->pad_at = viewer->desktop_at = 0;
  memset(viewer->keys, 0, sizeof(viewer->keys));
  viewer->pad_mask = 0;
  viewer->pad_latch = (vt_pad_latch){0};
}

static void neutralize_local_input(client *viewer) {
  bool desktop = viewer->grant.lease && !viewer->release &&
                 !input_endpoint(viewer, VT_DEVICE_GAMEPAD);
  if (desktop) {
    for (unsigned code = 0; code < VT_NET_KEY_BYTES * 8; code++) {
      if (viewer->keys[code / 8] & (1u << (code % 8))) {
        queue_input(viewer, (vt_input){.device = VT_DEVICE_KEYBOARD,
                                       .state.key = {(uint8_t)code, false}});
      }
    }
    if (viewer->pointer_buttons) {
      queue_input(viewer, (vt_input){.device = VT_DEVICE_POINTER,
                                     .state.pointer = {0, 0, 0}});
    }
  } else {
    viewer->count = 0;
  }
  viewer->pointer_buttons = 0;
  memset(viewer->keys, 0, sizeof(viewer->keys));
  viewer->pad_latch = (vt_pad_latch){0};
  viewer->pad_at = 0;
}

static int32_t pointer_delta(float delta) {
  /* SDL reports floating point motion; clamp before converting to wire type */
  return (int32_t)SDL_clamp(delta, -32767.0f, 32767.0f);
}

static void toggle_overlay(client *viewer) {
  if (viewer->in_launch) {
    if (viewer->launch_settings) {
      if (viewer->editing_nick) {
        viewer->editing_nick = false;
        SDL_StopTextInput(viewer->window);
      } else if (viewer->rebind_slot >= 0) {
        viewer->rebind_slot = -1;
      } else {
        viewer->launch_settings = false;
        viewer->overlay = OVERLAY_NONE;
      }
      viewer->dirty = true;
    }
    return;
  }
  if (viewer->overlay == OVERLAY_NONE) {
    neutralize_local_input(viewer);
    viewer->overlay = OVERLAY_MAIN;
    viewer->overlay_cursor = 0;
    viewer->rebind_slot = -1;
    viewer->editing_nick = false;
  } else if (viewer->editing_nick) {
    viewer->editing_nick = false;
    SDL_StopTextInput(viewer->window);
  } else if (viewer->rebind_slot >= 0) {
    viewer->rebind_slot = -1;
  } else if (viewer->overlay != OVERLAY_MAIN) {
    viewer->overlay = OVERLAY_MAIN;
    viewer->overlay_cursor = 0;
  } else {
    viewer->overlay = OVERLAY_NONE;
  }
  viewer->dirty = true;
}

static bool fill_random(uint8_t *bytes, size_t size) {
  size_t filled = 0;
  while (filled < size) {
    ssize_t count = getrandom(bytes + filled, size - filled, 0);
    if (count > 0) {
      filled += (size_t)count;
    } else if (count < 0 && errno != EINTR) {
      return false;
    }
  }
  return true;
}

static bool random_id(uint64_t *id) {
  if (!fill_random((uint8_t *)id, sizeof(*id))) {
    return false;
  }
  if (!*id) {
    *id = 1;
  }
  return true;
}

static bool connect_qlinq(client *viewer,
                          const qlinq_endpoint_config_t *config) {
  viewer->context = qlinq_context_create(NULL);
  if (!viewer->context ||
      !(viewer->endpoint = qlinq_connect(viewer->context, config))) {
    goto fail;
  }
  viewer->requests = qlinq_publish(viewer->endpoint, &vt_net_request_stream);
  if (viewer->observe) {
    if (viewer->requests &&
        qlinq_subscribe(viewer->endpoint, &vt_net_state_stream) != NULL) {
      return true;
    }
    goto fail;
  }
  viewer->pad_stream = qlinq_publish(viewer->endpoint, &vt_net_pad_stream);
  viewer->events_stream =
      qlinq_publish(viewer->endpoint, &vt_net_events_stream);
  if (viewer->requests && viewer->pad_stream && viewer->events_stream &&
      qlinq_subscribe(viewer->endpoint, &vt_net_state_stream)) {
    return true;
  }
fail:
  if (viewer->context) {
    qlinq_context_destroy(viewer->context);
    viewer->context = NULL;
  }
  viewer->endpoint = NULL;
  viewer->requests = viewer->pad_stream = viewer->events_stream = NULL;
  viewer->video_stream = viewer->audio_stream = NULL;
  return false;
}

static void disconnect_session(client *viewer) {
  if (viewer->endpoint && viewer->ready &&
      qlinq_endpoint_shutdown(viewer->endpoint, "client closed") ==
          QLINQ_STATUS_OK) {
    uint64_t deadline = vt_ipc_now() + 500000000;
    while (!qlinq_endpoint_is_drained(viewer->endpoint) &&
           vt_ipc_now() < deadline) {
      if (qlinq_service(viewer->context, 5) < QLINQ_STATUS_OK) {
        break;
      }
      qlinq_event_t event;
      while (qlinq_next_event(viewer->context, &event)) {
        qlinq_event_release(&event);
      }
    }
  }
  if (viewer->context) {
    qlinq_context_destroy(viewer->context);
    viewer->context = NULL;
  }
  viewer->endpoint = NULL;
  viewer->requests = viewer->pad_stream = viewer->events_stream = NULL;
  viewer->video_stream = viewer->audio_stream = NULL;
  if (viewer->texture) {
    SDL_DestroyTexture(viewer->texture);
    viewer->texture = NULL;
    viewer->texture_w = viewer->texture_h = 0;
  }
  if (viewer->audio) {
    SDL_DestroyAudioStream(viewer->audio);
    viewer->audio = NULL;
  }
  if (viewer->window) {
    SDL_StopTextInput(viewer->window);
    SDL_SetWindowRelativeMouseMode(viewer->window, false);
  }
  clear_predictive_queue(viewer);
  vt_opus_close(&viewer->opus_decoder);
  clear_grant(viewer);
  viewer->state = (vt_net_state){0};
  viewer->roster = (vt_net_roster){0};
  viewer->perf = (vt_client_perf){0};
  viewer->pending = (vt_net_request){0};
  viewer->claim_at = viewer->retry_at = viewer->last_key_request = 0;
  viewer->seat = 0;
  viewer->frames = viewer->blocks = 0;
  viewer->video_received = viewer->video_missing = 0;
  viewer->audio_missing_samples = viewer->audio_clears = 0;
  viewer->played_generation = 0;
  viewer->have_latency = false;
  viewer->have_roster = viewer->have_state = viewer->have_video = false;
  viewer->ready = viewer->joined = viewer->reconnecting = false;
  viewer->have_welcome = viewer->hello_dirty = viewer->want_any_seat =
      viewer->occupied_notified = false;
  viewer->member_id = 0;
  viewer->hello_retry_at = 0;
  viewer->compact_video = false;
  viewer->protected_audio = viewer->audio_started = false;
  viewer->audio_reorder_count = 0;
  viewer->codec_mode = VT_VIDEO_RAW;
  viewer->overlay = OVERLAY_NONE;
  viewer->editing_nick = false;
  viewer->rebind_slot = -1;
  viewer->video_epoch++;
}

static bool start_invite_session(client *viewer, const vt_invite *invite) {
  uint8_t authorization[VT_INVITE_AUTH_SIZE] = {0};
  memcpy(authorization, invite->credential, VT_INVITE_KEY_SIZE);
  if (!fill_random(authorization + VT_INVITE_KEY_SIZE, VT_INVITE_KEY_SIZE)) {
    explicit_bzero(authorization, sizeof(authorization));
    snprintf(viewer->launch_error, sizeof(viewer->launch_error),
             "Could not generate reconnect credential.");
    return false;
  }
  const char *bind_address = getenv("VULTITAP_BIND_ADDRESS");
  qlinq_endpoint_config_t config = {
      .bind_addresses = {bind_address && *bind_address ? bind_address
                                                       : "0.0.0.0"},
      .bind_address_count = 1,
      .remote_addresses = {invite->address},
      .remote_address_count = 1,
      .port = invite->port,
      .reconnect_enabled = true,
      .idle_timeout_ms = 5000,
      .security =
          {
              .trust_store_pem = {invite->trust, invite->trust_size},
              .tls_server_name = invite->tls_name,
              .verify_peer = true,
              .shared_secret = authorization,
              .shared_secret_size = sizeof(authorization),
          },
  };
  if (viewer->multicast) {
    config.group_delivery.enabled = true;
    if (viewer->multicast_interface[0]) {
      config.group_delivery.interface_address = viewer->multicast_interface;
    }
  }
  if (!random_id(&viewer->id)) {
    explicit_bzero(authorization, sizeof(authorization));
    snprintf(viewer->launch_error, sizeof(viewer->launch_error),
             "Could not generate participant identifier.");
    return false;
  }
  bool ok = connect_qlinq(viewer, &config);
  explicit_bzero(authorization, sizeof(authorization));
  if (!ok) {
    snprintf(viewer->launch_error, sizeof(viewer->launch_error),
             "Could not open network socket to %s:%u.", invite->address,
             (unsigned)invite->port);
    return false;
  }
  viewer->invited = true;
  viewer->can_play = false;
  viewer->have_welcome = false;
  viewer->hello_dirty = false;
  viewer->member_id = 0;
  viewer->hello_retry_at = 0;
  viewer->seat = invite->seat_hint;
  viewer->want_any_seat = invite->seat_hint == 0;
  snprintf(viewer->remote_host, sizeof(viewer->remote_host), "%s",
           invite->address);
  viewer->remote_port = invite->port;
  viewer->target_app[0] = '\0';
  if (!viewer->follow) {
    memcpy(viewer->target_app, invite->app_id, sizeof(viewer->target_app));
  }
  viewer->in_launch = false;
  viewer->launch_settings = false;
  viewer->launch_error[0] = '\0';
  viewer->connect_deadline = vt_ipc_now() + UINT64_C(10000000000);
  viewer->dirty = true;
  return true;
}

static bool try_open_invite_file(client *viewer, const char *path) {
  vt_invite invite;
  if (!vt_invite_read(path, &invite)) {
    snprintf(viewer->launch_error, sizeof(viewer->launch_error),
             "That file is not a valid VT1 invitation.");
    viewer->dirty = true;
    return false;
  }
  bool ok = start_invite_session(viewer, &invite);
  explicit_bzero(&invite, sizeof(invite));
  return ok;
}

static bool try_paste_invite(client *viewer) {
  char *clip = SDL_GetClipboardText();
  if (!clip || !*clip) {
    SDL_free(clip);
    snprintf(viewer->launch_error, sizeof(viewer->launch_error),
             "Clipboard is empty. Copy a VT1-... token first.");
    viewer->dirty = true;
    return false;
  }
  size_t clip_len = strlen(clip);
  char *text = clip;
  while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') {
    text++;
  }
  size_t len = strlen(text);
  while (len && (text[len - 1] == ' ' || text[len - 1] == '\t' ||
                 text[len - 1] == '\r' || text[len - 1] == '\n')) {
    text[--len] = '\0';
  }
  vt_invite invite;
  bool parsed = vt_invite_decode(text, &invite);
  explicit_bzero(clip, clip_len);
  SDL_free(clip);
  if (!parsed) {
    snprintf(viewer->launch_error, sizeof(viewer->launch_error),
             "Clipboard does not contain a valid VT1-... invitation token.");
    viewer->dirty = true;
    return false;
  }
  bool ok = start_invite_session(viewer, &invite);
  explicit_bzero(&invite, sizeof(invite));
  return ok;
}

static void dialog_state_release(dialog_state *state, bool cancel) {
  if (!state) {
    return;
  }
  SDL_LockMutex(state->lock);
  if (cancel) {
    state->cancelled = true;
  }
  int remaining = --state->refs;
  SDL_UnlockMutex(state->lock);
  if (remaining == 0) {
    SDL_free(state->path);
    SDL_DestroyMutex(state->lock);
    free(state);
  }
}

static void SDLCALL file_dialog_done(void *userdata,
                                     const char *const *filelist, int filter) {
  (void)filter;
  dialog_state *state = userdata;
  if (!state) {
    return;
  }
  SDL_LockMutex(state->lock);
  if (!state->cancelled && filelist && filelist[0]) {
    char *copy = SDL_strdup(filelist[0]);
    if (copy) {
      SDL_free(state->path);
      state->path = copy;
      state->ready = true;
    }
  }
  int remaining = --state->refs;
  SDL_UnlockMutex(state->lock);
  if (remaining == 0) {
    SDL_free(state->path);
    SDL_DestroyMutex(state->lock);
    free(state);
  }
}

static void open_invite_dialog(client *viewer) {
  if (!viewer->dialog) {
    return;
  }
  static const SDL_DialogFileFilter filters[] = {
      {"Vultitap Invites", "vti"},
      {"All Files", "*"},
  };
  SDL_LockMutex(viewer->dialog->lock);
  viewer->dialog->refs++;
  SDL_UnlockMutex(viewer->dialog->lock);
  SDL_ShowOpenFileDialog(file_dialog_done, viewer->dialog, viewer->window,
                         filters, 2, NULL, false);
}

static bool build_current_menu(const client *viewer,
                               vt_overlay_item items[VT_OVERLAY_MENU_MAX],
                               size_t *count_out) {
  bool s1 = seat_exists(&viewer->state, 1);
  bool s2 = seat_exists(&viewer->state, 2);
  bool s1_occ = seat_lease(&viewer->state, 1) != 0;
  bool s2_occ = seat_lease(&viewer->state, 2) != 0;
  *count_out =
      vt_overlay_build_menu(items, viewer->can_play, viewer->grant.lease != 0,
                            s1, s2, s1_occ, s2_occ);
  return true;
}

static bool handle_av_adjust(client *viewer, int delta) {
  bool changed = false;
  switch (viewer->overlay_cursor) {
  case 0: /* volume */
    viewer->prefs.volume += delta * 5;
    if (viewer->prefs.volume < 0) {
      viewer->prefs.volume = 0;
    }
    if (viewer->prefs.volume > 100) {
      viewer->prefs.volume = 100;
    }
    if (viewer->prefs.volume > 0 && viewer->mute) {
      viewer->mute = false;
      viewer->prefs.mute = false;
      subscribe_audio_if_needed(viewer);
    }
    apply_audio_gain(viewer);
    changed = true;
    break;
  case 1: /* mute */
    viewer->mute = !viewer->mute;
    viewer->prefs.mute = viewer->mute;
    if (!viewer->mute) {
      subscribe_audio_if_needed(viewer);
    }
    apply_audio_gain(viewer);
    push_toast(viewer, VT_TOAST_INFO,
               viewer->mute ? "Audio muted" : "Audio unmuted");
    changed = true;
    break;
  case 2: /* fullscreen */
    viewer->prefs.fullscreen = !viewer->prefs.fullscreen;
    SDL_SetWindowFullscreen(viewer->window, viewer->prefs.fullscreen);
    changed = true;
    break;
  case 3: /* integer scaling */
    viewer->prefs.integer_scale = !viewer->prefs.integer_scale;
    if (viewer->state.manifest.width && wants_app(viewer)) {
      apply_logical_presentation(viewer, (int)viewer->state.manifest.width,
                                 (int)viewer->state.manifest.height);
    }
    changed = true;
    break;
  case 4: { /* pixel art */
#if SDL_VERSION_ATLEAST(3, 4, 0)
    if (SDL_GetVersion() >= SDL_VERSIONNUM(3, 4, 0)) {
      bool prev = viewer->pixel_art;
      viewer->pixel_art = !prev;
      if (viewer->texture && !apply_texture_scale(viewer)) {
        push_toast(viewer, VT_TOAST_WARN,
                   "Renderer does not support PixelArt scaling");
        viewer->pixel_art = prev;
        SDL_ClearError();
      } else {
        viewer->prefs.pixel_art = viewer->pixel_art;
        changed = true;
      }
    } else
#endif
    {
      push_toast(viewer, VT_TOAST_WARN, "PixelArt requires SDL 3.4 or newer");
    }
    break;
  }
  case 5: /* perf hud */
    viewer->prefs.perf_hud = !viewer->prefs.perf_hud;
    changed = true;
    break;
  case 6: /* nickname */
    viewer->editing_nick = !viewer->editing_nick;
    if (viewer->editing_nick) {
      SDL_StartTextInput(viewer->window);
    } else {
      SDL_StopTextInput(viewer->window);
      changed = true;
      viewer->hello_dirty = true;
      viewer->hello_retry_at = 0;
    }
    break;
  default:
    break;
  }
  if (changed) {
    save_prefs(viewer);
  }
  viewer->dirty = true;
  return true;
}

static bool handle_menu_nav(client *viewer, int dir, bool confirm, bool back,
                            bool *quit) {
  if (viewer->in_launch && !viewer->launch_settings) {
    enum { LAUNCH_ITEMS = 4 };
    if (back) {
      *quit = true;
      return true;
    }
    if (dir != 0) {
      viewer->launch_cursor =
          (viewer->launch_cursor + LAUNCH_ITEMS + dir) % LAUNCH_ITEMS;
      viewer->dirty = true;
    } else if (confirm) {
      if (viewer->launch_cursor == 0) {
        try_paste_invite(viewer);
      } else if (viewer->launch_cursor == 1) {
        open_invite_dialog(viewer);
      } else if (viewer->launch_cursor == 2) {
        viewer->launch_settings = true;
        viewer->overlay = OVERLAY_AV;
        viewer->overlay_cursor = 0;
        viewer->dirty = true;
      } else {
        *quit = true;
      }
    }
    return true;
  }

  if (viewer->overlay == OVERLAY_MAIN) {
    vt_overlay_item items[VT_OVERLAY_MENU_MAX];
    size_t count = 0;
    build_current_menu(viewer, items, &count);
    if (back) {
      viewer->overlay = OVERLAY_NONE;
      viewer->dirty = true;
      return true;
    }
    if (dir != 0 && count) {
      viewer->overlay_cursor =
          (viewer->overlay_cursor + (int)count + dir) % (int)count;
      viewer->dirty = true;
    } else if (confirm && count) {
      if (viewer->overlay_cursor >= (int)count) {
        viewer->overlay_cursor = 0;
      }
      vt_overlay_action action = items[viewer->overlay_cursor].action;
      switch (action) {
      case VT_OVERLAY_RESUME:
        viewer->overlay = OVERLAY_NONE;
        break;
      case VT_OVERLAY_PARTICIPANTS:
        viewer->overlay = OVERLAY_PARTICIPANTS;
        viewer->overlay_cursor = 0;
        break;
      case VT_OVERLAY_RELEASE_SEAT:
        viewer->seat = 0;
        viewer->want_any_seat = false;
        viewer->release = viewer->grant.lease != 0;
        viewer->overlay = OVERLAY_NONE;
        push_toast(viewer, VT_TOAST_INFO, "Controller released - now watching");
        break;
      case VT_OVERLAY_CLAIM_SEAT_1:
      case VT_OVERLAY_CLAIM_SEAT_2: {
        uint32_t target = action == VT_OVERLAY_CLAIM_SEAT_1 ? 1 : 2;
        viewer->seat = target;
        viewer->want_any_seat = false;
        viewer->claim_at = 0;
        viewer->occupied_notified = false;
        viewer->overlay = OVERLAY_NONE;
        if (seat_lease(&viewer->state, target)) {
          char msg[96];
          snprintf(msg, sizeof(msg),
                   "Player %u is occupied - will claim when free", target);
          push_toast(viewer, VT_TOAST_WARN, msg);
        }
        break;
      }
      case VT_OVERLAY_CONTROLLER:
        viewer->overlay = OVERLAY_CONTROLLER;
        viewer->overlay_cursor = 0;
        viewer->rebind_slot = -1;
        break;
      case VT_OVERLAY_AUDIO_VIDEO:
        viewer->overlay = OVERLAY_AV;
        viewer->overlay_cursor = 0;
        break;
      case VT_OVERLAY_STATS:
        viewer->overlay = OVERLAY_STATS;
        viewer->overlay_cursor = 0;
        break;
      case VT_OVERLAY_LEAVE:
        if (viewer->from_launch) {
          viewer->return_to_launch = true;
          viewer->launch_error[0] = '\0';
        } else {
          *quit = true;
        }
        break;
      }
      viewer->dirty = true;
    }
    return true;
  }

  if (viewer->overlay == OVERLAY_AV) {
    enum { AV_ITEMS = 8 }; /* 7 settings + Back/Controller */
    if (back) {
      if (viewer->in_launch) {
        viewer->launch_settings = false;
        viewer->overlay = OVERLAY_NONE;
      } else {
        viewer->overlay = OVERLAY_MAIN;
        viewer->overlay_cursor = 0;
      }
      viewer->dirty = true;
      return true;
    }
    if (dir != 0) {
      viewer->overlay_cursor =
          (viewer->overlay_cursor + AV_ITEMS + dir) % AV_ITEMS;
      viewer->dirty = true;
    } else if (confirm) {
      if (viewer->overlay_cursor == 7) {
        if (viewer->in_launch) {
          viewer->overlay = OVERLAY_CONTROLLER;
          viewer->overlay_cursor = 0;
          viewer->rebind_slot = -1;
        } else {
          viewer->overlay = OVERLAY_MAIN;
          viewer->overlay_cursor = 0;
        }
        viewer->dirty = true;
      } else {
        handle_av_adjust(viewer, 1);
      }
    }
    return true;
  }

  if (viewer->overlay == OVERLAY_CONTROLLER) {
    enum {
      CTRL_ITEMS = VT_PAD_BUTTON_COUNT + 2
    }; /* 12 buttons + Reset + Back */
    if (back) {
      if (viewer->in_launch) {
        viewer->overlay = OVERLAY_AV;
        viewer->overlay_cursor = 0;
      } else {
        viewer->overlay = OVERLAY_MAIN;
        viewer->overlay_cursor = 0;
      }
      viewer->dirty = true;
      return true;
    }
    if (dir != 0) {
      viewer->overlay_cursor =
          (viewer->overlay_cursor + CTRL_ITEMS + dir) % CTRL_ITEMS;
      viewer->dirty = true;
    } else if (confirm) {
      if (viewer->overlay_cursor < VT_PAD_BUTTON_COUNT) {
        viewer->rebind_slot = viewer->overlay_cursor;
      } else if (viewer->overlay_cursor == VT_PAD_BUTTON_COUNT) {
        vt_client_prefs_reset_bindings(&viewer->prefs);
        save_prefs(viewer);
        push_toast(viewer, VT_TOAST_INFO, "Controller bindings reset");
      } else if (viewer->in_launch) {
        viewer->overlay = OVERLAY_AV;
        viewer->overlay_cursor = 0;
      } else {
        viewer->overlay = OVERLAY_MAIN;
        viewer->overlay_cursor = 0;
      }
      viewer->dirty = true;
    }
    return true;
  }

  if (viewer->overlay == OVERLAY_PARTICIPANTS ||
      viewer->overlay == OVERLAY_STATS) {
    if (back || confirm) {
      viewer->overlay = OVERLAY_MAIN;
      viewer->overlay_cursor = 0;
      viewer->dirty = true;
    }
    return true;
  }

  return true;
}

static bool local_events(client *viewer, bool *quit) {
  SDL_Event event;
  while (SDL_PollEvent(&event)) {
    switch (event.type) {
    case SDL_EVENT_QUIT:
      *quit = true;
      return true;
    case SDL_EVENT_DROP_FILE:
      if (viewer->in_launch && event.drop.data) {
        try_open_invite_file(viewer, event.drop.data);
      }
      break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
      viewer->focused = true;
      break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      viewer->focused = false;
      if (!viewer->in_launch) {
        viewer->release = true;
        neutralize_local_input(viewer);
      }
      break;
    case SDL_EVENT_WINDOW_EXPOSED:
    case SDL_EVENT_WINDOW_RESIZED:
      viewer->dirty = true;
      break;
    case SDL_EVENT_GAMEPAD_ADDED:
      if (!viewer->pad) {
        viewer->pad = SDL_OpenGamepad(event.gdevice.which);
        if (viewer->pad) {
          char msg[128];
          const char *name = SDL_GetGamepadName(viewer->pad);
          snprintf(msg, sizeof(msg), "Controller connected: %s",
                   name ? name : "Gamepad");
          push_toast(viewer, VT_TOAST_INFO, msg);
          viewer->dirty = true;
        }
      }
      break;
    case SDL_EVENT_GAMEPAD_REMOVED:
      if (viewer->pad && SDL_GetGamepadID(viewer->pad) == event.gdevice.which) {
        SDL_CloseGamepad(viewer->pad);
        viewer->pad = NULL;
        push_toast(viewer, VT_TOAST_WARN, "Controller disconnected");
        viewer->dirty = true;
      }
      break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
      if (!viewer->pad ||
          SDL_GetGamepadID(viewer->pad) != event.gbutton.which) {
        break;
      }
      {
        SDL_GamepadButton btn = (SDL_GamepadButton)event.gbutton.button;
        if (viewer->editing_nick) {
          if (btn == SDL_GAMEPAD_BUTTON_SOUTH ||
              btn == SDL_GAMEPAD_BUTTON_EAST) {
            viewer->editing_nick = false;
            SDL_StopTextInput(viewer->window);
            if (btn == SDL_GAMEPAD_BUTTON_SOUTH) {
              save_prefs(viewer);
              viewer->hello_dirty = true;
              viewer->hello_retry_at = 0;
            }
            viewer->dirty = true;
          }
          break;
        }
        if (viewer->rebind_slot >= 0) {
          if (btn >= 0 && btn < 32) {
            viewer->prefs.pad_buttons[viewer->rebind_slot] = (int8_t)btn;
            viewer->rebind_slot = -1;
            save_prefs(viewer);
            push_toast(viewer, VT_TOAST_INFO, "Button binding updated");
            viewer->dirty = true;
          }
          break;
        }
        bool combo =
            (btn == SDL_GAMEPAD_BUTTON_GUIDE) ||
            (btn == SDL_GAMEPAD_BUTTON_START &&
             SDL_GetGamepadButton(viewer->pad, SDL_GAMEPAD_BUTTON_BACK)) ||
            (btn == SDL_GAMEPAD_BUTTON_BACK &&
             SDL_GetGamepadButton(viewer->pad, SDL_GAMEPAD_BUTTON_START));
        if (combo && !viewer->in_launch) {
          toggle_overlay(viewer);
          break;
        }
        if (viewer->in_launch || viewer->overlay != OVERLAY_NONE) {
          if (btn == SDL_GAMEPAD_BUTTON_DPAD_UP) {
            handle_menu_nav(viewer, -1, false, false, quit);
          } else if (btn == SDL_GAMEPAD_BUTTON_DPAD_DOWN) {
            handle_menu_nav(viewer, 1, false, false, quit);
          } else if (btn == SDL_GAMEPAD_BUTTON_DPAD_LEFT &&
                     viewer->overlay == OVERLAY_AV) {
            handle_av_adjust(viewer, -1);
          } else if (btn == SDL_GAMEPAD_BUTTON_DPAD_RIGHT &&
                     viewer->overlay == OVERLAY_AV) {
            handle_av_adjust(viewer, 1);
          } else if (btn == SDL_GAMEPAD_BUTTON_SOUTH) {
            if (!handle_menu_nav(viewer, 0, true, false, quit)) {
              return false;
            }
          } else if (btn == SDL_GAMEPAD_BUTTON_EAST) {
            handle_menu_nav(viewer, 0, false, true, quit);
          }
          break;
        }
        latch_pad_press(viewer, SDL_SCANCODE_UNKNOWN, btn);
      }
      break;
    case SDL_EVENT_TEXT_INPUT:
      if (viewer->editing_nick) {
        size_t len = strlen(viewer->prefs.nickname);
        for (const char *c = event.text.text; *c && len < VT_NET_NICK_MAX;
             c++) {
          unsigned char ch = (unsigned char)*c;
          if (ch >= 32 && ch != 127) {
            viewer->prefs.nickname[len++] = (char)ch;
            viewer->prefs.nickname[len] = '\0';
          }
        }
        viewer->dirty = true;
      }
      break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
      SDL_Scancode sc = event.key.scancode;
      if (viewer->rebind_slot >= 0) {
        if (event.key.down && !event.key.repeat) {
          if (sc == SDL_SCANCODE_ESCAPE) {
            viewer->rebind_slot = -1;
          } else if (sc == SDL_SCANCODE_SEMICOLON) {
            push_toast(viewer, VT_TOAST_INFO,
                       "Semicolon opens the session menu");
          } else if ((unsigned)sc < SDL_SCANCODE_COUNT) {
            viewer->prefs.pad_keys[viewer->rebind_slot] = (uint16_t)sc;
            viewer->rebind_slot = -1;
            save_prefs(viewer);
            push_toast(viewer, VT_TOAST_INFO, "Key binding updated");
          }
          viewer->dirty = true;
        }
        break;
      }
      if (viewer->editing_nick) {
        if (event.key.down) {
          if (sc == SDL_SCANCODE_ESCAPE || sc == SDL_SCANCODE_RETURN) {
            viewer->editing_nick = false;
            SDL_StopTextInput(viewer->window);
            save_prefs(viewer);
            viewer->hello_dirty = true;
            viewer->hello_retry_at = 0;
            viewer->dirty = true;
          } else if (sc == SDL_SCANCODE_BACKSPACE) {
            size_t len = strlen(viewer->prefs.nickname);
            if (len) {
              viewer->prefs.nickname[len - 1] = '\0';
              viewer->dirty = true;
            }
          }
        }
        break;
      }
      if (sc == SDL_SCANCODE_SEMICOLON && !viewer->in_launch) {
        if (event.key.down && !event.key.repeat) {
          toggle_overlay(viewer);
        }
        break;
      }
      if (sc == SDL_SCANCODE_ESCAPE && event.key.down && !event.key.repeat) {
        if (viewer->in_launch && !viewer->launch_settings) {
          *quit = true;
          return true;
        }
        toggle_overlay(viewer);
        break;
      }
      if (viewer->in_launch || viewer->overlay != OVERLAY_NONE) {
        if (!event.key.down) {
          break;
        }
        if (viewer->in_launch && !viewer->launch_settings &&
            sc == SDL_SCANCODE_V && (event.key.mod & SDL_KMOD_CTRL)) {
          try_paste_invite(viewer);
          break;
        }
        if (sc == SDL_SCANCODE_UP) {
          handle_menu_nav(viewer, -1, false, false, quit);
        } else if (sc == SDL_SCANCODE_DOWN) {
          handle_menu_nav(viewer, 1, false, false, quit);
        } else if (sc == SDL_SCANCODE_LEFT && viewer->overlay == OVERLAY_AV) {
          handle_av_adjust(viewer, -1);
        } else if (sc == SDL_SCANCODE_RIGHT && viewer->overlay == OVERLAY_AV) {
          handle_av_adjust(viewer, 1);
        } else if (sc == SDL_SCANCODE_RETURN && !event.key.repeat) {
          if (!handle_menu_nav(viewer, 0, true, false, quit)) {
            return false;
          }
        }
        break;
      }
#if SDL_VERSION_ATLEAST(3, 4, 0)
      if (sc == SDL_SCANCODE_F4 &&
          SDL_GetVersion() >= SDL_VERSIONNUM(3, 4, 0)) {
        if (event.key.down && !event.key.repeat) {
          bool previous = viewer->pixel_art;
          viewer->pixel_art = !previous;
          if (viewer->texture && !apply_texture_scale(viewer)) {
            fprintf(stderr, "Could not toggle PixelArt scaling: %s\n",
                    SDL_GetError());
            viewer->pixel_art = previous;
            SDL_ClearError();
          } else {
            viewer->prefs.pixel_art = viewer->pixel_art;
            save_prefs(viewer);
          }
          viewer->dirty = true;
        }
        break;
      }
#endif
      if (sc == SDL_SCANCODE_F11 && event.key.down && !event.key.repeat) {
        viewer->prefs.fullscreen = !viewer->prefs.fullscreen;
        SDL_SetWindowFullscreen(viewer->window, viewer->prefs.fullscreen);
        save_prefs(viewer);
        viewer->dirty = true;
        break;
      }
      if (viewer->invited && (sc == SDL_SCANCODE_F2 || sc == SDL_SCANCODE_F3)) {
        if (event.key.down && !event.key.repeat && viewer->can_play) {
          uint32_t seat = sc == SDL_SCANCODE_F2 ? 1 : 2;
          if (viewer->seat != seat) {
            viewer->release =
                viewer->grant.lease != 0 || viewer->pending.id != 0;
            viewer->count = 0;
            viewer->seat = seat;
          }
          viewer->want_any_seat = false;
          viewer->claim_at = 0;
          viewer->occupied_notified = false;
          viewer->dirty = true;
        }
        break;
      }
      if (event.key.down && !event.key.repeat) {
        latch_pad_press(viewer, sc, SDL_GAMEPAD_BUTTON_INVALID);
      }
      if (!event.key.repeat && (unsigned)sc <= UINT8_MAX) {
        unsigned code = (unsigned)sc;
        if (viewer->focused && viewer->grant.lease && !viewer->release &&
            input_endpoint(viewer, VT_DEVICE_KEYBOARD)) {
          uint8_t bit = (uint8_t)(1u << (code % 8));
          if (event.key.down) {
            viewer->keys[code / 8] |= bit;
          } else {
            viewer->keys[code / 8] &= (uint8_t)~bit;
          }
        }
        queue_input(viewer,
                    (vt_input){.device = VT_DEVICE_KEYBOARD,
                               .state.key = {(uint8_t)sc, event.key.down}});
      }
      break;
    }
    case SDL_EVENT_MOUSE_MOTION:
      if (!gameplay_paused(viewer) &&
          SDL_GetWindowRelativeMouseMode(viewer->window) &&
          SDL_ConvertEventToRenderCoordinates(viewer->renderer, &event)) {
        queue_input(viewer, (vt_input){.device = VT_DEVICE_POINTER,
                                       .state.pointer = {
                                           pointer_delta(event.motion.xrel),
                                           pointer_delta(event.motion.yrel),
                                           viewer->pointer_buttons}});
      }
      break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
      if (!gameplay_paused(viewer) &&
          SDL_GetWindowRelativeMouseMode(viewer->window) &&
          event.button.button >= 1 && event.button.button <= 16) {
        uint16_t bit = (uint16_t)SDL_BUTTON_MASK(event.button.button);
        if (event.button.down) {
          viewer->pointer_buttons |= bit;
        } else {
          viewer->pointer_buttons &= (uint16_t)~bit;
        }
        queue_input(viewer, (vt_input){.device = VT_DEVICE_POINTER,
                                       .state.pointer.buttons =
                                           viewer->pointer_buttons});
      }
      break;
    default:
      break;
    }
  }
  return true;
}

static void begin_request(client *viewer, vt_net_request request,
                          uint64_t now) {
  request.id = ++viewer->request_id;
  request.participant = viewer->id;
  viewer->pending = request;
  viewer->retry_at = now;
}

static bool service_requests(client *viewer) {
  uint64_t now = vt_ipc_now();
  if (!viewer->ready) {
    return true;
  }
  if ((!viewer->have_welcome || viewer->hello_dirty) && viewer->requests &&
      now >= viewer->hello_retry_at) {
    qlinq_send_result_t res =
        vt_net_send_hello(viewer->requests, ++viewer->send_id, viewer->id,
                          viewer->observe, viewer->prefs.nickname);
    bool retry_fast =
        res == QLINQ_SEND_WOULD_BLOCK || res == QLINQ_SEND_NO_SUBSCRIBERS;
    if (!retry_fast && res != QLINQ_SEND_FAILED && res != QLINQ_SEND_INVALID) {
      viewer->hello_dirty = false;
    }
    viewer->hello_retry_at = now + (retry_fast ? 20000000 : 250000000);
  }
  if (viewer->observe) {
    return true;
  }
  if (!viewer->pending.id) {
    if (viewer->release && viewer->grant.lease) {
      begin_request(
          viewer,
          (vt_net_request){.operation = VT_NET_RELEASE, .grant = viewer->grant},
          now);
    } else if (!viewer->grant.lease && viewer->focused && viewer->can_play &&
               (!viewer->invited || viewer->have_welcome) &&
               wants_app(viewer) && now >= viewer->claim_at) {
      uint32_t target =
          viewer->seat
              ? (seat_exists(&viewer->state, viewer->seat) ? viewer->seat : 0)
              : (viewer->want_any_seat ? vt_find_open_seat(&viewer->state) : 0);
      if (viewer->seat && seat_exists(&viewer->state, viewer->seat) &&
          seat_lease(&viewer->state, viewer->seat)) {
        if (!viewer->occupied_notified) {
          char msg[96];
          snprintf(msg, sizeof(msg),
                   "Player %u is occupied - watching until available",
                   viewer->seat);
          push_toast(viewer, VT_TOAST_WARN, msg);
          viewer->occupied_notified = true;
        }
      } else if (!viewer->seat && viewer->want_any_seat && !target) {
        if (viewer->state.manifest.endpoint_count &&
            !viewer->occupied_notified) {
          push_toast(viewer, VT_TOAST_WARN,
                     "All seats are occupied - watching until one opens");
          viewer->occupied_notified = true;
        }
      } else if (target) {
        viewer->release = false;
        begin_request(
            viewer,
            (vt_net_request){.operation = VT_NET_CLAIM,
                             .grant = {.generation = viewer->state.generation,
                                       .seat = target}},
            now);
      }
    }
  }
  if (viewer->observe) {
    return true;
  }
  if (!viewer->pending.id) {
    return true;
  }
  if (now >= viewer->retry_at) {
    uint8_t bytes[VT_NET_REQUEST_SIZE];
    vt_net_encode_request(bytes, &viewer->pending);
    qlinq_record_t record = {
        .sequence = ++viewer->send_id, .data = bytes, .size = sizeof(bytes)};
    qlinq_send_result_t result = qlinq_stream_send(viewer->requests, &record);
    if (result == QLINQ_SEND_INVALID || result == QLINQ_SEND_FAILED) {
      fputs("Could not send Vultitap seat request.\n", stderr);
      return false;
    }
    viewer->retry_at = now + (result == QLINQ_SEND_WOULD_BLOCK ||
                                      result == QLINQ_SEND_NO_SUBSCRIBERS
                                  ? 20000000
                                  : 250000000);
  }
  return true;
}

static bool service_input(client *viewer) {
  if (!viewer->ready || !viewer->grant.lease || viewer->release ||
      !viewer->focused) {
    return true;
  }
  const vt_endpoint *endpoint = input_endpoint(viewer, VT_DEVICE_GAMEPAD);
  uint64_t now = vt_ipc_now();
  if (!endpoint && gameplay_paused(viewer)) {
    /* flush queued release events, then pause refreshes so host neutralizes */
    while (viewer->count) {
      qlinq_send_result_t result = vt_net_send_input(
          viewer->events_stream, &viewer->grant, &viewer->inputs[viewer->head]);
      if (result == QLINQ_SEND_WOULD_BLOCK ||
          result == QLINQ_SEND_NO_SUBSCRIBERS) {
        break;
      }
      if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
        return false;
      }
      viewer->head = (viewer->head + 1) % INPUT_QUEUE;
      viewer->count--;
    }
    return true;
  }
  uint16_t mask = endpoint ? gamepad_mask(viewer, now) : 0;
  bool changed = endpoint && (!viewer->pad_at || mask != viewer->pad_mask ||
                              viewer->pad_latch.pressed);
  if (changed || now >= viewer->pad_at) {
    uint64_t sequence = ++viewer->sequence;
    qlinq_send_result_t result;
    if (endpoint) {
      vt_input input = {
          .device = VT_DEVICE_GAMEPAD,
          .seat = endpoint->seat,
          .endpoint = endpoint->endpoint,
          .sequence = sequence,
          .state.pad_buttons = mask,
      };
      result = vt_net_send_input(viewer->pad_stream, &viewer->grant, &input);
    } else {
      result =
          vt_net_send_refresh(viewer->pad_stream, &viewer->grant, sequence);
    }
    if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
      return false;
    }
    if (result != QLINQ_SEND_WOULD_BLOCK &&
        result != QLINQ_SEND_NO_SUBSCRIBERS) {
      if (endpoint && (changed || viewer->trace)) {
        size_t slot = sequence % INPUT_QUEUE;
        viewer->samples[slot].sequence = sequence;
        viewer->samples[slot].queued_ns = now;
        viewer->samples[slot].changed = changed;
      }
      if (endpoint) {
        uint16_t pressed =
            (uint16_t)((mask & ~viewer->pad_mask) | viewer->pad_latch.pressed);
        vt_pad_latch_sent(&viewer->pad_latch, pressed, now,
                          now >= viewer->pad_at);
      }
      viewer->pad_mask = mask;
      viewer->pad_at = now + VT_NET_INPUT_INTERVAL_NS;
    }
  }
  while (viewer->count) {
    qlinq_send_result_t result = vt_net_send_input(
        viewer->events_stream, &viewer->grant, &viewer->inputs[viewer->head]);
    if (result == QLINQ_SEND_WOULD_BLOCK ||
        result == QLINQ_SEND_NO_SUBSCRIBERS) {
      break;
    }
    if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
      return false;
    }
    viewer->head = (viewer->head + 1) % INPUT_QUEUE;
    viewer->count--;
  }
  if (!endpoint && !viewer->count && now >= viewer->desktop_at) {
    qlinq_send_result_t result = vt_net_send_desktop_state(
        viewer->events_stream, &viewer->grant, ++viewer->sequence, viewer->keys,
        viewer->pointer_buttons);
    if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
      return false;
    }
    if (result != QLINQ_SEND_WOULD_BLOCK &&
        result != QLINQ_SEND_NO_SUBSCRIBERS) {
      viewer->desktop_at = now + 4 * VT_NET_INPUT_INTERVAL_NS;
    }
  }
  return true;
}

static void apply_decision(client *viewer, const vt_net_decision *decision) {
  if (!viewer->pending.id || decision->id != viewer->pending.id ||
      decision->participant != viewer->id) {
    return;
  }
  if (viewer->pending.operation == VT_NET_CLAIM) {
    if (decision->accepted && decision->grant.lease != 0 &&
        decision->grant.seat == viewer->pending.grant.seat &&
        decision->grant.generation == viewer->state.generation &&
        decision->grant.lease ==
            seat_lease(&viewer->state, decision->grant.seat)) {
      viewer->grant = decision->grant;
      if (viewer->want_any_seat && !viewer->seat) {
        viewer->seat = decision->grant.seat;
        viewer->want_any_seat = false;
      }
      viewer->can_play = true;
      viewer->occupied_notified = false;
      if (viewer->seat != viewer->grant.seat || !wants_app(viewer)) {
        viewer->release = true;
      }
      viewer->pad_at = 0;
      printf("Claimed seat %u in generation %" PRIu64 "\n", viewer->grant.seat,
             viewer->grant.generation);
      char msg[64];
      snprintf(msg, sizeof(msg), "Playing as Player %u", viewer->grant.seat);
      push_toast(viewer, VT_TOAST_INFO, msg);
    } else {
      if (viewer->want_any_seat && viewer->can_play &&
          seat_lease(&viewer->state, viewer->pending.grant.seat)) {
        viewer->claim_at = vt_ipc_now() + UINT64_C(50000000);
      } else if (viewer->invited && !viewer->have_welcome &&
                 seat_exists(&viewer->state, viewer->pending.grant.seat) &&
                 !seat_lease(&viewer->state, viewer->pending.grant.seat)) {
        viewer->can_play = false;
        viewer->seat = 0;
        viewer->want_any_seat = false;
        push_toast(viewer, VT_TOAST_WARN,
                   "Spectator invitation - watching only");
      } else {
        viewer->claim_at = vt_ipc_now() + UINT64_C(750000000);
      }
    }
  } else if (viewer->pending.operation == VT_NET_RELEASE) {
    clear_grant(viewer);
  }
  viewer->pending.id = 0;
  viewer->dirty = true;
}

static bool same_manifest(const vt_net_state *a, const vt_net_state *b) {
  if (strcmp(a->app_id, b->app_id) != 0 ||
      a->manifest.width != b->manifest.width ||
      a->manifest.height != b->manifest.height ||
      a->manifest.ticks_per_second != b->manifest.ticks_per_second ||
      a->manifest.audio_rate != b->manifest.audio_rate ||
      a->manifest.endpoint_count != b->manifest.endpoint_count ||
      a->manifest.camera != b->manifest.camera ||
      a->manifest.microphone != b->manifest.microphone) {
    return false;
  }
  for (size_t i = 0; i < a->manifest.endpoint_count; i++) {
    if (a->manifest.endpoints[i].seat != b->manifest.endpoints[i].seat ||
        a->manifest.endpoints[i].endpoint !=
            b->manifest.endpoints[i].endpoint ||
        a->manifest.endpoints[i].device != b->manifest.endpoints[i].device) {
      return false;
    }
  }
  return true;
}

static bool apply_state(client *viewer, const vt_net_state *state) {
  if (viewer->have_state) {
    if (state->revision <= viewer->state.revision ||
        state->generation < viewer->state.generation) {
      return true;
    }
    if (state->generation == viewer->state.generation &&
        same_manifest(&viewer->state, state)) {
      if ((viewer->seat && seat_lease(&viewer->state, viewer->seat) &&
           !seat_lease(state, viewer->seat)) ||
          (viewer->want_any_seat && !viewer->seat &&
           vt_find_open_seat(state) != 0)) {
        viewer->claim_at = 0;
        viewer->occupied_notified = false;
      }
      if (viewer->grant.lease &&
          viewer->grant.lease != seat_lease(state, viewer->grant.seat)) {
        bool host_released = !viewer->release && !viewer->pending.id;
        clear_grant(viewer);
        if (viewer->pending.operation == VT_NET_RELEASE) {
          viewer->pending.id = 0;
        }
        if (host_released) {
          viewer->seat = 0;
          viewer->want_any_seat = false;
          push_toast(viewer, VT_TOAST_WARN,
                     "Your controller seat was released");
        }
      }
      viewer->state = *state;
      if (viewer->observe) {
        observe_state(state);
      }
      viewer->dirty = true;
      return true;
    }
  }
  bool had_app = viewer->have_state && viewer->state.app_id[0] != '\0';
  bool app_changed = had_app && state->app_id[0] &&
                     strcmp(viewer->state.app_id, state->app_id) != 0;
  bool was_predictive = uses_predictive(viewer);
  bool was_opus = uses_opus(viewer);
  viewer->state = *state;
  if (viewer->video_stream && was_predictive != uses_predictive(viewer)) {
    qlinq_stream_close(viewer->video_stream);
    viewer->video_stream = NULL;
  }
  if (viewer->audio_stream && was_opus != uses_opus(viewer)) {
    qlinq_stream_close(viewer->audio_stream);
    viewer->audio_stream = NULL;
  }
  if (viewer->observe) {
    observe_state(state);
  } else if (app_changed) {
    char msg[96];
    snprintf(msg, sizeof(msg), "Switched to %s", state->app_id);
    push_toast(viewer, VT_TOAST_INFO, msg);
  }
  viewer->have_state = true;
  clear_grant(viewer);
  viewer->pending.id = 0;
  viewer->claim_at = 0;
  viewer->occupied_notified = false;
  return refresh_playback(viewer);
}

static bool decode_predictive(client *viewer, const video_record *record,
                              decoded_video *decoded) {
  const uint8_t *payload;
  size_t length;
  bool key;
  if (!vt_net_predictive_payload(&record->state, record->bytes, record->length,
                                 &decoded->frame, &payload, &length, &key)) {
    return false;
  }
  if (viewer->predictive_epoch != record->epoch ||
      (viewer->predictive_last_decoded &&
       record->sequence != viewer->predictive_last_decoded + 1)) {
    vt_predictive_close(&viewer->predictive_decoder);
    viewer->predictive_epoch = record->epoch;
    viewer->predictive_last_decoded = 0;
  }
  if ((key || viewer->predictive_decoder) &&
      vt_predictive_decode(&viewer->predictive_decoder,
                           decoded->timing.codec_mode, decoded->frame.width,
                           decoded->frame.height, payload, length,
                           decoded->pixels)) {
    viewer->predictive_last_decoded = record->sequence;
    decoded->frame.pixels = decoded->pixels;
    decoded->timing.keyframe = key;
    return true;
  }
  vt_predictive_close(&viewer->predictive_decoder);
  viewer->predictive_last_decoded = 0;
  decoded->waiting_for_keyframe = true;
  return true;
}

static bool decode_video(void *opaque, const void *input, void *output) {
  client *viewer = opaque;
  const video_record *record = input;
  decoded_video *decoded = output;
  decoded->epoch = record->epoch;
  decoded->waiting_for_keyframe = false;
  decoded->timing = (video_timing){
      .sequence = record->sequence,
      .arrival_ns = record->arrival_ns,
      .decode_start_ns = vt_ipc_now(),
      .payload_bytes = record->length,
      .codec_mode = record->codec_mode,
  };
  qlinq_event_t event = {
      .type = QLINQ_EVENT_RECORD,
      .content_type = QLINQ_CONTENT_VIDEO,
      .record = {.data = record->bytes, .size = record->length},
  };
  bool ok =
      decoded->timing.codec_mode != VT_VIDEO_RAW
          ? decode_predictive(viewer, record, decoded)
          : vt_net_decode_video(&record->state, &event, viewer->video_scratch,
                                decoded->pixels, &decoded->frame);
  decoded->timing.decode_end_ns = vt_ipc_now();
  if (ok && !decoded->waiting_for_keyframe) {
    decoded->timing.frame = decoded->frame.index;
  }
  return ok;
}

static void trace_presentation(const client *viewer,
                               const video_timing *timing) {
  if (!viewer->trace) {
    return;
  }
  vt_frame_worker_stats worker = vt_frame_worker_get_stats(viewer->decoder);
  vt_net_delivery_stats dstats = {0};
  vt_net_delivery_stats_snapshot(viewer->endpoint, &dstats);
  fprintf(
      viewer->trace,
      "{\"event\":\"video_rx\",\"generation\":%" PRIu64 ",\"frame\":%" PRIu64
      ",\"sequence\":%" PRIu64 ",\"arrival_ns\":%" PRIu64
      ",\"decode_start_ns\":%" PRIu64 ",\"decode_end_ns\":%" PRIu64
      ",\"present_ns\":%" PRIu64 ",\"payload_bytes\":%zu"
      ",\"codec\":\"%s\",\"keyframe\":%s"
      ",\"observer\":%s,\"video_received\":%" PRIu64
      ",\"video_sequence_missing\":%" PRIu64
      ",\"decoder_input_replaced\":%" PRIu64
      ",\"decoder_output_replaced\":%" PRIu64 ",\"audio_blocks\":%" PRIu64
      ",\"audio_missing_samples\":%" PRIu64 ",\"audio_queue_clears\":%" PRIu64
      ",\"qlinq_group_packets_received\":%" PRIu64
      ",\"qlinq_group_fallbacks\":%" PRIu64 ",\"qlinq_active_group_flows\":%zu"
      ",\"qlinq_fec_objects_decoded\":%" PRIu64
      ",\"qlinq_fec_objects_lost\":%" PRIu64 "}\n",
      viewer->state.generation, timing->frame, timing->sequence,
      timing->arrival_ns, timing->decode_start_ns, timing->decode_end_ns,
      vt_ipc_now(), timing->payload_bytes,
      timing->codec_mode == VT_VIDEO_ZMBV  ? "zmbv"
      : timing->codec_mode != VT_VIDEO_RAW ? "h264"
                                           : "rgb565",
      timing->keyframe ? "true" : "false", viewer->observe ? "true" : "false",
      viewer->video_received, viewer->video_missing, worker.input_replaced,
      worker.output_replaced, viewer->blocks, viewer->audio_missing_samples,
      viewer->audio_clears, dstats.group_packets_received,
      dstats.group_fallbacks, dstats.active_group_flows,
      dstats.fec_objects_decoded, dstats.fec_objects_lost);
}

static bool present_decoded_video(client *viewer) {
  bool ok;
  const decoded_video *decoded = vt_frame_worker_take(viewer->decoder, &ok);
  if (!decoded || decoded->epoch != viewer->video_epoch) {
    return true;
  }
  if (!ok) {
    /* drop malformed decoded video frame instead of killing the client */
    return true;
  }
  if (decoded->waiting_for_keyframe) {
    uint64_t now = vt_ipc_now();
    if (viewer->requests && (!viewer->last_key_request ||
                             now - viewer->last_key_request >= 100000000)) {
      viewer->last_key_request = now;
      vt_net_request_keyframe(viewer->requests, ++viewer->send_id,
                              viewer->state.generation);
      if (viewer->trace) {
        fprintf(viewer->trace,
                "{\"event\":\"keyframe_request\",\"at_ns\":%" PRIu64
                ",\"sequence\":%" PRIu64 "}\n",
                now, decoded->timing.sequence);
      }
    }
    return true;
  }
  const vt_video *frame = &decoded->frame;
  if (viewer->have_video && frame->index <= viewer->video_index) {
    return true;
  }
  if (viewer->observe) {
    trace_presentation(viewer, &decoded->timing);
    return observe_frame(viewer, frame, decoded->timing.sequence);
  }
  double dec_ms = (double)(decoded->timing.decode_end_ns -
                           decoded->timing.decode_start_ns) /
                  1000000.0;
  vt_client_perf_note_video(&viewer->perf, vt_ipc_now(),
                            decoded->timing.payload_bytes, dec_ms);
  viewer->video_index = frame->index;
  viewer->presentation = decoded->timing;
  viewer->have_video = viewer->new_frame = viewer->dirty = true;
  for (size_t i = 0; i < frame->echo_count; i++) {
    viewer->echo[i] = frame->echoes[i].sequence;
  }
  if (!viewer->texture || frame->width != viewer->texture_w ||
      frame->height != viewer->texture_h) {
    return true;
  }
  return SDL_UpdateTexture(viewer->texture, NULL, frame->pixels,
                           (int)frame->pitch_bytes);
}

static void submit_video(client *viewer, const vt_net_state *state,
                         vt_video_codec codec_mode, uint64_t epoch,
                         uint64_t sequence, uint64_t arrival_ns,
                         const uint8_t *bytes, size_t length) {
  video_record *record = vt_frame_worker_input(viewer->decoder);
  record->state = *state;
  record->codec_mode = codec_mode;
  record->epoch = epoch;
  record->sequence = sequence;
  record->arrival_ns = arrival_ns;
  record->length = length;
  memcpy(record->bytes, bytes, length);
  vt_frame_worker_submit(viewer->decoder);
}

static void pump_predictive_queue(client *viewer) {
  while (viewer->predictive_count &&
         !vt_frame_worker_input_pending(viewer->decoder)) {
    queued_predictive *item =
        &viewer->predictive_queue[viewer->predictive_head];
    viewer->predictive_head = (viewer->predictive_head + 1) % PREDICTIVE_QUEUE;
    viewer->predictive_count--;
    if (item->epoch == viewer->video_epoch) {
      submit_video(viewer, &item->state, item->codec_mode, item->epoch,
                   item->sequence, item->arrival_ns, item->bytes, item->length);
    }
    free(item->bytes);
    item->bytes = NULL;
  }
}

static bool play_audio(client *viewer, const uint8_t *bytes, size_t length);

static bool queue_protected_audio(client *viewer, const uint8_t *bytes,
                                  size_t length) {
  if (length <= VT_IPC_HEADER + 8 ||
      length > sizeof(viewer->audio_reorder[0].bytes)) {
    return false;
  }
  uint64_t first = vt_get64(bytes + VT_IPC_HEADER);
  if (viewer->have_audio_sample && first < viewer->next_audio_sample) {
    return true;
  }
  size_t count = viewer->audio_reorder_count;
  size_t at = 0;
  while (at < count && viewer->audio_reorder[at].first_sample < first) {
    at++;
  }
  if (at < count && viewer->audio_reorder[at].first_sample == first) {
    return true;
  }
  if (count == PROTECTED_AUDIO_QUEUE) {
    if (at == 0) {
      return play_audio(viewer, bytes, length);
    }
    pending_audio *oldest = &viewer->audio_reorder[0];
    if (!play_audio(viewer, oldest->bytes, oldest->length)) {
      return false;
    }
    count--;
    memmove(oldest, oldest + 1, count * sizeof(*oldest));
    viewer->audio_reorder_count = count;
    at--;
  }
  memmove(&viewer->audio_reorder[at + 1], &viewer->audio_reorder[at],
          (count - at) * sizeof(viewer->audio_reorder[0]));
  pending_audio *packet = &viewer->audio_reorder[at];
  packet->first_sample = first;
  packet->received_at = vt_ipc_now();
  packet->length = length;
  memcpy(packet->bytes, bytes, length);
  viewer->audio_reorder_count = count + 1;
  return true;
}

static bool pump_protected_audio(client *viewer) {
  const uint64_t hold_ns = PROTECTED_AUDIO_WAIT_MS * UINT64_C(1000000);
  uint64_t now = vt_ipc_now();
  while (viewer->audio_reorder_count) {
    pending_audio *packet = &viewer->audio_reorder[0];
    bool in_order = viewer->have_audio_sample &&
                    packet->first_sample == viewer->next_audio_sample;
    if (!in_order && now - packet->received_at < hold_ns &&
        viewer->audio_reorder_count < PROTECTED_AUDIO_QUEUE) {
      break;
    }
    if (!play_audio(viewer, packet->bytes, packet->length)) {
      return false;
    }
    viewer->audio_reorder_count--;
    memmove(packet, packet + 1, viewer->audio_reorder_count * sizeof(*packet));
  }
  return true;
}

static bool receive_media(client *viewer, const qlinq_event_t *event) {
  if (event->content_type == QLINQ_CONTENT_VIDEO) {
    if (event->record.size > sizeof(((video_record *)0)->bytes)) {
      return false;
    }
    uint64_t sequence = event->record.sequence;
    if (sequence <= viewer->last_received_sequence) {
      return true;
    }
    if (viewer->last_received_sequence &&
        sequence > viewer->last_received_sequence + 1) {
      viewer->video_missing += sequence - viewer->last_received_sequence - 1;
    }
    viewer->last_received_sequence = sequence;
    viewer->video_received++;
    uint64_t arrival = vt_ipc_now();
    const uint8_t *bytes = event->record.data;
    uint16_t kind = vt_get16(bytes + 6);
    vt_video_codec codec_mode =
        kind == VT_NET_ZMBV_KIND ? VT_VIDEO_ZMBV
        : kind == VT_NET_H264_KIND
            ? (viewer->codec_mode == VT_VIDEO_H264_444 ? VT_VIDEO_H264_444
                                                       : VT_VIDEO_H264)
            : VT_VIDEO_RAW;
    if (codec_mode != VT_VIDEO_RAW) {
      pump_predictive_queue(viewer);
      if (!viewer->predictive_count &&
          !vt_frame_worker_input_pending(viewer->decoder)) {
        submit_video(viewer, &viewer->state, codec_mode, viewer->video_epoch,
                     sequence, arrival, bytes, event->record.size);
        return true;
      }
      vt_video probe;
      const uint8_t *payload;
      size_t payload_length;
      bool key = false;
      bool is_key =
          vt_net_predictive_payload(&viewer->state, bytes, event->record.size,
                                    &probe, &payload, &payload_length, &key) &&
          key;
      if (is_key) {
        clear_predictive_queue(viewer);
        submit_video(viewer, &viewer->state, codec_mode, viewer->video_epoch,
                     sequence, arrival, bytes, event->record.size);
        return true;
      }
      if (viewer->predictive_count == PREDICTIVE_QUEUE) {
        clear_predictive_queue(viewer);
      }
      uint8_t *copy = malloc(event->record.size);
      if (!copy) {
        return false;
      }
      memcpy(copy, bytes, event->record.size);
      size_t slot = (viewer->predictive_head + viewer->predictive_count++) %
                    PREDICTIVE_QUEUE;
      viewer->predictive_queue[slot] = (queued_predictive){
          .state = viewer->state,
          .codec_mode = codec_mode,
          .epoch = viewer->video_epoch,
          .sequence = sequence,
          .arrival_ns = arrival,
          .length = event->record.size,
          .bytes = copy,
      };
      return true;
    }
    submit_video(viewer, &viewer->state, VT_VIDEO_RAW, viewer->video_epoch,
                 sequence, arrival, bytes, event->record.size);
    return true;
  }
  const uint8_t *bytes = event->record.data;
  if (viewer->protected_audio && vt_get16(bytes + 6) == VT_NET_OPUS_KIND) {
    return queue_protected_audio(viewer, bytes, event->record.size);
  }
  return play_audio(viewer, bytes, event->record.size);
}

static bool play_audio(client *viewer, const uint8_t *bytes, size_t length) {
  bool opus = vt_get16(bytes + 6) == VT_NET_OPUS_KIND;
  bool buffered = viewer->protected_audio && opus;
  vt_audio block;
  uint64_t missing = 0;
  if (opus) {
    size_t metadata = VT_IPC_HEADER + 8;
    if (length <= metadata || length > metadata + VT_OPUS_PACKET_MAX) {
      return false;
    }
    uint64_t first = vt_get64(bytes + VT_IPC_HEADER);
    if (viewer->have_audio_sample && first < viewer->next_audio_sample) {
      return true;
    }
    if (viewer->have_audio_sample) {
      missing = first - viewer->next_audio_sample;
    }
    if (missing > 3 * VT_OPUS_SAMPLES || missing % VT_OPUS_SAMPLES) {
      vt_opus_close(&viewer->opus_decoder);
    }
    block = (vt_audio){.samples = viewer->pcm,
                       .frame_count = VT_OPUS_SAMPLES,
                       .first_sample = first};
  } else {
    vt_ipc_rx rx = {
        .header = {.kind = VT_IPC_AUDIO, .length = vt_get32(bytes)},
        .payload = (uint8_t *)bytes + VT_IPC_HEADER,
    };
    if (rx.header.length < 20 ||
        !vt_ipc_decode_audio(&rx, viewer->pcm, &block)) {
      return true;
    }
    if (viewer->have_audio_sample &&
        block.first_sample > viewer->next_audio_sample) {
      missing = block.first_sample - viewer->next_audio_sample;
    }
  }
  uint32_t audio_rate = opus ? VT_OPUS_RATE : viewer->state.manifest.audio_rate;
  if (!audio_rate || audio_rate > 192000) {
    return false;
  }
  if (!viewer->audio) {
    SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, (int)audio_rate};
    viewer->audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                              &spec, NULL, NULL);
    if (!viewer->audio ||
        (!buffered && !SDL_ResumeAudioStreamDevice(viewer->audio))) {
      return false;
    }
    viewer->audio_started = !buffered;
    apply_audio_gain(viewer);
  }
  int queued = SDL_GetAudioStreamQueued(viewer->audio);
  unsigned max_queue_ms =
      buffered ? PROTECTED_AUDIO_MAX_QUEUE_MS : AUDIO_QUEUE_MS;
  uint64_t max_queued = (uint64_t)audio_rate * 4 * max_queue_ms / 1000;
  if (queued > 0 && (uint64_t)queued > max_queued) {
    viewer->audio_clears++;
    SDL_ClearAudioStream(viewer->audio);
    queued = 0;
  }
  if (buffered && viewer->audio_started && queued >= 0) {
    int queued_ms = queued / (VT_OPUS_RATE * 4 / 1000);
    /* keep a reserve for repaired packets and absorb small clock drift */
    float ratio = queued_ms < PROTECTED_AUDIO_LOW_MS    ? 0.98f
                  : queued_ms > PROTECTED_AUDIO_HIGH_MS ? 1.02f
                                                        : 1.0f;
    if (!SDL_SetAudioStreamFrequencyRatio(viewer->audio, ratio)) {
      return false;
    }
  }
  if (opus) {
    if (missing && missing <= 3 * VT_OPUS_SAMPLES &&
        missing % VT_OPUS_SAMPLES == 0) {
      for (uint64_t skipped = 0; skipped < missing;
           skipped += VT_OPUS_SAMPLES) {
        if (!vt_opus_decode(&viewer->opus_decoder, NULL, 0, viewer->pcm) ||
            !SDL_PutAudioStreamData(viewer->audio, viewer->pcm,
                                    VT_OPUS_SAMPLES * 4)) {
          return false;
        }
      }
    }
    if (!vt_opus_decode(&viewer->opus_decoder, bytes + VT_IPC_HEADER + 8,
                        length - VT_IPC_HEADER - 8, viewer->pcm)) {
      return true;
    }
  }
  vt_client_perf_note_audio(&viewer->perf, vt_ipc_now(), length);
  viewer->blocks++;
  viewer->audio_missing_samples += missing;
  viewer->have_audio_sample = true;
  viewer->next_audio_sample = block.first_sample + block.frame_count;
  if (!SDL_PutAudioStreamData(viewer->audio, block.samples,
                              (int)(block.frame_count * 4))) {
    return false;
  }
  if (buffered && !viewer->audio_started &&
      SDL_GetAudioStreamQueued(viewer->audio) >=
          VT_OPUS_RATE * 4 * PROTECTED_AUDIO_START_MS / 1000) {
    if (!SDL_ResumeAudioStreamDevice(viewer->audio)) {
      return false;
    }
    viewer->audio_started = true;
  }
  if (viewer->trace) {
    fprintf(viewer->trace,
            "{\"event\":\"audio_rx\",\"generation\":%" PRIu64
            ",\"at_ns\":%" PRIu64 ",\"codec\":\"%s\",\"sample_rate\":%u"
            ",\"first_sample\":%" PRIu64
            ",\"samples\":%zu,\"missing_samples\":%" PRIu64
            ",\"queued_bytes_before\":%d,\"queue_clears\":%" PRIu64 "}\n",
            viewer->state.generation, vt_ipc_now(), opus ? "opus" : "pcm",
            audio_rate, block.first_sample, block.frame_count, missing, queued,
            viewer->audio_clears);
  }
  return true;
}

static bool receive(client *viewer, const qlinq_event_t *event) {
  if (event->type == QLINQ_EVENT_PEER_READY) {
    bool was_reconnecting = viewer->reconnecting;
    viewer->ready = viewer->joined = viewer->dirty = true;
    viewer->reconnecting = false;
    viewer->have_welcome = false;
    viewer->hello_retry_at = 0;
    puts(viewer->observe ? "{\"v\":1,\"event\":\"connected\"}"
                         : "QLINQ connected");
    if (was_reconnecting) {
      push_toast(viewer, VT_TOAST_INFO, "Reconnected to session");
    }
  } else if (event->type == QLINQ_EVENT_PEER_DISCONNECTED && viewer->invited &&
             viewer->joined &&
             (!event->disconnect.reason ||
              (strcmp(event->disconnect.reason, "membership removed") &&
               strcmp(event->disconnect.reason, "membership reattached")))) {
    if (viewer->ready) {
      viewer->ready = viewer->have_state = false;
      viewer->reconnecting = true;
      viewer->reconnect_since_ns = vt_ipc_now();
      viewer->connect_deadline =
          viewer->reconnect_since_ns + UINT64_C(15000000000);
      if (viewer->frame_deadline &&
          viewer->frame_deadline < viewer->connect_deadline) {
        viewer->frame_deadline = viewer->connect_deadline;
      }
      if (viewer->video_stream) {
        qlinq_stream_close(viewer->video_stream);
        viewer->video_stream = NULL;
      }
      if (viewer->audio_stream) {
        qlinq_stream_close(viewer->audio_stream);
        viewer->audio_stream = NULL;
      }
      if (viewer->audio) {
        SDL_DestroyAudioStream(viewer->audio);
        viewer->audio = NULL;
      }
      clear_predictive_queue(viewer);
      vt_opus_close(&viewer->opus_decoder);
      clear_grant(viewer);
      viewer->pending = (vt_net_request){0};
      viewer->claim_at = 0;
      viewer->compact_video = false;
      viewer->codec_mode = VT_VIDEO_RAW;
      viewer->protected_audio = viewer->audio_started = false;
      viewer->audio_reorder_count = 0;
      viewer->have_audio_sample = false;
      viewer->video_epoch++;
      viewer->dirty = true;
      puts(viewer->observe ? "{\"v\":1,\"event\":\"reconnecting\"}"
                           : "QLINQ reconnecting");
    }
  } else if (event->type == QLINQ_EVENT_PEER_REJECTED ||
             event->type == QLINQ_EVENT_PEER_DISCONNECTED ||
             event->type == QLINQ_EVENT_ERROR) {
    char friendly[160], safe_msg[160] = {0};
    vt_friendly_disconnect_error(
        viewer->invited, viewer->joined || event->disconnect.was_ready,
        event->disconnect.reason, event->message, friendly, sizeof(friendly));
    for (size_t i = 0; friendly[i]; i++) {
      unsigned char c = (unsigned char)friendly[i];
      if (c < 32 || c > 126) {
        friendly[i] = '?';
      }
    }
    if (event->message) {
      size_t out = 0;
      for (const unsigned char *p = (const unsigned char *)event->message;
           *p && out + 1 < sizeof(safe_msg); p++) {
        if (*p >= 32 && *p <= 126) {
          safe_msg[out++] = (char)*p;
        }
      }
      safe_msg[out] = '\0';
    }
    fprintf(stderr, "%s%s%s\n", friendly, safe_msg[0] ? ": " : "", safe_msg);
    if (viewer->from_launch) {
      snprintf(viewer->launch_error, sizeof(viewer->launch_error), "%s",
               friendly);
      viewer->return_to_launch = true;
      return true;
    }
    return false;
  } else if (event->type == QLINQ_EVENT_RECORD) {
    if (event->content_type == QLINQ_CONTENT_DATA) {
      vt_net_state state;
      vt_net_decision decision;
      vt_net_welcome welcome;
      vt_net_roster roster;
      if (vt_net_advertises_protected_audio(&event->record)) {
#ifdef VT_WITH_CODECS
        if (!viewer->protected_audio) {
          viewer->protected_audio = true;
          if (viewer->audio_stream) {
            qlinq_stream_close(viewer->audio_stream);
            viewer->audio_stream = NULL;
            if (viewer->audio) {
              SDL_DestroyAudioStream(viewer->audio);
              viewer->audio = NULL;
            }
            viewer->have_audio_sample = false;
            viewer->audio_reorder_count = 0;
            viewer->audio_started = false;
            vt_opus_close(&viewer->opus_decoder);
            if (viewer->have_state && !viewer->observe) {
              return subscribe_audio_if_needed(viewer);
            }
          }
        }
#endif
        return true;
      }
      vt_video_codec mode = vt_net_advertised_codec(&event->record);
      if (mode != VT_VIDEO_RAW) {
        if (viewer->codec_mode != mode && vt_predictive_can_decode(mode)) {
          viewer->codec_mode = mode;
          if (viewer->video_stream) {
            qlinq_stream_close(viewer->video_stream);
            viewer->video_stream = NULL;
          }
          if (viewer->audio_stream) {
            qlinq_stream_close(viewer->audio_stream);
            viewer->audio_stream = NULL;
          }
          if (viewer->have_state) {
            return refresh_playback(viewer);
          }
        }
        return true;
      }
      if (vt_net_advertises_compact_video(&event->record)) {
        if (!viewer->compact_video) {
          viewer->compact_video = true;
          if (viewer->video_stream && !uses_predictive(viewer)) {
            qlinq_stream_close(viewer->video_stream);
            viewer->video_epoch++;
            viewer->last_received_sequence = 0;
            return subscribe_video(viewer);
          }
        }
        return true;
      }
      if (vt_net_decode_state(&event->record, &state)) {
        return apply_state(viewer, &state);
      }
      if (vt_net_decode_roster(&event->record, &roster)) {
        if (viewer->have_roster && !viewer->observe) {
          vt_roster_diff_notify(&viewer->toasts, &viewer->roster, &roster,
                                vt_ipc_now());
        }
        viewer->roster = roster;
        viewer->have_roster = true;
        viewer->dirty = true;
        return true;
      }
      if (vt_net_decode_welcome(&event->record, &welcome)) {
        if (welcome.participant == viewer->id) {
          viewer->have_welcome = true;
          viewer->member_id = welcome.member_id;
          viewer->can_play = welcome.can_play;
          if (!viewer->can_play) {
            viewer->seat = 0;
            viewer->want_any_seat = false;
            viewer->occupied_notified = false;
          }
          viewer->dirty = true;
        }
        return true;
      }
      if (vt_net_decode_decision(&event->record, &decision)) {
        apply_decision(viewer, &decision);
      }
    } else if ((event->stream == viewer->video_stream ||
                event->stream == viewer->audio_stream) &&
               wants_app(viewer) &&
               vt_net_media_current(&viewer->state, event)) {
      return receive_media(viewer, event);
    }
  }
  return true;
}

static bool begin_ui_layer(client *viewer) {
  int w = 0, h = 0;
  SDL_GetRenderOutputSize(viewer->renderer, &w, &h);
  if (w < 320 || h < 240) {
    w = UI_CANVAS_W;
    h = UI_CANVAS_H;
  }
  return SDL_SetRenderDrawBlendMode(viewer->renderer, SDL_BLENDMODE_BLEND) &&
         SDL_SetRenderLogicalPresentation(viewer->renderer, UI_CANVAS_W,
                                          UI_CANVAS_H,
                                          SDL_LOGICAL_PRESENTATION_LETTERBOX) &&
         SDL_SetRenderScale(viewer->renderer, 2.0f, 2.0f);
}

static void end_ui_layer(client *viewer) {
  SDL_SetRenderScale(viewer->renderer, 1.0f, 1.0f);
  if (!viewer->in_launch && wants_app(viewer) && viewer->state.manifest.width &&
      viewer->state.manifest.height) {
    apply_logical_presentation(viewer, (int)viewer->state.manifest.width,
                               (int)viewer->state.manifest.height);
  }
}

static bool paint_box(SDL_Renderer *r, SDL_FRect rect, uint8_t br, uint8_t bg,
                      uint8_t bb, uint8_t ba) {
  SDL_SetRenderDrawColor(r, br, bg, bb, ba);
  if (!SDL_RenderFillRect(r, &rect)) {
    return false;
  }
  SDL_SetRenderDrawColor(r, 94, 129, 172, ba);
  return SDL_RenderRect(r, &rect);
}

static bool paint_launch(client *viewer) {
  SDL_Renderer *r = viewer->renderer;
  if (!begin_ui_layer(viewer)) {
    return false;
  }
  SDL_SetRenderDrawColor(r, 236, 239, 244, 255);
  SDL_RenderDebugText(r, 156, 36, "VULTITAP");
  SDL_SetRenderDrawColor(r, 143, 188, 187, 255);
  SDL_RenderDebugText(r, 86, 52, "Pass a controller across the internet");

  static const char *const buttons[] = {
      "Paste invitation (Ctrl+V)",
      "Open invite file (.vti)",
      "Settings",
      "Quit",
  };
  for (int i = 0; i < 4; i++) {
    float y = 84.0f + (float)i * 28.0f;
    SDL_FRect box = {80, y, 224, 22};
    bool sel = viewer->launch_cursor == i;
    paint_box(r, box, sel ? 67 : 52, sel ? 76 : 60, sel ? 94 : 74, 255);
    SDL_SetRenderDrawColor(r, sel ? 136 : 229, sel ? 192 : 233, sel ? 208 : 240,
                           255);
    SDL_RenderDebugText(r, 94, y + 7.0f, buttons[i]);
  }

  SDL_SetRenderDrawColor(r, 94, 129, 172, 180);
  SDL_RenderLine(r, 80, 206, 304, 206);

  if (viewer->pad) {
    const char *name = SDL_GetGamepadName(viewer->pad);
    SDL_SetRenderDrawColor(r, 163, 190, 140, 255);
    SDL_RenderDebugText(r, 84, 218, "Controller connected");
    SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
    SDL_RenderDebugTextFormat(r, 84, 232, "%.32s", name ? name : "Gamepad");
  } else {
    SDL_SetRenderDrawColor(r, 180, 186, 198, 255);
    SDL_RenderDebugText(r, 84, 218, "No controller detected");
    SDL_RenderDebugText(r, 84, 232, "Keyboard ready (drop .vti to join)");
  }

  if (viewer->launch_error[0]) {
    SDL_FRect err = {32, 260, 320, 28};
    paint_box(r, err, 84, 42, 48, 240);
    SDL_SetRenderDrawColor(r, 240, 180, 180, 255);
    SDL_RenderDebugTextFormat(r, 40, 270, "%.38s", viewer->launch_error);
  }

  SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
  SDL_RenderDebugText(r, 64, 308, "Up/Down + Enter or D-Pad + A");
  end_ui_layer(viewer);
  return true;
}

static bool paint_connecting(client *viewer) {
  SDL_Renderer *r = viewer->renderer;
  if (!begin_ui_layer(viewer)) {
    return false;
  }
  SDL_FRect card = {52, 68, 280, 184};
  paint_box(r, card, 40, 46, 58, 235);
  SDL_SetRenderDrawColor(r, 236, 239, 244, 255);
  SDL_RenderDebugText(r, 68, 84, "Joining session");
  if (viewer->remote_host[0]) {
    SDL_SetRenderDrawColor(r, 143, 188, 187, 255);
    SDL_RenderDebugTextFormat(r, 68, 100, "%s:%u", viewer->remote_host,
                              (unsigned)viewer->remote_port);
  }
  const char *s1 = viewer->ready ? "[ok]" : "[..]";
  bool accepted = viewer->ready && (!viewer->invited || viewer->have_welcome);
  const char *s1b = accepted ? "[ok]" : "[..]";
  const char *s2 = viewer->have_state && wants_app(viewer) ? "[ok]" : "[..]";
  const char *s3 = viewer->grant.lease                       ? "[ok]"
                   : (viewer->seat || viewer->want_any_seat) ? "[..]"
                                                             : "[ok]";
  SDL_SetRenderDrawColor(r, viewer->ready ? 163 : 216,
                         viewer->ready ? 190 : 222, viewer->ready ? 140 : 233,
                         255);
  SDL_RenderDebugTextFormat(r, 68, 126, "%s Host verified", s1);
  SDL_SetRenderDrawColor(r, accepted ? 163 : 216, accepted ? 190 : 222,
                         accepted ? 140 : 233, 255);
  SDL_RenderDebugTextFormat(r, 68, 142, "%s Invitation accepted", s1b);
  SDL_SetRenderDrawColor(r, viewer->have_state ? 163 : 216,
                         viewer->have_state ? 190 : 222,
                         viewer->have_state ? 140 : 233, 255);
  SDL_RenderDebugTextFormat(r, 68, 158, "%s Connected to %.18s", s2,
                            viewer->state.app_id[0] ? viewer->state.app_id
                                                    : "session");
  char seat_line[48];
  if (viewer->grant.lease) {
    snprintf(seat_line, sizeof(seat_line), "%s Player %u assigned", s3,
             viewer->grant.seat);
  } else if (viewer->invited && !viewer->have_welcome) {
    snprintf(seat_line, sizeof(seat_line), "[..] Checking permissions");
  } else if (viewer->seat && seat_lease(&viewer->state, viewer->seat)) {
    snprintf(seat_line, sizeof(seat_line), "[..] Player %u occupied (watching)",
             viewer->seat);
  } else if (viewer->seat) {
    snprintf(seat_line, sizeof(seat_line), "%s Claiming Player %u", s3,
             viewer->seat);
  } else if (viewer->want_any_seat && viewer->can_play) {
    if (!viewer->have_state || !wants_app(viewer) ||
        vt_find_open_seat(&viewer->state)) {
      snprintf(seat_line, sizeof(seat_line), "[..] Claiming open seat");
    } else {
      snprintf(seat_line, sizeof(seat_line),
               "[..] All seats occupied (watching)");
    }
  } else {
    snprintf(seat_line, sizeof(seat_line), "[ok] Spectating");
  }
  SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
  SDL_RenderDebugText(r, 68, 174, seat_line);
  SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
  SDL_RenderDebugText(r, 112, 212, "Starting playback...");
  SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
  SDL_RenderDebugText(r, 112, 232, "Esc or ; for menu");
  end_ui_layer(viewer);
  return true;
}

static bool paint_reconnecting(client *viewer) {
  SDL_Renderer *r = viewer->renderer;
  if (!begin_ui_layer(viewer)) {
    return false;
  }
  SDL_FRect card = {62, 116, 260, 86};
  paint_box(r, card, 38, 43, 54, 225);
  uint64_t secs =
      (vt_ipc_now() - viewer->reconnect_since_ns) / UINT64_C(1000000000);
  SDL_SetRenderDrawColor(r, 235, 203, 139, 255);
  SDL_RenderDebugText(r, 84, 132, "Connection interrupted");
  SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
  SDL_RenderDebugTextFormat(r, 84, 152, "Reconnecting... (%" PRIu64 "s)", secs);
  SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
  SDL_RenderDebugText(r, 84, 178, "Esc or ; for menu");
  end_ui_layer(viewer);
  return true;
}

static bool paint_overlay(client *viewer) {
  SDL_Renderer *r = viewer->renderer;
  if (!begin_ui_layer(viewer)) {
    return false;
  }
  SDL_FRect backdrop = {0, 0, UI_CANVAS_W / 2.0f, UI_CANVAS_H / 2.0f};
  SDL_SetRenderDrawColor(r, 18, 22, 28, viewer->in_launch ? 255 : 165);
  SDL_RenderFillRect(r, &backdrop);

  SDL_FRect card = {36, 24, 312, 288};
  paint_box(r, card, 42, 48, 60, 245);

  SDL_SetRenderDrawColor(r, 236, 239, 244, 255);
  SDL_RenderDebugText(r, 50, 36, "VULTITAP");
  if (!viewer->in_launch) {
    SDL_SetRenderDrawColor(r, viewer->ready ? 163 : 235,
                           viewer->ready ? 190 : 203, viewer->ready ? 140 : 139,
                           255);
    SDL_RenderDebugText(r, 242, 36,
                        viewer->ready ? "* Connected" : "* Reconnecting");
  }

  if (viewer->overlay == OVERLAY_MAIN) {
    SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
    SDL_RenderDebugTextFormat(r, 50, 56, "%.28s",
                              viewer->state.app_id[0] ? viewer->state.app_id
                                                      : "Session idle");
    SDL_SetRenderDrawColor(r, 180, 188, 200, 255);
    if (viewer->grant.lease) {
      SDL_RenderDebugTextFormat(r, 50, 70, "Playing as Player %u",
                                viewer->grant.seat);
    } else if (viewer->seat) {
      SDL_RenderDebugTextFormat(r, 50, 70, "Watching (Player %u)",
                                viewer->seat);
    } else if (viewer->want_any_seat && viewer->can_play) {
      SDL_RenderDebugText(r, 50, 70, "Watching (waiting for open seat)");
    } else {
      SDL_RenderDebugText(r, 50, 70, "Spectating");
    }

    vt_overlay_item items[VT_OVERLAY_MENU_MAX];
    size_t count = 0;
    build_current_menu(viewer, items, &count);
    for (size_t i = 0; i < count; i++) {
      float y = 94.0f + (float)i * 20.0f;
      if ((int)i == viewer->overlay_cursor) {
        SDL_FRect hi = {46, y - 3, 292, 16};
        SDL_SetRenderDrawColor(r, 67, 76, 94, 255);
        SDL_RenderFillRect(r, &hi);
        SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
      } else {
        SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
      }
      SDL_RenderDebugText(r, 56, y, items[i].label);
    }
  } else if (viewer->overlay == OVERLAY_PARTICIPANTS) {
    SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
    SDL_RenderDebugText(r, 50, 56, "Participants");
    if (!viewer->roster.count) {
      SDL_SetRenderDrawColor(r, 180, 188, 200, 255);
      SDL_RenderDebugText(r, 54, 84, "No participant list received yet.");
    } else {
      for (size_t i = 0; i < viewer->roster.count && i < 10; i++) {
        const vt_net_participant *p = &viewer->roster.entries[i];
        float y = 80.0f + (float)i * 18.0f;
        char role[12];
        if (p->seat) {
          snprintf(role, sizeof(role), "P%u", (unsigned)p->seat);
        } else if (p->observer) {
          strcpy(role, "Obs");
        } else {
          strcpy(role, "Watch");
        }
        char name[20];
        if (p->nickname[0]) {
          snprintf(name, sizeof(name), "%.16s", p->nickname);
        } else {
          snprintf(name, sizeof(name), "Guest #%" PRIu32, p->member_id);
        }
        SDL_SetRenderDrawColor(r, p->online ? 216 : 130, p->online ? 222 : 135,
                               p->online ? 233 : 145, 255);
        SDL_RenderDebugTextFormat(r, 52, y, "%-5s %-16s %s", role, name,
                                  !p->online ? "Offline"
                                  : p->seat  ? "Playing"
                                             : "Watching");
      }
    }
    SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
    SDL_RenderDebugText(r, 50, 290, "Esc / B to return");
  } else if (viewer->overlay == OVERLAY_AV) {
    SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
    SDL_RenderDebugText(r, 50, 56,
                        viewer->in_launch ? "Settings" : "Audio & video");
    char rows[8][48];
    snprintf(rows[0], sizeof(rows[0]), "Volume          < %3d%% >",
             viewer->prefs.volume);
    snprintf(rows[1], sizeof(rows[1]), "Mute            %s",
             viewer->mute ? "On" : "Off");
    snprintf(rows[2], sizeof(rows[2]), "Fullscreen      %s",
             viewer->prefs.fullscreen ? "On" : "Off");
    snprintf(rows[3], sizeof(rows[3]), "Integer scale   %s",
             viewer->prefs.integer_scale ? "On" : "Off");
    snprintf(rows[4], sizeof(rows[4]), "PixelArt scale  %s",
             viewer->pixel_art ? "On" : "Off");
    snprintf(rows[5], sizeof(rows[5]), "Perf overlay    %s",
             viewer->prefs.perf_hud ? "On" : "Off");
    snprintf(rows[6], sizeof(rows[6]), "Nickname        %.16s%s",
             viewer->prefs.nickname[0] ? viewer->prefs.nickname : "(none)",
             viewer->editing_nick ? "_" : "");
    snprintf(rows[7], sizeof(rows[7]), "%s",
             viewer->in_launch ? "Controller settings..." : "Back");
    for (int i = 0; i < 8; i++) {
      float y = 84.0f + (float)i * 22.0f;
      if (i == viewer->overlay_cursor) {
        SDL_FRect hi = {46, y - 3, 292, 16};
        SDL_SetRenderDrawColor(r, 67, 76, 94, 255);
        SDL_RenderFillRect(r, &hi);
        SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
      } else {
        SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
      }
      SDL_RenderDebugText(r, 54, y, rows[i]);
    }
    SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
    SDL_RenderDebugText(r, 50, 290,
                        viewer->editing_nick ? "Type name, Enter to save"
                                             : "Left/Right/Enter  Esc: Back");
  } else if (viewer->overlay == OVERLAY_CONTROLLER) {
    SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
    SDL_RenderDebugText(r, 50, 52, "Controller settings");
    const char *pad_name =
        viewer->pad ? SDL_GetGamepadName(viewer->pad) : "None (keyboard)";
    SDL_SetRenderDrawColor(r, 163, 190, 140, 255);
    SDL_RenderDebugTextFormat(r, 50, 66, "Pad: %.28s",
                              pad_name ? pad_name : "Gamepad");
    int total = VT_PAD_BUTTON_COUNT + 2;
    int start = viewer->overlay_cursor > 7 ? viewer->overlay_cursor - 7 : 0;
    for (int i = start; i < total && i < start + 10; i++) {
      float y = 86.0f + (float)(i - start) * 18.0f;
      if (i == viewer->overlay_cursor) {
        SDL_FRect hi = {46, y - 3, 292, 15};
        SDL_SetRenderDrawColor(r, 67, 76, 94, 255);
        SDL_RenderFillRect(r, &hi);
        SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
      } else {
        SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
      }
      if (i < VT_PAD_BUTTON_COUNT) {
        if (viewer->rebind_slot == i) {
          SDL_SetRenderDrawColor(r, 235, 203, 139, 255);
          SDL_RenderDebugTextFormat(r, 52, y, "%-11s Press key or button...",
                                    vt_pad_button_label((size_t)i));
        } else {
          const char *kname =
              SDL_GetScancodeName((SDL_Scancode)viewer->prefs.pad_keys[i]);
          const char *bname =
              viewer->prefs.pad_buttons[i] >= 0
                  ? SDL_GetGamepadStringForButton(
                        (SDL_GamepadButton)viewer->prefs.pad_buttons[i])
                  : "-";
          SDL_RenderDebugTextFormat(r, 52, y, "%-11s %-8.8s / %-10.10s",
                                    vt_pad_button_label((size_t)i),
                                    kname && *kname ? kname : "-",
                                    bname && *bname ? bname : "-");
        }
      } else if (i == VT_PAD_BUTTON_COUNT) {
        SDL_RenderDebugText(r, 52, y, "Reset default bindings");
      } else {
        SDL_RenderDebugText(r, 52, y, "Back");
      }
    }
    SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
    SDL_RenderDebugText(r, 50, 290, "Enter/A: Rebind   Esc/B: Back");
  } else if (viewer->overlay == OVERLAY_STATS) {
    SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
    SDL_RenderDebugText(r, 50, 56, "Connection statistics");
    qlinq_path_info_t path = {0};
    bool have_rtt = viewer->endpoint &&
                    qlinq_endpoint_get_path(viewer->endpoint, 0, &path) &&
                    path.smoothed_rtt_ms > 0;
    SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
    SDL_RenderDebugTextFormat(r, 54, 84, "Codec         %s",
                              active_codec_label(viewer));
    SDL_RenderDebugTextFormat(r, 54, 102, "Frame rate    %.1f FPS",
                              viewer->perf.fps);
    SDL_RenderDebugTextFormat(r, 54, 120, "Bitrate       %.2f Mbps",
                              viewer->perf.bitrate_mbps);
    SDL_RenderDebugTextFormat(r, 54, 138, "Decode time   %.2f ms",
                              viewer->perf.decode_ms);
    if (viewer->have_latency) {
      SDL_RenderDebugTextFormat(r, 54, 156, "Input->frame  %.1f ms",
                                viewer->latency_ms);
    } else {
      SDL_RenderDebugText(r, 54, 156, "Input->frame  -");
    }
    if (have_rtt) {
      SDL_RenderDebugTextFormat(r, 54, 174, "Path RTT      %u ms",
                                path.smoothed_rtt_ms);
    } else {
      SDL_RenderDebugText(r, 54, 174, "Path RTT      -");
    }
    SDL_RenderDebugTextFormat(r, 54, 192,
                              "Video rx/drop %" PRIu64 " / %" PRIu64,
                              viewer->video_received, viewer->video_missing);
    SDL_RenderDebugTextFormat(r, 54, 210, "Audio blocks  %" PRIu64 " (%s)",
                              viewer->blocks,
                              uses_opus(viewer) ? "Opus" : "PCM");
    SDL_RenderDebugTextFormat(r, 54, 228, "Audio clears  %" PRIu64,
                              viewer->audio_clears);
    vt_net_delivery_stats dstats = {0};
    vt_net_delivery_stats_snapshot(viewer->endpoint, &dstats);
    const char *delivery = !viewer->multicast                  ? "Unicast"
                           : dstats.group_packets_received > 0 ? "Native SSM"
                           : dstats.group_fallbacks > 0 ? "Fallback (unicast)"
                                                        : "Multicast pending";
    SDL_RenderDebugTextFormat(r, 54, 246, "Delivery      %s", delivery);
    if (viewer->multicast) {
      SDL_RenderDebugTextFormat(
          r, 54, 264, "Group rx/fb   %" PRIu64 " / %" PRIu64,
          dstats.group_packets_received, dstats.group_fallbacks);
    }
    SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
    SDL_RenderDebugText(r, 50, 290, "Esc / B to return");
  }

  end_ui_layer(viewer);
  return true;
}

static bool paint_hud_and_toasts(client *viewer, uint64_t now_ns) {
  vt_toasts_prune(&viewer->toasts, now_ns);
  bool show_perf = viewer->prefs.perf_hud && !viewer->in_launch &&
                   viewer->overlay == OVERLAY_NONE && viewer->have_video;
  if (!show_perf && !viewer->toasts.count) {
    return true;
  }
  SDL_Renderer *r = viewer->renderer;
  if (!begin_ui_layer(viewer)) {
    return false;
  }
  if (show_perf) {
    SDL_FRect pill = {8, 8, 256, 20};
    SDL_SetRenderDrawColor(r, 24, 28, 36, 185);
    SDL_RenderFillRect(r, &pill);
    SDL_SetRenderDrawColor(r, 163, 190, 140, 255);
    if (viewer->have_latency) {
      SDL_RenderDebugTextFormat(r, 14, 14, "%s %.0fFPS %.2fM %.0fms d:%" PRIu64,
                                active_codec_label(viewer), viewer->perf.fps,
                                viewer->perf.bitrate_mbps, viewer->latency_ms,
                                viewer->video_missing);
    } else {
      SDL_RenderDebugTextFormat(r, 14, 14, "%s %.0fFPS %.2fM drop:%" PRIu64,
                                active_codec_label(viewer), viewer->perf.fps,
                                viewer->perf.bitrate_mbps,
                                viewer->video_missing);
    }
  }
  for (size_t i = 0; i < viewer->toasts.count; i++) {
    const vt_toast *t = &viewer->toasts.items[i];
    uint8_t alpha = vt_toast_alpha(t, now_ns);
    if (!alpha) {
      continue;
    }
    float y = 8.0f + (float)i * 22.0f;
    float w = (float)strlen(t->text) * 8.0f + 16.0f;
    if (w > 340.0f) {
      w = 340.0f;
    }
    float x = (UI_CANVAS_W / 2.0f) - w - 8.0f;
    SDL_FRect bg = {x, y, w, 18};
    uint8_t bg_a = (uint8_t)((alpha * 215) / 255);
    SDL_SetRenderDrawColor(r, 34, 40, 52, bg_a);
    SDL_RenderFillRect(r, &bg);
    SDL_FRect accent = {x, y, 3, 18};
    if (t->level == VT_TOAST_ERROR) {
      SDL_SetRenderDrawColor(r, 191, 97, 106, alpha);
    } else if (t->level == VT_TOAST_WARN) {
      SDL_SetRenderDrawColor(r, 235, 203, 139, alpha);
    } else {
      SDL_SetRenderDrawColor(r, 136, 192, 208, alpha);
    }
    SDL_RenderFillRect(r, &accent);
    SDL_SetRenderDrawColor(r, 236, 239, 244, alpha);
    SDL_RenderDebugTextFormat(r, x + 8.0f, y + 5.0f, "%.40s", t->text);
  }
  end_ui_layer(viewer);
  return true;
}

static bool present(client *viewer) {
  uint64_t now_ns = vt_ipc_now();
  SDL_SetRenderDrawColor(viewer->renderer, 46, 52, 64, 255);
  if (!SDL_RenderClear(viewer->renderer)) {
    return false;
  }
  if (viewer->in_launch) {
    if (viewer->launch_settings) {
      if (!paint_overlay(viewer)) {
        return false;
      }
    } else if (!paint_launch(viewer)) {
      return false;
    }
  } else {
    if (viewer->have_video && viewer->texture) {
      if (!SDL_RenderTexture(viewer->renderer, viewer->texture, NULL, NULL)) {
        return false;
      }
    } else if (!viewer->reconnecting) {
      if (!paint_connecting(viewer)) {
        return false;
      }
    }
    if (viewer->reconnecting && viewer->overlay == OVERLAY_NONE) {
      if (!paint_reconnecting(viewer)) {
        return false;
      }
    }
    if (viewer->overlay != OVERLAY_NONE) {
      if (!paint_overlay(viewer)) {
        return false;
      }
    }
  }
  if (!paint_hud_and_toasts(viewer, now_ns) ||
      !SDL_RenderPresent(viewer->renderer)) {
    return false;
  }

  if (viewer->new_frame) {
    trace_presentation(viewer, &viewer->presentation);
    viewer->frames++;
    viewer->new_frame = false;
    if (viewer->follow &&
        viewer->played_generation != viewer->state.generation) {
      viewer->played_generation = viewer->state.generation;
      printf("Playing %s (generation %" PRIu64 ")\n", viewer->state.app_id,
             viewer->state.generation);
      fflush(stdout);
    }
  }
  for (size_t i = 0;
       i < viewer->state.manifest.endpoint_count && viewer->grant.lease; i++) {
    if (viewer->state.manifest.endpoints[i].seat != viewer->grant.seat) {
      continue;
    }
    uint64_t echo = viewer->echo[i];
    size_t slot = echo % INPUT_QUEUE;
    if (echo && viewer->samples[slot].sequence == echo) {
      double elapsed =
          (double)(vt_ipc_now() - viewer->samples[slot].queued_ns) / 1000000.0;
      bool changed = viewer->samples[slot].changed;
      if (changed) {
        viewer->latency_ms = elapsed;
        viewer->have_latency = true;
      }
      viewer->samples[slot].sequence = 0;
      if (viewer->trace) {
        fprintf(viewer->trace,
                "{\"event\":\"input_to_frame\",\"generation\":%" PRIu64
                ",\"input_sequence\":%" PRIu64 ",\"frame\":%" PRIu64
                ",\"changed\":%s,\"latency_ms\":%.3f}\n",
                viewer->state.generation, echo, viewer->presentation.frame,
                changed ? "true" : "false", elapsed);
      }
    }
  }
  char title[192];
  if (viewer->in_launch) {
    strcpy(title, "Vultitap");
  } else {
    const char *app = wants_app(viewer)       ? viewer->state.app_id
                      : viewer->target_app[0] ? viewer->target_app
                                              : "Connecting";
    char mode[80] = "Spectator";
    if (viewer->reconnecting) {
      strcpy(mode, "Reconnecting");
    } else if (!viewer->ready) {
      strcpy(mode, "Connecting");
    } else if (!wants_app(viewer)) {
      strcpy(mode, "Waiting for app (Esc or ;: menu)");
    } else if (viewer->seat) {
      snprintf(mode, sizeof(mode), "Player %u%s", viewer->seat,
               viewer->grant.lease                        ? ""
               : seat_lease(&viewer->state, viewer->seat) ? " (occupied)"
                                                          : " (available)");
    } else if (viewer->want_any_seat && viewer->can_play) {
      strcpy(mode, "Waiting for open seat");
    }
    const char *scaling = viewer->pixel_art ? " | PixelArt" : "";
    if (viewer->have_latency) {
      snprintf(title, sizeof(title),
               "Vultitap | %s | %s%s | %.1f ms (Esc or ;: menu)", app, mode,
               scaling, viewer->latency_ms);
    } else {
      snprintf(title, sizeof(title), "Vultitap | %s | %s%s (Esc or ;: menu)",
               app, mode, scaling);
    }
  }
  SDL_SetWindowTitle(viewer->window, title);
  viewer->dirty = false;
  return true;
}

static bool run(client *viewer, uint64_t frame_limit) {
  uint64_t deadline = vt_ipc_now() + UINT64_C(10000000000);
  if (!viewer->in_launch) {
    viewer->connect_deadline = deadline;
    viewer->frame_deadline = frame_limit ? deadline : 0;
  }
  while (!stop_requested) {
    bool quit = false;
    if (!viewer->observe && !local_events(viewer, &quit)) {
      return false;
    }
    if (quit) {
      return frame_limit == 0;
    }
    if (viewer->dialog) {
      char *selected = NULL;
      SDL_LockMutex(viewer->dialog->lock);
      if (viewer->dialog->ready) {
        selected = viewer->dialog->path;
        viewer->dialog->path = NULL;
        viewer->dialog->ready = false;
      }
      SDL_UnlockMutex(viewer->dialog->lock);
      if (selected) {
        if (selected[0] && viewer->in_launch) {
          try_open_invite_file(viewer, selected);
        }
        SDL_free(selected);
      }
    }
    if (viewer->return_to_launch) {
      viewer->return_to_launch = false;
      disconnect_session(viewer);
      viewer->in_launch = true;
      viewer->launch_settings = false;
      viewer->dirty = true;
    }

    uint64_t now = vt_ipc_now();
    if (viewer->in_launch) {
      if (viewer->toasts.count ||
          now - viewer->last_ui_tick_ns >= UINT64_C(100000000)) {
        viewer->last_ui_tick_ns = now;
        viewer->dirty = true;
      }
      if (viewer->dirty && !present(viewer)) {
        return false;
      }
      SDL_Delay(12);
      continue;
    }

    if (!service_input(viewer)) {
      fputs("Could not publish Vultitap input.\n", stderr);
      return false;
    }
    if (qlinq_service(viewer->context, viewer->predictive_count ? 1 : 4) <
        QLINQ_STATUS_OK) {
      if (stop_requested) {
        break;
      }
      fputs("QLINQ service failed.\n", stderr);
      return false;
    }
    qlinq_event_t event;
    while (qlinq_next_event(viewer->context, &event)) {
      bool ok = receive(viewer, &event);
      qlinq_event_release(&event);
      if (!ok) {
        return false;
      }
    }
    if (viewer->return_to_launch) {
      continue;
    }
    pump_predictive_queue(viewer);
    if (!pump_protected_audio(viewer) || !present_decoded_video(viewer)) {
      return false;
    }
    pump_predictive_queue(viewer);
    if (!service_requests(viewer)) {
      return false;
    }
    if (!viewer->observe) {
      vt_client_perf_tick(&viewer->perf, now);
      if (viewer->toasts.count || viewer->reconnecting ||
          viewer->overlay == OVERLAY_STATS ||
          (!viewer->have_video &&
           now - viewer->last_ui_tick_ns >= UINT64_C(100000000))) {
        viewer->last_ui_tick_ns = now;
        viewer->dirty = true;
      }
      bool relative = !gameplay_paused(viewer) && viewer->focused &&
                      viewer->grant.lease && !viewer->release &&
                      input_endpoint(viewer, VT_DEVICE_POINTER);
      if (relative != SDL_GetWindowRelativeMouseMode(viewer->window)) {
        SDL_SetWindowRelativeMouseMode(viewer->window, relative);
      }
      if (viewer->dirty && !present(viewer)) {
        return false;
      }
    }
    if (frame_limit && viewer->frames >= frame_limit &&
        (viewer->observe || viewer->mute || viewer->blocks)) {
      if (!viewer->observe) {
        printf("Presented %" PRIu64 " frames and received %" PRIu64
               " %s blocks.\n",
               viewer->frames, viewer->blocks,
               uses_opus(viewer) ? "Opus" : "PCM");
      }
      return true;
    }
    if ((!viewer->ready && vt_ipc_now() >= viewer->connect_deadline) ||
        (frame_limit && vt_ipc_now() >= viewer->frame_deadline)) {
      const char *msg =
          viewer->reconnecting
              ? "Could not reconnect to host. Check your connection."
              : "Host unreachable. Check address, port, and firewall.";
      fprintf(stderr, "%s\n", msg);
      if (viewer->from_launch) {
        snprintf(viewer->launch_error, sizeof(viewer->launch_error), "%s", msg);
        viewer->return_to_launch = true;
        continue;
      }
      return false;
    }
  }
  return frame_limit == 0;
}

static unsigned long number(const char *text) {
  char *end;
  unsigned long value = strtoul(text, &end, 10);
  return end != text && *end == '\0' && *text >= '0' && *text <= '9' ? value
                                                                     : 0;
}

static bool looks_like_vti_path(const char *arg) {
  if (!arg || !*arg || arg[0] == '-') {
    return false;
  }
  size_t len = strlen(arg);
  if (len >= 4 && !strcmp(arg + len - 4, ".vti")) {
    return true;
  }
  return access(arg, R_OK) == 0;
}

int main(int argc, char **argv) {
  vt_invite invite = {0};
  uint8_t authorization[VT_INVITE_AUTH_SIZE] = {0};
  int options = 1;
  bool launch_screen =
      argc == 1 || (argv[1][0] == '-' && strcmp(argv[1], "--invite-file") != 0);
  bool from_file =
      !launch_screen && argc > 1 && !strcmp(argv[1], "--invite-file");
  bool from_token = !launch_screen && argc > 1 && !strncmp(argv[1], "VT1-", 4);
  bool from_bare_file = !launch_screen && !from_file && !from_token &&
                        (argc == 2 || (argc > 2 && argv[2][0] == '-')) &&
                        looks_like_vti_path(argv[1]);
  bool invited = from_file || from_token || from_bare_file;
  const char *bind_address = getenv("VULTITAP_BIND_ADDRESS");
  if (bind_address && *bind_address && !vt_net_valid_ip_address(bind_address)) {
    fprintf(stderr, "Invalid VULTITAP_BIND_ADDRESS: %s\n", bind_address);
    return EXIT_FAILURE;
  }
  qlinq_endpoint_config_t config = {
      .bind_addresses = {bind_address && *bind_address ? bind_address
                                                       : "0.0.0.0"},
      .bind_address_count = 1,
      .remote_address_count = 1,
  };
  if (launch_screen) {
    options = 1;
  } else if (invited) {
    bool parsed = from_file ? argc > 2 && vt_invite_read(argv[2], &invite)
                  : from_bare_file ? vt_invite_read(argv[1], &invite)
                                   : vt_invite_decode(argv[1], &invite);
    if (!parsed) {
      fputs("Invalid VT1 invite.\n", stderr);
      return EXIT_FAILURE;
    }
    options = from_file ? 3 : 2;
    config.remote_addresses[0] = invite.address;
    config.port = invite.port;
    config.reconnect_enabled = true;
    config.idle_timeout_ms = 5000;
    memcpy(authorization, invite.credential, VT_INVITE_KEY_SIZE);
    if (!fill_random(authorization + VT_INVITE_KEY_SIZE, VT_INVITE_KEY_SIZE)) {
      explicit_bzero(authorization, sizeof(authorization));
      explicit_bzero(&invite, sizeof(invite));
      fputs("Could not generate the reconnect credential.\n", stderr);
      return EXIT_FAILURE;
    }
    config.security = (qlinq_security_config_t){
        .trust_store_pem = {invite.trust, invite.trust_size},
        .tls_server_name = invite.tls_name,
        .verify_peer = true,
        .shared_secret = authorization,
        .shared_secret_size = sizeof(authorization),
    };
  } else if (argc >= 6) {
    unsigned long port = number(argv[2]);
    const char *secret = getenv("VULTITAP_SESSION_SECRET");
    const char *server_name = getenv("VULTITAP_TLS_SERVER_NAME");
    if (!port || port > UINT16_MAX || !secret || !*secret) {
      goto usage;
    }
    options = 6;
    config.remote_addresses[0] = argv[1];
    config.port = (uint16_t)port;
    config.security = (qlinq_security_config_t){
        .certificate_file = argv[3],
        .private_key_file = argv[4],
        .trust_store_file = argv[5],
        .verify_peer = true,
        .tls_server_name = server_name && *server_name ? server_name : NULL,
        .shared_secret = secret,
        .shared_secret_size = strlen(secret),
    };
  } else {
    goto usage;
  }

  uint64_t frame_limit = 0;
  uint32_t seat = invite.seat_hint;
  bool mute = false, observe = false, follow = false, pixel_art = false;
  bool cli_mute = false, cli_pixel = false;
  const char *multicast_env = getenv("VULTITAP_MULTICAST");
  const char *multicast_iface = getenv("VULTITAP_MULTICAST_INTERFACE");
  bool multicast = false;
  bool multicast_disabled = false;
  if (multicast_env && *multicast_env) {
    if (!strcmp(multicast_env, "1")) {
      multicast = true;
    } else if (!strcmp(multicast_env, "0")) {
      multicast_disabled = true;
    } else {
      fputs("VULTITAP_MULTICAST must be 0 or 1.\n", stderr);
      goto usage;
    }
  }
  if (multicast_iface && *multicast_iface) {
    if (!multicast_disabled) {
      multicast = true;
    }
  } else {
    multicast_iface = NULL;
  }
  unsigned long sample_hz = 0;
  const char *sample_file = NULL;
  const char *cli_name = NULL;
  for (int i = options; i < argc; i++) {
    if (!strcmp(argv[i], "--observe")) {
      observe = true;
    } else if (!strcmp(argv[i], "--follow")) {
      follow = true;
    } else if (!strcmp(argv[i], "--multicast")) {
      multicast = true;
    } else if (!strcmp(argv[i], "--multicast-interface") && i + 1 < argc) {
      multicast = true;
      multicast_iface = argv[++i];
    } else if (!strcmp(argv[i], "--pixel-art")) {
      pixel_art = cli_pixel = true;
    } else if (!strcmp(argv[i], "--sample-file") && i + 1 < argc) {
      sample_file = argv[++i];
    } else if (!strcmp(argv[i], "--sample-hz") && i + 1 < argc) {
      sample_hz = number(argv[++i]);
      if (!sample_hz || sample_hz > 60) {
        goto usage;
      }
    } else if (!strcmp(argv[i], "--mute")) {
      mute = cli_mute = true;
    } else if (!strcmp(argv[i], "--name") && i + 1 < argc) {
      cli_name = argv[++i];
    } else if (!strcmp(argv[i], "--seat") && i + 1 < argc) {
      unsigned long choice = number(argv[++i]);
      seat = choice <= 2 ? (uint32_t)choice : 0;
      if (!seat) {
        goto usage;
      }
    } else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
      frame_limit = number(argv[++i]);
      if (!frame_limit) {
        goto usage;
      }
    } else {
      goto usage;
    }
  }
  if ((observe && (!invited || seat || pixel_art)) ||
      (!observe && (sample_file || sample_hz)) ||
      (launch_screen && (observe || seat || frame_limit))) {
    goto usage;
  }
  if (!launch_screen && config.remote_addresses[0] &&
      (!bind_address || !*bind_address) &&
      vt_net_same_address_family(config.remote_addresses[0], "::1")) {
    config.bind_addresses[0] = "::";
  }
  if (multicast_iface && !vt_net_valid_interface_address(multicast_iface)) {
    fprintf(stderr, "Invalid multicast interface address: %s\n",
            multicast_iface);
    goto usage;
  }
  if (!launch_screen && config.remote_addresses[0] &&
      !vt_net_same_address_family(config.bind_addresses[0],
                                  config.remote_addresses[0])) {
    fputs("Bind address and remote host must use the same IP version.\n",
          stderr);
    goto usage;
  }
  if (multicast) {
    config.group_delivery.enabled = true;
    if (multicast_iface) {
      if (!launch_screen && config.remote_addresses[0] &&
          !vt_net_same_address_family(multicast_iface,
                                      config.remote_addresses[0])) {
        fputs("Multicast interface and remote host must use the same IP "
              "version.\n",
              stderr);
        goto usage;
      }
      config.group_delivery.interface_address = multicast_iface;
    } else if (bind_address && *bind_address &&
               vt_net_valid_interface_address(bind_address)) {
      config.group_delivery.interface_address = bind_address;
    }
  }
  if (pixel_art && (!SDL_VERSION_ATLEAST(3, 4, 0) ||
                    SDL_GetVersion() < SDL_VERSIONNUM(3, 4, 0))) {
    fputs("PixelArt scaling requires SDL 3.4 or newer.\n", stderr);
    goto usage;
  }
  client *viewer = calloc(1, sizeof(*viewer));
  if (!viewer) {
    explicit_bzero(authorization, sizeof(authorization));
    explicit_bzero(&invite, sizeof(invite));
    return EXIT_FAILURE;
  }
  vt_client_prefs_defaults(&viewer->prefs);
  if (!observe && !frame_limit) {
    vt_client_prefs_load(&viewer->prefs, NULL);
  }
  if (cli_name) {
    snprintf(viewer->prefs.nickname, sizeof(viewer->prefs.nickname), "%s",
             cli_name);
  }
  if (!cli_mute && !frame_limit) {
    mute = viewer->prefs.mute;
  }
  if (!cli_pixel && !frame_limit && SDL_VERSION_ATLEAST(3, 4, 0) &&
      SDL_GetVersion() >= SDL_VERSIONNUM(3, 4, 0)) {
    pixel_art = viewer->prefs.pixel_art;
  }
  viewer->seat = seat;
  viewer->want_any_seat = invited && !observe && !seat;
  viewer->invited = invited;
  viewer->can_play = !invited;
  viewer->observe = observe;
  viewer->mute = mute;
  viewer->follow = follow;
  viewer->pixel_art = pixel_art;
  viewer->multicast = multicast;
  if (multicast_iface) {
    snprintf(viewer->multicast_interface, sizeof(viewer->multicast_interface),
             "%s", multicast_iface);
  } else if (multicast && bind_address && *bind_address &&
             strcmp(bind_address, "0.0.0.0") != 0 &&
             strcmp(bind_address, "::") != 0) {
    snprintf(viewer->multicast_interface, sizeof(viewer->multicast_interface),
             "%s", bind_address);
  }
  viewer->cli_mute_override = cli_mute;
  viewer->cli_pixel_override = cli_pixel;
  viewer->from_launch = launch_screen;
  viewer->in_launch = launch_screen;
  viewer->rebind_slot = -1;
  viewer->dirty = true;
  viewer->sample_file = sample_file;
  viewer->sample_interval = UINT64_C(1000000000) / (sample_hz ? sample_hz : 2);
  if (!follow && !observe && invited) {
    memcpy(viewer->target_app, invite.app_id, sizeof(viewer->target_app));
  }
  if (!launch_screen && config.remote_addresses[0]) {
    snprintf(viewer->remote_host, sizeof(viewer->remote_host), "%s",
             config.remote_addresses[0]);
    viewer->remote_port = config.port;
  }
  setvbuf(stdout, NULL, _IOLBF, 0);
  struct sigaction action = {.sa_handler = stop_client};
  bool ok = sigemptyset(&action.sa_mask) == 0 &&
            sigaction(SIGINT, &action, NULL) == 0 &&
            sigaction(SIGTERM, &action, NULL) == 0 && random_id(&viewer->id) &&
            (observe ||
             (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD |
                       (mute ? 0 : SDL_INIT_AUDIO)) &&
              SDL_CreateWindowAndRenderer("Vultitap", UI_CANVAS_W, UI_CANVAS_H,
                                          SDL_WINDOW_RESIZABLE, &viewer->window,
                                          &viewer->renderer)));
  if (ok && !observe) {
    viewer->dialog = calloc(1, sizeof(*viewer->dialog));
    if (viewer->dialog) {
      viewer->dialog->lock = SDL_CreateMutex();
      viewer->dialog->refs = 1;
      if (!viewer->dialog->lock) {
        free(viewer->dialog);
        viewer->dialog = NULL;
      }
    }
    ok = viewer->dialog != NULL;
    viewer->focused =
        (SDL_GetWindowFlags(viewer->window) & SDL_WINDOW_INPUT_FOCUS) != 0;
    if (viewer->prefs.fullscreen && !frame_limit) {
      SDL_SetWindowFullscreen(viewer->window, true);
    }
  }
  if (ok && !launch_screen) {
    ok = connect_qlinq(viewer, &config);
  }
  explicit_bzero(authorization, sizeof(authorization));
  explicit_bzero(&invite, sizeof(invite));
  const char *trace = getenv("VULTITAP_TRACE_FILE");
  if (ok && trace && *trace) {
    viewer->trace = fopen(trace, "w");
    if (!viewer->trace) {
      perror(trace);
      ok = false;
    }
  }
  if (ok) {
    viewer->decoder = vt_frame_worker_open(
        sizeof(video_record), sizeof(decoded_video), decode_video, viewer);
    ok = viewer->decoder && run(viewer, frame_limit);
  }
  if (!ok) {
    const char *detail = viewer->observe ? "" : SDL_GetError();
    fprintf(stderr, "Vultitap client stopped%s%s\n", *detail ? ": " : "",
            detail);
  }
  disconnect_session(viewer);
  vt_frame_worker_close(viewer->decoder);
  vt_predictive_close(&viewer->predictive_decoder);
  if (viewer->trace) {
    fclose(viewer->trace);
  }
  if (viewer->pad) {
    SDL_CloseGamepad(viewer->pad);
  }
  if (!observe) {
    SDL_DestroyRenderer(viewer->renderer);
    SDL_DestroyWindow(viewer->window);
    SDL_Quit();
  }
  dialog_state_release(viewer->dialog, true);
  free(viewer);
  return ok ? EXIT_SUCCESS : EXIT_FAILURE;

usage:
  explicit_bzero(authorization, sizeof(authorization));
  explicit_bzero(&invite, sizeof(invite));
  fprintf(stderr,
          "usage: %s [VT1-... | <file.vti> | --invite-file <path>] [--name "
          "<nick>] [--seat 1|2] [--mute] [--follow] [--multicast] "
          "[--multicast-interface <ip>] [--pixel-art] [--frames N]\n"
          "observer: use a watch invite with --observe [--multicast] "
          "[--multicast-interface <ip>] [--sample-hz N] [--sample-file PATH]\n"
          "legacy: set VULTITAP_SESSION_SECRET and run %s <IPv4 host> <port> "
          "<cert> <key> <trust> [--name <nick>] [--seat 1|2] [--mute] "
          "[--multicast] [--multicast-interface <ip>] [--pixel-art] "
          "[--frames N]\n",
          argv[0], argv[0]);
  return EXIT_FAILURE;
}
