#include "client/ui_state.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static const uint64_t toast_fade_ns = UINT64_C(700000000);
static const uint64_t default_toast_ns = UINT64_C(3500000000);

void vt_toasts_push(vt_toast_queue *queue, uint64_t now_ns,
                    uint64_t duration_ns, vt_toast_level level,
                    const char *text) {
  if (!queue || !text || !*text) {
    return;
  }
  uint64_t dur = duration_ns ? duration_ns : default_toast_ns;
  vt_toasts_prune(queue, now_ns);
  if (queue->count == VT_TOAST_CAPACITY) {
    memmove(&queue->items[0], &queue->items[1],
            (VT_TOAST_CAPACITY - 1) * sizeof(*queue->items));
    queue->count--;
  }
  vt_toast *slot = &queue->items[queue->count++];
  snprintf(slot->text, sizeof(slot->text), "%s", text);
  slot->level = level;
  slot->created_ns = now_ns;
  slot->expires_ns = now_ns > UINT64_MAX - dur ? UINT64_MAX : now_ns + dur;
}

void vt_toasts_prune(vt_toast_queue *queue, uint64_t now_ns) {
  if (!queue) {
    return;
  }
  size_t kept = 0;
  for (size_t i = 0; i < queue->count; i++) {
    if (now_ns < queue->items[i].expires_ns) {
      if (kept != i) {
        queue->items[kept] = queue->items[i];
      }
      kept++;
    }
  }
  queue->count = kept;
}

uint8_t vt_toast_alpha(const vt_toast *toast, uint64_t now_ns) {
  if (!toast || now_ns >= toast->expires_ns) {
    return 0;
  }
  uint64_t rem = toast->expires_ns - now_ns;
  if (rem >= toast_fade_ns) {
    return 255;
  }
  return (uint8_t)((rem * 255) / toast_fade_ns);
}

static const vt_net_participant *find_member(const vt_net_roster *roster,
                                             uint32_t member_id) {
  for (size_t i = 0; i < roster->count; i++) {
    if (roster->entries[i].member_id == member_id) {
      return &roster->entries[i];
    }
  }
  return NULL;
}

static void display_name(const vt_net_participant *p,
                         char out[VT_INVITE_NICK_SIZE]) {
  if (p->nickname[0]) {
    snprintf(out, VT_INVITE_NICK_SIZE, "%s", p->nickname);
  } else if (p->observer) {
    snprintf(out, VT_INVITE_NICK_SIZE, "Observer #%" PRIu32, p->member_id);
  } else {
    snprintf(out, VT_INVITE_NICK_SIZE, "Guest #%" PRIu32, p->member_id);
  }
}

void vt_roster_diff_notify(vt_toast_queue *toasts, const vt_net_roster *prev,
                           const vt_net_roster *next, uint64_t now_ns) {
  if (!toasts || !prev || !next) {
    return;
  }
  char msg[VT_TOAST_TEXT_MAX];
  char name[VT_INVITE_NICK_SIZE];
  for (size_t i = 0; i < next->count; i++) {
    const vt_net_participant *cur = &next->entries[i];
    const vt_net_participant *old = find_member(prev, cur->member_id);
    display_name(cur, name);
    if ((!old || !old->online) && cur->online) {
      snprintf(msg, sizeof(msg), "%s joined", name);
      vt_toasts_push(toasts, now_ns, default_toast_ns, VT_TOAST_INFO, msg);
    } else if (old && old->seat != cur->seat) {
      if (cur->seat) {
        snprintf(msg, sizeof(msg), "%s took Player %u", name,
                 (unsigned)cur->seat);
        vt_toasts_push(toasts, now_ns, default_toast_ns, VT_TOAST_INFO, msg);
      } else if (old->seat) {
        snprintf(msg, sizeof(msg), "Player %u is now available",
                 (unsigned)old->seat);
        vt_toasts_push(toasts, now_ns, default_toast_ns, VT_TOAST_INFO, msg);
      }
    }
  }
  for (size_t i = 0; i < prev->count; i++) {
    const vt_net_participant *old = &prev->entries[i];
    if (!old->online) {
      continue;
    }
    const vt_net_participant *cur = find_member(next, old->member_id);
    if (!cur || !cur->online) {
      display_name(old, name);
      snprintf(msg, sizeof(msg), "%s left", name);
      vt_toasts_push(toasts, now_ns, default_toast_ns, VT_TOAST_INFO, msg);
    }
  }
}

void vt_friendly_disconnect_error(bool invited, bool was_ready, bool rejected,
                                  bool application_error, uint64_t error_code,
                                  const char *reason, const char *message,
                                  char *out, size_t capacity) {
  if (!out || !capacity) {
    return;
  }
  /* authentication can arrive as DISCONNECTED before PEER_READY */
  rejected |= !was_ready && reason && strstr(reason, "authentication failed");
  if ((application_error && error_code == VT_NET_ERR_MEMBERSHIP_REMOVED) ||
      (reason && !strcmp(reason, "membership removed"))) {
    snprintf(out, capacity, "Removed from the session by the host.");
  } else if ((application_error &&
              error_code == VT_NET_ERR_MEMBERSHIP_REATTACHED) ||
             (reason && !strcmp(reason, "membership reattached"))) {
    snprintf(out, capacity, "Session moved to another client window.");
  } else if (application_error && error_code == VT_NET_ERR_HOST_SHUTDOWN) {
    snprintf(out, capacity, "The host ended the session.");
  } else if (invited && rejected) {
    snprintf(
        out, capacity,
        "Invitation expired, revoked, or already used. Ask for a new one.");
  } else if (rejected) {
    snprintf(out, capacity, "Host rejected credentials.");
  } else if (!was_ready) {
    if (reason && *reason && strcmp(reason, "unspecified") != 0) {
      snprintf(out, capacity, "Could not connect to host: %s", reason);
    } else {
      snprintf(out, capacity,
               "Could not reach host. Check address, port, and firewall.");
    }
  } else if (reason && *reason) {
    snprintf(out, capacity, "Disconnected: %s", reason);
  } else if (message && *message) {
    snprintf(out, capacity, "Connection error: %s", message);
  } else {
    snprintf(out, capacity, "Disconnected from host.");
  }
}

void vt_client_perf_tick(vt_client_perf *perf, uint64_t now_ns) {
  if (!perf) {
    return;
  }
  if (!perf->window_start_ns || now_ns < perf->window_start_ns) {
    perf->window_start_ns = now_ns;
    return;
  }
  uint64_t elapsed = now_ns - perf->window_start_ns;
  if (elapsed >= UINT64_C(1000000000)) {
    double secs = (double)elapsed / 1000000000.0;
    perf->fps = (double)perf->window_frames / secs;
    perf->bitrate_mbps =
        ((double)perf->window_bytes * 8.0) / (secs * 1000000.0);
    perf->window_start_ns = now_ns;
    perf->window_frames = 0;
    perf->window_bytes = 0;
  }
}

void vt_client_perf_note_video(vt_client_perf *perf, uint64_t now_ns,
                               size_t payload_bytes, double decode_ms) {
  if (!perf) {
    return;
  }
  if (!perf->window_start_ns) {
    perf->window_start_ns = now_ns;
  }
  perf->window_frames++;
  perf->window_bytes += payload_bytes;
  perf->decode_ms = perf->decode_ms > 0.0
                        ? perf->decode_ms * 0.8 + decode_ms * 0.2
                        : decode_ms;
  vt_client_perf_tick(perf, now_ns);
}

void vt_client_perf_note_audio(vt_client_perf *perf, uint64_t now_ns,
                               size_t payload_bytes) {
  if (!perf) {
    return;
  }
  if (!perf->window_start_ns) {
    perf->window_start_ns = now_ns;
  }
  perf->window_bytes += payload_bytes;
  vt_client_perf_tick(perf, now_ns);
}

bool vt_manifest_has_gamepad(const vt_manifest *manifest) {
  if (!manifest || manifest->multi_media) {
    return false;
  }
  size_t count = manifest->endpoint_count <= VT_MAX_ENDPOINTS
                     ? manifest->endpoint_count
                     : VT_MAX_ENDPOINTS;
  for (size_t i = 0; i < count; i++) {
    if (manifest->endpoints[i].device == VT_DEVICE_GAMEPAD) {
      return true;
    }
  }
  return false;
}

bool vt_manifest_is_retro_video(const vt_manifest *manifest) {
  return manifest && !manifest->multi_media && manifest->width > 0 &&
         manifest->height > 0 && manifest->width <= 640 &&
         manifest->height <= 480;
}

void vt_client_preferred_window_size(const vt_manifest *manifest,
                                     int *width_out, int *height_out) {
  int w = 768;
  int h = 672;
  if (manifest) {
    if (manifest->multi_media) {
      w = 1280;
      h = 720;
    } else if (manifest->width && manifest->height) {
      const uint32_t max_w = 1280u;
      const uint32_t max_h = 720u;
      uint32_t mw = manifest->width;
      uint32_t mh = manifest->height;
      if (mw > max_w || mh > max_h) {
        if ((uint64_t)mw * max_h >= (uint64_t)mh * max_w) {
          w = (int)max_w;
          h = (int)(((uint64_t)mh * max_w + mw / 2u) / mw);
        } else {
          h = (int)max_h;
          w = (int)(((uint64_t)mw * max_h + mh / 2u) / mh);
        }
      } else {
        uint32_t scale = max_w / mw;
        uint32_t scale_h = max_h / mh;
        if (scale_h < scale) {
          scale = scale_h;
        }
        if (scale < 1u) {
          scale = 1u;
        }
        w = (int)(mw * scale);
        h = (int)(mh * scale);
      }
      if (w < 320) {
        w = 320;
      }
      if (h < 240) {
        h = 240;
      }
    }
  }
  if (width_out) {
    *width_out = w;
  }
  if (height_out) {
    *height_out = h;
  }
}

size_t vt_overlay_build_menu_caps(vt_overlay_item items[VT_OVERLAY_MENU_MAX],
                                  vt_overlay_caps caps,
                                  const bool seat_exists[VT_MAX_ENDPOINTS],
                                  const bool seat_occupied[VT_MAX_ENDPOINTS]) {
  static const char *const take_player[VT_MAX_ENDPOINTS] = {
      "Take Player 1",
      "Take Player 2",
      "Take Player 3",
      "Take Player 4",
  };
  static const char *const req_player[VT_MAX_ENDPOINTS] = {
      "Request Player 1 (occupied)",
      "Request Player 2 (occupied)",
      "Request Player 3 (occupied)",
      "Request Player 4 (occupied)",
  };
  static const char *const take_seat[VT_MAX_ENDPOINTS] = {
      "Join Seat 1",
      "Join Seat 2",
      "Join Seat 3",
      "Join Seat 4",
  };
  static const char *const req_seat[VT_MAX_ENDPOINTS] = {
      "Request Seat 1 (occupied)",
      "Request Seat 2 (occupied)",
      "Request Seat 3 (occupied)",
      "Request Seat 4 (occupied)",
  };
  const char *const *take_labels = caps.has_gamepad ? take_player : take_seat;
  const char *const *req_labels = caps.has_gamepad ? req_player : req_seat;
  size_t count = 0;
  items[count++] = (vt_overlay_item){VT_OVERLAY_RESUME, "Resume"};
  items[count++] = (vt_overlay_item){VT_OVERLAY_PARTICIPANTS, "Participants"};
  if (caps.can_play) {
    if (caps.has_seat) {
      items[count++] = (vt_overlay_item){
          VT_OVERLAY_RELEASE_SEAT,
          caps.has_gamepad ? "Release controller" : "Leave seat",
      };
    } else if (seat_exists && seat_occupied) {
      for (size_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
        if (seat_exists[i]) {
          items[count++] = (vt_overlay_item){
              (vt_overlay_action)(VT_OVERLAY_CLAIM_SEAT_1 + i),
              seat_occupied[i] ? req_labels[i] : take_labels[i],
          };
        }
      }
    }
  }
  if (caps.can_play && caps.has_gamepad) {
    items[count++] =
        (vt_overlay_item){VT_OVERLAY_CONTROLLER, "Controller settings"};
  }
  items[count++] = (vt_overlay_item){VT_OVERLAY_AUDIO_VIDEO, "Audio & video"};
  items[count++] = (vt_overlay_item){VT_OVERLAY_STATS, "Connection statistics"};
  items[count++] = (vt_overlay_item){VT_OVERLAY_LEAVE, "Leave session"};
  return count;
}

size_t vt_overlay_build_menu(vt_overlay_item items[VT_OVERLAY_MENU_MAX],
                             bool can_play, bool has_seat,
                             const bool seat_exists[VT_MAX_ENDPOINTS],
                             const bool seat_occupied[VT_MAX_ENDPOINTS]) {
  vt_overlay_caps caps = {
      .can_play = can_play,
      .has_seat = has_seat,
      .has_gamepad = true,
  };
  return vt_overlay_build_menu_caps(items, caps, seat_exists, seat_occupied);
}

size_t vt_overlay_build_av_menu(vt_av_item items[VT_AV_MENU_MAX],
                                vt_av_caps caps) {
  size_t count = 0;
  if (caps.in_launch || caps.has_audio) {
    items[count++] = VT_AV_ITEM_VOLUME;
    items[count++] = VT_AV_ITEM_MUTE;
  }
  if (!caps.in_launch && caps.has_camera) {
    items[count++] = VT_AV_ITEM_CAMERA;
  }
  if (!caps.in_launch && caps.has_microphone) {
    items[count++] = VT_AV_ITEM_MICROPHONE;
  }
  if (!caps.in_launch && caps.multi_media) {
    items[count++] = VT_AV_ITEM_LAYOUT;
  }
  items[count++] = VT_AV_ITEM_FULLSCREEN;
  if (caps.in_launch || caps.retro_video) {
    items[count++] = VT_AV_ITEM_INTEGER_SCALE;
    items[count++] = VT_AV_ITEM_PIXEL_ART;
  }
  items[count++] = VT_AV_ITEM_PERF_HUD;
  items[count++] = VT_AV_ITEM_NICKNAME;
  items[count++] = VT_AV_ITEM_BACK;
  return count;
}

uint32_t vt_find_open_seat(const vt_net_state *state) {
  if (!state || !state->app_id[0]) {
    return 0;
  }
  const vt_manifest *manifest = &state->manifest;
  size_t count = manifest->endpoint_count <= VT_MAX_ENDPOINTS
                     ? manifest->endpoint_count
                     : VT_MAX_ENDPOINTS;
  for (size_t i = 0; i < count; i++) {
    uint32_t seat = manifest->endpoints[i].seat;
    if (!seat) {
      continue;
    }
    bool occupied = false;
    for (size_t j = 0; j < count; j++) {
      if (manifest->endpoints[j].seat == seat && state->leases[j]) {
        occupied = true;
        break;
      }
    }
    if (!occupied) {
      return seat;
    }
  }
  return 0;
}
