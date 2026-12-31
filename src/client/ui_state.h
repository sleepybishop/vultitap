#ifndef VULTITAP_CLIENT_UI_STATE_H
#define VULTITAP_CLIENT_UI_STATE_H

#include "fabric/qlinq_protocol.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { VT_TOAST_CAPACITY = 4, VT_TOAST_TEXT_MAX = 128 };

typedef enum {
  VT_TOAST_INFO = 0,
  VT_TOAST_WARN = 1,
  VT_TOAST_ERROR = 2,
} vt_toast_level;

typedef struct {
  char text[VT_TOAST_TEXT_MAX];
  vt_toast_level level;
  uint64_t created_ns;
  uint64_t expires_ns;
} vt_toast;

typedef struct {
  vt_toast items[VT_TOAST_CAPACITY];
  size_t count;
} vt_toast_queue;

void vt_toasts_push(vt_toast_queue *queue, uint64_t now_ns,
                    uint64_t duration_ns, vt_toast_level level,
                    const char *text);
void vt_toasts_prune(vt_toast_queue *queue, uint64_t now_ns);
/* returns 0..255 opacity with smooth fade-out in the final 700ms */
uint8_t vt_toast_alpha(const vt_toast *toast, uint64_t now_ns);

void vt_roster_diff_notify(vt_toast_queue *toasts, const vt_net_roster *prev,
                           const vt_net_roster *next, uint64_t now_ns);

void vt_friendly_disconnect_error(bool invited, bool was_ready, bool rejected,
                                  bool application_error, uint64_t error_code,
                                  const char *reason, const char *message,
                                  char *out, size_t capacity);

typedef struct {
  uint64_t window_start_ns;
  uint64_t window_frames;
  uint64_t window_bytes;
  double fps;
  double bitrate_mbps;
  double decode_ms;
} vt_client_perf;

void vt_client_perf_note_video(vt_client_perf *perf, uint64_t now_ns,
                               size_t payload_bytes, double decode_ms);
void vt_client_perf_note_audio(vt_client_perf *perf, uint64_t now_ns,
                               size_t payload_bytes);
void vt_client_perf_tick(vt_client_perf *perf, uint64_t now_ns);

typedef enum {
  VT_OVERLAY_RESUME = 0,
  VT_OVERLAY_PARTICIPANTS,
  VT_OVERLAY_RELEASE_SEAT,
  VT_OVERLAY_CLAIM_SEAT_1,
  VT_OVERLAY_CLAIM_SEAT_2,
  VT_OVERLAY_CLAIM_SEAT_3,
  VT_OVERLAY_CLAIM_SEAT_4,
  VT_OVERLAY_CONTROLLER,
  VT_OVERLAY_AUDIO_VIDEO,
  VT_OVERLAY_STATS,
  VT_OVERLAY_LEAVE,
} vt_overlay_action;

typedef enum {
  VT_AV_ITEM_VOLUME = 0,
  VT_AV_ITEM_MUTE,
  VT_AV_ITEM_CAMERA,
  VT_AV_ITEM_MICROPHONE,
  VT_AV_ITEM_LAYOUT,
  VT_AV_ITEM_FULLSCREEN,
  VT_AV_ITEM_INTEGER_SCALE,
  VT_AV_ITEM_PIXEL_ART,
  VT_AV_ITEM_PERF_HUD,
  VT_AV_ITEM_NICKNAME,
  VT_AV_ITEM_BACK,
} vt_av_item;

enum { VT_OVERLAY_MENU_MAX = 12, VT_AV_MENU_MAX = 12 };

typedef struct {
  vt_overlay_action action;
  const char *label;
} vt_overlay_item;

typedef struct {
  bool can_play;
  bool has_seat;
  bool has_gamepad;
  bool multi_media;
} vt_overlay_caps;

typedef struct {
  bool in_launch;
  bool has_audio;
  bool has_camera;
  bool has_microphone;
  bool multi_media;
  bool pixel_video;
} vt_av_caps;

bool vt_manifest_has_gamepad(const vt_manifest *manifest);
bool vt_manifest_is_pixel_video(const vt_manifest *manifest);
void vt_client_preferred_window_size(const vt_manifest *manifest,
                                     int *width_out, int *height_out);

size_t vt_overlay_build_menu_caps(vt_overlay_item items[VT_OVERLAY_MENU_MAX],
                                  vt_overlay_caps caps,
                                  const bool seat_exists[VT_MAX_ENDPOINTS],
                                  const bool seat_occupied[VT_MAX_ENDPOINTS]);
size_t vt_overlay_build_menu(vt_overlay_item items[VT_OVERLAY_MENU_MAX],
                             bool can_play, bool has_seat,
                             const bool seat_exists[VT_MAX_ENDPOINTS],
                             const bool seat_occupied[VT_MAX_ENDPOINTS]);
size_t vt_overlay_build_av_menu(vt_av_item items[VT_AV_MENU_MAX],
                                vt_av_caps caps);
/* return the first unoccupied seat in manifest order, or zero if none */
uint32_t vt_find_open_seat(const vt_net_state *state);

#endif
