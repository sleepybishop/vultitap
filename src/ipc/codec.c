#include "ipc/codec.h"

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

bool vt_ipc_decode_input(const uint8_t bytes[32], vt_input *input) {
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
    return true;
  case VT_DEVICE_TOUCH:
    input->state.touch.x = vt_get_s16(bytes + 20);
    input->state.touch.y = vt_get_s16(bytes + 22);
    input->state.touch.pressed = bytes[24] != 0;
    return bytes[24] <= 1;
  }
  return false;
}

size_t vt_ipc_encode_manifest(uint8_t *bytes, const vt_manifest *manifest) {
  vt_put32(bytes, manifest->width);
  vt_put32(bytes + 4, manifest->height);
  vt_put32(bytes + 8, manifest->ticks_per_second);
  vt_put32(bytes + 12, manifest->audio_rate);
  vt_put32(bytes + 16, (uint32_t)manifest->endpoint_count);
  vt_put32(bytes + 20,
           (uint32_t)manifest->camera | ((uint32_t)manifest->microphone << 1));
  for (size_t index = 0; index < manifest->endpoint_count; index++) {
    uint8_t *endpoint = bytes + 24 + index * 12;
    vt_put32(endpoint, manifest->endpoints[index].seat);
    vt_put32(endpoint + 4, manifest->endpoints[index].endpoint);
    vt_put32(endpoint + 8, manifest->endpoints[index].device);
  }
  return 24 + 12 * manifest->endpoint_count;
}

bool vt_ipc_decode_manifest(const uint8_t *bytes, size_t length,
                            vt_manifest *manifest) {
  if (!bytes || !manifest || length < 24) {
    return false;
  }
  uint32_t count = vt_get32(bytes + 16);
  uint32_t media = vt_get32(bytes + 20);
  if (count > VT_MAX_ENDPOINTS || length != 24 + 12 * count || media > 3) {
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
  };
  bool has_video = decoded.width != 0 || decoded.height != 0;
  if (has_video && (!decoded.width || !decoded.height ||
                    decoded.width > VT_VIDEO_PIXELS / decoded.height)) {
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

bool vt_ipc_encode_video(vt_ipc_tx *tx, uint64_t generation, uint64_t lease,
                         const vt_video *video) {
  if (!video->pixels || !video->width || !video->height ||
      video->width > VT_VIDEO_PIXELS / video->height ||
      video->pitch_bytes != 2 * video->width ||
      video->echo_count > VT_MAX_ENDPOINTS) {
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

bool vt_ipc_decode_video(const vt_ipc_rx *rx, const vt_manifest *manifest,
                         uint16_t *pixels, vt_video *video) {
  if (!rx || !rx->payload || !manifest || !pixels || !video ||
      (rx->header.kind != VT_IPC_VIDEO && rx->header.kind != VT_IPC_CAMERA) ||
      !manifest->width || !manifest->height ||
      manifest->width > VT_VIDEO_PIXELS / manifest->height ||
      manifest->endpoint_count > VT_MAX_ENDPOINTS) {
    return false;
  }
  bool camera = rx->header.kind == VT_IPC_CAMERA;
  if (rx->header.length < (camera ? 32U : 28U)) {
    return false;
  }
  const uint8_t *fields = rx->payload + (camera ? 8 : 0);
  uint32_t width = vt_get32(fields);
  uint32_t height = vt_get32(fields + 4);
  uint32_t echoes = camera ? 0 : vt_get32(fields + 24);
  if (width != manifest->width || height != manifest->height ||
      (!camera && echoes != manifest->endpoint_count)) {
    return false;
  }
  size_t count = (size_t)width * height;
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

bool vt_ipc_encode_audio(vt_ipc_tx *tx, uint64_t generation, uint64_t lease,
                         const vt_audio *audio) {
  if (!audio->samples || audio->frame_count == 0 ||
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
