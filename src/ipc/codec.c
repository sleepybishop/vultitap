#define _POSIX_C_SOURCE 200809L

#include "ipc/codec.h"

#include <stdlib.h>
#include <string.h>

void vt_ipc_encode_input(uint8_t bytes[32], const vt_input *input) {
  memset(bytes, 0, 32);
  vt_put32(bytes, input->seat);
  vt_put32(bytes + 4, input->endpoint);
  vt_put32(bytes + 8, input->device);
  vt_put64(bytes + 12, input->sequence);
  switch (input->device) {
  case VT_DEVICE_GAMEPAD:
    vt_put16(bytes + 20, input->state.pad_buttons);
    break;
  case VT_DEVICE_KEYBOARD:
    bytes[20] = input->state.key.code;
    bytes[21] = input->state.key.pressed;
    break;
  case VT_DEVICE_POINTER:
    vt_put32(bytes + 20, (uint32_t)input->state.pointer.dx);
    vt_put32(bytes + 24, (uint32_t)input->state.pointer.dy);
    vt_put16(bytes + 28, input->state.pointer.buttons);
    break;
  case VT_DEVICE_TOUCH:
    vt_put16(bytes + 20, (uint16_t)input->state.touch.x);
    vt_put16(bytes + 22, (uint16_t)input->state.touch.y);
    bytes[24] = input->state.touch.pressed ? 1 : 0;
    break;
  }
}

size_t vt_ipc_encode_input_ex(uint8_t bytes[VT_IPC_INPUT_MAX],
                              const vt_input *input) {
  vt_ipc_encode_input(bytes, input);
  if (input->device == VT_DEVICE_POINTER &&
      (input->state.pointer.absolute || input->state.pointer.wheel_x ||
       input->state.pointer.wheel_y)) {
    memset(bytes + 30, 0, VT_IPC_INPUT_MAX - 30);
    vt_put16(bytes + 30, (uint16_t)input->state.pointer.wheel_x);
    vt_put16(bytes + 32, (uint16_t)input->state.pointer.wheel_y);
    vt_put16(bytes + 34, input->state.pointer.x);
    vt_put16(bytes + 36, input->state.pointer.y);
    bytes[38] = input->state.pointer.absolute ? 1 : 0;
    return VT_IPC_INPUT_MAX;
  }
  return VT_IPC_INPUT_SIZE;
}

bool vt_ipc_decode_input_ex(const uint8_t *bytes, size_t len, vt_input *input) {
  if (!bytes || !input ||
      (len != VT_IPC_INPUT_SIZE && len != VT_IPC_INPUT_MAX)) {
    return false;
  }
  uint32_t device = vt_get32(bytes + 8);
  *input = (vt_input){
      .seat = vt_get32(bytes),
      .endpoint = vt_get32(bytes + 4),
      .device = device,
      .sequence = vt_get64(bytes + 12),
  };
  switch (device) {
  case VT_DEVICE_GAMEPAD:
    input->state.pad_buttons = vt_get16(bytes + 20);
    return true;
  case VT_DEVICE_KEYBOARD:
    input->state.key.code = bytes[20];
    input->state.key.pressed = bytes[21] != 0;
    return bytes[21] <= 1;
  case VT_DEVICE_POINTER:
    input->state.pointer.dx = vt_get_s32(bytes + 20);
    input->state.pointer.dy = vt_get_s32(bytes + 24);
    input->state.pointer.buttons = vt_get16(bytes + 28);
    if (len == VT_IPC_INPUT_MAX) {
      if (bytes[38] > 1 || bytes[39] != 0) {
        return false;
      }
      input->state.pointer.wheel_x = vt_get_s16(bytes + 30);
      input->state.pointer.wheel_y = vt_get_s16(bytes + 32);
      input->state.pointer.x = vt_get16(bytes + 34);
      input->state.pointer.y = vt_get16(bytes + 36);
      input->state.pointer.absolute = bytes[38] != 0;
    }
    return true;
  case VT_DEVICE_TOUCH:
    input->state.touch.x = vt_get_s16(bytes + 20);
    input->state.touch.y = vt_get_s16(bytes + 22);
    input->state.touch.pressed = bytes[24] != 0;
    return bytes[24] <= 1;
  }
  return false;
}

bool vt_ipc_decode_input(const uint8_t bytes[32], vt_input *input) {
  return vt_ipc_decode_input_ex(bytes, VT_IPC_INPUT_SIZE, input);
}

size_t vt_encode_session_manifest(uint8_t *bytes, const vt_manifest *manifest) {
  vt_put32(bytes, manifest->width);
  vt_put32(bytes + 4, manifest->height);
  vt_put32(bytes + 8, manifest->ticks_per_second);
  vt_put32(bytes + 12, manifest->audio_rate);
  vt_put32(bytes + 16, (uint32_t)manifest->endpoint_count);
  vt_put32(bytes + 20, (uint32_t)manifest->camera |
                           ((uint32_t)manifest->microphone << 1) |
                           ((uint32_t)manifest->app_messages << 2));
  for (size_t index = 0; index < manifest->endpoint_count; index++) {
    uint8_t *endpoint = bytes + 24 + index * 12;
    vt_put32(endpoint, manifest->endpoints[index].seat);
    vt_put32(endpoint + 4, manifest->endpoints[index].endpoint);
    vt_put32(endpoint + 8, manifest->endpoints[index].device);
  }
  return 24 + 12 * manifest->endpoint_count;
}

bool vt_decode_session_manifest(const uint8_t *bytes, size_t length,
                                vt_manifest *manifest) {
  if (!bytes || !manifest || length < 24) {
    return false;
  }
  uint32_t count = vt_get32(bytes + 16);
  uint32_t media = vt_get32(bytes + 20);
  if (count > VT_MAX_ENDPOINTS || length != 24 + 12 * count || media > 7) {
    return false;
  }
  vt_manifest decoded = {
      .width = vt_get32(bytes),
      .height = vt_get32(bytes + 4),
      .ticks_per_second = vt_get32(bytes + 8),
      .audio_rate = vt_get32(bytes + 12),
      .endpoint_count = count,
      .camera = (media & 1) != 0,
      .microphone = (media & 2) != 0,
      .app_messages = (media & 4) != 0,
  };
  bool has_video = decoded.width != 0 || decoded.height != 0;
  if (has_video && (!decoded.width || !decoded.height ||
                    decoded.width > VT_VIDEO_MAX_WIDTH ||
                    decoded.height > VT_VIDEO_MAX_HEIGHT ||
                    decoded.width > VT_VIDEO_MAX_PIXELS / decoded.height)) {
    return false;
  }
  if ((decoded.camera && !has_video) ||
      (decoded.microphone && !decoded.audio_rate)) {
    return false;
  }
  for (size_t index = 0; index < count; index++) {
    const uint8_t *endpoint = bytes + 24 + index * 12;
    vt_endpoint ep = {vt_get32(endpoint), vt_get32(endpoint + 4),
                      vt_get32(endpoint + 8)};
    if (!ep.seat || !ep.endpoint || ep.device < VT_DEVICE_GAMEPAD ||
        ep.device > VT_DEVICE_TOUCH) {
      return false;
    }
    for (size_t prior = 0; prior < index; prior++) {
      if (decoded.endpoints[prior].endpoint == ep.endpoint) {
        return false;
      }
    }
    decoded.endpoints[index] = ep;
  }
  *manifest = decoded;
  return true;
}

size_t vt_ipc_encode_manifest_ex(uint8_t *bytes, size_t capacity,
                                 const vt_manifest *manifest, bool video_shm) {
  if (!bytes || !manifest || manifest->endpoint_count > VT_MAX_ENDPOINTS) {
    return 0;
  }
  size_t base = 24 + 12 * manifest->endpoint_count;
  size_t profile_len = strnlen(manifest->profile, sizeof(manifest->profile));
  if (profile_len >= sizeof(manifest->profile)) {
    return 0;
  }
  size_t total = base + 10 + profile_len;
  if (total > capacity) {
    return 0;
  }
  vt_encode_session_manifest(bytes, manifest);
  uint32_t caps =
      (manifest->checkpoints ? 1u : 0u) | (manifest->reconfigure ? 2u : 0u) |
      (manifest->encoded_video ? 4u : 0u) | (video_shm ? 8u : 0u) |
      (manifest->encoded_video && manifest->encoded_format == VT_PIXFMT_HEVC
           ? 16u
           : 0u) |
      (manifest->app_messages ? 32u : 0u);
  vt_put32(bytes + base, manifest->native_video_fps);
  vt_put32(bytes + base + 4, caps);
  vt_put16(bytes + base + 8, (uint16_t)profile_len);
  if (profile_len) {
    memcpy(bytes + base + 10, manifest->profile, profile_len);
  }
  return total;
}

size_t vt_ipc_encode_manifest(uint8_t *bytes, size_t capacity,
                              const vt_manifest *manifest) {
  return vt_ipc_encode_manifest_ex(bytes, capacity, manifest, false);
}

bool vt_ipc_decode_manifest_ex(const uint8_t *bytes, size_t length,
                               vt_manifest *manifest, bool *video_shm) {
  if (video_shm) {
    *video_shm = false;
  }
  if (!bytes || !manifest || length < 24) {
    return false;
  }
  uint32_t count = vt_get32(bytes + 16);
  if (count > VT_MAX_ENDPOINTS) {
    return false;
  }
  size_t base = 24 + 12 * count;
  if (length < base + 10) {
    return false;
  }
  vt_manifest decoded;
  if (!vt_decode_session_manifest(bytes, base, &decoded)) {
    return false;
  }
  decoded.native_video_fps = vt_get32(bytes + base);
  uint32_t caps = vt_get32(bytes + base + 4);
  uint16_t profile_len = vt_get16(bytes + base + 8);
  if (caps > 63 || profile_len >= sizeof(decoded.profile) ||
      length != base + 10 + profile_len ||
      memchr(bytes + base + 10, 0, profile_len)) {
    return false;
  }
  decoded.checkpoints = (caps & 1u) != 0;
  decoded.reconfigure = (caps & 2u) != 0;
  decoded.encoded_video = (caps & 4u) != 0;
  decoded.encoded_format = (caps & 16u) != 0       ? (uint8_t)VT_PIXFMT_HEVC
                           : decoded.encoded_video ? (uint8_t)VT_PIXFMT_H264
                                                   : 0;
  decoded.app_messages = decoded.app_messages || (caps & 32u) != 0;
  if (video_shm) {
    *video_shm = (caps & 8u) != 0;
  }
  if (profile_len) {
    memcpy(decoded.profile, bytes + base + 10, profile_len);
    decoded.profile[profile_len] = '\0';
  }
  *manifest = decoded;
  return true;
}

bool vt_ipc_decode_manifest(const uint8_t *bytes, size_t length,
                            vt_manifest *manifest) {
  return vt_ipc_decode_manifest_ex(bytes, length, manifest, NULL);
}

size_t vt_ipc_encode_open(uint8_t *bytes, size_t capacity,
                          const vt_config *config) {
  if (!bytes || !config) {
    return 0;
  }
  size_t app_len = config->app_id ? strlen(config->app_id) : 0;
  size_t save_len = config->save_dir ? strlen(config->save_dir) : 0;
  size_t cfg_len = config->config_text ? strlen(config->config_text) : 0;
  if (app_len >= 64 || save_len >= 512 ||
      24 + app_len + save_len + cfg_len > capacity ||
      24 + app_len + save_len + cfg_len > VT_IPC_CONTROL_MAX) {
    return 0;
  }
  vt_put32(bytes, config->width);
  vt_put32(bytes + 4, config->height);
  vt_put32(bytes + 8, 0);
  vt_put32(bytes + 12, (uint32_t)config->manual_clock);
  vt_put16(bytes + 16, (uint16_t)app_len);
  vt_put16(bytes + 18, (uint16_t)save_len);
  vt_put32(bytes + 20, (uint32_t)cfg_len);
  size_t pos = 24;
  if (app_len) {
    memcpy(bytes + pos, config->app_id, app_len);
    pos += app_len;
  }
  if (save_len) {
    memcpy(bytes + pos, config->save_dir, save_len);
    pos += save_len;
  }
  if (cfg_len) {
    memcpy(bytes + pos, config->config_text, cfg_len);
    pos += cfg_len;
  }
  return pos;
}

bool vt_ipc_decode_open(const uint8_t *bytes, size_t length, vt_ipc_open *out) {
  if (!bytes || !out || length < 24) {
    return false;
  }
  *out = (vt_ipc_open){0};
  uint32_t mode = vt_get32(bytes + 12);
  uint16_t app_len = vt_get16(bytes + 16);
  uint16_t save_len = vt_get16(bytes + 18);
  uint32_t cfg_len = vt_get32(bytes + 20);
  if (mode > 1 || app_len >= sizeof(out->app_id) ||
      save_len >= sizeof(out->save_dir) ||
      (size_t)24 + app_len + save_len + cfg_len != length) {
    return false;
  }
  size_t pos = 24;
  if (memchr(bytes + pos, 0, app_len) ||
      memchr(bytes + pos + app_len, 0, save_len) ||
      memchr(bytes + pos + app_len + save_len, 0, cfg_len)) {
    return false;
  }
  out->width = vt_get32(bytes);
  out->height = vt_get32(bytes + 4);
  out->manual_clock = mode != 0;
  if (app_len) {
    memcpy(out->app_id, bytes + pos, app_len);
    pos += app_len;
  }
  if (save_len) {
    memcpy(out->save_dir, bytes + pos, save_len);
    pos += save_len;
  }
  if (cfg_len) {
    out->config_text = malloc((size_t)cfg_len + 1);
    if (!out->config_text) {
      return false;
    }
    memcpy(out->config_text, bytes + pos, cfg_len);
    out->config_text[cfg_len] = '\0';
  }
  return true;
}

bool vt_ipc_encode_video(vt_ipc_tx *tx, uint64_t generation, uint64_t lease,
                         const vt_video *video) {
  if (!tx || !video || !video->width || !video->height ||
      video->width > VT_VIDEO_MAX_WIDTH ||
      video->height > VT_VIDEO_MAX_HEIGHT ||
      video->echo_count > VT_MAX_ENDPOINTS) {
    return false;
  }
  if (video->format == VT_PIXFMT_H264 || video->format == VT_PIXFMT_HEVC) {
    if (lease || !video->encoded || !video->encoded_size ||
        video->encoded_size > VT_VIDEO_ENCODED_MAX ||
        video->width > VT_VIDEO_MAX_PIXELS / video->height) {
      return false;
    }
    size_t metadata = 28 + 12 * video->echo_count;
    vt_ipc_kind kind =
        video->format == VT_PIXFMT_HEVC ? VT_IPC_VIDEO_HEVC : VT_IPC_VIDEO_H264;
    uint8_t *bytes =
        vt_ipc_record(tx, (vt_ipc_header){
                              kind,
                              (uint32_t)(metadata + 1 + video->encoded_size),
                              generation,
                              0,
                          });
    if (!bytes) {
      return false;
    }
    vt_put32(bytes, video->width);
    vt_put32(bytes + 4, video->height);
    vt_put64(bytes + 8, video->index);
    vt_put64(bytes + 16, video->pts_ns);
    vt_put32(bytes + 24, (uint32_t)video->echo_count);
    for (size_t index = 0; index < video->echo_count; index++) {
      vt_put32(bytes + 28 + 12 * index, video->echoes[index].endpoint);
      vt_put64(bytes + 32 + 12 * index, video->echoes[index].sequence);
    }
    bytes[metadata] =
        (uint8_t)((video->keyframe ? 1u : 0u) | (video->slice_more ? 2u : 0u));
    memcpy(bytes + metadata + 1, video->encoded, video->encoded_size);
    return true;
  }
  if (video->format == VT_PIXFMT_YUV420P) {
    if (lease || (video->width & 1u) != 0 || (video->height & 1u) != 0 ||
        video->width > VT_VIDEO_MAX_PIXELS / video->height ||
        !video->planes[0] || !video->planes[1] || !video->planes[2] ||
        video->plane_pitch[0] < video->width ||
        video->plane_pitch[1] < video->width / 2 ||
        video->plane_pitch[2] < video->width / 2) {
      return false;
    }
    size_t y_size = (size_t)video->width * video->height;
    size_t cw = video->width / 2;
    size_t ch = video->height / 2;
    size_t uv_size = cw * ch;
    size_t metadata = 28 + 12 * video->echo_count;
    uint8_t *bytes =
        vt_ipc_record(tx, (vt_ipc_header){
                              VT_IPC_VIDEO_YUV,
                              (uint32_t)(metadata + y_size + 2 * uv_size),
                              generation,
                              0,
                          });
    if (!bytes) {
      return false;
    }
    vt_put32(bytes, video->width);
    vt_put32(bytes + 4, video->height);
    vt_put64(bytes + 8, video->index);
    vt_put64(bytes + 16, video->pts_ns);
    vt_put32(bytes + 24, (uint32_t)video->echo_count);
    for (size_t index = 0; index < video->echo_count; index++) {
      vt_put32(bytes + 28 + 12 * index, video->echoes[index].endpoint);
      vt_put64(bytes + 32 + 12 * index, video->echoes[index].sequence);
    }
    uint8_t *dst = bytes + metadata;
    for (uint32_t row = 0; row < video->height; row++) {
      memcpy(dst + (size_t)row * video->width,
             video->planes[0] + (size_t)row * video->plane_pitch[0],
             video->width);
    }
    dst += y_size;
    for (uint32_t row = 0; row < ch; row++) {
      memcpy(dst + (size_t)row * cw,
             video->planes[1] + (size_t)row * video->plane_pitch[1], cw);
    }
    dst += uv_size;
    for (uint32_t row = 0; row < ch; row++) {
      memcpy(dst + (size_t)row * cw,
             video->planes[2] + (size_t)row * video->plane_pitch[2], cw);
    }
    return true;
  }
  size_t max_pixels = lease ? VT_VIDEO_PIXELS : VT_VIDEO_MAX_PIXELS;
  if (!video->pixels || video->width > max_pixels / video->height ||
      video->pitch_bytes != 2 * video->width) {
    return false;
  }
  size_t pixels = (size_t)video->width * video->height;
  size_t metadata = lease ? 32 : 28 + 12 * video->echo_count;
  uint8_t *bytes = vt_ipc_record(tx, (vt_ipc_header){
                                         lease ? VT_IPC_CAMERA : VT_IPC_VIDEO,
                                         (uint32_t)(metadata + 2 * pixels),
                                         generation,
                                         0,
                                     });
  if (!bytes) {
    return false;
  }
  uint8_t *fields = bytes;
  if (lease) {
    vt_put64(fields, lease);
    fields += 8;
  }
  vt_put32(fields, video->width);
  vt_put32(fields + 4, video->height);
  vt_put64(fields + 8, video->index);
  vt_put64(fields + 16, video->pts_ns);
  if (!lease) {
    vt_put32(fields + 24, (uint32_t)video->echo_count);
    for (size_t index = 0; index < video->echo_count; index++) {
      vt_put32(fields + 28 + 12 * index, video->echoes[index].endpoint);
      vt_put64(fields + 32 + 12 * index, video->echoes[index].sequence);
    }
  }
  for (size_t index = 0; index < pixels; index++) {
    vt_put16(bytes + metadata + 2 * index, video->pixels[index]);
  }
  return true;
}

bool vt_ipc_encode_video_shm(vt_ipc_tx *tx, uint64_t generation, uint32_t slot,
                             const vt_video *video) {
  if (!tx || !video || !video->width || !video->height ||
      video->width > VT_VIDEO_MAX_WIDTH ||
      video->height > VT_VIDEO_MAX_HEIGHT ||
      video->width > VT_VIDEO_MAX_PIXELS / video->height ||
      video->echo_count > VT_MAX_ENDPOINTS ||
      (video->format != VT_PIXFMT_RGB565 &&
       video->format != VT_PIXFMT_YUV420P)) {
    return false;
  }
  if (video->format == VT_PIXFMT_YUV420P &&
      ((video->width & 1u) != 0 || (video->height & 1u) != 0)) {
    return false;
  }
  size_t length = 36 + 12 * video->echo_count;
  uint8_t *bytes = vt_ipc_record(
      tx, (vt_ipc_header){VT_IPC_VIDEO_SHM, (uint32_t)length, generation, 0});
  if (!bytes) {
    return false;
  }
  vt_put32(bytes, video->width);
  vt_put32(bytes + 4, video->height);
  vt_put64(bytes + 8, video->index);
  vt_put64(bytes + 16, video->pts_ns);
  vt_put32(bytes + 24, (uint32_t)video->echo_count);
  vt_put32(bytes + 28, slot);
  vt_put32(bytes + 32, (uint32_t)video->format);
  for (size_t index = 0; index < video->echo_count; index++) {
    vt_put32(bytes + 36 + 12 * index, video->echoes[index].endpoint);
    vt_put64(bytes + 40 + 12 * index, video->echoes[index].sequence);
  }
  return true;
}

bool vt_ipc_decode_video_ex(const vt_ipc_rx *rx, const vt_manifest *manifest,
                            uint16_t *pixels, size_t pixels_cap,
                            vt_video *video) {
  if (!rx || !rx->payload || !manifest || !pixels || !video ||
      (rx->header.kind != VT_IPC_VIDEO && rx->header.kind != VT_IPC_CAMERA) ||
      !manifest->width || !manifest->height ||
      manifest->width > VT_VIDEO_MAX_WIDTH ||
      manifest->height > VT_VIDEO_MAX_HEIGHT ||
      manifest->endpoint_count > VT_MAX_ENDPOINTS) {
    return false;
  }
  bool camera = rx->header.kind == VT_IPC_CAMERA;
  size_t max_pixels = camera ? VT_VIDEO_PIXELS : VT_VIDEO_MAX_PIXELS;
  if (rx->header.length < (camera ? 32U : 28U)) {
    return false;
  }
  const uint8_t *fields = rx->payload + (camera ? 8 : 0);
  uint32_t width = vt_get32(fields);
  uint32_t height = vt_get32(fields + 4);
  uint32_t echoes = camera ? 0 : vt_get32(fields + 24);
  if (!width || !height || width > VT_VIDEO_MAX_WIDTH ||
      height > VT_VIDEO_MAX_HEIGHT || width > max_pixels / height) {
    return false;
  }
  if (camera && (width != manifest->width || height != manifest->height)) {
    return false;
  }
  if (!camera && echoes != manifest->endpoint_count) {
    return false;
  }
  size_t count = (size_t)width * height;
  if (count > pixels_cap) {
    return false;
  }
  size_t metadata = camera ? 32 : 28 + 12 * echoes;
  if (rx->header.length != metadata + 2 * count) {
    return false;
  }
  *video = (vt_video){
      .pixels = pixels,
      .width = width,
      .height = height,
      .pitch_bytes = 2 * width,
      .index = vt_get64(fields + 8),
      .pts_ns = vt_get64(fields + 16),
      .echo_count = echoes,
  };
  for (size_t index = 0; index < echoes; index++) {
    video->echoes[index] = (vt_input_echo){vt_get32(fields + 28 + 12 * index),
                                           vt_get64(fields + 32 + 12 * index)};
    if (video->echoes[index].endpoint != manifest->endpoints[index].endpoint) {
      return false;
    }
  }
  for (size_t index = 0; index < count; index++) {
    pixels[index] = vt_get16(rx->payload + metadata + 2 * index);
  }
  return true;
}

bool vt_ipc_decode_video(const vt_ipc_rx *rx, const vt_manifest *manifest,
                         uint16_t *pixels, vt_video *video) {
  if (!manifest || !manifest->width || !manifest->height ||
      manifest->width > VT_VIDEO_MAX_WIDTH ||
      manifest->height > VT_VIDEO_MAX_HEIGHT ||
      manifest->width > VT_VIDEO_MAX_PIXELS / manifest->height) {
    return false;
  }
  return vt_ipc_decode_video_ex(
      rx, manifest, pixels, (size_t)manifest->width * manifest->height, video);
}

bool vt_ipc_decode_video_yuv(const vt_ipc_rx *rx, const vt_manifest *manifest,
                             uint8_t *yuv, size_t yuv_cap, vt_video *video) {
  if (!rx || !rx->payload || !manifest || !yuv || !video ||
      rx->header.kind != VT_IPC_VIDEO_YUV || !manifest->width ||
      !manifest->height || manifest->width > VT_VIDEO_MAX_WIDTH ||
      manifest->height > VT_VIDEO_MAX_HEIGHT ||
      manifest->endpoint_count > VT_MAX_ENDPOINTS || rx->header.length < 28U) {
    return false;
  }
  const uint8_t *fields = rx->payload;
  uint32_t width = vt_get32(fields);
  uint32_t height = vt_get32(fields + 4);
  uint32_t echoes = vt_get32(fields + 24);
  if (!width || !height || (width & 1u) != 0 || (height & 1u) != 0 ||
      width > VT_VIDEO_MAX_WIDTH || height > VT_VIDEO_MAX_HEIGHT ||
      width > VT_VIDEO_MAX_PIXELS / height ||
      echoes != manifest->endpoint_count) {
    return false;
  }
  size_t y_size = (size_t)width * height;
  size_t uv_size = (size_t)(width / 2) * (height / 2);
  size_t total_yuv = y_size + 2 * uv_size;
  size_t metadata = 28 + 12 * (size_t)echoes;
  if (total_yuv > yuv_cap || rx->header.length != metadata + total_yuv) {
    return false;
  }
  memcpy(yuv, rx->payload + metadata, total_yuv);
  *video = (vt_video){
      .width = width,
      .height = height,
      .index = vt_get64(fields + 8),
      .pts_ns = vt_get64(fields + 16),
      .echo_count = echoes,
      .format = VT_PIXFMT_YUV420P,
      .planes = {yuv, yuv + y_size, yuv + y_size + uv_size},
      .plane_pitch = {width, width / 2, width / 2},
  };
  for (size_t index = 0; index < echoes; index++) {
    video->echoes[index] = (vt_input_echo){vt_get32(fields + 28 + 12 * index),
                                           vt_get64(fields + 32 + 12 * index)};
    if (video->echoes[index].endpoint != manifest->endpoints[index].endpoint) {
      return false;
    }
  }
  return true;
}

bool vt_ipc_decode_video_shm(const vt_ipc_rx *rx, const vt_manifest *manifest,
                             uint32_t slot_count, uint32_t *slot,
                             vt_video *video) {
  if (!rx || !rx->payload || !manifest || !slot || !video || !slot_count ||
      rx->header.kind != VT_IPC_VIDEO_SHM || !manifest->width ||
      !manifest->height || manifest->width > VT_VIDEO_MAX_WIDTH ||
      manifest->height > VT_VIDEO_MAX_HEIGHT ||
      manifest->endpoint_count > VT_MAX_ENDPOINTS || rx->header.length < 36U) {
    return false;
  }
  const uint8_t *fields = rx->payload;
  uint32_t width = vt_get32(fields);
  uint32_t height = vt_get32(fields + 4);
  uint32_t echoes = vt_get32(fields + 24);
  uint32_t s = vt_get32(fields + 28);
  uint32_t fmt = vt_get32(fields + 32);
  if (!width || !height || width > VT_VIDEO_MAX_WIDTH ||
      height > VT_VIDEO_MAX_HEIGHT || width > VT_VIDEO_MAX_PIXELS / height ||
      echoes != manifest->endpoint_count || s >= slot_count ||
      (fmt != VT_PIXFMT_RGB565 && fmt != VT_PIXFMT_YUV420P) ||
      rx->header.length != 36U + 12U * echoes) {
    return false;
  }
  if (fmt == VT_PIXFMT_YUV420P && ((width & 1u) != 0 || (height & 1u) != 0)) {
    return false;
  }
  *slot = s;
  *video = (vt_video){
      .width = width,
      .height = height,
      .index = vt_get64(fields + 8),
      .pts_ns = vt_get64(fields + 16),
      .echo_count = echoes,
      .format = (vt_video_format)fmt,
  };
  for (size_t index = 0; index < echoes; index++) {
    video->echoes[index] = (vt_input_echo){vt_get32(fields + 36 + 12 * index),
                                           vt_get64(fields + 40 + 12 * index)};
    if (video->echoes[index].endpoint != manifest->endpoints[index].endpoint) {
      return false;
    }
  }
  return true;
}

bool vt_ipc_decode_video_h264(const vt_ipc_rx *rx, const vt_manifest *manifest,
                              vt_video *video) {
  if (!rx || !rx->payload || !manifest || !video ||
      (rx->header.kind != VT_IPC_VIDEO_H264 &&
       rx->header.kind != VT_IPC_VIDEO_HEVC) ||
      !manifest->width || !manifest->height ||
      manifest->width > VT_VIDEO_MAX_WIDTH ||
      manifest->height > VT_VIDEO_MAX_HEIGHT ||
      manifest->endpoint_count > VT_MAX_ENDPOINTS) {
    return false;
  }
  if (rx->header.length <= 29U) {
    return false;
  }
  const uint8_t *fields = rx->payload;
  uint32_t width = vt_get32(fields);
  uint32_t height = vt_get32(fields + 4);
  uint32_t echoes = vt_get32(fields + 24);
  if (!width || !height || width > VT_VIDEO_MAX_WIDTH ||
      height > VT_VIDEO_MAX_HEIGHT || width > VT_VIDEO_MAX_PIXELS / height ||
      echoes != manifest->endpoint_count) {
    return false;
  }
  size_t metadata = 28 + 12 * (size_t)echoes;
  if (rx->header.length <= metadata + 1) {
    return false;
  }
  uint8_t flags = rx->payload[metadata];
  if (flags > 3) {
    return false;
  }
  size_t encoded_size = rx->header.length - metadata - 1;
  if (!encoded_size || encoded_size > VT_VIDEO_ENCODED_MAX) {
    return false;
  }
  *video = (vt_video){
      .width = width,
      .height = height,
      .index = vt_get64(fields + 8),
      .pts_ns = vt_get64(fields + 16),
      .echo_count = echoes,
      .format = rx->header.kind == VT_IPC_VIDEO_HEVC ? VT_PIXFMT_HEVC
                                                     : VT_PIXFMT_H264,
      .encoded = rx->payload + metadata + 1,
      .encoded_size = encoded_size,
      .keyframe = (flags & 1u) != 0,
      .slice_more = (flags & 2u) != 0,
  };
  for (size_t index = 0; index < echoes; index++) {
    video->echoes[index] = (vt_input_echo){vt_get32(fields + 28 + 12 * index),
                                           vt_get64(fields + 32 + 12 * index)};
    if (video->echoes[index].endpoint != manifest->endpoints[index].endpoint) {
      return false;
    }
  }
  return true;
}

bool vt_ipc_encode_audio(vt_ipc_tx *tx, uint64_t generation, uint64_t lease,
                         const vt_audio *audio) {
  if (!tx || !audio->samples || audio->frame_count == 0 ||
      audio->frame_count > VT_AUDIO_FRAMES) {
    return false;
  }
  size_t offset = lease ? 8 : 0;
  uint8_t *bytes =
      vt_ipc_record(tx, (vt_ipc_header){
                            lease ? VT_IPC_MICROPHONE : VT_IPC_AUDIO,
                            (uint32_t)(offset + 20 + 4 * audio->frame_count),
                            generation,
                            0,
                        });
  if (!bytes) {
    return false;
  }
  if (lease) {
    vt_put64(bytes, lease);
  }
  uint8_t *fields = bytes + offset;
  vt_put32(fields, (uint32_t)audio->frame_count);
  vt_put64(fields + 4, audio->first_sample);
  vt_put64(fields + 12, audio->pts_ns);
  for (size_t index = 0; index < 2 * audio->frame_count; index++) {
    vt_put16(fields + 20 + 2 * index, (uint16_t)audio->samples[index]);
  }
  return true;
}

bool vt_ipc_decode_audio(const vt_ipc_rx *rx, int16_t *samples,
                         vt_audio *audio) {
  if (!rx || !rx->payload || !samples || !audio ||
      (rx->header.kind != VT_IPC_AUDIO &&
       rx->header.kind != VT_IPC_MICROPHONE)) {
    return false;
  }
  size_t offset = rx->header.kind == VT_IPC_MICROPHONE ? 8 : 0;
  if (rx->header.length < offset + 20U) {
    return false;
  }
  const uint8_t *fields = rx->payload + offset;
  uint32_t frames = vt_get32(fields);
  if (frames == 0 || frames > VT_AUDIO_FRAMES ||
      rx->header.length != offset + 20 + 4 * frames) {
    return false;
  }
  *audio =
      (vt_audio){samples, frames, vt_get64(fields + 4), vt_get64(fields + 12)};
  for (size_t index = 0; index < 2 * frames; index++) {
    samples[index] = vt_get_s16(fields + 20 + 2 * index);
  }
  return true;
}

bool vt_ipc_encode_catalog_declare(vt_ipc_tx *tx, uint64_t generation,
                                   const vt_stream_catalog *src) {
  if (!tx || !generation || !src || src->count > VT_CATALOG_TRACKS ||
      src->input_count > VT_CATALOG_INPUTS ||
      src->command_count > VT_CATALOG_COMMANDS) {
    return false;
  }
  vt_stream_catalog *catalog = malloc(sizeof(*catalog));
  uint8_t *encoded = malloc(VT_CATALOG_BYTES);
  if (!catalog || !encoded) {
    free(catalog);
    free(encoded);
    return false;
  }
  *catalog = *src;
  catalog->generation = generation;
  if (!catalog->revision) {
    catalog->revision = 1;
  }
  uint64_t next_id = 0;
  for (size_t i = 0; i < catalog->count; i++) {
    if (!catalog->tracks[i].binding) {
      catalog->tracks[i].binding = ++next_id;
    } else if (catalog->tracks[i].binding > next_id) {
      next_id = catalog->tracks[i].binding;
    }
  }
  for (size_t i = 0; i < catalog->input_count; i++) {
    if (!catalog->inputs[i].binding) {
      catalog->inputs[i].binding = ++next_id;
    } else if (catalog->inputs[i].binding > next_id) {
      next_id = catalog->inputs[i].binding;
    }
  }
  for (size_t i = 0; i < catalog->command_count; i++) {
    if (!catalog->commands[i].binding) {
      catalog->commands[i].binding = ++next_id;
    } else if (catalog->commands[i].binding > next_id) {
      next_id = catalog->commands[i].binding;
    }
  }
  size_t length = vt_catalog_encode(catalog, encoded, VT_CATALOG_BYTES);
  vt_ipc_kind kind = VT_IPC_STREAMS_DECLARE;
  for (size_t i = 0; i < catalog->count; i++) {
    if (catalog->tracks[i].queue_mode == VT_STREAM_QUEUE_ORDERED) {
      kind = VT_IPC_STREAMS_DECLARE_ORDERED;
    }
  }
  free(catalog);
  if (!length) {
    free(encoded);
    return false;
  }
  uint8_t *dst =
      vt_ipc_record(tx, (vt_ipc_header){kind, (uint32_t)length, generation, 0});
  if (!dst) {
    free(encoded);
    return false;
  }
  memcpy(dst, encoded, length);
  free(encoded);
  return true;
}

bool vt_ipc_encode_streams_declare(vt_ipc_tx *tx, uint64_t generation,
                                   const vt_stream_offer *offers,
                                   size_t count) {
  if (!tx || !generation || count > VT_CATALOG_TRACKS || (count && !offers)) {
    return false;
  }
  vt_stream_catalog *catalog = calloc(1, sizeof(*catalog));
  if (!catalog) {
    return false;
  }
  catalog->generation = generation;
  catalog->revision = 1;
  catalog->count = count;
  for (size_t i = 0; i < count; i++) {
    catalog->tracks[i] = offers[i];
    if (!catalog->tracks[i].binding) {
      catalog->tracks[i].binding = i + 1;
    }
  }
  bool ok = vt_ipc_encode_catalog_declare(tx, generation, catalog);
  free(catalog);
  return ok;
}

bool vt_ipc_encode_stream_sample(vt_ipc_tx *tx, uint64_t generation,
                                 uint32_t slot, uint64_t sequence,
                                 uint64_t pts_ns, bool keyframe,
                                 const void *data, size_t size) {
  if (!tx || !generation || !sequence || !data || !size ||
      size > VT_IPC_SAMPLE_MAX || slot >= VT_CATALOG_TRACKS) {
    return false;
  }
  uint8_t *dst =
      vt_ipc_record(tx, (vt_ipc_header){VT_IPC_STREAM_SAMPLE,
                                        (uint32_t)(24 + size), generation, 0});
  if (!dst) {
    return false;
  }
  vt_put32(dst, slot);
  vt_put32(dst + 4, keyframe ? 1u : 0u);
  vt_put64(dst + 8, sequence);
  vt_put64(dst + 16, pts_ns);
  memcpy(dst + 24, data, size);
  return true;
}

bool vt_ipc_decode_stream_sample(const vt_ipc_rx *rx, uint32_t *slot,
                                 uint64_t *sequence, uint64_t *pts_ns,
                                 bool *keyframe, const uint8_t **data,
                                 size_t *size) {
  if (!rx || !rx->payload || rx->header.kind != VT_IPC_STREAM_SAMPLE ||
      rx->header.length <= 24 || !slot || !sequence || !pts_ns || !keyframe ||
      !data || !size) {
    return false;
  }
  uint32_t s = vt_get32(rx->payload);
  uint32_t flags = vt_get32(rx->payload + 4);
  uint64_t seq = vt_get64(rx->payload + 8);
  if (s >= VT_CATALOG_TRACKS || flags > 1 || !seq) {
    return false;
  }
  *slot = s;
  *keyframe = flags != 0;
  *sequence = seq;
  *pts_ns = vt_get64(rx->payload + 16);
  *data = rx->payload + 24;
  *size = rx->header.length - 24;
  return true;
}

bool vt_ipc_encode_notice(vt_ipc_tx *tx, uint64_t generation,
                          vt_notice_level level, const char *message) {
  if (!tx || !generation || !message || !*message) {
    return false;
  }
  size_t len = strnlen(message, VT_NOTICE_MAX);
  if (!len || len > VT_NOTICE_MAX) {
    return false;
  }
  uint8_t *dst = vt_ipc_record(
      tx, (vt_ipc_header){VT_IPC_NOTICE, (uint32_t)(4 + len), generation, 0});
  if (!dst) {
    return false;
  }
  vt_put32(dst, (uint32_t)level);
  memcpy(dst + 4, message, len);
  return true;
}

bool vt_ipc_decode_notice(const vt_ipc_rx *rx, vt_notice_level *level,
                          char *message, size_t capacity) {
  if (!rx || !rx->payload || rx->header.kind != VT_IPC_NOTICE ||
      rx->header.length < 5 || !level || !message || capacity < 2) {
    return false;
  }
  uint32_t lvl = vt_get32(rx->payload);
  size_t len = rx->header.length - 4;
  if (lvl > VT_NOTICE_ERROR || len > VT_NOTICE_MAX ||
      memchr(rx->payload + 4, 0, len)) {
    return false;
  }
  if (len >= capacity) {
    len = capacity - 1;
  }
  *level = (vt_notice_level)lvl;
  memcpy(message, rx->payload + 4, len);
  message[len] = '\0';
  return true;
}
