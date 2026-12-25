#define _GNU_SOURCE

#include "client/intent_cli.h"
#include "client/prefs.h"
#include "client/runtime.h"
#include "client/ui_state.h"
#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "ipc/codec.h"
#include "media/codecs.h"
#include "platform/platform.h"

#include <SDL3/SDL.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
  AUDIO_QUEUE_MS = 100,
  PROTECTED_AUDIO_START_MS = 80,
  PROTECTED_AUDIO_MAX_QUEUE_MS = 160,
  PROTECTED_AUDIO_LOW_MS = 45,
  PROTECTED_AUDIO_HIGH_MS = 75,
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

  vt_client_runtime *rt;

  FILE *trace;
  uint64_t connect_deadline, frame_deadline, last_ui_tick_ns;
  uint64_t audio_clears;
  bool audio_started, new_frame, dirty;
  bool pixel_art;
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

  const char *sample_file;
  uint64_t sample_interval, next_sample, played_generation;
  bool discover, discovery_failed;
  uint64_t discovery_count, discovery_limit;
  vt_discovery_status selection_status;
  uint64_t selected_generation;
  vt_stream_offer selected;
  uint16_t pointer_buttons;
} client;

static volatile sig_atomic_t stop_requested;

static void stop_client(int signal_number) {
  (void)signal_number;
  stop_requested = 1;
}

static bool gameplay_paused(const client *viewer) {
  return viewer->in_launch || viewer->overlay != OVERLAY_NONE;
}

static void push_toast(client *viewer, vt_toast_level level, const char *text) {
  if (!viewer->rt->observe) {
    vt_toasts_push(&viewer->toasts, vt_ipc_now(), 0, level, text);
    viewer->dirty = true;
  }
}

static void save_prefs(const client *viewer) {
  if (!viewer->rt->observe) {
    vt_client_prefs_save(&viewer->prefs, NULL);
  }
}

static void apply_audio_gain(client *viewer) {
  if (viewer->audio) {
    float gain = viewer->rt->mute ? 0.0f : (float)viewer->prefs.volume / 100.0f;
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

static void trace_presentation(const client *viewer,
                               const vt_client_video_timing *timing) {
  if (!viewer->trace) {
    return;
  }
  vt_client_runtime *rt = viewer->rt;
  vt_frame_worker_stats worker = vt_client_get_decoder_stats(rt);
  vt_net_delivery_stats dstats = {0};
  vt_client_get_delivery_stats(rt, &dstats);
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
      rt->state.generation, timing->frame, timing->sequence, timing->arrival_ns,
      timing->decode_start_ns, timing->decode_end_ns, vt_ipc_now(),
      timing->payload_bytes,
      timing->codec_mode == VT_VIDEO_ZMBV  ? "zmbv"
      : timing->codec_mode != VT_VIDEO_RAW ? "h264"
                                           : "rgb565",
      timing->keyframe ? "true" : "false", rt->observe ? "true" : "false",
      rt->video_received, rt->video_missing, worker.input_replaced,
      worker.output_replaced, rt->blocks, rt->audio_missing_samples,
      viewer->audio_clears, dstats.group_packets_received,
      dstats.group_fallbacks, dstats.active_group_flows,
      dstats.fec_objects_decoded, dstats.fec_objects_lost);
}

static bool sample_frame(client *viewer, const vt_video *frame) {
  viewer->next_sample = frame->pts_ns > UINT64_MAX - viewer->sample_interval
                            ? UINT64_MAX
                            : frame->pts_ns + viewer->sample_interval;
  if (viewer->sample_file && !save_sample(viewer->sample_file, frame)) {
    perror("Write observer image");
    return false;
  }
  return true;
}

static bool observe_frame(client *viewer, const vt_video *frame,
                          uint64_t sequence) {
  vt_client_runtime *rt = viewer->rt;
  if (rt->have_video && sequence > rt->video_record_sequence + 1) {
    printf("{\"v\":1,\"event\":\"gap\",\"generation\":%" PRIu64
           ",\"after\":%" PRIu64 ",\"before\":%" PRIu64 "}\n",
           rt->state.generation, rt->video_index, frame->index);
  }
  if (frame->pts_ns < viewer->next_sample) {
    return true;
  }
  if (!sample_frame(viewer, frame)) {
    return false;
  }
  printf("{\"v\":1,\"event\":\"frame\",\"generation\":%" PRIu64
         ",\"frame\":%" PRIu64 ",\"pts_us\":%" PRIu64,
         rt->state.generation, frame->index, frame->pts_ns / 1000);
  printf(",\"stream\":\"%s\",\"app\":", vt_client_video_stream_name(rt));
  json_string(rt->state.app_id);
  if (viewer->sample_file) {
    printf(",\"image\":");
    json_string(viewer->sample_file);
  }
  if (rt->multicast) {
    vt_net_delivery_stats dstats = {0};
    vt_client_get_delivery_stats(rt, &dstats);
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

static void clear_texture(client *viewer) {
  if (viewer->texture) {
    SDL_DestroyTexture(viewer->texture);
    viewer->texture = NULL;
    viewer->texture_w = viewer->texture_h = 0;
  }
  viewer->new_frame = false;
}

static bool create_texture(client *viewer, uint32_t width, uint32_t height) {
  clear_texture(viewer);
  if (!apply_logical_presentation(viewer, (int)width, (int)height)) {
    return false;
  }
  viewer->texture =
      SDL_CreateTexture(viewer->renderer, SDL_PIXELFORMAT_RGB565,
                        SDL_TEXTUREACCESS_STREAMING, (int)width, (int)height);
  if (!viewer->texture || !apply_texture_scale(viewer)) {
    return false;
  }
  viewer->texture_w = width;
  viewer->texture_h = height;
  return true;
}

static bool update_texture(client *viewer, const vt_video *frame) {
  if (!viewer->texture || frame->width != viewer->texture_w ||
      frame->height != viewer->texture_h) {
    return true;
  }
  viewer->new_frame = viewer->dirty = true;
  return SDL_UpdateTexture(viewer->texture, NULL, frame->pixels,
                           (int)frame->pitch_bytes);
}

static void on_rt_connected(void *opaque, bool reconnected) {
  (void)reconnected;
  client *viewer = opaque;
  puts(viewer->rt->observe ? "{\"v\":1,\"event\":\"connected\"}"
                           : "QLINQ connected");
  viewer->dirty = true;
}

static void on_rt_reconnecting(void *opaque) {
  client *viewer = opaque;
  if (viewer->discover) {
    clear_texture(viewer);
    viewer->next_sample = 0;
    viewer->selected = (vt_stream_offer){0};
    viewer->selection_status = VT_DISCOVERY_PENDING;
  }
  viewer->connect_deadline =
      viewer->rt->reconnect_since_ns + UINT64_C(15000000000);
  if (viewer->frame_deadline &&
      viewer->frame_deadline < viewer->connect_deadline) {
    viewer->frame_deadline = viewer->connect_deadline;
  }
  viewer->dirty = true;
  puts(viewer->rt->observe ? "{\"v\":1,\"event\":\"reconnecting\"}"
                           : "QLINQ reconnecting");
}

static bool on_rt_disconnected(void *opaque, const char *friendly,
                               const char *detail) {
  client *viewer = opaque;
  fprintf(stderr, "%s%s%s\n", friendly, detail && detail[0] ? ": " : "",
          detail ? detail : "");
  if (viewer->from_launch) {
    snprintf(viewer->launch_error, sizeof(viewer->launch_error), "%s",
             friendly);
    viewer->return_to_launch = true;
    return true;
  }
  return false;
}

static bool on_rt_playback_refresh(void *opaque, bool wants_app,
                                   bool reconnecting) {
  client *viewer = opaque;
  viewer->new_frame = false;
  viewer->dirty = true;
  if (viewer->rt->observe) {
    viewer->next_sample = 0;
    return true;
  }
  if (viewer->discover) {
    return true;
  }
  const vt_manifest *manifest = &viewer->rt->state.manifest;
  if (!wants_app || !manifest->width || !manifest->height) {
    if (!reconnecting) {
      clear_texture(viewer);
      return SDL_SetRenderLogicalPresentation(
          viewer->renderer, UI_CANVAS_W, UI_CANVAS_H,
          SDL_LOGICAL_PRESENTATION_LETTERBOX);
    }
    return true;
  }
  return create_texture(viewer, manifest->width, manifest->height);
}

static void on_rt_state(void *opaque, const vt_net_state *state,
                        bool app_changed) {
  (void)app_changed;
  client *viewer = opaque;
  if (viewer->rt->observe) {
    observe_state(state);
  }
}

static bool discovery_complete(const client *viewer) {
  return viewer->discovery_limit &&
         viewer->discovery_count >= viewer->discovery_limit;
}

/* UI metadata is supplied by the remote application */
static void clean_display_text(char *text) {
  for (char *p = text; *p; p++) {
    if ((unsigned char)*p < 32 || *p == 127) {
      *p = '?';
    }
  }
}

static void on_rt_discovery(void *opaque, vt_discovery_status status,
                            const vt_stream_catalog *catalog,
                            const vt_stream_selection *selections,
                            size_t count) {
  client *viewer = opaque;
  if (viewer->discovery_failed || discovery_complete(viewer)) {
    return;
  }
  /* graphical viewing and image sampling use one logical feed */
  if (!viewer->rt->observe || viewer->sample_interval) {
    const vt_stream_offer *selected = NULL;
    viewer->selection_status = status;
    if (catalog && count == 1) {
      viewer->selection_status = selections[0].status;
      if (selections[0].count == 1 &&
          selections[0].tracks[0] < catalog->count) {
        selected = &catalog->tracks[selections[0].tracks[0]];
      }
    }
    if (!selected || viewer->selected_generation != catalog->generation ||
        viewer->selected.binding != selected->binding) {
      clear_texture(viewer);
      viewer->next_sample = 0;
    }
    viewer->selected_generation = catalog ? catalog->generation : 0;
    viewer->selected = selected ? *selected : (vt_stream_offer){0};
    clean_display_text(viewer->selected.label);
    clean_display_text(viewer->selected.stream);
    clean_display_text(viewer->selected.name);
    viewer->dirty = true;
  }
  if (!viewer->rt->observe) {
    return;
  }
  viewer->discovery_failed =
      !vt_cli_discovery(status, catalog, selections, count);
  if (!count && catalog && status == VT_DISCOVERY_READY) {
    viewer->discovery_count++;
  }
}

static void on_rt_stream_record(void *opaque, const vt_stream_offer *offer,
                                uint64_t sequence, uint64_t pts_ns,
                                const uint8_t *data, size_t size) {
  client *viewer = opaque;
  if (viewer->discovery_failed || discovery_complete(viewer)) {
    return;
  }
  viewer->discovery_failed = !vt_cli_record(viewer->rt->state.generation, offer,
                                            sequence, pts_ns, data, size);
  viewer->discovery_count++;
}

static bool on_rt_stream_video(void *opaque, const vt_stream_offer *offer,
                               const vt_video *frame, uint64_t sequence) {
  client *viewer = opaque;
  if (viewer->discovery_failed || discovery_complete(viewer)) {
    return true;
  }
  const vt_net_state *state = &viewer->rt->state;
  if (!viewer->rt->observe) {
    viewer->discovery_count++;
    if (!viewer->texture &&
        !create_texture(viewer, frame->width, frame->height)) {
      return false;
    }
    return update_texture(viewer, frame);
  }
  if (viewer->sample_interval) {
    if (frame->pts_ns < viewer->next_sample) {
      return true;
    }
    if (!sample_frame(viewer, frame)) {
      return false;
    }
  }
  viewer->discovery_count++;
  return vt_cli_frame(state->generation, offer, sequence, frame, state->app_id,
                      viewer->sample_file);
}

static void on_rt_roster(void *opaque, const vt_net_roster *prev,
                         bool have_prev, const vt_net_roster *next) {
  client *viewer = opaque;
  if (have_prev && !viewer->rt->observe) {
    vt_roster_diff_notify(&viewer->toasts, prev, next, vt_ipc_now());
  }
}

static void on_rt_toast(void *opaque, vt_toast_level level, const char *text) {
  push_toast(opaque, level, text);
}

static void on_rt_seat_claimed(void *opaque, const vt_grant *grant) {
  (void)opaque;
  printf("Claimed seat %u in generation %" PRIu64 "\n", grant->seat,
         grant->generation);
}

static bool on_rt_video_frame(void *opaque, const vt_video *frame,
                              const vt_client_video_timing *timing) {
  client *viewer = opaque;
  if (viewer->rt->observe) {
    trace_presentation(viewer, timing);
    return observe_frame(viewer, frame, timing->sequence);
  }
  return update_texture(viewer, frame);
}

static bool on_rt_audio_prepare(void *opaque) {
  (void)opaque;
  if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO)) {
    return SDL_InitSubSystem(SDL_INIT_AUDIO);
  }
  return true;
}

static void on_rt_audio_reset(void *opaque) {
  client *viewer = opaque;
  if (viewer->audio) {
    SDL_DestroyAudioStream(viewer->audio);
    viewer->audio = NULL;
  }
  viewer->audio_started = false;
}

static bool on_rt_audio_block(void *opaque, const vt_audio *block,
                              uint32_t sample_rate, bool opus,
                              bool protected_audio, bool concealed,
                              uint64_t missing_samples, size_t wire_bytes) {
  (void)wire_bytes;
  client *viewer = opaque;
  bool buffered = protected_audio && opus;
  if (!viewer->audio) {
    SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, (int)sample_rate};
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
  if (!concealed) {
    unsigned max_queue_ms =
        buffered ? PROTECTED_AUDIO_MAX_QUEUE_MS : AUDIO_QUEUE_MS;
    uint64_t max_queued = (uint64_t)sample_rate * 4 * max_queue_ms / 1000;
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
  }
  if (!SDL_PutAudioStreamData(viewer->audio, block->samples,
                              (int)(block->frame_count * 4))) {
    return false;
  }
  if (!concealed && buffered && !viewer->audio_started &&
      SDL_GetAudioStreamQueued(viewer->audio) >=
          VT_OPUS_RATE * 4 * PROTECTED_AUDIO_START_MS / 1000) {
    if (!SDL_ResumeAudioStreamDevice(viewer->audio)) {
      return false;
    }
    viewer->audio_started = true;
  }
  if (!concealed && viewer->trace) {
    fprintf(viewer->trace,
            "{\"event\":\"audio_rx\",\"generation\":%" PRIu64
            ",\"at_ns\":%" PRIu64 ",\"codec\":\"%s\",\"sample_rate\":%u"
            ",\"first_sample\":%" PRIu64
            ",\"samples\":%zu,\"missing_samples\":%" PRIu64
            ",\"queued_bytes_before\":%d,\"queue_clears\":%" PRIu64 "}\n",
            viewer->rt->state.generation, vt_ipc_now(), opus ? "opus" : "pcm",
            sample_rate, block->first_sample, block->frame_count,
            missing_samples, queued, viewer->audio_clears);
  }
  return true;
}

static void on_rt_input_latency(void *opaque, uint64_t input_sequence,
                                uint64_t frame_index, bool changed,
                                double latency_ms) {
  client *viewer = opaque;
  if (viewer->trace) {
    fprintf(viewer->trace,
            "{\"event\":\"input_to_frame\",\"generation\":%" PRIu64
            ",\"input_sequence\":%" PRIu64 ",\"frame\":%" PRIu64
            ",\"changed\":%s,\"latency_ms\":%.3f}\n",
            viewer->rt->state.generation, input_sequence, frame_index,
            changed ? "true" : "false", latency_ms);
  }
}

static void on_rt_dirty(void *opaque) {
  client *viewer = opaque;
  viewer->dirty = true;
}

static uint16_t poll_pad_held(const client *viewer) {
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
  return held;
}

static void latch_pad_press(client *viewer, SDL_Scancode key,
                            SDL_GamepadButton button) {
  if (gameplay_paused(viewer)) {
    return;
  }
  for (size_t i = 0; i < VT_PAD_BUTTON_COUNT; i++) {
    bool key_match = key != SDL_SCANCODE_UNKNOWN &&
                     (uint16_t)key == viewer->prefs.pad_keys[i];
    bool btn_match = button != SDL_GAMEPAD_BUTTON_INVALID &&
                     viewer->prefs.pad_buttons[i] >= 0 &&
                     (int)button == (int)viewer->prefs.pad_buttons[i];
    if (key_match || btn_match) {
      vt_client_latch_pad_bits(viewer->rt, (uint16_t)(1u << i));
      break;
    }
  }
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
    viewer->pointer_buttons = 0;
    vt_client_neutralize_input(viewer->rt);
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
  vt_client_set_paused(viewer->rt, gameplay_paused(viewer));
  viewer->dirty = true;
}

static void disconnect_session(client *viewer) {
  vt_client_disconnect(viewer->rt);
  clear_texture(viewer);
  if (viewer->audio) {
    SDL_DestroyAudioStream(viewer->audio);
    viewer->audio = NULL;
  }
  if (viewer->window) {
    SDL_StopTextInput(viewer->window);
    SDL_SetWindowRelativeMouseMode(viewer->window, false);
  }
  viewer->audio_clears = 0;
  viewer->audio_started = false;
  viewer->played_generation = 0;
  viewer->pointer_buttons = 0;
  viewer->overlay = OVERLAY_NONE;
  viewer->editing_nick = false;
  viewer->rebind_slot = -1;
  vt_client_set_paused(viewer->rt, gameplay_paused(viewer));
}

static bool start_invite_session(client *viewer, const vt_invite *invite) {
  if (!vt_client_connect_invite(viewer->rt, invite, viewer->launch_error,
                                sizeof(viewer->launch_error))) {
    viewer->dirty = true;
    return false;
  }
  viewer->in_launch = false;
  viewer->launch_settings = false;
  viewer->launch_error[0] = '\0';
  viewer->connect_deadline = vt_ipc_now() + UINT64_C(10000000000);
  vt_client_set_paused(viewer->rt, false);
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
  vt_secure_zero(&invite, sizeof(invite));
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
  vt_secure_zero(clip, clip_len);
  SDL_free(clip);
  if (!parsed) {
    snprintf(viewer->launch_error, sizeof(viewer->launch_error),
             "Clipboard does not contain a valid VT1-... invitation token.");
    viewer->dirty = true;
    return false;
  }
  bool ok = start_invite_session(viewer, &invite);
  vt_secure_zero(&invite, sizeof(invite));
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
  const vt_client_runtime *rt = viewer->rt;
  bool exists[VT_MAX_ENDPOINTS];
  bool occupied[VT_MAX_ENDPOINTS];
  for (uint32_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
    exists[i] = vt_client_seat_exists(&rt->state, i + 1);
    occupied[i] = vt_client_seat_lease(&rt->state, i + 1) != 0;
  }
  *count_out = vt_overlay_build_menu(items, rt->can_play, rt->grant.lease != 0,
                                     exists, occupied);
  return true;
}

static bool handle_av_adjust(client *viewer, int delta) {
  vt_client_runtime *rt = viewer->rt;
  if (viewer->discover && viewer->overlay_cursor <= 1) {
    push_toast(viewer, VT_TOAST_INFO, "Watching a video-only stream");
    return true;
  }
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
    if (viewer->prefs.volume > 0 && rt->mute) {
      viewer->prefs.mute = false;
      vt_client_set_mute(rt, false);
    }
    apply_audio_gain(viewer);
    changed = true;
    break;
  case 1: /* mute */
    viewer->prefs.mute = !rt->mute;
    vt_client_set_mute(rt, viewer->prefs.mute);
    apply_audio_gain(viewer);
    push_toast(viewer, VT_TOAST_INFO,
               rt->mute ? "Audio muted" : "Audio unmuted");
    changed = true;
    break;
  case 2: /* fullscreen */
    viewer->prefs.fullscreen = !viewer->prefs.fullscreen;
    SDL_SetWindowFullscreen(viewer->window, viewer->prefs.fullscreen);
    changed = true;
    break;
  case 3: /* integer scaling */
    viewer->prefs.integer_scale = !viewer->prefs.integer_scale;
    if (viewer->texture && vt_client_wants_app(rt)) {
      apply_logical_presentation(viewer, (int)viewer->texture_w,
                                 (int)viewer->texture_h);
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
      vt_client_set_nickname(rt, viewer->prefs.nickname);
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
  vt_client_runtime *rt = viewer->rt;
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
      vt_client_set_paused(rt, false);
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
        vt_client_set_paused(rt, false);
        break;
      case VT_OVERLAY_PARTICIPANTS:
        viewer->overlay = OVERLAY_PARTICIPANTS;
        viewer->overlay_cursor = 0;
        break;
      case VT_OVERLAY_RELEASE_SEAT:
        vt_client_release_seat(rt);
        viewer->overlay = OVERLAY_NONE;
        vt_client_set_paused(rt, false);
        push_toast(viewer, VT_TOAST_INFO, "Controller released - now watching");
        break;
      case VT_OVERLAY_CLAIM_SEAT_1:
      case VT_OVERLAY_CLAIM_SEAT_2:
      case VT_OVERLAY_CLAIM_SEAT_3:
      case VT_OVERLAY_CLAIM_SEAT_4: {
        uint32_t target = (uint32_t)(action - VT_OVERLAY_CLAIM_SEAT_1) + 1;
        vt_client_request_seat(rt, target);
        viewer->overlay = OVERLAY_NONE;
        vt_client_set_paused(rt, false);
        if (vt_client_seat_lease(&rt->state, target)) {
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
    enum { AV_ITEMS = 8 };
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
    enum { CTRL_ITEMS = VT_PAD_BUTTON_COUNT + 2 };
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
  vt_client_runtime *rt = viewer->rt;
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
      vt_client_set_focused(rt, true);
      break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      vt_client_set_focused(rt, false);
      if (!viewer->in_launch) {
        viewer->pointer_buttons = 0;
        vt_client_suspend_seat(rt);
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
              vt_client_set_nickname(rt, viewer->prefs.nickname);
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
            vt_client_set_nickname(rt, viewer->prefs.nickname);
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
      if (rt->invited && (sc == SDL_SCANCODE_F2 || sc == SDL_SCANCODE_F3)) {
        if (event.key.down && !event.key.repeat && rt->can_play) {
          vt_client_request_seat(rt, sc == SDL_SCANCODE_F2 ? 1 : 2);
          viewer->dirty = true;
        }
        break;
      }
      if (event.key.down && !event.key.repeat) {
        latch_pad_press(viewer, sc, SDL_GAMEPAD_BUTTON_INVALID);
      }
      if (!event.key.repeat && (unsigned)sc <= UINT8_MAX) {
        vt_client_queue_key(rt, (uint8_t)sc, event.key.down);
      }
      break;
    }
    case SDL_EVENT_MOUSE_MOTION:
      if (!gameplay_paused(viewer) &&
          SDL_GetWindowRelativeMouseMode(viewer->window) &&
          SDL_ConvertEventToRenderCoordinates(viewer->renderer, &event)) {
        vt_client_queue_pointer(rt, pointer_delta(event.motion.xrel),
                                pointer_delta(event.motion.yrel),
                                viewer->pointer_buttons);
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
        vt_client_queue_pointer(rt, 0, 0, viewer->pointer_buttons);
      }
      break;
    default:
      break;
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
  const vt_client_runtime *rt = viewer->rt;
  SDL_SetRenderScale(viewer->renderer, 1.0f, 1.0f);
  if (!viewer->in_launch && vt_client_wants_app(rt) && viewer->texture) {
    apply_logical_presentation(viewer, (int)viewer->texture_w,
                               (int)viewer->texture_h);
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

/* debug text is eight pixels wide; wrap within each message card */
static void paint_message(SDL_Renderer *renderer, float x, float y,
                          const char *text, size_t columns) {
  while (*text) {
    size_t length = strlen(text);
    if (length > columns) {
      length = columns;
    }
    SDL_RenderDebugTextFormat(renderer, x, y, "%.*s", (int)length, text);
    text += length;
    y += 10.0f;
  }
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
    SDL_FRect err = {32, 250, 320, 56};
    paint_box(r, err, 84, 42, 48, 240);
    SDL_SetRenderDrawColor(r, 240, 180, 180, 255);
    paint_message(r, 40, 254, viewer->launch_error, 38);
  }

  SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
  SDL_RenderDebugText(r, 64, 308, "Up/Down + Enter or D-Pad + A");
  end_ui_layer(viewer);
  return true;
}

static const char *stream_status(vt_discovery_status status) {
  switch (status) {
  case VT_DISCOVERY_PENDING:
    return "Waiting for catalog";
  case VT_DISCOVERY_AMBIGUOUS:
    return "Multiple feeds. Set stream=ID.";
  case VT_DISCOVERY_UNAVAILABLE:
    return "Requested video unavailable";
  case VT_DISCOVERY_ERROR:
    return "Stream discovery failed";
  default:
    return "Starting playback...";
  }
}

static bool paint_connecting(client *viewer) {
  const vt_client_runtime *rt = viewer->rt;
  SDL_Renderer *r = viewer->renderer;
  if (!begin_ui_layer(viewer)) {
    return false;
  }
  SDL_FRect card = {52, 68, 280, 184};
  paint_box(r, card, 40, 46, 58, 235);
  SDL_SetRenderDrawColor(r, 236, 239, 244, 255);
  bool active = rt->have_state && vt_client_wants_app(rt);
  SDL_RenderDebugText(r, 68, 84, active ? "Session active" : "Joining session");
  if (rt->remote_host[0]) {
    SDL_SetRenderDrawColor(r, 143, 188, 187, 255);
    SDL_RenderDebugTextFormat(r, 68, 100, "%s:%u", rt->remote_host,
                              (unsigned)rt->remote_port);
  }
  const char *s1 = rt->ready ? "[ok]" : "[..]";
  bool accepted = rt->ready && (!rt->invited || rt->have_welcome);
  const char *s1b = accepted ? "[ok]" : "[..]";
  const char *s2 = rt->have_state && vt_client_wants_app(rt) ? "[ok]" : "[..]";
  const char *s3 = rt->grant.lease                   ? "[ok]"
                   : (rt->seat || rt->want_any_seat) ? "[..]"
                                                     : "[ok]";
  SDL_SetRenderDrawColor(r, rt->ready ? 163 : 216, rt->ready ? 190 : 222,
                         rt->ready ? 140 : 233, 255);
  SDL_RenderDebugTextFormat(r, 68, 126, "%s Host verified", s1);
  SDL_SetRenderDrawColor(r, accepted ? 163 : 216, accepted ? 190 : 222,
                         accepted ? 140 : 233, 255);
  SDL_RenderDebugTextFormat(r, 68, 142, "%s Invitation accepted", s1b);
  SDL_SetRenderDrawColor(r, rt->have_state ? 163 : 216,
                         rt->have_state ? 190 : 222, rt->have_state ? 140 : 233,
                         255);
  SDL_RenderDebugTextFormat(r, 68, 158, "%s Connected to %.18s", s2,
                            rt->state.app_id[0] ? rt->state.app_id : "session");
  char seat_line[48];
  if (rt->grant.lease) {
    snprintf(seat_line, sizeof(seat_line), "%s Player %u assigned", s3,
             rt->grant.seat);
  } else if (rt->invited && !rt->have_welcome) {
    snprintf(seat_line, sizeof(seat_line), "[..] Checking permissions");
  } else if (rt->seat && vt_client_seat_lease(&rt->state, rt->seat)) {
    snprintf(seat_line, sizeof(seat_line), "[..] Player %u occupied (watching)",
             rt->seat);
  } else if (rt->seat) {
    snprintf(seat_line, sizeof(seat_line), "%s Claiming Player %u", s3,
             rt->seat);
  } else if (rt->want_any_seat && rt->can_play) {
    if (!rt->have_state || !vt_client_wants_app(rt) ||
        vt_find_open_seat(&rt->state)) {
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
  const char *message =
      viewer->discover ? stream_status(viewer->selection_status)
      : active && !rt->state.manifest.width ? "No main video"
                                            : "Starting playback...";
  SDL_RenderDebugText(r, 192 - 4 * (int)strlen(message), 212, message);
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
      (vt_ipc_now() - viewer->rt->reconnect_since_ns) / UINT64_C(1000000000);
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
  const vt_client_runtime *rt = viewer->rt;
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
    SDL_SetRenderDrawColor(r, rt->ready ? 163 : 235, rt->ready ? 190 : 203,
                           rt->ready ? 140 : 139, 255);
    SDL_RenderDebugText(r, 242, 36,
                        rt->ready ? "* Connected" : "* Reconnecting");
  }

  if (viewer->overlay == OVERLAY_MAIN) {
    SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
    SDL_RenderDebugTextFormat(r, 50, 56, "%.28s",
                              rt->state.app_id[0] ? rt->state.app_id
                                                  : "Session idle");
    SDL_SetRenderDrawColor(r, 180, 188, 200, 255);
    if (rt->grant.lease) {
      SDL_RenderDebugTextFormat(r, 50, 70, "Playing as Player %u",
                                rt->grant.seat);
    } else if (rt->seat) {
      SDL_RenderDebugTextFormat(r, 50, 70, "Watching (Player %u)", rt->seat);
    } else if (rt->want_any_seat && rt->can_play) {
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
    if (!rt->roster.count) {
      SDL_SetRenderDrawColor(r, 180, 188, 200, 255);
      SDL_RenderDebugText(r, 54, 84, "No participant list received yet.");
    } else {
      for (size_t i = 0; i < rt->roster.count && i < 10; i++) {
        const vt_net_participant *p = &rt->roster.entries[i];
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
             rt->mute ? "On" : "Off");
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
    int32_t rtt_ms = vt_client_get_rtt_ms(rt);
    SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
    if (viewer->discover) {
      const vt_stream_offer *offer = &viewer->selected;
      if (offer->binding) {
        SDL_RenderDebugTextFormat(r, 54, 84, "Source    %.23s", offer->stream);
        SDL_RenderDebugTextFormat(r, 54, 102, "Track     %.23s", offer->name);
        SDL_RenderDebugTextFormat(r, 54, 120, "Codec     %.23s", offer->codec);
        SDL_RenderDebugTextFormat(r, 54, 138, "Video     %u x %u", offer->width,
                                  offer->height);
        SDL_RenderDebugTextFormat(r, 54, 156, "Binding   %" PRIu64,
                                  offer->binding);
      } else {
        SDL_RenderDebugText(r, 54, 84, stream_status(viewer->selection_status));
      }
      SDL_RenderDebugTextFormat(r, 54, 192, "Frames        %" PRIu64,
                                viewer->discovery_count);
    } else {
      SDL_RenderDebugTextFormat(r, 54, 84, "Codec         %s",
                                vt_client_codec_label(rt));
      SDL_RenderDebugTextFormat(r, 54, 102, "Frame rate    %.1f FPS",
                                rt->perf.fps);
      SDL_RenderDebugTextFormat(r, 54, 120, "Bitrate       %.2f Mbps",
                                rt->perf.bitrate_mbps);
      SDL_RenderDebugTextFormat(r, 54, 138, "Decode time   %.2f ms",
                                rt->perf.decode_ms);
      if (rt->have_latency) {
        SDL_RenderDebugTextFormat(r, 54, 156, "Input->frame  %.1f ms",
                                  rt->latency_ms);
      } else {
        SDL_RenderDebugText(r, 54, 156, "Input->frame  -");
      }
      SDL_RenderDebugTextFormat(r, 54, 192,
                                "Video rx/drop %" PRIu64 " / %" PRIu64,
                                rt->video_received, rt->video_missing);
      SDL_RenderDebugTextFormat(r, 54, 210, "Audio blocks  %" PRIu64 " (%s)",
                                rt->blocks,
                                vt_client_uses_opus(rt) ? "Opus" : "PCM");
      SDL_RenderDebugTextFormat(r, 54, 228,
                                "Freezes/gaps  %" PRIu32 " / %" PRIu64,
                                rt->freeze_count, rt->audio_gaps);
    }
    if (rtt_ms >= 0) {
      SDL_RenderDebugTextFormat(r, 54, 174, "Path RTT      %" PRId32 " ms",
                                rtt_ms);
    } else {
      SDL_RenderDebugText(r, 54, 174, "Path RTT      -");
    }
    vt_net_delivery_stats dstats = {0};
    vt_client_get_delivery_stats(rt, &dstats);
    const char *delivery = !rt->multicast                      ? "Unicast"
                           : dstats.group_packets_received > 0 ? "Native SSM"
                           : dstats.group_fallbacks > 0 ? "Fallback (unicast)"
                                                        : "Multicast pending";
    SDL_RenderDebugTextFormat(r, 54, 246, "Delivery      %s", delivery);
    if (rt->multicast) {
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
  const vt_client_runtime *rt = viewer->rt;
  vt_toasts_prune(&viewer->toasts, now_ns);
  bool show_perf = viewer->prefs.perf_hud && !viewer->in_launch &&
                   viewer->overlay == OVERLAY_NONE && rt->have_video;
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
    if (viewer->discover) {
      SDL_RenderDebugTextFormat(r, 14, 14, "%.10s %ux%u #%" PRIu64,
                                viewer->selected.codec, viewer->selected.width,
                                viewer->selected.height,
                                viewer->discovery_count);
    } else if (rt->have_latency) {
      SDL_RenderDebugTextFormat(r, 14, 14, "%s %.0fFPS %.2fM %.0fms d:%" PRIu64,
                                vt_client_codec_label(rt), rt->perf.fps,
                                rt->perf.bitrate_mbps, rt->latency_ms,
                                rt->video_missing);
    } else {
      SDL_RenderDebugTextFormat(r, 14, 14, "%s %.0fFPS %.2fM drop:%" PRIu64,
                                vt_client_codec_label(rt), rt->perf.fps,
                                rt->perf.bitrate_mbps, rt->video_missing);
    }
  }
  float toast_y = 8.0f;
  for (size_t i = 0; i < viewer->toasts.count; i++) {
    const vt_toast *t = &viewer->toasts.items[i];
    uint8_t alpha = vt_toast_alpha(t, now_ns);
    if (!alpha) {
      continue;
    }
    float y = toast_y;
    float w = (float)strlen(t->text) * 8.0f + 16.0f;
    if (w > 340.0f) {
      w = 340.0f;
    }
    float x = (UI_CANVAS_W / 2.0f) - w - 8.0f;
    size_t lines = (strlen(t->text) + 39) / 40;
    float height = 8.0f + (float)lines * 10.0f;
    toast_y += height + 4.0f;
    SDL_FRect bg = {x, y, w, height};
    uint8_t bg_a = (uint8_t)((alpha * 215) / 255);
    SDL_SetRenderDrawColor(r, 34, 40, 52, bg_a);
    SDL_RenderFillRect(r, &bg);
    SDL_FRect accent = {x, y, 3, height};
    if (t->level == VT_TOAST_ERROR) {
      SDL_SetRenderDrawColor(r, 191, 97, 106, alpha);
    } else if (t->level == VT_TOAST_WARN) {
      SDL_SetRenderDrawColor(r, 235, 203, 139, alpha);
    } else {
      SDL_SetRenderDrawColor(r, 136, 192, 208, alpha);
    }
    SDL_RenderFillRect(r, &accent);
    SDL_SetRenderDrawColor(r, 236, 239, 244, alpha);
    paint_message(r, x + 8.0f, y + 5.0f, t->text, 40);
  }
  end_ui_layer(viewer);
  return true;
}

static bool present(client *viewer) {
  vt_client_runtime *rt = viewer->rt;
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
    if (rt->have_video && viewer->texture) {
      if (!SDL_RenderTexture(viewer->renderer, viewer->texture, NULL, NULL)) {
        return false;
      }
    } else if (!rt->reconnecting) {
      if (!paint_connecting(viewer)) {
        return false;
      }
    }
    if (rt->reconnecting && viewer->overlay == OVERLAY_NONE) {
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
    if (!viewer->discover) {
      trace_presentation(viewer, &rt->presentation);
    }
    viewer->new_frame = false;
    if (rt->follow && viewer->played_generation != rt->state.generation) {
      viewer->played_generation = rt->state.generation;
      printf("Playing %s (generation %" PRIu64 ")\n", rt->state.app_id,
             rt->state.generation);
      fflush(stdout);
    }
  }
  char title[320];
  if (viewer->in_launch) {
    strcpy(title, "Vultitap");
  } else {
    const char *app = vt_client_wants_app(rt) ? rt->state.app_id
                      : rt->target_app[0]     ? rt->target_app
                                              : "Connecting";
    char mode[128] = "Spectator";
    if (rt->reconnecting) {
      strcpy(mode, "Reconnecting");
    } else if (!rt->ready) {
      strcpy(mode, "Connecting");
    } else if (!vt_client_wants_app(rt)) {
      strcpy(mode, "Waiting for app (Esc or ;: menu)");
    } else if (viewer->discover) {
      snprintf(mode, sizeof(mode), "%s",
               viewer->selected.binding
                   ? viewer->selected.label
                   : stream_status(viewer->selection_status));
    } else if (rt->seat) {
      snprintf(mode, sizeof(mode), "Player %u%s", rt->seat,
               rt->grant.lease                              ? ""
               : vt_client_seat_lease(&rt->state, rt->seat) ? " (occupied)"
                                                            : " (available)");
    } else if (rt->want_any_seat && rt->can_play) {
      strcpy(mode, "Waiting for open seat");
    }
    const char *scaling = viewer->pixel_art ? " | PixelArt" : "";
    if (rt->have_latency) {
      snprintf(title, sizeof(title),
               "Vultitap | %s | %s%s | %.1f ms (Esc or ;: menu)", app, mode,
               scaling, rt->latency_ms);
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
  vt_client_runtime *rt = viewer->rt;
  uint64_t deadline = vt_ipc_now() + UINT64_C(10000000000);
  if (!viewer->in_launch) {
    viewer->connect_deadline = deadline;
    viewer->frame_deadline = frame_limit ? deadline : 0;
  }
  while (!stop_requested) {
    bool quit = false;
    if (!rt->observe && !local_events(viewer, &quit)) {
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
      vt_client_set_paused(rt, true);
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

    if (!rt->observe) {
      vt_client_set_pad_held(rt, poll_pad_held(viewer));
    }
    if (!vt_client_step(rt, vt_client_has_pending_predictive(rt) ? 1 : 4)) {
      if (stop_requested) {
        break;
      }
      return false;
    }
    if (viewer->return_to_launch) {
      continue;
    }
    if (!rt->observe) {
      if (viewer->toasts.count || rt->reconnecting ||
          viewer->overlay == OVERLAY_STATS ||
          (!rt->have_video &&
           now - viewer->last_ui_tick_ns >= UINT64_C(100000000))) {
        viewer->last_ui_tick_ns = now;
        viewer->dirty = true;
      }
      bool relative = !gameplay_paused(viewer) && rt->focused &&
                      rt->grant.lease && !rt->release &&
                      vt_client_input_endpoint(rt, VT_DEVICE_POINTER);
      if (relative != SDL_GetWindowRelativeMouseMode(viewer->window)) {
        SDL_SetWindowRelativeMouseMode(viewer->window, relative);
      }
      if (viewer->dirty && !present(viewer)) {
        return false;
      }
    }
    if (viewer->discovery_failed) {
      return false;
    }
    if (discovery_complete(viewer)) {
      if (!rt->observe) {
        printf("Presented %" PRIu64 " video frames.\n",
               viewer->discovery_count);
      }
      return true;
    }
    if (!viewer->discover && frame_limit && rt->frames >= frame_limit &&
        (rt->observe || rt->mute || rt->blocks)) {
      if (!rt->observe) {
        printf("Presented %" PRIu64 " frames and received %" PRIu64
               " %s blocks.\n",
               rt->frames, rt->blocks,
               vt_client_uses_opus(rt) ? "Opus" : "PCM");
      }
      return true;
    }
    if ((!rt->ready && vt_ipc_now() >= viewer->connect_deadline) ||
        (frame_limit && vt_ipc_now() >= viewer->frame_deadline)) {
      const char *msg =
          viewer->discover && rt->ready
              ? "Timed out waiting for requested streams or catalog snapshots."
          : rt->reconnecting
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
  bool list_streams = false;
  vt_stream_intent intents[VT_MAX_INTENTS];
  size_t intent_count = 0;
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
    } else if (!strcmp(argv[i], "--list-streams")) {
      list_streams = true;
    } else if (!strcmp(argv[i], "--intent") && i + 1 < argc) {
      if (intent_count == VT_MAX_INTENTS) {
        fprintf(stderr, "Specify at most %d stream intents.\n", VT_MAX_INTENTS);
        goto usage;
      }
      if (!vt_cli_parse_intent(argv[++i], &intents[intent_count])) {
        fprintf(stderr, "Invalid stream intent at argument %d.\n", i);
        goto usage;
      }
      intent_count++;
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
      seat = choice <= VT_MAX_ENDPOINTS ? (uint32_t)choice : 0;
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
  bool discover = list_streams || intent_count;
  bool single_video = intent_count == 1 && !intents[0].all &&
                      intents[0].type == QLINQ_CONTENT_VIDEO;
  if (discover && (!observe || sample_file || sample_hz) && !single_video) {
    fputs("The window and image sampler require one video intent with "
          "select=one. Use --observe for other requests.\n",
          stderr);
    goto usage;
  }
  if ((observe && (!invited || seat || pixel_art)) ||
      (!observe && (sample_file || sample_hz)) ||
      (discover && (!invited || seat)) || (list_streams && intent_count) ||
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
    vt_secure_zero(&invite, sizeof(invite));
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
  if (discover) {
    mute = true;
  }
  if (!cli_pixel && !frame_limit && SDL_VERSION_ATLEAST(3, 4, 0) &&
      SDL_GetVersion() >= SDL_VERSIONNUM(3, 4, 0)) {
    pixel_art = viewer->prefs.pixel_art;
  }
  vt_client_config rt_cfg = {
      .discover = discover,
      .intent_count = intent_count,
      .intents = intent_count ? intents : NULL,
      .observe = observe,
      .follow = follow,
      .mute = mute,
      .multicast = multicast,
      .seat = seat,
      .callbacks =
          {
              .opaque = viewer,
              .on_connected = on_rt_connected,
              .on_reconnecting = on_rt_reconnecting,
              .on_disconnected = on_rt_disconnected,
              .on_playback_refresh = on_rt_playback_refresh,
              .on_state = on_rt_state,
              .on_discovery = discover ? on_rt_discovery : NULL,
              .on_stream_record =
                  discover && observe ? on_rt_stream_record : NULL,
              .on_stream_video = discover ? on_rt_stream_video : NULL,
              .on_roster = on_rt_roster,
              .on_toast = on_rt_toast,
              .on_seat_claimed = on_rt_seat_claimed,
              .on_video_frame = on_rt_video_frame,
              .on_audio_prepare = on_rt_audio_prepare,
              .on_audio_block = on_rt_audio_block,
              .on_audio_reset = on_rt_audio_reset,
              .on_input_latency = on_rt_input_latency,
              .on_dirty = on_rt_dirty,
          },
  };
  snprintf(rt_cfg.nickname, sizeof(rt_cfg.nickname), "%s",
           viewer->prefs.nickname);
  if (bind_address && *bind_address) {
    snprintf(rt_cfg.bind_address, sizeof(rt_cfg.bind_address), "%s",
             bind_address);
  }
  if (multicast_iface) {
    snprintf(rt_cfg.multicast_interface, sizeof(rt_cfg.multicast_interface),
             "%s", multicast_iface);
  } else if (multicast && bind_address && *bind_address &&
             strcmp(bind_address, "0.0.0.0") != 0 &&
             strcmp(bind_address, "::") != 0) {
    snprintf(rt_cfg.multicast_interface, sizeof(rt_cfg.multicast_interface),
             "%s", bind_address);
  }
  viewer->discover = discover;
  viewer->discovery_limit = discover ? frame_limit : 0;
  viewer->rt = vt_client_create(&rt_cfg);
  viewer->pixel_art = pixel_art;
  viewer->cli_mute_override = cli_mute;
  viewer->cli_pixel_override = cli_pixel;
  viewer->from_launch = launch_screen;
  viewer->in_launch = launch_screen;
  viewer->rebind_slot = -1;
  viewer->dirty = true;
  viewer->sample_file = sample_file;
  if (!discover || sample_file || sample_hz) {
    viewer->sample_interval =
        UINT64_C(1000000000) / (sample_hz ? sample_hz : 2);
  }
  setvbuf(stdout, NULL, _IOLBF, 0);
  struct sigaction action = {.sa_handler = stop_client};
  bool ok = viewer->rt != NULL && sigemptyset(&action.sa_mask) == 0 &&
            sigaction(SIGINT, &action, NULL) == 0 &&
            sigaction(SIGTERM, &action, NULL) == 0 &&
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
    vt_client_set_focused(viewer->rt, (SDL_GetWindowFlags(viewer->window) &
                                       SDL_WINDOW_INPUT_FOCUS) != 0);
    vt_client_set_paused(viewer->rt, launch_screen);
    if (viewer->prefs.fullscreen && !frame_limit) {
      SDL_SetWindowFullscreen(viewer->window, true);
    }
  }
  if (ok && !launch_screen) {
    char err[160] = {0};
    if (invited) {
      ok = vt_client_connect_invite(viewer->rt, &invite, err, sizeof(err));
    } else {
      ok = vt_client_connect_config(viewer->rt, &config, NULL, false, seat,
                                    false, err, sizeof(err));
    }
    if (!ok && err[0]) {
      fprintf(stderr, "%s\n", err);
    }
  }
  vt_secure_zero(&invite, sizeof(invite));
  const char *trace = getenv("VULTITAP_TRACE_FILE");
  if (ok && trace && *trace) {
    viewer->trace = fopen(trace, "w");
    if (!viewer->trace) {
      perror(trace);
      ok = false;
    } else {
      vt_client_set_trace(viewer->rt, viewer->trace);
    }
  }
  if (ok) {
    ok = run(viewer, frame_limit);
  }
  if (!ok) {
    const char *detail = observe ? "" : SDL_GetError();
    fprintf(stderr, "Vultitap client stopped%s%s\n", *detail ? ": " : "",
            detail);
  }
  disconnect_session(viewer);
  vt_client_destroy(viewer->rt);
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
  vt_secure_zero(&invite, sizeof(invite));
  fprintf(stderr,
          "usage: %s [VT1-... | <file.vti> | --invite-file <path>] [--name "
          "<nick>] [--seat 1..4] [--mute] [--follow] [--multicast] "
          "[--multicast-interface <ip>] [--pixel-art] [--frames N]\n"
          "watch a single video with --intent "
          "type=video,purpose=camera,facing=aft\n"
          "observer: use a watch invite with --observe [--multicast] "
          "[--multicast-interface <ip>] [--sample-hz N] [--sample-file PATH]\n"
          "  --list-streams watches catalog snapshots. Add --frames 1 to list "
          "once.\n"
          "  --intent type=video|audio|data[,select=one|all][,stream=ID]"
          "[,purpose=P][,facing=F][,aggregation=A][,schema=S][,prefer=C1|C2]\n"
          "  Repeat --intent for several views. Quote codec lists. "
          "--frames N counts records across views.\n"
          "  Try --intent type=video,purpose=display or "
          "--intent type=data,purpose=telemetry,aggregation=combined\n"
          "legacy: set VULTITAP_SESSION_SECRET and run %s <IPv4 host> <port> "
          "<cert> <key> <trust> [--name <nick>] [--seat 1..4] [--mute] "
          "[--multicast] [--multicast-interface <ip>] [--pixel-art] "
          "[--frames N]\n",
          argv[0], argv[0]);
  return EXIT_FAILURE;
}
