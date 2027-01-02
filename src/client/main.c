#define _GNU_SOURCE

#include "client/av_sync.h"
#include "client/intent_cli.h"
#include "client/launch_args.h"
#include "client/media_capture.h"
#include "client/prefs.h"
#include "client/runtime.h"
#include "client/sdl_common.h"
#include "client/ui_state.h"
#include "fabric/invite_token.h"
#include "fabric/qlinq_protocol.h"
#include "ipc/codec.h"
#include "media/codecs.h"
#include "platform/base.h"
#include "platform/file.h"
#include "platform/mp_json.h"

#include <SDL3/SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

enum { VT_MULTI_MAX_REMOTE = 4 };

typedef enum {
  MULTI_LAYOUT_PIP = 0,
  MULTI_LAYOUT_SPLIT,
} multi_layout;

typedef struct {
  SDL_Texture *tex;
  uint32_t w;
  uint32_t h;
  vt_video_format format;
  uint64_t binding;
  uint64_t last_ns;
  char label[32];
} remote_video_slot;

typedef struct {
  SDL_Window *window;
  SDL_Renderer *renderer;
  SDL_Texture *texture;
  uint32_t texture_w, texture_h;
  vt_video_format texture_format;
  remote_video_slot remote[VT_MULTI_MAX_REMOTE];
  SDL_Texture *self_tex;
  uint32_t self_w, self_h;
  vt_media_capture *capture;
  bool want_camera, want_mic;
  bool cam_muted, mic_muted;
  bool cam_paused, cam_force_key;
  uint64_t cam_lease, cam_generation;
  uint64_t mic_lease, mic_generation;
  multi_layout layout;
  vt_sdl_audio audio;
  vt_sdl_mixer mixer;
  vt_av_sync *av_sync;
  SDL_Gamepad *pad;
  dialog_state *dialog;

  vt_client_runtime *rt;

  FILE *trace;
  uint64_t connect_deadline, frame_deadline, last_ui_tick_ns;
  bool new_frame, dirty;
  bool pixel_art, abs_pointer, capture_keyboard;
  bool keyboard_grabbed, had_alt_tab_hint;
  char saved_alt_tab_hint[16];
  int auto_win_w, auto_win_h;
  bool user_resized;
  bool from_launch, in_launch, launch_settings, return_to_launch;
  char launch_error[160];
  int launch_cursor;

  overlay_screen overlay;
  int overlay_cursor;
  int rebind_slot; /* -1 when not capturing */
  bool editing_nick;

  vt_client_prefs prefs;
  const char *prefs_file;
  bool saved_fullscreen;
  vt_toast_queue toasts;

  const char *sample_file;
  const char *remember_path;
  const char *return_file;
  bool remember_saved;
  bool has_opened_return;
  vt_return_record remembered_return;
  vt_return_record opened_return;
  uint64_t sample_interval, next_sample, last_sample_pts, played_generation;
  bool has_sample_pts;
  bool discover, discovery_failed;
  bool local_observer, data_dashboard, ready_signaled;
  bool have_data_sample;
  uint64_t data_sequence;
  char data_text[256];
  uint64_t discovery_count, discovery_limit;
  uint64_t frame_count, observe_limit;
  vt_discovery_status selection_status;
  uint64_t selected_generation;
  vt_stream_offer selected;
  uint16_t pointer_buttons;
  SDL_PenID pen_id;
  vt_pen_state pen;
  bool has_remember_placeholder;
  uint8_t remember_placeholder[VT_RETURN_PLACEHOLDER_SIZE];
} client;

static volatile sig_atomic_t stop_requested;

static void stop_client(int signal_number) {
  (void)signal_number;
  stop_requested = 1;
}

static bool input_paused(const client *viewer) {
  return viewer->in_launch || viewer->overlay != OVERLAY_NONE;
}

/* Capture only a granted desktop keyboard, never the launcher or overlay. */
static bool capture_keyboard_active(const client *viewer) {
  const vt_client_runtime *rt = viewer->rt;
  return viewer->capture_keyboard && !input_paused(viewer) &&
         !viewer->local_observer && rt->focused && rt->grant.lease &&
         !rt->release && vt_client_can_present(rt) &&
         vt_client_input_endpoint(rt, VT_DEVICE_KEYBOARD);
}

static void set_keyboard_grab(client *viewer, bool capture) {
  if (!viewer->window) {
    capture = false;
  }
  if (capture == viewer->keyboard_grabbed) {
    return;
  }
  if (capture) {
    const char *prev = SDL_GetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED);
    viewer->had_alt_tab_hint = prev != NULL;
    if (prev) {
      snprintf(viewer->saved_alt_tab_hint, sizeof(viewer->saved_alt_tab_hint),
               "%s", prev);
    } else {
      viewer->saved_alt_tab_hint[0] = '\0';
    }
    SDL_SetHintWithPriority(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED, "0",
                            SDL_HINT_OVERRIDE);
    SDL_SetWindowKeyboardGrab(viewer->window, true);
    viewer->keyboard_grabbed = true;
  } else {
    if (viewer->window) {
      SDL_SetWindowKeyboardGrab(viewer->window, false);
    }
    SDL_ResetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED);
    if (viewer->had_alt_tab_hint) {
      const char *restored = SDL_GetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED);
      if (!restored || strcmp(restored, viewer->saved_alt_tab_hint) != 0) {
        if (!SDL_SetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED,
                         viewer->saved_alt_tab_hint)) {
          SDL_SetHintWithPriority(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED,
                                  viewer->saved_alt_tab_hint,
                                  SDL_HINT_OVERRIDE);
        }
      }
    }
    viewer->had_alt_tab_hint = false;
    viewer->saved_alt_tab_hint[0] = '\0';
    viewer->keyboard_grabbed = false;
  }
}

static void sync_keyboard_grab(client *viewer) {
  set_keyboard_grab(viewer, capture_keyboard_active(viewer));
}

static void reset_local_pen(client *viewer) {
  viewer->pen_id = 0;
  viewer->pen = (vt_pen_state){0};
  if (viewer->rt) {
    vt_client_set_pen_state(viewer->rt, NULL);
  }
}

static bool use_abs_pointer(const client *viewer) {
  return viewer->abs_pointer ||
         vt_client_input_endpoint(viewer->rt, VT_DEVICE_PEN) != NULL;
}

static void push_toast(client *viewer, vt_toast_level level, const char *text) {
  if (!viewer->rt->observe && !viewer->local_observer) {
    vt_toasts_push(&viewer->toasts, vt_ipc_now(), 0, level, text);
    viewer->dirty = true;
  }
}

static void save_prefs(client *viewer) {
  if (viewer->rt->observe)
    return;
  vt_client_prefs next = viewer->prefs;
  vt_client_prefs disk;
  /* external tools can update next-launch settings while a viewer is open;
   * preserve those edits when saving an unrelated volume or key change */
  if (viewer->prefs_file && vt_client_prefs_load(&disk, viewer->prefs_file)) {
    next.abs_pointer = disk.abs_pointer;
    next.capture_keyboard = disk.capture_keyboard;
    if (next.fullscreen == viewer->saved_fullscreen)
      next.fullscreen = disk.fullscreen;
  }
  if (vt_client_prefs_save(&next, viewer->prefs_file))
    viewer->saved_fullscreen = viewer->prefs.fullscreen;
}

static void apply_audio_gain(client *viewer) {
  vt_sdl_audio_apply_gain(&viewer->audio, viewer->prefs.volume,
                          viewer->rt->mute);
  vt_sdl_mixer_apply_gain(&viewer->mixer, viewer->prefs.volume,
                          viewer->rt->mute);
}

static bool session_has_per_seat_camera(const client *viewer) {
  const vt_client_runtime *rt = viewer->rt;
  return !viewer->discover && !viewer->in_launch && rt->have_state &&
         vt_client_wants_app(rt) && rt->state.manifest.camera &&
         rt->state.manifest.multi_media;
}

static bool has_remote_seat_video(const client *viewer) {
  for (size_t i = 0; i < VT_MULTI_MAX_REMOTE; i++) {
    if (viewer->remote[i].tex && viewer->remote[i].last_ns) {
      return true;
    }
  }
  return false;
}

static bool session_uses_seat_grid(const client *viewer) {
  const vt_client_runtime *rt = viewer->rt;
  if (viewer->discover || viewer->in_launch || !rt->have_state ||
      !vt_client_wants_app(rt)) {
    return false;
  }
  return has_remote_seat_video(viewer) || viewer->self_tex != NULL ||
         (rt->state.manifest.multi_media && rt->state.manifest.camera);
}

static void sync_media_active(client *viewer) {
  const vt_client_runtime *rt = viewer->rt;
  bool active =
      !viewer->in_launch && !rt->observe && rt->have_state &&
      vt_client_wants_app(rt) &&
      ((viewer->want_camera && !viewer->cam_muted &&
        rt->state.manifest.camera && rt->state.manifest.multi_media) ||
       (viewer->want_mic && !viewer->mic_muted &&
        rt->state.manifest.microphone));
  vt_client_set_media_active(viewer->rt, active);
}

static bool session_has_gamepad(const client *viewer) {
  const vt_client_runtime *rt = viewer->rt;
  if (viewer->discover || viewer->in_launch || !rt->have_state ||
      !vt_client_wants_app(rt)) {
    return false;
  }
  return vt_manifest_has_gamepad(&rt->state.manifest);
}

static bool key_bound_to_pad(const client *viewer, SDL_Scancode sc) {
  if (!session_has_gamepad(viewer)) {
    return false;
  }
  for (size_t i = 0; i < VT_PAD_BUTTON_COUNT; i++) {
    if (viewer->prefs.pad_keys[i] == (uint16_t)sc) {
      return true;
    }
  }
  return false;
}

static bool session_is_pixel_video(const client *viewer) {
  const vt_client_runtime *rt = viewer->rt;
  if (viewer->discover || viewer->in_launch || !rt->have_state ||
      !vt_client_wants_app(rt)) {
    return false;
  }
  return vt_manifest_is_pixel_video(&rt->state.manifest);
}

static void clamp_window_to_display(SDL_DisplayID disp, int *w_io, int *h_io) {
  SDL_Rect usable = {0};
  if (!disp || !SDL_GetDisplayUsableBounds(disp, &usable) || usable.w <= 0 ||
      usable.h <= 0) {
    return;
  }
  int w = *w_io;
  int h = *h_io;
  int max_w = usable.w > 64 ? usable.w - 32 : usable.w;
  int max_h = usable.h > 96 ? usable.h - 64 : usable.h;
  if (w > max_w || h > max_h) {
    if ((int64_t)w * max_h >= (int64_t)h * max_w) {
      h = (int)(((int64_t)h * max_w + w / 2) / w);
      w = max_w;
    } else {
      w = (int)(((int64_t)w * max_h + h / 2) / h);
      h = max_h;
    }
  }
  *w_io = w;
  *h_io = h;
}

static void apply_preferred_window_size(client *viewer) {
  if (!viewer || !viewer->window || viewer->local_observer ||
      viewer->prefs.fullscreen || viewer->user_resized || viewer->in_launch ||
      viewer->rt->observe) {
    return;
  }
  const vt_client_runtime *rt = viewer->rt;
  if (!rt->have_state || !vt_client_wants_app(rt)) {
    return;
  }
  int w = VT_SDL_UI_CANVAS_W;
  int h = VT_SDL_UI_CANVAS_H;
  vt_client_preferred_window_size(&rt->state.manifest, &w, &h);
  clamp_window_to_display(SDL_GetDisplayForWindow(viewer->window), &w, &h);
  int cur_w = 0, cur_h = 0;
  SDL_GetWindowSize(viewer->window, &cur_w, &cur_h);
  if (cur_w != w || cur_h != h) {
    viewer->auto_win_w = w;
    viewer->auto_win_h = h;
    SDL_SetWindowSize(viewer->window, w, h);
  }
}

static bool cam_should_capture(const client *viewer) {
  const vt_client_runtime *rt = viewer->rt;
  return !viewer->in_launch && !rt->observe && viewer->want_camera &&
         !viewer->cam_muted && session_has_per_seat_camera(viewer);
}

static void sync_camera_capture(client *viewer) {
  if (!viewer->capture || !viewer->want_camera) {
    return;
  }
  const vt_client_runtime *rt = viewer->rt;
  bool active = cam_should_capture(viewer);
  if (!active) {
    if (!viewer->cam_paused) {
      vt_media_capture_set_camera_paused(viewer->capture, true);
      viewer->cam_paused = true;
    }
    if (viewer->self_tex) {
      SDL_DestroyTexture(viewer->self_tex);
      viewer->self_tex = NULL;
      viewer->self_w = viewer->self_h = 0;
    }
    viewer->cam_lease = 0;
    viewer->cam_generation = 0;
    viewer->cam_force_key = false;
    return;
  }
  bool changed = viewer->cam_paused || viewer->cam_lease != rt->grant.lease ||
                 viewer->cam_generation != rt->state.generation;
  if (changed) {
    vt_media_capture_clear_camera(viewer->capture);
    if (viewer->cam_paused) {
      vt_media_capture_set_camera_paused(viewer->capture, false);
      viewer->cam_paused = false;
    }
    viewer->cam_lease = rt->grant.lease;
    viewer->cam_generation = rt->state.generation;
    viewer->cam_force_key = true;
  }
}

static bool mic_should_capture(const client *viewer) {
  const vt_client_runtime *rt = viewer->rt;
  return !viewer->in_launch && !rt->observe && viewer->want_mic &&
         !viewer->mic_muted && rt->ready && rt->grant.lease != 0 &&
         vt_client_wants_app(rt) && rt->state.manifest.microphone;
}

static void sync_mic_capture(client *viewer) {
  if (!viewer->capture || !viewer->want_mic) {
    return;
  }
  const vt_client_runtime *rt = viewer->rt;
  bool active = mic_should_capture(viewer);
  if (!active) {
    vt_media_capture_set_mic_paused(viewer->capture, true);
    viewer->mic_lease = 0;
    viewer->mic_generation = 0;
    return;
  }
  uint32_t want_rate =
      rt->state.manifest.audio_rate ? rt->state.manifest.audio_rate : 48000u;
  if (vt_media_capture_mic_rate(viewer->capture) != want_rate) {
    if (!vt_media_capture_open_mic(viewer->capture, want_rate)) {
      viewer->want_mic = false;
      viewer->mic_lease = 0;
      viewer->mic_generation = 0;
      return;
    }
    viewer->mic_lease = 0;
    viewer->mic_generation = 0;
  }
  if (viewer->mic_lease != rt->grant.lease ||
      viewer->mic_generation != rt->state.generation) {
    vt_media_capture_clear_mic(viewer->capture);
    viewer->mic_lease = rt->grant.lease;
    viewer->mic_generation = rt->state.generation;
  }
  vt_media_capture_set_mic_paused(viewer->capture, false);
}

static bool apply_logical_presentation(client *viewer, int w, int h) {
  bool int_scale =
      viewer->prefs.integer_scale && session_is_pixel_video(viewer);
  SDL_RendererLogicalPresentation mode =
      int_scale ? SDL_LOGICAL_PRESENTATION_INTEGER_SCALE
                : SDL_LOGICAL_PRESENTATION_LETTERBOX;
  return SDL_SetRenderLogicalPresentation(viewer->renderer, w, h, mode);
}

static bool save_sample(const char *path, const vt_video *frame) {
  char header[64];
  int hlen = snprintf(header, sizeof(header), "P6\n%u %u\n255\n", frame->width,
                      frame->height);
  if (hlen <= 0 || (size_t)hlen >= sizeof(header)) {
    return false;
  }
  size_t pixels = (size_t)frame->width * frame->height;
  size_t total = (size_t)hlen + pixels * 3;
  uint8_t *buf = malloc(total);
  if (!buf) {
    return false;
  }
  memcpy(buf, header, (size_t)hlen);
  uint8_t *out = buf + hlen;
  for (size_t i = 0; i < pixels; i++) {
    uint16_t pixel = frame->pixels[i];
    *out++ = (uint8_t)((pixel >> 11) * 255 / 31);
    *out++ = (uint8_t)(((pixel >> 5) & 63) * 255 / 63);
    *out++ = (uint8_t)((pixel & 31) * 255 / 31);
  }
  bool ok = vt_file_write_atomic(path, buf, total, ".XXXXXX", false, NULL);
  free(buf);
  return ok;
}

static void observe_state(const vt_net_state *state) {
  cmsgpack_arena_t *arena = cmsgpack_arena_create(512);
  if (!arena) {
    return;
  }
  cmsgpack_use_arena(arena);
  cmsgpack *m = cmsgpack_create_map();
  if (m) {
    vt_mp_add_u64(m, "v", 1);
    vt_mp_add_str(m, "event", "state");
    vt_mp_add_u64(m, "generation", state->generation);
    vt_mp_add_u64(m, "revision", state->revision);
    vt_mp_add_u64(m, "occupied", state->occupied_endpoints);
    vt_mp_add_u64(m, "width", state->manifest.width);
    vt_mp_add_u64(m, "height", state->manifest.height);
    vt_mp_add_str(m, "app", state->app_id);
    (void)vt_mp_print_json_line(stdout, m);
  }
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(arena);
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
      timing->codec_mode == VT_VIDEO_HEVC  ? "hevc"
      : timing->codec_mode != VT_VIDEO_RAW ? "h264"
                                           : "rgb565",
      timing->keyframe ? "true" : "false", rt->observe ? "true" : "false",
      rt->video_received, rt->video_missing, worker.input_replaced,
      worker.output_replaced, rt->blocks, rt->audio_missing_samples,
      viewer->audio.clears, dstats.group_packets_received,
      dstats.group_fallbacks, dstats.active_group_flows,
      dstats.fec_objects_decoded, dstats.fec_objects_lost);
}

static bool sample_frame(client *viewer, const vt_video *frame) {
  viewer->last_sample_pts = frame->pts_ns;
  viewer->has_sample_pts = true;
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
  if (viewer->observe_limit && viewer->frame_count >= viewer->observe_limit) {
    return true;
  }
  uint64_t prev_seq = rt->video_delivery_sequence ? rt->video_delivery_sequence
                                                  : rt->video_record_sequence;
  if (rt->have_video && prev_seq && sequence > prev_seq + 1) {
    printf("{\"v\":1,\"event\":\"gap\",\"generation\":%" PRIu64
           ",\"after\":%" PRIu64 ",\"before\":%" PRIu64 "}\n",
           rt->state.generation, rt->video_index, frame->index);
  }
  if (viewer->has_sample_pts && frame->pts_ns < viewer->last_sample_pts) {
    /* checkpoint restore or source reset rewound PTS; re-anchor sampling */
    viewer->next_sample = 0;
    viewer->has_sample_pts = false;
  }
  if (frame->pts_ns < viewer->next_sample) {
    return true;
  }
  if (!sample_frame(viewer, frame)) {
    return false;
  }
  cmsgpack_arena_t *arena = cmsgpack_arena_create(512);
  if (arena) {
    cmsgpack_use_arena(arena);
    cmsgpack *m = cmsgpack_create_map();
    if (m) {
      vt_mp_add_u64(m, "v", 1);
      vt_mp_add_str(m, "event", "frame");
      vt_mp_add_u64(m, "generation", rt->state.generation);
      vt_mp_add_u64(m, "frame", frame->index);
      vt_mp_add_u64(m, "pts_us", frame->pts_ns / 1000);
      vt_mp_add_str(m, "stream", vt_client_video_stream_name(rt));
      vt_mp_add_str(m, "app", rt->state.app_id);
      if (viewer->sample_file) {
        vt_mp_add_str(m, "image", viewer->sample_file);
      }
      if (rt->multicast) {
        vt_net_delivery_stats dstats = {0};
        vt_client_get_delivery_stats(rt, &dstats);
        const char *mode = dstats.group_packets_received > 0 ? "native"
                           : dstats.group_fallbacks > 0      ? "fallback"
                                                             : "unicast";
        vt_mp_add_str(m, "delivery", mode);
        vt_mp_add_u64(m, "group_packets_received",
                      dstats.group_packets_received);
        vt_mp_add_u64(m, "group_fallbacks", dstats.group_fallbacks);
        vt_mp_add_u64(m, "active_group_flows", dstats.active_group_flows);
      }
      (void)vt_mp_print_json_line(stdout, m);
    }
    cmsgpack_use_arena(NULL);
    cmsgpack_arena_destroy(arena);
  }
  viewer->frame_count++;
  return true;
}

static bool apply_texture_scale(client *viewer) {
  return vt_sdl_apply_texture_scale(viewer->texture, viewer->renderer,
                                    viewer->pixel_art &&
                                        session_is_pixel_video(viewer));
}

static void clear_remote_textures(client *viewer) {
  for (size_t i = 0; i < VT_MULTI_MAX_REMOTE; i++) {
    if (viewer->remote[i].tex) {
      SDL_DestroyTexture(viewer->remote[i].tex);
    }
    viewer->remote[i] = (remote_video_slot){0};
  }
}

static void clear_texture(client *viewer) {
  viewer->have_data_sample = false;
  viewer->data_sequence = 0;
  viewer->data_text[0] = '\0';
  if (viewer->texture) {
    SDL_DestroyTexture(viewer->texture);
    viewer->texture = NULL;
    viewer->texture_w = viewer->texture_h = 0;
    viewer->texture_format = VT_PIXFMT_RGB565;
  }
  clear_remote_textures(viewer);
  viewer->new_frame = false;
}

static SDL_Texture *create_video_texture(SDL_Renderer *renderer, uint32_t width,
                                         uint32_t height,
                                         vt_video_format format) {
  SDL_PixelFormat sdl_fmt = format == VT_PIXFMT_YUV420P
                                ? SDL_PIXELFORMAT_IYUV
                                : SDL_PIXELFORMAT_RGB565;
  SDL_Texture *tex = NULL;
  if (format == VT_PIXFMT_YUV420P) {
    SDL_PropertiesID props = SDL_CreateProperties();
    if (!props) {
      return NULL;
    }
    SDL_Colorspace cs = (uint64_t)width * height >= 1280u * 720u
                            ? SDL_COLORSPACE_BT709_LIMITED
                            : SDL_COLORSPACE_BT601_LIMITED;
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER,
                          sdl_fmt);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER,
                          SDL_TEXTUREACCESS_STREAMING);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER,
                          (Sint64)width);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER,
                          (Sint64)height);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, cs);
    tex = SDL_CreateTextureWithProperties(renderer, props);
    SDL_DestroyProperties(props);
  } else {
    tex = SDL_CreateTexture(renderer, sdl_fmt, SDL_TEXTUREACCESS_STREAMING,
                            (int)width, (int)height);
  }
  if (tex) {
    SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_LINEAR);
  }
  return tex;
}

static bool upload_video_texture(SDL_Texture *tex, const vt_video *frame) {
  if (frame->format == VT_PIXFMT_YUV420P) {
    return SDL_UpdateYUVTexture(tex, NULL, frame->planes[0],
                                (int)frame->plane_pitch[0], frame->planes[1],
                                (int)frame->plane_pitch[1], frame->planes[2],
                                (int)frame->plane_pitch[2]);
  }
  return SDL_UpdateTexture(tex, NULL, frame->pixels, (int)frame->pitch_bytes);
}

static bool update_self_texture(client *viewer, const vt_video *frame) {
  if (!viewer->renderer || !frame || !frame->width || !frame->height) {
    return true;
  }
  if (!viewer->self_tex || viewer->self_w != frame->width ||
      viewer->self_h != frame->height) {
    if (viewer->self_tex) {
      SDL_DestroyTexture(viewer->self_tex);
      viewer->self_tex = NULL;
    }
    viewer->self_tex = create_video_texture(viewer->renderer, frame->width,
                                            frame->height, frame->format);
    if (!viewer->self_tex) {
      return false;
    }
    viewer->self_w = frame->width;
    viewer->self_h = frame->height;
  }
  viewer->dirty = true;
  return upload_video_texture(viewer->self_tex, frame);
}

static bool update_remote_texture(client *viewer, const vt_stream_offer *offer,
                                  const vt_video *frame) {
  if (!viewer->renderer || !offer || !frame || !frame->width ||
      !frame->height) {
    return true;
  }
  uint64_t now = vt_ipc_now();
  size_t slot = VT_MULTI_MAX_REMOTE;
  size_t oldest = 0;
  for (size_t i = 0; i < VT_MULTI_MAX_REMOTE; i++) {
    if (viewer->remote[i].binding == offer->binding) {
      slot = i;
      break;
    }
    if (!viewer->remote[i].binding && slot == VT_MULTI_MAX_REMOTE) {
      slot = i;
    }
    if (viewer->remote[i].last_ns < viewer->remote[oldest].last_ns) {
      oldest = i;
    }
  }
  if (slot == VT_MULTI_MAX_REMOTE) {
    slot = oldest;
  }
  remote_video_slot *r = &viewer->remote[slot];
  if (!r->tex || r->w != frame->width || r->h != frame->height ||
      r->format != frame->format) {
    if (r->tex) {
      SDL_DestroyTexture(r->tex);
      r->tex = NULL;
    }
    r->tex = create_video_texture(viewer->renderer, frame->width, frame->height,
                                  frame->format);
    if (!r->tex) {
      return false;
    }
    r->w = frame->width;
    r->h = frame->height;
    r->format = frame->format;
  }
  r->binding = offer->binding;
  r->last_ns = now;
  vt_str_copy(r->label, sizeof(r->label),
              offer->label[0] ? offer->label : offer->stream);
  viewer->new_frame = viewer->dirty = true;
  return upload_video_texture(r->tex, frame);
}

static bool create_texture(client *viewer, uint32_t width, uint32_t height,
                           vt_video_format format) {
  clear_texture(viewer);
  if (!apply_logical_presentation(viewer, (int)width, (int)height)) {
    return false;
  }
  viewer->texture =
      create_video_texture(viewer->renderer, width, height, format);
  if (!viewer->texture || !apply_texture_scale(viewer)) {
    return false;
  }
  viewer->texture_w = width;
  viewer->texture_h = height;
  viewer->texture_format = format;
  return true;
}

static bool update_texture(client *viewer, const vt_video *frame) {
  if (!frame || !frame->width || !frame->height) {
    return true;
  }
  if (!viewer->texture || frame->width != viewer->texture_w ||
      frame->height != viewer->texture_h ||
      frame->format != viewer->texture_format) {
    if (!create_texture(viewer, frame->width, frame->height, frame->format)) {
      return false;
    }
  }
  viewer->new_frame = viewer->dirty = true;
  if (frame->format == VT_PIXFMT_YUV420P) {
    return SDL_UpdateYUVTexture(viewer->texture, NULL, frame->planes[0],
                                (int)frame->plane_pitch[0], frame->planes[1],
                                (int)frame->plane_pitch[1], frame->planes[2],
                                (int)frame->plane_pitch[2]);
  }
  return SDL_UpdateTexture(viewer->texture, NULL, frame->pixels,
                           (int)frame->pitch_bytes);
}

static void on_rt_connected(void *opaque, bool reconnected) {
  client *viewer = opaque;
  if (!reconnected) {
    viewer->remember_saved = false;
  }
  puts(viewer->rt->observe ? "{\"v\":1,\"event\":\"connected\"}"
                           : "QLINQ connected");
  viewer->dirty = true;
}

static void on_rt_reconnecting(void *opaque) {
  client *viewer = opaque;
  vt_av_sync_reset(viewer->av_sync);
  sync_camera_capture(viewer);
  sync_mic_capture(viewer);
  vt_sdl_mixer_reset(&viewer->mixer);
  if (viewer->discover) {
    clear_texture(viewer);
    viewer->next_sample = 0;
    viewer->has_sample_pts = false;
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
  vt_av_sync_reset(viewer->av_sync);
  sync_media_active(viewer);
  sync_camera_capture(viewer);
  sync_mic_capture(viewer);
  vt_sdl_mixer_reset(&viewer->mixer);
  if (!session_has_per_seat_camera(viewer) && viewer->self_tex) {
    SDL_DestroyTexture(viewer->self_tex);
    viewer->self_tex = NULL;
    viewer->self_w = viewer->self_h = 0;
  }
  viewer->new_frame = false;
  viewer->dirty = true;
  if (viewer->rt->observe) {
    viewer->next_sample = 0;
    viewer->has_sample_pts = false;
    return true;
  }
  if (viewer->discover) {
    return true;
  }
  const vt_manifest *manifest = &viewer->rt->state.manifest;
  if (wants_app) {
    apply_preferred_window_size(viewer);
  }
  if (!wants_app || !manifest->width || !manifest->height) {
    if (!reconnecting) {
      clear_texture(viewer);
      return SDL_SetRenderLogicalPresentation(
          viewer->renderer, VT_SDL_UI_CANVAS_W, VT_SDL_UI_CANVAS_H,
          SDL_LOGICAL_PRESENTATION_LETTERBOX);
    }
    return true;
  }
  /* Allocate the texture when the first frame supplies its pixel format. */
  clear_texture(viewer);
  return apply_logical_presentation(viewer, (int)manifest->width,
                                    (int)manifest->height);
}

static void on_rt_state(void *opaque, const vt_net_state *state,
                        bool app_changed) {
  client *viewer = opaque;
  if (app_changed) {
    reset_local_pen(viewer);
    vt_media_capture_clear_camera(viewer->capture);
    vt_media_capture_clear_mic(viewer->capture);
    sync_camera_capture(viewer);
    sync_mic_capture(viewer);
  }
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
      viewer->has_sample_pts = false;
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
  if (!viewer->rt->observe) {
    size_t copy = size < sizeof(viewer->data_text) - 1
                      ? size
                      : sizeof(viewer->data_text) - 1;
    const unsigned char *src = (const unsigned char *)data;
    for (size_t i = 0; i < copy; i++) {
      unsigned char c = src[i];
      viewer->data_text[i] =
          (c == '\n' || (c >= 32 && c <= 126)) ? (char)c : ' ';
    }
    viewer->data_text[copy] = '\0';
    viewer->data_sequence = sequence;
    viewer->have_data_sample = true;
    viewer->new_frame = true;
    viewer->dirty = true;
    viewer->discovery_count++;
    return;
  }
  viewer->discovery_failed = !vt_cli_record(viewer->rt->state.generation, offer,
                                            sequence, pts_ns, data, size);
  viewer->discovery_count++;
}

static void on_rt_stream_gap(void *opaque, const vt_stream_offer *offer,
                             vt_stream_gap_reason reason,
                             uint64_t expected_sequence,
                             uint64_t received_sequence) {
  client *viewer = opaque;
  if (viewer->discovery_failed || !viewer->rt->observe) {
    return;
  }
  viewer->discovery_failed =
      !vt_cli_stream_gap(viewer->rt->state.generation, offer, reason,
                         expected_sequence, received_sequence);
}

static bool on_rt_stream_video(void *opaque, const vt_stream_offer *offer,
                               const vt_video *frame, uint64_t sequence) {
  client *viewer = opaque;
  if (viewer->discovery_failed || discovery_complete(viewer)) {
    return true;
  }
  const vt_net_state *state = &viewer->rt->state;
  if (!viewer->rt->observe) {
    if (!viewer->discover) {
      return update_remote_texture(viewer, offer, frame);
    }
    if (viewer->av_sync) {
      vt_client_video_timing timing = {
          .frame = frame->index,
          .sequence = sequence,
          .arrival_ns = vt_ipc_now(),
      };
      return vt_av_sync_push(viewer->av_sync, state->generation, frame, &timing,
                             timing.arrival_ns);
    }
    viewer->discovery_count++;
    return update_texture(viewer, frame);
  }
  if (!viewer->discover && viewer->observe_limit &&
      viewer->frame_count >= viewer->observe_limit) {
    return true;
  }
  if (viewer->sample_interval) {
    if (viewer->has_sample_pts && frame->pts_ns < viewer->last_sample_pts) {
      viewer->next_sample = 0;
      viewer->has_sample_pts = false;
    }
    if (frame->pts_ns < viewer->next_sample) {
      return true;
    }
    if (!sample_frame(viewer, frame)) {
      return false;
    }
  }
  if (viewer->discover) {
    viewer->discovery_count++;
  } else {
    viewer->frame_count++;
  }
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
  client *viewer = opaque;
  sync_camera_capture(viewer);
  sync_mic_capture(viewer);
  printf("Claimed seat %u in generation %" PRIu64 "\n", grant->seat,
         grant->generation);
}

static bool on_rt_video_frame(void *opaque, const vt_video *frame,
                              const vt_client_video_timing *timing) {
  client *viewer = opaque;
  if (viewer->rt->observe) {
    trace_presentation(viewer, timing);
    uint64_t observe_seq = timing->delivery_sequence ? timing->delivery_sequence
                                                     : timing->sequence;
    return observe_frame(viewer, frame, observe_seq);
  }
  if (viewer->av_sync) {
    return vt_av_sync_push(viewer->av_sync, viewer->rt->state.generation, frame,
                           timing, vt_ipc_now());
  }
  return update_texture(viewer, frame);
}

static bool on_rt_audio_prepare(void *opaque) {
  (void)opaque;
  return vt_sdl_audio_prepare();
}

static void on_rt_audio_reset(void *opaque) {
  client *viewer = opaque;
  vt_sdl_audio_reset(&viewer->audio);
  vt_sdl_mixer_reset(&viewer->mixer);
}

static bool on_rt_stream_audio(void *opaque, const vt_stream_offer *offer,
                               const vt_audio *block, uint32_t sample_rate,
                               bool opus, size_t wire_bytes) {
  (void)opus;
  (void)wire_bytes;
  client *viewer = opaque;
  if (viewer->rt->observe || !offer) {
    return true;
  }
  return vt_sdl_mixer_push(&viewer->mixer, offer->binding, block, sample_rate,
                           viewer->prefs.volume, viewer->rt->mute);
}

static bool on_rt_audio_block(void *opaque, const vt_audio *block,
                              uint32_t sample_rate, bool opus,
                              bool protected_audio, bool concealed,
                              uint64_t missing_samples, size_t wire_bytes) {
  (void)wire_bytes;
  client *viewer = opaque;
  return vt_sdl_audio_push(&viewer->audio, block, sample_rate, opus,
                           protected_audio, concealed, missing_samples,
                           viewer->prefs.volume, viewer->rt->mute,
                           viewer->trace, viewer->rt->state.generation);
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
  if (input_paused(viewer)) {
    return 0;
  }
  return vt_sdl_pad_poll_held(viewer->pad, &viewer->prefs);
}

static void sync_pad_state(const client *viewer) {
  if (input_paused(viewer)) {
    vt_client_set_pad_state(viewer->rt, 0, NULL);
    return;
  }
  vt_pad_axes axes = vt_sdl_pad_poll_axes(viewer->pad);
  vt_client_set_pad_state(viewer->rt, poll_pad_held(viewer), &axes);
}

static int32_t pointer_delta(float delta) {
  /* SDL reports floating point motion; clamp before converting to wire type */
  return (int32_t)SDL_clamp(delta, -32767.0f, 32767.0f);
}

static int16_t pointer_wheel_delta(float delta) {
  float scaled = SDL_clamp(delta * 120.0f, -32767.0f, 32767.0f);
  return (int16_t)SDL_lroundf(scaled);
}

static uint16_t pointer_abs_coord(float pos, uint32_t extent) {
  if (extent <= 1) {
    return 0;
  }
  float norm = SDL_clamp(pos / (float)(extent - 1), 0.0f, 1.0f);
  return (uint16_t)SDL_lroundf(norm * 65535.0f);
}

static void set_pen_coords(client *viewer, float wx, float wy) {
  if (viewer->renderer) {
    int lw = 0;
    int lh = 0;
    SDL_RendererLogicalPresentation lmode = SDL_LOGICAL_PRESENTATION_DISABLED;
    if (SDL_GetRenderLogicalPresentation(viewer->renderer, &lw, &lh, &lmode) &&
        lmode != SDL_LOGICAL_PRESENTATION_DISABLED && lw > 0 && lh > 0) {
      float rx = wx;
      float ry = wy;
      if (SDL_RenderCoordinatesFromWindow(viewer->renderer, wx, wy, &rx, &ry)) {
        viewer->pen.x = pointer_abs_coord(rx, (uint32_t)lw);
        viewer->pen.y = pointer_abs_coord(ry, (uint32_t)lh);
      }
      return;
    }
    int ow = 0;
    int oh = 0;
    if (SDL_GetCurrentRenderOutputSize(viewer->renderer, &ow, &oh) && ow > 0 &&
        oh > 0) {
      float rx = wx;
      float ry = wy;
      if (SDL_RenderCoordinatesFromWindow(viewer->renderer, wx, wy, &rx, &ry)) {
        viewer->pen.x = pointer_abs_coord(rx, (uint32_t)ow);
        viewer->pen.y = pointer_abs_coord(ry, (uint32_t)oh);
        return;
      }
    }
  }
  int ww = 0;
  int wh = 0;
  if (viewer->window && SDL_GetWindowSize(viewer->window, &ww, &wh) && ww > 0 &&
      wh > 0) {
    viewer->pen.x = pointer_abs_coord(wx, (uint32_t)ww);
    viewer->pen.y = pointer_abs_coord(wy, (uint32_t)wh);
  }
}

static bool accept_pen_id(client *viewer, SDL_PenID which, bool allow_switch) {
  if (!which) {
    return false;
  }
  if (!viewer->pen_id || (allow_switch && viewer->pen_id != which &&
                          !(viewer->pen.flags & VT_PEN_DOWN))) {
    if (viewer->pen_id != which) {
      viewer->pen = (vt_pen_state){0};
    }
    viewer->pen_id = which;
  }
  return viewer->pen_id == which;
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
    reset_local_pen(viewer);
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
  vt_client_set_paused(viewer->rt, input_paused(viewer));
  sync_keyboard_grab(viewer);
  viewer->dirty = true;
}

static void disconnect_session(client *viewer) {
  vt_client_disconnect(viewer->rt);
  sync_camera_capture(viewer);
  sync_mic_capture(viewer);
  vt_av_sync_reset(viewer->av_sync);
  clear_texture(viewer);
  if (viewer->self_tex) {
    SDL_DestroyTexture(viewer->self_tex);
    viewer->self_tex = NULL;
    viewer->self_w = viewer->self_h = 0;
  }
  vt_sdl_audio_reset(&viewer->audio);
  vt_sdl_mixer_reset(&viewer->mixer);
  if (viewer->window) {
    SDL_StopTextInput(viewer->window);
    SDL_SetWindowRelativeMouseMode(viewer->window, false);
  }
  set_keyboard_grab(viewer, false);
  viewer->audio.clears = 0;
  viewer->played_generation = 0;
  viewer->frame_count = 0;
  viewer->pointer_buttons = 0;
  reset_local_pen(viewer);
  viewer->overlay = OVERLAY_NONE;
  viewer->editing_nick = false;
  viewer->rebind_slot = -1;
  vt_client_set_paused(viewer->rt, input_paused(viewer));
}

static bool profile_supported(const char *profile) {
  return !profile || !profile[0] || strcmp(profile, "av-v1") == 0;
}

static bool invite_compatible(const client *viewer, const vt_invite *invite,
                              char *error, size_t error_size) {
  if (invite && !viewer->rt->follow && !viewer->rt->observe &&
      !viewer->discover && !profile_supported(invite->app_profile)) {
    snprintf(error, error_size,
             "%.32s requires profile '%.32s' (use vultitap open, a matching "
             "client, or --follow).",
             invite->app_id, invite->app_profile);
    return false;
  }
  return true;
}

static bool start_invite_session(client *viewer, const vt_invite *invite) {
  if (!invite_compatible(viewer, invite, viewer->launch_error,
                         sizeof(viewer->launch_error)) ||
      !vt_client_connect_invite(viewer->rt, invite, viewer->launch_error,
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
  vt_overlay_caps caps = {
      .can_play = rt->can_play && vt_client_can_present(rt),
      .has_seat = rt->grant.lease != 0 || rt->seat_suspended,
      .has_gamepad = session_has_gamepad(viewer),
  };
  *count_out = vt_overlay_build_menu_caps(items, caps, exists, occupied);
  return true;
}

static size_t build_current_av_menu(const client *viewer,
                                    vt_av_item items[VT_AV_MENU_MAX]) {
  const vt_client_runtime *rt = viewer->rt;
  bool has_manifest =
      !viewer->in_launch && rt->have_state && vt_client_wants_app(rt);
  vt_av_caps caps = {
      .in_launch = viewer->in_launch,
      .has_audio = !viewer->discover && has_manifest &&
                   rt->state.manifest.audio_rate > 0,
      .has_camera = session_has_per_seat_camera(viewer) && viewer->want_camera,
      .has_microphone = !viewer->discover && has_manifest &&
                        rt->state.manifest.microphone && viewer->want_mic,
      .has_layout = session_uses_seat_grid(viewer),
      .pixel_video = session_is_pixel_video(viewer),
  };
  return vt_overlay_build_av_menu(items, caps);
}

static bool handle_av_adjust(client *viewer, int delta) {
  vt_client_runtime *rt = viewer->rt;
  vt_av_item items[VT_AV_MENU_MAX];
  size_t count = build_current_av_menu(viewer, items);
  if (!count) {
    return true;
  }
  if (viewer->overlay_cursor < 0 || viewer->overlay_cursor >= (int)count) {
    viewer->overlay_cursor = (int)count - 1;
    viewer->dirty = true;
    return true;
  }
  vt_av_item item = items[viewer->overlay_cursor];
  bool changed = false;
  switch (item) {
  case VT_AV_ITEM_VOLUME:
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
  case VT_AV_ITEM_MUTE:
    viewer->prefs.mute = !rt->mute;
    vt_client_set_mute(rt, viewer->prefs.mute);
    apply_audio_gain(viewer);
    push_toast(viewer, VT_TOAST_INFO,
               rt->mute ? "Audio muted" : "Audio unmuted");
    changed = true;
    break;
  case VT_AV_ITEM_CAMERA:
    viewer->cam_muted = !viewer->cam_muted;
    sync_media_active(viewer);
    sync_camera_capture(viewer);
    push_toast(viewer, VT_TOAST_INFO,
               viewer->cam_muted ? "Camera off" : "Camera on");
    break;
  case VT_AV_ITEM_MICROPHONE:
    viewer->mic_muted = !viewer->mic_muted;
    sync_media_active(viewer);
    sync_mic_capture(viewer);
    push_toast(viewer, VT_TOAST_INFO,
               viewer->mic_muted ? "Mic muted" : "Mic live");
    break;
  case VT_AV_ITEM_LAYOUT:
    viewer->layout = viewer->layout == MULTI_LAYOUT_PIP ? MULTI_LAYOUT_SPLIT
                                                        : MULTI_LAYOUT_PIP;
    push_toast(viewer, VT_TOAST_INFO,
               viewer->layout == MULTI_LAYOUT_SPLIT ? "View: Split"
                                                    : "View: PiP");
    break;
  case VT_AV_ITEM_FULLSCREEN:
    viewer->prefs.fullscreen = !viewer->prefs.fullscreen;
    SDL_SetWindowFullscreen(viewer->window, viewer->prefs.fullscreen);
    if (!viewer->prefs.fullscreen) {
      apply_preferred_window_size(viewer);
    }
    changed = true;
    break;
  case VT_AV_ITEM_INTEGER_SCALE:
    viewer->prefs.integer_scale = !viewer->prefs.integer_scale;
    if (viewer->texture && vt_client_wants_app(rt) &&
        !session_uses_seat_grid(viewer)) {
      apply_logical_presentation(viewer, (int)viewer->texture_w,
                                 (int)viewer->texture_h);
    }
    changed = true;
    break;
  case VT_AV_ITEM_PIXEL_ART: {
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
  case VT_AV_ITEM_PERF_HUD:
    viewer->prefs.perf_hud = !viewer->prefs.perf_hud;
    changed = true;
    break;
  case VT_AV_ITEM_NICKNAME:
    viewer->editing_nick = !viewer->editing_nick;
    if (viewer->editing_nick) {
      SDL_StartTextInput(viewer->window);
    } else {
      SDL_StopTextInput(viewer->window);
      changed = true;
      vt_client_set_nickname(rt, viewer->prefs.nickname);
    }
    break;
  case VT_AV_ITEM_BACK:
    break;
  }
  if (changed) {
    save_prefs(viewer);
  }
  viewer->dirty = true;
  return true;
}

static void set_overlay(client *viewer, overlay_screen screen) {
  viewer->overlay = screen;
  viewer->overlay_cursor = 0;
  if (screen == OVERLAY_CONTROLLER) {
    viewer->rebind_slot = -1;
  }
  viewer->dirty = true;
}

static void resume_from_overlay(client *viewer) {
  set_overlay(viewer, OVERLAY_NONE);
  vt_client_set_paused(viewer->rt, false);
}

static int wrap_cursor(int cur, int count, int dir) {
  return (cur + count + dir) % count;
}

static void handle_main_menu_action(client *viewer, vt_overlay_action action,
                                    bool *quit) {
  vt_client_runtime *rt = viewer->rt;
  switch (action) {
  case VT_OVERLAY_RESUME:
    resume_from_overlay(viewer);
    break;
  case VT_OVERLAY_PARTICIPANTS:
    set_overlay(viewer, OVERLAY_PARTICIPANTS);
    break;
  case VT_OVERLAY_RELEASE_SEAT:
    vt_client_release_seat(rt);
    resume_from_overlay(viewer);
    push_toast(viewer, VT_TOAST_INFO,
               session_has_gamepad(viewer)
                   ? "Controller released - now watching"
                   : "Seat released - now watching");
    break;
  case VT_OVERLAY_CLAIM_SEAT_1:
  case VT_OVERLAY_CLAIM_SEAT_2:
  case VT_OVERLAY_CLAIM_SEAT_3:
  case VT_OVERLAY_CLAIM_SEAT_4: {
    uint32_t target = (uint32_t)(action - VT_OVERLAY_CLAIM_SEAT_1) + 1;
    vt_client_request_seat(rt, target);
    resume_from_overlay(viewer);
    if (vt_client_seat_lease(&rt->state, target)) {
      char msg[96];
      snprintf(msg, sizeof(msg), "%s %u is occupied - will claim when free",
               session_has_gamepad(viewer) ? "Player" : "Seat", target);
      push_toast(viewer, VT_TOAST_WARN, msg);
    }
    break;
  }
  case VT_OVERLAY_CONTROLLER:
    set_overlay(viewer, OVERLAY_CONTROLLER);
    break;
  case VT_OVERLAY_AUDIO_VIDEO:
    set_overlay(viewer, OVERLAY_AV);
    break;
  case VT_OVERLAY_STATS:
    set_overlay(viewer, OVERLAY_STATS);
    break;
  case VT_OVERLAY_LEAVE:
    if (viewer->from_launch) {
      viewer->return_to_launch = true;
      viewer->launch_error[0] = '\0';
      viewer->dirty = true;
    } else {
      *quit = true;
    }
    break;
  }
}

static bool handle_menu_nav(client *viewer, int dir, bool confirm, bool back,
                            bool *quit) {
  if (viewer->in_launch && !viewer->launch_settings) {
    enum { LAUNCH_ITEMS = 4 };
    if (back) {
      *quit = true;
    } else if (dir != 0) {
      viewer->launch_cursor =
          wrap_cursor(viewer->launch_cursor, LAUNCH_ITEMS, dir);
      viewer->dirty = true;
    } else if (confirm) {
      if (viewer->launch_cursor == 0) {
        try_paste_invite(viewer);
      } else if (viewer->launch_cursor == 1) {
        open_invite_dialog(viewer);
      } else if (viewer->launch_cursor == 2) {
        viewer->launch_settings = true;
        set_overlay(viewer, OVERLAY_AV);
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
      resume_from_overlay(viewer);
    } else if (dir != 0 && count) {
      if (viewer->overlay_cursor < 0 || viewer->overlay_cursor >= (int)count) {
        viewer->overlay_cursor = (int)count - 1;
      }
      viewer->overlay_cursor =
          wrap_cursor(viewer->overlay_cursor, (int)count, dir);
      viewer->dirty = true;
    } else if (confirm && count) {
      if (viewer->overlay_cursor < 0 || viewer->overlay_cursor >= (int)count) {
        viewer->overlay_cursor = (int)count - 1;
        viewer->dirty = true;
        return true;
      }
      handle_main_menu_action(viewer, items[viewer->overlay_cursor].action,
                              quit);
    }
    return true;
  }

  if (viewer->overlay == OVERLAY_AV) {
    vt_av_item items[VT_AV_MENU_MAX];
    size_t count = build_current_av_menu(viewer, items);
    if (back) {
      if (viewer->in_launch) {
        viewer->launch_settings = false;
      }
      set_overlay(viewer, viewer->in_launch ? OVERLAY_NONE : OVERLAY_MAIN);
    } else if (dir != 0 && count) {
      if (viewer->overlay_cursor < 0 || viewer->overlay_cursor >= (int)count) {
        viewer->overlay_cursor = (int)count - 1;
      }
      viewer->overlay_cursor =
          wrap_cursor(viewer->overlay_cursor, (int)count, dir);
      viewer->dirty = true;
    } else if (confirm && count) {
      if (viewer->overlay_cursor < 0 || viewer->overlay_cursor >= (int)count) {
        viewer->overlay_cursor = (int)count - 1;
        viewer->dirty = true;
        return true;
      }
      if (items[viewer->overlay_cursor] == VT_AV_ITEM_BACK) {
        set_overlay(viewer,
                    viewer->in_launch ? OVERLAY_CONTROLLER : OVERLAY_MAIN);
      } else {
        handle_av_adjust(viewer, 1);
      }
    }
    return true;
  }

  if (viewer->overlay == OVERLAY_CONTROLLER) {
    enum { CTRL_ITEMS = VT_PAD_BUTTON_COUNT + 2 };
    overlay_screen parent = viewer->in_launch ? OVERLAY_AV : OVERLAY_MAIN;
    if (back) {
      set_overlay(viewer, parent);
    } else if (dir != 0) {
      viewer->overlay_cursor =
          wrap_cursor(viewer->overlay_cursor, CTRL_ITEMS, dir);
      viewer->dirty = true;
    } else if (confirm) {
      if (viewer->overlay_cursor < VT_PAD_BUTTON_COUNT) {
        viewer->rebind_slot = viewer->overlay_cursor;
        viewer->dirty = true;
      } else if (viewer->overlay_cursor == VT_PAD_BUTTON_COUNT) {
        vt_client_prefs_reset_bindings(&viewer->prefs);
        save_prefs(viewer);
        push_toast(viewer, VT_TOAST_INFO, "Controller bindings reset");
      } else {
        set_overlay(viewer, parent);
      }
    }
    return true;
  }

  if ((viewer->overlay == OVERLAY_PARTICIPANTS ||
       viewer->overlay == OVERLAY_STATS) &&
      (back || confirm)) {
    set_overlay(viewer, OVERLAY_MAIN);
  }
  return true;
}

static bool local_events(client *viewer, bool *quit) {
  vt_client_runtime *rt = viewer->rt;
  SDL_Event event;
  while (SDL_PollEvent(&event)) {
    if (viewer->local_observer) {
      if (event.type == SDL_EVENT_QUIT) {
        *quit = true;
        return true;
      }
      if (event.type == SDL_EVENT_WINDOW_EXPOSED ||
          event.type == SDL_EVENT_WINDOW_RESIZED) {
        viewer->dirty = true;
      }
      continue;
    }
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
      sync_keyboard_grab(viewer);
      break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      vt_client_neutralize_input(rt);
      set_keyboard_grab(viewer, false);
      sync_media_active(viewer);
      if (!viewer->in_launch) {
        viewer->pointer_buttons = 0;
        reset_local_pen(viewer);
      }
      vt_client_set_focused(rt, false);
      if (!viewer->in_launch && !rt->media_active) {
        vt_client_suspend_seat(rt);
      }
      break;
    case SDL_EVENT_WINDOW_EXPOSED:
      viewer->dirty = true;
      break;
    case SDL_EVENT_WINDOW_RESIZED:
      if (!viewer->prefs.fullscreen &&
          !(SDL_GetWindowFlags(viewer->window) & SDL_WINDOW_FULLSCREEN) &&
          (event.window.data1 != viewer->auto_win_w ||
           event.window.data2 != viewer->auto_win_h)) {
        viewer->user_resized = true;
      }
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
        sync_pad_state(viewer);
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
        sync_pad_state(viewer);
      }
      break;
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
      if (viewer->pad && SDL_GetGamepadID(viewer->pad) == event.gbutton.which) {
        sync_pad_state(viewer);
      }
      break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
      if (viewer->pad && SDL_GetGamepadID(viewer->pad) == event.gaxis.which) {
        sync_pad_state(viewer);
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
      if (capture_keyboard_active(viewer)) {
        if (sc == SDL_SCANCODE_ESCAPE && event.key.down &&
            (event.key.mod & SDL_KMOD_CTRL) && (event.key.mod & SDL_KMOD_ALT) &&
            (event.key.mod & SDL_KMOD_SHIFT)) {
          if (!event.key.repeat) {
            toggle_overlay(viewer);
          }
          break;
        }
        if (!event.key.repeat && (unsigned)sc <= UINT8_MAX) {
          vt_client_queue_key(rt, (uint8_t)sc, event.key.down);
        }
        break;
      }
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
      if (!vt_client_input_endpoint(rt, VT_DEVICE_KEYBOARD) &&
          !key_bound_to_pad(viewer, sc) && event.key.down &&
          !event.key.repeat) {
        if (sc == SDL_SCANCODE_V && session_uses_seat_grid(viewer)) {
          viewer->layout = viewer->layout == MULTI_LAYOUT_PIP
                               ? MULTI_LAYOUT_SPLIT
                               : MULTI_LAYOUT_PIP;
          push_toast(viewer, VT_TOAST_INFO,
                     viewer->layout == MULTI_LAYOUT_SPLIT ? "View: Split"
                                                          : "View: PiP");
          viewer->dirty = true;
          break;
        }
        if (sc == SDL_SCANCODE_M && viewer->want_mic &&
            rt->state.manifest.microphone) {
          viewer->mic_muted = !viewer->mic_muted;
          sync_media_active(viewer);
          sync_mic_capture(viewer);
          push_toast(viewer, VT_TOAST_INFO,
                     viewer->mic_muted ? "Mic muted" : "Mic live");
          viewer->dirty = true;
          break;
        }
        if (sc == SDL_SCANCODE_C && viewer->want_camera &&
            session_has_per_seat_camera(viewer)) {
          viewer->cam_muted = !viewer->cam_muted;
          sync_media_active(viewer);
          sync_camera_capture(viewer);
          push_toast(viewer, VT_TOAST_INFO,
                     viewer->cam_muted ? "Camera off" : "Camera on");
          viewer->dirty = true;
          break;
        }
      }
#if SDL_VERSION_ATLEAST(3, 4, 0)
      if (sc == SDL_SCANCODE_F4 && session_is_pixel_video(viewer) &&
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
        if (!viewer->prefs.fullscreen) {
          apply_preferred_window_size(viewer);
        }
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
      if (!event.key.repeat) {
        sync_pad_state(viewer);
      }
      if (!event.key.repeat && (unsigned)sc <= UINT8_MAX) {
        vt_client_queue_key(rt, (uint8_t)sc, event.key.down);
      }
      break;
    }
    case SDL_EVENT_MOUSE_MOTION:
      if (event.motion.which == SDL_PEN_MOUSEID &&
          vt_client_input_endpoint(rt, VT_DEVICE_PEN)) {
        break;
      }
      if (!input_paused(viewer) &&
          SDL_ConvertEventToRenderCoordinates(viewer->renderer, &event)) {
        if (SDL_GetWindowRelativeMouseMode(viewer->window)) {
          vt_client_queue_pointer(rt, pointer_delta(event.motion.xrel),
                                  pointer_delta(event.motion.yrel),
                                  viewer->pointer_buttons);
        } else if (use_abs_pointer(viewer) && viewer->texture_w &&
                   viewer->texture_h &&
                   vt_client_input_endpoint(rt, VT_DEVICE_POINTER)) {
          vt_client_queue_pointer_abs(
              rt, pointer_abs_coord(event.motion.x, viewer->texture_w),
              pointer_abs_coord(event.motion.y, viewer->texture_h),
              viewer->pointer_buttons);
        }
      }
      break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
      if (event.button.which == SDL_PEN_MOUSEID &&
          vt_client_input_endpoint(rt, VT_DEVICE_PEN)) {
        break;
      }
      if (!input_paused(viewer) && event.button.button >= 1 &&
          event.button.button <= 16) {
        bool rel = SDL_GetWindowRelativeMouseMode(viewer->window);
        bool abs = !rel && use_abs_pointer(viewer) && viewer->texture_w &&
                   viewer->texture_h &&
                   vt_client_input_endpoint(rt, VT_DEVICE_POINTER);
        if (rel || abs) {
          uint16_t bit = (uint16_t)SDL_BUTTON_MASK(event.button.button);
          if (event.button.down) {
            viewer->pointer_buttons |= bit;
          } else {
            viewer->pointer_buttons &= (uint16_t)~bit;
          }
          if (abs &&
              SDL_ConvertEventToRenderCoordinates(viewer->renderer, &event)) {
            vt_client_queue_pointer_abs(
                rt, pointer_abs_coord(event.button.x, viewer->texture_w),
                pointer_abs_coord(event.button.y, viewer->texture_h),
                viewer->pointer_buttons);
          } else {
            vt_client_queue_pointer(rt, 0, 0, viewer->pointer_buttons);
          }
        }
      }
      break;
    case SDL_EVENT_MOUSE_WHEEL:
      if (event.wheel.which == SDL_PEN_MOUSEID &&
          vt_client_input_endpoint(rt, VT_DEVICE_PEN)) {
        break;
      }
      if (!input_paused(viewer) &&
          vt_client_input_endpoint(rt, VT_DEVICE_POINTER)) {
        int16_t wx = pointer_wheel_delta(event.wheel.x);
        int16_t wy = pointer_wheel_delta(event.wheel.y);
        if (wx || wy) {
          vt_client_queue_pointer_wheel(rt, wx, wy, viewer->pointer_buttons);
        }
      }
      break;
    case SDL_EVENT_PEN_PROXIMITY_IN:
      if (!input_paused(viewer) &&
          vt_client_input_endpoint(rt, VT_DEVICE_PEN)) {
        (void)accept_pen_id(viewer, event.pproximity.which, true);
      }
      break;
    case SDL_EVENT_PEN_PROXIMITY_OUT:
      if (!viewer->pen_id || viewer->pen_id == event.pproximity.which) {
        reset_local_pen(viewer);
      }
      break;
    case SDL_EVENT_PEN_DOWN:
    case SDL_EVENT_PEN_UP:
      if (!input_paused(viewer) &&
          vt_client_input_endpoint(rt, VT_DEVICE_PEN) &&
          accept_pen_id(viewer, event.ptouch.which, event.ptouch.down)) {
        set_pen_coords(viewer, event.ptouch.x, event.ptouch.y);
        uint16_t flags = vt_sdl_pen_flags(event.ptouch.pen_state);
        if (event.ptouch.down) {
          flags |= VT_PEN_DOWN;
        } else {
          flags &= (uint16_t)~VT_PEN_DOWN;
          viewer->pen.pressure = 0;
        }
        if (event.ptouch.eraser) {
          flags |= VT_PEN_ERASER;
        } else {
          flags &= (uint16_t)~VT_PEN_ERASER;
        }
        viewer->pen.flags = flags;
        vt_client_set_pen_state(rt, &viewer->pen);
      }
      break;
    case SDL_EVENT_PEN_MOTION:
      if (!input_paused(viewer) &&
          vt_client_input_endpoint(rt, VT_DEVICE_PEN) &&
          accept_pen_id(viewer, event.pmotion.which, false)) {
        set_pen_coords(viewer, event.pmotion.x, event.pmotion.y);
        viewer->pen.flags = vt_sdl_pen_flags(event.pmotion.pen_state);
        vt_client_set_pen_state(rt, &viewer->pen);
      }
      break;
    case SDL_EVENT_PEN_BUTTON_DOWN:
    case SDL_EVENT_PEN_BUTTON_UP:
      if (!input_paused(viewer) &&
          vt_client_input_endpoint(rt, VT_DEVICE_PEN) &&
          accept_pen_id(viewer, event.pbutton.which, false)) {
        set_pen_coords(viewer, event.pbutton.x, event.pbutton.y);
        uint16_t flags = vt_sdl_pen_flags(event.pbutton.pen_state);
        if (event.pbutton.button >= 1 && event.pbutton.button <= 5) {
          uint16_t bit = (uint16_t)(1u << event.pbutton.button);
          if (event.pbutton.down) {
            flags |= bit;
          } else {
            flags &= (uint16_t)~bit;
          }
        }
        viewer->pen.flags = flags;
        vt_client_set_pen_state(rt, &viewer->pen);
      }
      break;
    case SDL_EVENT_PEN_AXIS:
      if (!input_paused(viewer) &&
          vt_client_input_endpoint(rt, VT_DEVICE_PEN) &&
          accept_pen_id(viewer, event.paxis.which, false)) {
        set_pen_coords(viewer, event.paxis.x, event.paxis.y);
        viewer->pen.flags = vt_sdl_pen_flags(event.paxis.pen_state);
        vt_sdl_pen_apply_axis(&viewer->pen, event.paxis.axis,
                              event.paxis.value);
        vt_client_set_pen_state(rt, &viewer->pen);
      }
      break;
    default:
      break;
    }
  }
  return true;
}

static bool begin_ui_layer(client *viewer) {
  return SDL_SetRenderDrawBlendMode(viewer->renderer, SDL_BLENDMODE_BLEND) &&
         SDL_SetRenderLogicalPresentation(viewer->renderer, VT_SDL_UI_CANVAS_W,
                                          VT_SDL_UI_CANVAS_H,
                                          SDL_LOGICAL_PRESENTATION_LETTERBOX) &&
         SDL_SetRenderScale(viewer->renderer, 2.0f, 2.0f);
}

static void end_ui_layer(client *viewer) {
  const vt_client_runtime *rt = viewer->rt;
  SDL_SetRenderScale(viewer->renderer, 1.0f, 1.0f);
  if (session_uses_seat_grid(viewer)) {
    SDL_SetRenderLogicalPresentation(viewer->renderer, 0, 0,
                                     SDL_LOGICAL_PRESENTATION_DISABLED);
  } else if (!viewer->in_launch && vt_client_wants_app(rt) && viewer->texture) {
    apply_logical_presentation(viewer, (int)viewer->texture_w,
                               (int)viewer->texture_h);
  }
}

static bool paint_box(SDL_Renderer *r, SDL_FRect rect, uint8_t br, uint8_t bg,
                      uint8_t bb, uint8_t ba) {
  return vt_sdl_ui_box(r, rect, br, bg, bb, ba);
}

static void paint_message(SDL_Renderer *renderer, float x, float y,
                          const char *text, size_t columns) {
  vt_sdl_ui_message(renderer, x, y, text, columns);
}

static bool paint_launch(client *viewer) {
  SDL_Renderer *r = viewer->renderer;
  if (!begin_ui_layer(viewer)) {
    return false;
  }
  SDL_SetRenderDrawColor(r, 236, 239, 244, 255);
  SDL_RenderDebugText(r, 156, 36, "VULTITAP");
  SDL_SetRenderDrawColor(r, 143, 188, 187, 255);
  SDL_RenderDebugText(r, 56, 52, "Share media, telemetry and control");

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
  const char *seat_word = session_has_gamepad(viewer) ? "Player" : "Seat";
  char seat_line[48];
  if (rt->grant.lease) {
    snprintf(seat_line, sizeof(seat_line), "%s %s %u assigned", s3, seat_word,
             rt->grant.seat);
  } else if (rt->invited && !rt->have_welcome) {
    snprintf(seat_line, sizeof(seat_line), "[..] Checking permissions");
  } else if (active && !viewer->discover && !vt_client_can_present(rt)) {
    snprintf(seat_line, sizeof(seat_line), "[--] Needs specialized client");
  } else if (rt->seat && vt_client_seat_lease(&rt->state, rt->seat)) {
    snprintf(seat_line, sizeof(seat_line), "[..] %s %u occupied (watching)",
             seat_word, rt->seat);
  } else if (rt->seat) {
    snprintf(seat_line, sizeof(seat_line), "%s Claiming %s %u", s3, seat_word,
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
      : active && !rt->state.manifest.width ? "No main video (use app client)"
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
  if (!viewer->in_launch) {
    int out_w = 0, out_h = 0;
    SDL_SetRenderLogicalPresentation(r, 0, 0,
                                     SDL_LOGICAL_PRESENTATION_DISABLED);
    SDL_GetCurrentRenderOutputSize(r, &out_w, &out_h);
    if (out_w > 0 && out_h > 0) {
      SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
      SDL_SetRenderDrawColor(r, 18, 22, 28, 165);
      SDL_FRect full = {0, 0, (float)out_w, (float)out_h};
      SDL_RenderFillRect(r, &full);
    }
  }
  if (!begin_ui_layer(viewer)) {
    return false;
  }
  if (viewer->in_launch) {
    SDL_FRect backdrop = {0, 0, VT_SDL_UI_CANVAS_W / 2.0f,
                          VT_SDL_UI_CANVAS_H / 2.0f};
    SDL_SetRenderDrawColor(r, 18, 22, 28, 255);
    SDL_RenderFillRect(r, &backdrop);
  }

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

  bool use_player = session_has_gamepad(viewer);
  if (viewer->overlay == OVERLAY_MAIN) {
    SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
    SDL_RenderDebugTextFormat(r, 50, 56, "%.28s",
                              rt->state.app_id[0] ? rt->state.app_id
                                                  : "Session idle");
    SDL_SetRenderDrawColor(r, 180, 188, 200, 255);
    if (rt->grant.lease) {
      SDL_RenderDebugTextFormat(
          r, 50, 70, use_player ? "Playing as Player %u" : "Active in Seat %u",
          rt->grant.seat);
    } else if (rt->seat) {
      SDL_RenderDebugTextFormat(
          r, 50, 70, use_player ? "Watching (Player %u)" : "Watching (Seat %u)",
          rt->seat);
    } else if (rt->want_any_seat && rt->can_play) {
      SDL_RenderDebugText(r, 50, 70, "Watching (waiting for open seat)");
    } else {
      SDL_RenderDebugText(r, 50, 70, "Spectating");
    }

    vt_overlay_item items[VT_OVERLAY_MENU_MAX];
    size_t count = 0;
    build_current_menu(viewer, items, &count);
    if (count &&
        (viewer->overlay_cursor < 0 || viewer->overlay_cursor >= (int)count)) {
      viewer->overlay_cursor = (int)count - 1;
    }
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
    vt_sdl_ui_paint_participants(r, &rt->roster, use_player);
  } else if (viewer->overlay == OVERLAY_AV) {
    SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
    SDL_RenderDebugText(r, 50, 56,
                        viewer->in_launch ? "Settings" : "Audio & video");
    vt_av_item items[VT_AV_MENU_MAX];
    size_t count = build_current_av_menu(viewer, items);
    if (count &&
        (viewer->overlay_cursor < 0 || viewer->overlay_cursor >= (int)count)) {
      viewer->overlay_cursor = (int)count - 1;
    }
    float start_y = count > 8 ? 80.0f : 84.0f;
    float pitch = count > 8 ? 20.0f : 22.0f;
    for (size_t i = 0; i < count; i++) {
      char row[48] = {0};
      switch (items[i]) {
      case VT_AV_ITEM_VOLUME:
        snprintf(row, sizeof(row), "Volume          < %3d%% >",
                 viewer->prefs.volume);
        break;
      case VT_AV_ITEM_MUTE:
        snprintf(row, sizeof(row), "Mute            %s",
                 rt->mute ? "On" : "Off");
        break;
      case VT_AV_ITEM_CAMERA:
        snprintf(row, sizeof(row), "Camera          %s",
                 viewer->cam_muted ? "Off" : "On");
        break;
      case VT_AV_ITEM_MICROPHONE:
        snprintf(row, sizeof(row), "Microphone      %s",
                 viewer->mic_muted ? "Muted" : "Live");
        break;
      case VT_AV_ITEM_LAYOUT:
        snprintf(row, sizeof(row), "Layout          %s",
                 viewer->layout == MULTI_LAYOUT_SPLIT ? "Split" : "PiP");
        break;
      case VT_AV_ITEM_FULLSCREEN:
        snprintf(row, sizeof(row), "Fullscreen      %s",
                 viewer->prefs.fullscreen ? "On" : "Off");
        break;
      case VT_AV_ITEM_INTEGER_SCALE:
        snprintf(row, sizeof(row), "Integer scale   %s",
                 viewer->prefs.integer_scale ? "On" : "Off");
        break;
      case VT_AV_ITEM_PIXEL_ART:
        snprintf(row, sizeof(row), "PixelArt scale  %s",
                 viewer->pixel_art ? "On" : "Off");
        break;
      case VT_AV_ITEM_PERF_HUD:
        snprintf(row, sizeof(row), "Perf overlay    %s",
                 viewer->prefs.perf_hud ? "On" : "Off");
        break;
      case VT_AV_ITEM_NICKNAME:
        snprintf(row, sizeof(row), "Nickname        %.16s%s",
                 viewer->prefs.nickname[0] ? viewer->prefs.nickname : "(none)",
                 viewer->editing_nick ? "_" : "");
        break;
      case VT_AV_ITEM_BACK:
        snprintf(row, sizeof(row), "%s",
                 viewer->in_launch ? "Controller settings..." : "Back");
        break;
      }
      float y = start_y + (float)i * pitch;
      if ((int)i == viewer->overlay_cursor) {
        SDL_FRect hi = {46, y - 3, 292, 16};
        SDL_SetRenderDrawColor(r, 67, 76, 94, 255);
        SDL_RenderFillRect(r, &hi);
        SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
      } else {
        SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
      }
      SDL_RenderDebugText(r, 54, y, row);
    }
    SDL_SetRenderDrawColor(r, 160, 170, 185, 255);
    SDL_RenderDebugText(r, 50, 290,
                        viewer->editing_nick ? "Type name, Enter to save"
                                             : "Left/Right/Enter  Esc: Back");
  } else if (viewer->overlay == OVERLAY_CONTROLLER) {
    vt_sdl_ui_paint_controller(r, viewer->pad, &viewer->prefs,
                               viewer->overlay_cursor, viewer->rebind_slot);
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
  vt_sdl_ui_paint_toasts(r, &viewer->toasts, now_ns);
  end_ui_layer(viewer);
  return true;
}

static bool paint_data_stream(client *viewer) {
  SDL_Renderer *r = viewer->renderer;
  if (!begin_ui_layer(viewer)) {
    return false;
  }
  vt_sdl_ui_box(r, (SDL_FRect){28, 36, 328, 240}, 36, 42, 54, 240);
  SDL_SetRenderDrawColor(r, 136, 192, 208, 255);
  SDL_RenderDebugTextFormat(r, 44, 54, "%.32s",
                            viewer->selected.label[0] ? viewer->selected.label
                                                      : "Data Stream");
  SDL_SetRenderDrawColor(r, 180, 190, 205, 255);
  SDL_RenderDebugTextFormat(r, 44, 80, "Stream: %.32s",
                            viewer->selected.stream[0] ? viewer->selected.stream
                                                       : "waiting");
  SDL_RenderDebugTextFormat(r, 44, 100, "Record: #%" PRIu64,
                            viewer->data_sequence);
  SDL_SetRenderDrawColor(r, 163, 190, 140, 255);
  vt_sdl_ui_message(
      r, 44, 132,
      viewer->have_data_sample ? viewer->data_text : "Waiting for data...", 36);
  end_ui_layer(viewer);
  return true;
}

static void render_fit_tex(SDL_Renderer *r, SDL_Texture *tex, uint32_t tw,
                           uint32_t th, SDL_FRect box, bool mirror) {
  if (!tex || !tw || !th || box.w <= 0.0f || box.h <= 0.0f) {
    return;
  }
  float sx = box.w / (float)tw;
  float sy = box.h / (float)th;
  float scale = sx < sy ? sx : sy;
  SDL_FRect dst = {
      .w = (float)tw * scale,
      .h = (float)th * scale,
  };
  dst.x = box.x + (box.w - dst.w) * 0.5f;
  dst.y = box.y + (box.h - dst.h) * 0.5f;
  SDL_RenderTextureRotated(r, tex, NULL, &dst, 0.0, NULL,
                           mirror ? SDL_FLIP_HORIZONTAL : SDL_FLIP_NONE);
}

static bool paint_multi_media_view(client *viewer, uint64_t now_ns) {
  SDL_Renderer *r = viewer->renderer;
  int out_w = 0, out_h = 0;
  SDL_SetRenderLogicalPresentation(r, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
  SDL_GetCurrentRenderOutputSize(r, &out_w, &out_h);
  if (out_w <= 0 || out_h <= 0) {
    SDL_GetWindowSizeInPixels(viewer->window, &out_w, &out_h);
  }
  if (out_w <= 0 || out_h <= 0) {
    out_w = 1280;
    out_h = 720;
  }
  SDL_SetRenderDrawColor(r, 18, 22, 30, 255);
  SDL_RenderClear(r);

  const uint64_t stale_ns = UINT64_C(3000000000);
  size_t remotes[VT_MULTI_MAX_REMOTE];
  size_t nremote = 0;
  for (size_t i = 0; i < VT_MULTI_MAX_REMOTE; i++) {
    if (viewer->remote[i].tex && viewer->remote[i].last_ns) {
      if (now_ns - viewer->remote[i].last_ns < stale_ns) {
        remotes[nremote++] = i;
      } else {
        viewer->remote[i].last_ns = 0;
      }
    }
  }
  bool have_self = viewer->self_tex && !viewer->cam_muted;

  if (viewer->layout == MULTI_LAYOUT_SPLIT &&
      (nremote + (have_self ? 1u : 0u)) >= 2u) {
    size_t total = nremote + (have_self ? 1u : 0u);
    int cols = total > 4u ? 3 : 2;
    int rows = (int)((total + (size_t)cols - 1u) / (size_t)cols);
    float gap = 8.0f;
    float cell_w = ((float)out_w - gap * (float)(cols + 1)) / (float)cols;
    float cell_h = ((float)out_h - gap * (float)(rows + 1)) / (float)rows;
    for (size_t idx = 0; idx < total; idx++) {
      int c = (int)(idx % (size_t)cols);
      int row = (int)(idx / (size_t)cols);
      SDL_FRect box = {
          .x = gap + (float)c * (cell_w + gap),
          .y = gap + (float)row * (cell_h + gap),
          .w = cell_w,
          .h = cell_h,
      };
      SDL_SetRenderDrawColor(r, 28, 34, 46, 255);
      SDL_RenderFillRect(r, &box);
      if (idx < nremote) {
        remote_video_slot *rv = &viewer->remote[remotes[idx]];
        render_fit_tex(r, rv->tex, rv->w, rv->h, box, false);
      } else if (have_self) {
        render_fit_tex(r, viewer->self_tex, viewer->self_w, viewer->self_h, box,
                       true);
      }
      SDL_SetRenderDrawColor(r, 67, 76, 94, 255);
      SDL_RenderRect(r, &box);
    }
  } else if (nremote >= 1u) {
    if (nremote == 1u) {
      remote_video_slot *rv = &viewer->remote[remotes[0]];
      render_fit_tex(r, rv->tex, rv->w, rv->h,
                     (SDL_FRect){0, 0, (float)out_w, (float)out_h}, false);
    } else {
      int cols = 2;
      int rows = nremote <= 2u ? 1 : 2;
      float gap = 8.0f;
      float cell_w = ((float)out_w - gap * (float)(cols + 1)) / (float)cols;
      float cell_h = ((float)out_h - gap * (float)(rows + 1)) / (float)rows;
      for (size_t idx = 0; idx < nremote; idx++) {
        SDL_FRect box = {
            .x = gap + (float)(idx % 2u) * (cell_w + gap),
            .y = gap + (float)(idx / 2u) * (cell_h + gap),
            .w = cell_w,
            .h = cell_h,
        };
        remote_video_slot *rv = &viewer->remote[remotes[idx]];
        render_fit_tex(r, rv->tex, rv->w, rv->h, box, false);
      }
    }
    if (have_self && viewer->self_w && viewer->self_h) {
      float pip_w = (float)out_w * 0.24f;
      if (pip_w < 160.0f) {
        pip_w = 160.0f;
      }
      float pip_h = pip_w * (float)viewer->self_h / (float)viewer->self_w;
      float margin = 16.0f;
      SDL_FRect pip = {
          .x = (float)out_w - pip_w - margin,
          .y = (float)out_h - pip_h - margin,
          .w = pip_w,
          .h = pip_h,
      };
      SDL_FRect border = {pip.x - 2.0f, pip.y - 2.0f, pip.w + 4.0f,
                          pip.h + 4.0f};
      SDL_SetRenderDrawColor(r, 136, 192, 208, 220);
      SDL_RenderFillRect(r, &border);
      render_fit_tex(r, viewer->self_tex, viewer->self_w, viewer->self_h, pip,
                     true);
    }
  } else if (have_self) {
    render_fit_tex(r, viewer->self_tex, viewer->self_w, viewer->self_h,
                   (SDL_FRect){0, 0, (float)out_w, (float)out_h}, true);
  } else if (viewer->rt->have_video && viewer->texture) {
    render_fit_tex(r, viewer->texture, viewer->texture_w, viewer->texture_h,
                   (SDL_FRect){0, 0, (float)out_w, (float)out_h}, false);
  }

  /* compact bottom-left multi-media status pill */
  float scale = out_h >= 600 ? 1.5f : 1.0f;
  SDL_SetRenderScale(r, scale, scale);
  float pill_y = ((float)out_h / scale) - 26.0f;
  SDL_FRect pill = {10.0f, pill_y - 4.0f, 340.0f, 20.0f};
  SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
  SDL_SetRenderDrawColor(r, 18, 22, 30, 180);
  SDL_RenderFillRect(r, &pill);
  SDL_SetRenderDrawColor(r, 216, 222, 233, 255);
  SDL_RenderDebugTextFormat(
      r, 16.0f, pill_y, "%s | Cam:%s Mic:%s | [V] %s",
      nremote ? "Live" : "Waiting",
      !viewer->want_camera ? "N/A" : (viewer->cam_muted ? "OFF" : "ON"),
      !viewer->want_mic ? "N/A" : (viewer->mic_muted ? "MUTE" : "ON"),
      viewer->layout == MULTI_LAYOUT_PIP ? "Split" : "PiP");
  SDL_SetRenderScale(r, 1.0f, 1.0f);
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
    if (viewer->data_dashboard && viewer->have_data_sample) {
      if (!paint_data_stream(viewer)) {
        return false;
      }
    } else if (session_uses_seat_grid(viewer)) {
      if (!paint_multi_media_view(viewer, now_ns)) {
        return false;
      }
    } else if (rt->have_video && viewer->texture) {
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
      viewer->frame_count++;
      trace_presentation(viewer, &rt->presentation);
    }
    if (viewer->local_observer && !viewer->ready_signaled) {
      viewer->ready_signaled = true;
      vt_sdl_signal_ready();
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
    vt_str_copy(title, sizeof(title), "Vultitap");
  } else {
    const char *app = vt_client_wants_app(rt) ? rt->state.app_id
                      : rt->target_app[0]     ? rt->target_app
                                              : "Connecting";
    char mode[128] = "Spectator";
    if (rt->reconnecting) {
      vt_str_copy(mode, sizeof(mode), "Reconnecting");
    } else if (!rt->ready) {
      vt_str_copy(mode, sizeof(mode), "Connecting");
    } else if (!vt_client_wants_app(rt)) {
      vt_str_copy(mode, sizeof(mode), "Waiting for app (Esc or ;: menu)");
    } else if (!viewer->discover && !vt_client_can_present(rt)) {
      vt_str_copy(mode, sizeof(mode), "Needs specialized client");
    } else if (viewer->discover) {
      snprintf(mode, sizeof(mode), "%s",
               viewer->selected.binding
                   ? viewer->selected.label
                   : stream_status(viewer->selection_status));
    } else if (rt->seat) {
      const char *seat_word = session_has_gamepad(viewer) ? "Player" : "Seat";
      snprintf(mode, sizeof(mode), "%s %u%s", seat_word, rt->seat,
               rt->grant.lease                              ? ""
               : vt_client_seat_lease(&rt->state, rt->seat) ? " (occupied)"
                                                            : " (available)");
    } else if (rt->want_any_seat && rt->can_play) {
      vt_str_copy(mode, sizeof(mode), "Waiting for open seat");
    }
    const char *scaling = (viewer->pixel_art && session_is_pixel_video(viewer))
                              ? " | PixelArt"
                              : "";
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

static void maybe_save_return(client *viewer, bool allow_without_state) {
  if (!viewer->remember_path || !viewer->rt->have_welcome ||
      (!allow_without_state && !viewer->rt->have_state)) {
    return;
  }
  vt_return_record rec;
  if (vt_client_export_return(viewer->rt, &rec)) {
    bool new_session =
        !viewer->remember_saved || viewer->remembered_return.port != rec.port ||
        viewer->remembered_return.participant != rec.participant ||
        strcmp(viewer->remembered_return.address, rec.address) != 0 ||
        strcmp(viewer->remembered_return.tls_name, rec.tls_name) != 0 ||
        viewer->remembered_return.trust_size != rec.trust_size ||
        memcmp(viewer->remembered_return.trust, rec.trust, rec.trust_size) != 0;
    bool changed =
        new_session || viewer->remembered_return.player != rec.player ||
        strcmp(viewer->remembered_return.app_id, rec.app_id) != 0 ||
        strcmp(viewer->remembered_return.app_profile, rec.app_profile) != 0 ||
        strcmp(viewer->remembered_return.view, rec.view) != 0;
    if (changed) {
      if (new_session ? vt_return_record_save(viewer->remember_path, &rec)
                      : vt_return_record_refresh(viewer->remember_path, &rec)) {
        viewer->remember_saved = true;
        viewer->remembered_return = rec;
        memset(viewer->remembered_return.credential, 0,
               sizeof(viewer->remembered_return.credential));
      } else {
        fprintf(stderr, "Could not save return record to %s.\n",
                viewer->remember_path);
      }
    }
    vt_return_record_cleanse(&rec);
  }
}

static bool run(client *viewer, uint64_t frame_limit) {
  vt_client_runtime *rt = viewer->rt;
  uint64_t stall_ns = UINT64_C(10000000000);
  if (viewer->sample_interval &&
      viewer->sample_interval <= (UINT64_MAX - UINT64_C(2000000000)) / 2) {
    uint64_t min_stall = viewer->sample_interval * 2 + UINT64_C(2000000000);
    if (min_stall > stall_ns) {
      stall_ns = min_stall;
    }
  }
  uint64_t start_ns = vt_ipc_now();
  if (!viewer->in_launch) {
    viewer->connect_deadline = start_ns + UINT64_C(10000000000);
    viewer->frame_deadline = frame_limit ? start_ns + stall_ns : 0;
  }
  uint64_t last_progress = 0;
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
      viewer->user_resized = false;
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
      sync_pad_state(viewer);
      sync_media_active(viewer);
      sync_camera_capture(viewer);
      sync_mic_capture(viewer);
      if (viewer->capture && cam_should_capture(viewer)) {
        vt_video cam_frame = {0};
        if (vt_media_capture_poll_camera(viewer->capture, &cam_frame)) {
          (void)update_self_texture(viewer, &cam_frame);
          if (rt->ready && rt->grant.lease && rt->state.manifest.camera) {
            unsigned fps = vt_media_capture_camera_fps(viewer->capture);
            unsigned kbps = rt->state.manifest.camera_bitrate_kbps;
            if (!kbps) {
              kbps = (size_t)cam_frame.width * cam_frame.height >= 1280u * 720u
                         ? 1500u
                         : 800u;
            }
            if (kbps < 100u) {
              kbps = 100u;
            } else if (kbps > 20000u) {
              kbps = 20000u;
            }
            bool force_key = viewer->cam_force_key;
            viewer->cam_force_key = false;
            (void)vt_client_send_camera_frame(rt, &cam_frame, fps, kbps,
                                              force_key);
          }
        }
      }
      if (viewer->capture && mic_should_capture(viewer)) {
        int16_t mic_pcm[480];
        uint32_t mic_rate = vt_media_capture_mic_rate(viewer->capture);
        for (int burst = 0; burst < 4; burst++) {
          size_t got = vt_media_capture_poll_mic(viewer->capture, mic_pcm, 480);
          if (!got) {
            break;
          }
          (void)vt_client_send_microphone(rt, mic_pcm, got, mic_rate);
        }
      }
    }
    int wait_ms = vt_client_has_pending_predictive(rt) ? 1 : 4;
    if (viewer->av_sync && vt_av_sync_get_stats(viewer->av_sync).queue_depth) {
      wait_ms = 1;
    }
    if (!vt_client_step(rt, wait_ms)) {
      if (stop_requested) {
        break;
      }
      return false;
    }
    maybe_save_return(viewer, false);
    if (viewer->return_to_launch) {
      continue;
    }
    if (!rt->observe && viewer->av_sync) {
      uint64_t audio_clk = 0;
      bool have_audio =
          !rt->mute && vt_sdl_audio_clock_ns(&viewer->audio, &audio_clk);
      uint64_t now_ns = vt_ipc_now();
      /* without timestamps Opus can fall back to a zero-based sample clock
       * while video uses host monotonic time; use local playout then */
      if (have_audio && vt_client_uses_opus(rt) &&
          vt_av_sync_next_wake_ns(viewer->av_sync, now_ns, true, audio_clk) >
              now_ns + VT_AV_SYNC_MAX_PLAYOUT_MS * UINT64_C(1000000)) {
        have_audio = false;
      }
      const vt_video *due = vt_av_sync_pop_due(
          viewer->av_sync, now_ns, have_audio, audio_clk, &rt->presentation);
      if (due) {
        if (viewer->discover) {
          viewer->discovery_count++;
        }
        if (!update_texture(viewer, due)) {
          return false;
        }
      }
    }
    if (!rt->observe) {
      bool multi_tick = false;
      if (session_uses_seat_grid(viewer) &&
          now - viewer->last_ui_tick_ns >= UINT64_C(500000000)) {
        for (size_t i = 0; i < VT_MULTI_MAX_REMOTE; i++) {
          if (viewer->remote[i].tex && viewer->remote[i].last_ns) {
            multi_tick = true;
            break;
          }
        }
      }
      if (viewer->toasts.count || rt->reconnecting ||
          viewer->overlay == OVERLAY_STATS || multi_tick ||
          (!rt->have_video &&
           now - viewer->last_ui_tick_ns >= UINT64_C(100000000))) {
        viewer->last_ui_tick_ns = now;
        viewer->dirty = true;
      }
      sync_keyboard_grab(viewer);
      bool relative = !use_abs_pointer(viewer) && !input_paused(viewer) &&
                      rt->focused && rt->grant.lease && !rt->release &&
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
    if (!viewer->discover && frame_limit &&
        viewer->frame_count >= frame_limit &&
        (rt->observe || rt->mute || !rt->audio_stream || rt->blocks)) {
      if (!rt->observe) {
        printf("Presented %" PRIu64 " frames and received %" PRIu64
               " %s blocks.\n",
               viewer->frame_count, rt->blocks,
               vt_client_uses_opus(rt) ? "Opus" : "PCM");
      }
      return true;
    }
    if (frame_limit) {
      uint64_t progress =
          viewer->discover ? viewer->discovery_count : viewer->frame_count;
      if (progress != last_progress && progress < frame_limit) {
        last_progress = progress;
        uint64_t next_deadline = vt_ipc_now() + stall_ns;
        if (next_deadline > viewer->frame_deadline) {
          viewer->frame_deadline = next_deadline;
        }
      }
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

static bool parse_u64_arg(const char *text, unsigned long *out) {
  if (!text || *text < '0' || *text > '9' || !out) {
    return false;
  }
  char *end = NULL;
  errno = 0;
  unsigned long value = strtoul(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0') {
    return false;
  }
  *out = value;
  return true;
}

static unsigned long number(const char *text) {
  unsigned long value = 0;
  return parse_u64_arg(text, &value) ? value : 0;
}

static SDL_Texture *load_waiting_logo(SDL_Renderer *renderer) {
#if SDL_VERSION_ATLEAST(3, 4, 0)
  if (SDL_GetVersion() < SDL_VERSIONNUM(3, 4, 0)) {
    return NULL;
  }
  const char *base = SDL_GetBasePath();
  char beside[560] = {0};
  char shared[560] = {0};
  if (base && base[0]) {
    snprintf(beside, sizeof(beside), "%svultitap-logo-net.png", base);
    snprintf(shared, sizeof(shared),
             "%s../share/vultitap/vultitap-logo-net.png", base);
  }
  const char *paths[] = {
      getenv("VULTITAP_WAITING_LOGO"),
      beside[0] ? beside : NULL,
      shared[0] ? shared : NULL,
      "logo/vultitap-logo-net.png",
  };
  for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
    if (!paths[i] || !paths[i][0] || access(paths[i], R_OK) != 0) {
      continue;
    }
    SDL_Surface *surf = SDL_LoadPNG(paths[i]);
    if (!surf) {
      continue;
    }
    SDL_Texture *tex = SDL_CreateTextureFromSurface(renderer, surf);
    SDL_DestroySurface(surf);
    if (tex) {
      SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_LINEAR);
      SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
      return tex;
    }
  }
#else
  (void)renderer;
#endif
  return NULL;
}

static int run_waiting_screen(void) {
  struct sigaction action = {.sa_handler = stop_client};
  if (sigemptyset(&action.sa_mask) != 0 ||
      sigaction(SIGINT, &action, NULL) != 0 ||
      sigaction(SIGTERM, &action, NULL) != 0) {
    return EXIT_FAILURE;
  }
  SDL_SetAppMetadata("Vultitap", NULL, "vultitap-client");
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    fprintf(stderr, "Waiting screen video init failed: %s\n", SDL_GetError());
    return EXIT_FAILURE;
  }
  SDL_Window *window = NULL;
  SDL_Renderer *renderer = NULL;
  if (!SDL_CreateWindowAndRenderer("Vultitap", 640, 360,
                                   SDL_WINDOW_FULLSCREEN | SDL_WINDOW_RESIZABLE,
                                   &window, &renderer)) {
    fprintf(stderr, "Waiting screen window failed: %s\n", SDL_GetError());
    SDL_Quit();
    return EXIT_FAILURE;
  }
  SDL_HideCursor();
  SDL_Texture *logo = load_waiting_logo(renderer);
  bool first_paint = true;
  bool dirty = true;
  int last_w = 0, last_h = 0;
  while (!stop_requested) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
      if (ev.type == SDL_EVENT_QUIT) {
        stop_requested = 1;
      } else if (ev.type == SDL_EVENT_WINDOW_EXPOSED ||
                 ev.type == SDL_EVENT_WINDOW_RESIZED ||
                 ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
                 ev.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN ||
                 ev.type == SDL_EVENT_WINDOW_SHOWN ||
                 ev.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
        dirty = true;
      }
    }
    int cur_w = 0, cur_h = 0;
    SDL_GetCurrentRenderOutputSize(renderer, &cur_w, &cur_h);
    if (cur_w <= 0 || cur_h <= 0) {
      SDL_GetWindowSizeInPixels(window, &cur_w, &cur_h);
    }
    if (cur_w > 0 && cur_h > 0 && (cur_w != last_w || cur_h != last_h)) {
      dirty = true;
    }
    if (dirty) {
      last_w = cur_w;
      last_h = cur_h;
      if (logo) {
        int out_w = 0, out_h = 0;
        float tex_w = 0.0f, tex_h = 0.0f;
        SDL_SetRenderLogicalPresentation(renderer, 0, 0,
                                         SDL_LOGICAL_PRESENTATION_DISABLED);
        SDL_GetCurrentRenderOutputSize(renderer, &out_w, &out_h);
        if (out_w <= 0 || out_h <= 0) {
          SDL_GetWindowSizeInPixels(window, &out_w, &out_h);
        }
        if (out_w <= 0 || out_h <= 0) {
          out_w = 1280;
          out_h = 800;
        }
        SDL_GetTextureSize(logo, &tex_w, &tex_h);
        SDL_SetRenderDrawColor(renderer, 13, 18, 30, 255);
        SDL_RenderClear(renderer);
        if (tex_w > 0.0f && tex_h > 0.0f) {
          float sx = ((float)out_w * 0.84f) / tex_w;
          float sy = ((float)out_h * 0.68f) / tex_h;
          float scale = sx < sy ? sx : sy;
          SDL_FRect dst = {
              .w = tex_w * scale,
              .h = tex_h * scale,
          };
          dst.x = ((float)out_w - dst.w) * 0.5f;
          dst.y = ((float)out_h - dst.h) * 0.46f;
          SDL_RenderTexture(renderer, logo, NULL, &dst);
          const char *msg = "Ready for app";
          float text_scale = out_h >= 600 ? 2.0f : 1.0f;
          SDL_SetRenderScale(renderer, text_scale, text_scale);
          SDL_SetRenderDrawColor(renderer, 130, 145, 170, 255);
          float tx =
              (((float)out_w / text_scale) - (float)(strlen(msg) * 8)) * 0.5f;
          float ty = (dst.y + dst.h + (float)out_h * 0.05f) / text_scale;
          SDL_RenderDebugText(renderer, tx, ty, msg);
          SDL_SetRenderScale(renderer, 1.0f, 1.0f);
        }
      } else {
        SDL_SetRenderLogicalPresentation(renderer, 384, 216,
                                         SDL_LOGICAL_PRESENTATION_LETTERBOX);
        SDL_SetRenderDrawColor(renderer, 36, 42, 54, 255);
        SDL_RenderClear(renderer);
        SDL_SetRenderDrawColor(renderer, 136, 192, 208, 255);
        SDL_RenderDebugText(renderer, 152, 98, "VULTITAP");
        SDL_SetRenderDrawColor(renderer, 140, 150, 168, 255);
        SDL_RenderDebugText(renderer, 138, 118, "Ready for app");
      }
      SDL_RenderPresent(renderer);
      dirty = false;
      if (first_paint) {
        first_paint = false;
        vt_sdl_signal_ready();
      }
    }
    SDL_Delay(20);
  }
  if (logo) {
    SDL_DestroyTexture(logo);
  }
  SDL_DestroyRenderer(renderer);
  SDL_DestroyWindow(window);
  SDL_Quit();
  return EXIT_SUCCESS;
}

int main(int argc, char **argv) {
  if (argc == 2 && !strcmp(argv[1], "--waiting-screen")) {
    return run_waiting_screen();
  }
  const char *bind_address = getenv("VULTITAP_BIND_ADDRESS");
  if (bind_address && *bind_address && !vt_net_valid_ip_address(bind_address)) {
    fprintf(stderr, "Invalid VULTITAP_BIND_ADDRESS: %s\n", bind_address);
    return EXIT_FAILURE;
  }

  vt_launch_target launch = {0};
  uint64_t frame_limit = 0;
  bool list_streams = false;
  vt_stream_intent intents[VT_MAX_INTENTS];
  size_t intent_count = 0;
  vt_data_schema data_schemas[VT_MAX_DATA_SCHEMAS];
  size_t data_schema_count = 0;
  uint32_t seat = 0;
  bool cli_seat = false;
  bool mute = false, observe = false, follow = false, pixel_art = false;
  bool abs_pointer = false, capture_keyboard = false;
  const char *prefs_file = NULL;
  bool local_observer = getenv("VULTITAP_LOCAL_OBSERVER") != NULL;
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
  bool want_camera = false;
  bool want_mic = false;
  multi_layout layout = MULTI_LAYOUT_PIP;
  unsigned long playout_ms = 0;
  const char *sample_file = NULL;
  const char *cli_name = NULL;
  const char *positional = NULL;
  for (int i = 1; i < argc; i++) {
    char launch_err[160] = {0};
    int launch_rc = vt_launch_parse_option(argc, argv, &i, &launch, launch_err,
                                           sizeof(launch_err));
    if (launch_rc < 0) {
      fprintf(stderr, "%s\n", launch_err[0] ? launch_err : "Invalid option.");
      vt_launch_target_cleanse(&launch);
      return EXIT_FAILURE;
    }
    if (launch_rc > 0) {
      continue;
    }
    if (!strcmp(argv[i], "--observe")) {
      observe = true;
    } else if (!strcmp(argv[i], "--local-observer")) {
      local_observer = true;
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
    } else if (!strcmp(argv[i], "--data-schema") && i + 1 < argc) {
      if (data_schema_count == VT_MAX_DATA_SCHEMAS) {
        fprintf(stderr, "Specify at most %d data schemas.\n",
                VT_MAX_DATA_SCHEMAS);
        goto usage;
      }
      if (!vt_cli_parse_data_schema(argv[++i],
                                    &data_schemas[data_schema_count])) {
        fprintf(stderr, "Invalid data schema at argument %d.\n", i);
        goto usage;
      }
      data_schema_count++;
    } else if (!strcmp(argv[i], "--follow")) {
      follow = true;
    } else if (!strcmp(argv[i], "--multicast")) {
      multicast = true;
    } else if (!strcmp(argv[i], "--multicast-interface") && i + 1 < argc) {
      multicast = true;
      multicast_iface = argv[++i];
    } else if (!strcmp(argv[i], "--pixel-art")) {
      pixel_art = cli_pixel = true;
    } else if (!strcmp(argv[i], "--prefs-file") && i + 1 < argc) {
      prefs_file = argv[++i];
      if (!*prefs_file || prefs_file[0] == '-') {
        goto usage;
      }
    } else if (!strcmp(argv[i], "--capture-keyboard")) {
      capture_keyboard = true;
    } else if (!strcmp(argv[i], "--abs-pointer")) {
      abs_pointer = true;
    } else if (!strcmp(argv[i], "--playout-ms") && i + 1 < argc) {
      if (!parse_u64_arg(argv[++i], &playout_ms) ||
          playout_ms > VT_AV_SYNC_MAX_PLAYOUT_MS) {
        goto usage;
      }
    } else if (!strncmp(argv[i], "--playout-ms=", 13)) {
      if (!parse_u64_arg(argv[i] + 13, &playout_ms) ||
          playout_ms > VT_AV_SYNC_MAX_PLAYOUT_MS) {
        goto usage;
      }
    } else if (!strcmp(argv[i], "--sample-file") && i + 1 < argc) {
      sample_file = argv[++i];
    } else if (!strcmp(argv[i], "--sample-hz") && i + 1 < argc) {
      sample_hz = number(argv[++i]);
      if (!sample_hz || sample_hz > 60) {
        goto usage;
      }
    } else if (!strcmp(argv[i], "--mute")) {
      mute = cli_mute = true;
    } else if (!strcmp(argv[i], "--camera")) {
      want_camera = true;
    } else if (!strcmp(argv[i], "--mic")) {
      want_mic = true;
    } else if (!strcmp(argv[i], "--layout") && i + 1 < argc) {
      const char *mode = argv[++i];
      if (!strcmp(mode, "split")) {
        layout = MULTI_LAYOUT_SPLIT;
      } else if (!strcmp(mode, "pip")) {
        layout = MULTI_LAYOUT_PIP;
      } else {
        goto usage;
      }
    } else if (!strcmp(argv[i], "--name") && i + 1 < argc) {
      cli_name = argv[++i];
    } else if (!strcmp(argv[i], "--seat") && i + 1 < argc) {
      unsigned long choice = number(argv[++i]);
      seat = choice <= VT_MAX_ENDPOINTS ? (uint32_t)choice : 0;
      cli_seat = true;
      if (!seat) {
        goto usage;
      }
    } else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
      frame_limit = number(argv[++i]);
      if (!frame_limit) {
        goto usage;
      }
    } else if (argv[i][0] != '-' && !positional &&
               launch.kind == VT_LAUNCH_NONE) {
      positional = argv[i];
    } else {
      goto usage;
    }
  }
  if (positional) {
    char launch_err[160] = {0};
    if (!vt_launch_load_positional(positional, &launch, launch_err,
                                   sizeof(launch_err))) {
      fprintf(stderr, "%s\n", launch_err[0] ? launch_err : "Invalid invite.");
      vt_launch_target_cleanse(&launch);
      return EXIT_FAILURE;
    }
  }
  bool using_return = launch.kind == VT_LAUNCH_RETURN;
  bool invited = launch.kind != VT_LAUNCH_NONE;
  bool launch_screen = !invited;
  const char *remote_addr =
      launch.kind == VT_LAUNCH_RETURN   ? launch.return_rec.address
      : launch.kind == VT_LAUNCH_INVITE ? launch.invite.address
                                        : NULL;
  if (!cli_seat && launch.kind == VT_LAUNCH_INVITE) {
    seat = launch.invite.seat_hint;
  }
  bool discover = list_streams || intent_count;
  bool single_video = intent_count == 1 && !intents[0].all &&
                      intents[0].type == QLINQ_CONTENT_VIDEO;
  bool single_data = intent_count == 1 && !intents[0].all &&
                     intents[0].type == QLINQ_CONTENT_DATA;
  if (discover && (!observe || sample_file || sample_hz) && !single_video &&
      !(single_data && !observe && !sample_file && !sample_hz)) {
    fputs("The window requires one video or data intent with select=one, and "
          "the image sampler requires one video intent. Use --observe for "
          "other requests.\n",
          stderr);
    goto usage;
  }
  if (local_observer && !want_camera && !want_mic) {
    seat = 0;
  }
  if ((observe && (!invited || seat || pixel_art || playout_ms)) ||
      (!observe && (sample_file || sample_hz)) ||
      (discover && (!invited || seat)) || (list_streams && intent_count) ||
      (launch_screen && (observe || seat || frame_limit))) {
    goto usage;
  }
  const char *effective_bind =
      bind_address && *bind_address ? bind_address : "0.0.0.0";
  if (!launch_screen && remote_addr && (!bind_address || !*bind_address) &&
      vt_net_same_address_family(remote_addr, "::1")) {
    effective_bind = "::";
  }
  if (multicast_iface && !vt_net_valid_interface_address(multicast_iface)) {
    fprintf(stderr, "Invalid multicast interface address: %s\n",
            multicast_iface);
    goto usage;
  }
  if (!launch_screen && remote_addr &&
      !vt_net_same_address_family(effective_bind, remote_addr)) {
    fputs("Bind address and remote host must use the same IP version.\n",
          stderr);
    goto usage;
  }
  if (multicast && multicast_iface && !launch_screen && remote_addr &&
      !vt_net_same_address_family(multicast_iface, remote_addr)) {
    fputs("Multicast interface and remote host must use the same IP "
          "version.\n",
          stderr);
    goto usage;
  }
  if (pixel_art && (!SDL_VERSION_ATLEAST(3, 4, 0) ||
                    SDL_GetVersion() < SDL_VERSIONNUM(3, 4, 0))) {
    fputs("PixelArt scaling requires SDL 3.4 or newer.\n", stderr);
    goto usage;
  }
  client *viewer = calloc(1, sizeof(*viewer));
  if (!viewer) {
    vt_launch_target_cleanse(&launch);
    return EXIT_FAILURE;
  }
  vt_client_prefs_defaults(&viewer->prefs);
  viewer->prefs_file = prefs_file;
  if (!observe && (!frame_limit || prefs_file)) {
    vt_client_prefs_load(&viewer->prefs, prefs_file);
  }
  if (!observe && prefs_file) {
    viewer->saved_fullscreen = viewer->prefs.fullscreen;
    abs_pointer = abs_pointer || viewer->prefs.abs_pointer;
    capture_keyboard = capture_keyboard || viewer->prefs.capture_keyboard;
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
      .data_schema_count = data_schema_count,
      .data_schemas = data_schema_count ? data_schemas : NULL,
      .observe = observe,
      .prefer_yuv420p = !observe,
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
              .on_stream_record = discover && (observe || single_data)
                                      ? on_rt_stream_record
                                      : NULL,
              .on_stream_gap = discover && observe ? on_rt_stream_gap : NULL,
              .on_stream_video = on_rt_stream_video,
              .on_stream_audio = on_rt_stream_audio,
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
  viewer->local_observer = local_observer;
  viewer->data_dashboard = !observe && single_data;
  viewer->discovery_limit = discover ? frame_limit : 0;
  viewer->observe_limit = (!discover && observe) ? frame_limit : 0;
  viewer->remember_path = local_observer ? NULL : launch.remember_path;
  if (viewer->remember_path && *viewer->remember_path) {
    viewer->has_remember_placeholder = vt_return_record_read_placeholder(
        viewer->remember_path, viewer->remember_placeholder);
  }
  viewer->rt = vt_client_create(&rt_cfg);
  if (launch.kind == VT_LAUNCH_INVITE && viewer->rt) {
    char err[160] = {0};
    if (!invite_compatible(viewer, &launch.invite, err, sizeof(err))) {
      fprintf(stderr, "%s\n", err);
      if (viewer->has_remember_placeholder) {
        vt_return_record_release_placeholder(viewer->remember_path,
                                             viewer->remember_placeholder);
      }
      vt_launch_target_cleanse(&launch);
      vt_client_destroy(viewer->rt);
      free(viewer);
      return EXIT_FAILURE;
    }
  }
  viewer->return_file = launch.return_file;
  if (using_return) {
    viewer->opened_return = launch.return_rec;
    viewer->has_opened_return = true;
  }
  viewer->pixel_art = pixel_art;
  viewer->abs_pointer = abs_pointer;
  viewer->capture_keyboard = capture_keyboard;
  viewer->want_camera = want_camera;
  viewer->want_mic = want_mic;
  viewer->layout = layout;
  if (playout_ms && !observe) {
    viewer->av_sync = vt_av_sync_create((uint32_t)playout_ms);
    if (!viewer->av_sync) {
      vt_launch_target_cleanse(&launch);
      vt_client_destroy(viewer->rt);
      free(viewer);
      return EXIT_FAILURE;
    }
  }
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
  SDL_InitFlags sdl_flags = SDL_INIT_VIDEO |
                            (local_observer ? 0 : SDL_INIT_GAMEPAD) |
                            (mute ? 0 : SDL_INIT_AUDIO);
  SDL_WindowFlags win_flags =
      local_observer ? SDL_WINDOW_FULLSCREEN : SDL_WINDOW_RESIZABLE;
  if (!observe) {
    SDL_SetAppMetadata("Vultitap", NULL, "vultitap-client");
  }
  bool ok = viewer->rt != NULL && sigemptyset(&action.sa_mask) == 0 &&
            sigaction(SIGINT, &action, NULL) == 0 &&
            sigaction(SIGTERM, &action, NULL) == 0;
  if (ok && !observe) {
    ok = SDL_Init(sdl_flags);
    if (ok) {
      int init_w = (!launch_screen && (want_camera || want_mic))
                       ? 1280
                       : VT_SDL_UI_CANVAS_W;
      int init_h = (!launch_screen && (want_camera || want_mic))
                       ? 720
                       : VT_SDL_UI_CANVAS_H;
      if (!local_observer) {
        clamp_window_to_display(SDL_GetPrimaryDisplay(), &init_w, &init_h);
      }
      ok = SDL_CreateWindowAndRenderer("Vultitap", init_w, init_h, win_flags,
                                       &viewer->window, &viewer->renderer);
      if (ok) {
        SDL_GetWindowSize(viewer->window, &viewer->auto_win_w,
                          &viewer->auto_win_h);
      }
    }
  }
  if (ok && !observe) {
    if (local_observer) {
      SDL_HideCursor();
    }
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
    vt_client_set_focused(
        viewer->rt,
        (local_observer && (want_camera || want_mic)) ||
            (SDL_GetWindowFlags(viewer->window) & SDL_WINDOW_INPUT_FOCUS) != 0);
    vt_client_set_paused(viewer->rt, launch_screen);
    if (viewer->prefs.fullscreen && !frame_limit) {
      SDL_SetWindowFullscreen(viewer->window, true);
    }
  }
  if (ok && !observe && !mute) {
    vt_sdl_audio_warmup();
  }
  if (ok && !observe && (want_camera || want_mic)) {
    viewer->capture = vt_media_capture_create();
    if (viewer->capture) {
      if (want_camera &&
          !vt_media_capture_open_camera(viewer->capture, 1280, 720, 30)) {
        viewer->want_camera = false;
      } else if (want_camera) {
        vt_media_capture_set_camera_paused(viewer->capture, true);
        viewer->cam_paused = true;
      }
      if (want_mic && !vt_media_capture_open_mic(viewer->capture, 48000u)) {
        viewer->want_mic = false;
      } else if (want_mic) {
        vt_media_capture_set_mic_paused(viewer->capture, true);
      }
    }
  }
  if (ok && !launch_screen) {
    char err[160] = {0};
    ok = vt_launch_connect(viewer->rt, &launch, err, sizeof(err));
    if (!ok && err[0]) {
      fprintf(stderr, "%s\n", err);
    }
  }
  vt_launch_target_cleanse(&launch);
  const char *trace = getenv("VULTITAP_TRACE_FILE");
  if (ok && trace && *trace) {
    int trace_fd = open(trace, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    viewer->trace = trace_fd >= 0 ? fdopen(trace_fd, "w") : NULL;
    if (!viewer->trace) {
      if (trace_fd >= 0) {
        close(trace_fd);
      }
      perror(trace);
      ok = false;
    } else {
      vt_client_set_trace(viewer->rt, viewer->trace);
    }
  }
  if (ok) {
    ok = run(viewer, frame_limit);
    maybe_save_return(viewer, true);
  }
  if (viewer->remember_path && !viewer->remember_saved &&
      viewer->has_remember_placeholder) {
    vt_return_record_release_placeholder(viewer->remember_path,
                                         viewer->remember_placeholder);
  }
  bool return_rejected =
      using_return && viewer->rt && viewer->rt->return_rejected;
  if (return_rejected && viewer->return_file && viewer->has_opened_return) {
    bool removed = false;
    if (vt_return_record_remove_if_match(viewer->return_file,
                                         &viewer->opened_return, &removed) &&
        removed) {
      fputs("Saved return record is no longer valid and has been cleared.\n",
            stderr);
    }
  }
  vt_return_record_cleanse(&viewer->opened_return);
  if (!ok) {
    const char *detail = observe ? "" : SDL_GetError();
    fprintf(stderr, "Vultitap client stopped%s%s\n", *detail ? ": " : "",
            detail);
  }
  disconnect_session(viewer);
  if (viewer->self_tex) {
    SDL_DestroyTexture(viewer->self_tex);
    viewer->self_tex = NULL;
  }
  vt_media_capture_destroy(viewer->capture);
  viewer->capture = NULL;
  vt_av_sync_destroy(viewer->av_sync);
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
  if (return_rejected) {
    return 3;
  }
  return ok ? EXIT_SUCCESS : EXIT_FAILURE;

usage:
  vt_launch_target_cleanse(&launch);
  fprintf(
      stderr,
      "usage: %s [VT1-... | <file.vti> | --invite-file <path> | --invite-fd "
      "<fd> | --return-file <path> | --return-fd <fd>] [--remember <path>] "
      "[--name "
      "<nick>] [--seat 1..4] [--mute] [--follow] [--multicast] "
      "[--multicast-interface <ip>] [--pixel-art] [--playout-ms N] "
      "[--prefs-file PATH] [--abs-pointer] [--capture-keyboard] [--frames N]\n"
      "  --prefs-file uses a custom client preference file.\n"
      "  --abs-pointer sends absolute desktop pointer coordinates.\n"
      "  --capture-keyboard forwards shortcuts while a keyboard seat is "
      "active;\n"
      "  Ctrl+Alt+Shift+Esc opens the local session menu.\n"
      "watch a single video with --intent "
      "type=video,purpose=camera,facing=aft\n"
      "observer: use a watch invite with --observe [--multicast] "
      "[--multicast-interface <ip>] [--sample-hz N] [--sample-file PATH] "
      "[--frames N]\n"
      "  In --observe, --frames N counts emitted samples or records.\n"
      "  --list-streams watches catalog snapshots. Add --frames 1 to list "
      "once.\n"
      "  --intent type=video|audio|data[,select=one|all][,stream=ID]"
      "[,purpose=P][,facing=F][,aggregation=A][,schema=S][,prefer=C1|C2]\n"
      "  --data-schema SCHEMA[:CODEC] opts into custom DATA schemas.\n"
      "  Repeat --intent for several views. Quote codec lists. "
      "--frames N counts records across views.\n"
      "  Try --intent type=video,purpose=display or "
      "--intent type=data,purpose=telemetry,aggregation=combined\n",
      argv[0]);
  return EXIT_FAILURE;
}
