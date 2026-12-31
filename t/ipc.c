#define _POSIX_C_SOURCE 200809L

#include "fabric/stream_source.h"
#include "host/session.h"
#include "ipc/adapter.h"
#include "ipc/codec.h"
#include "ipc/helper.h"
#include "ipc/wire.h"
#include "platform/platform.h"
#include "platform/text.h"
#include "test_app.h"
#include "test_catalog.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);          \
      exit(EXIT_FAILURE);                                                      \
    }                                                                          \
  } while (0)

static void check_no_children(void) {
  /* XNU can briefly keep a failed posix_spawn child in p_children while the
   * kernel tears it down (waitpid returns 0); an unreaped zombie returns > 0 */
  uint64_t deadline = vt_ipc_now() + UINT64_C(200000000);
  for (;;) {
    errno = 0;
    pid_t pid = waitpid(-1, NULL, WNOHANG);
    if (pid == -1 && errno == ECHILD) {
      return;
    }
    if (pid == 0 && vt_ipc_now() < deadline) {
      poll(NULL, 0, 1);
      continue;
    }
    fprintf(stderr, "unexpected child state: waitpid=%ld errno=%d\n", (long)pid,
            errno);
    CHECK(pid == -1 && errno == ECHILD);
  }
}

static void check_framing(void) {
  int fd[2];
  CHECK(vt_socketpair_nonblock(fd));
  vt_ipc_rx rx = {0};
  uint8_t record[VT_IPC_HEADER + 4] = {0};
  vt_put32(record, 4);
  vt_put16(record + 4, VT_IPC_VERSION);
  vt_put16(record + 6, VT_IPC_RESET_SEAT);
  vt_put64(record + 8, 42);
  vt_put64(record + 16, 10);
  vt_put32(record + VT_IPC_HEADER, 2);
  for (size_t index = 0; index < sizeof(record); index++) {
    CHECK(write(fd[0], record + index, 1) == 1);
    int result = vt_ipc_read(fd[1], &rx, VT_IPC_RESET_SEAT, VT_IPC_RESET_SEAT);
    CHECK(result == (index == sizeof(record) - 1));
  }
  CHECK(rx.header.generation == 42 && rx.header.request == 10 &&
        vt_get32(rx.payload) == 2);
  vt_ipc_consume(&rx);
  /* a well-formed record tagged with any other wire version must fail */
  for (unsigned version = VT_IPC_VERSION - 1; version <= VT_IPC_VERSION + 1;
       ++version) {
    if (version == VT_IPC_VERSION)
      continue;
    vt_put16(record + 4, version);
    CHECK(write(fd[0], record, VT_IPC_HEADER) == VT_IPC_HEADER);
    CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_RESET_SEAT, VT_IPC_RESET_SEAT) == -1);
  }
  vt_put16(record + 4, VT_IPC_VERSION);
  vt_put32(record, UINT32_MAX);
  CHECK(write(fd[0], record, VT_IPC_HEADER) == VT_IPC_HEADER);
  CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_RESET_SEAT, VT_IPC_RESET_SEAT) == -1);
  CHECK(rx.capacity == 4);
  close(fd[0]);
  close(fd[1]);
  vt_ipc_rx_free(&rx);

  /* verify started large record finishes while queued replacement drops */
  CHECK(vt_socketpair_nonblock(fd));
  int send_buffer = 4096;
  CHECK(setsockopt(fd[0], SOL_SOCKET, SO_SNDBUF, &send_buffer,
                   sizeof(send_buffer)) == 0);
  vt_ipc_queue queue = {0};
  uint16_t *pixels = calloc(640 * 360, sizeof(*pixels));
  CHECK(pixels);
  pixels[0] = 0x1111;
  vt_video frame = {
      .pixels = pixels, .width = 640, .height = 360, .pitch_bytes = 640 * 2};
  CHECK(vt_ipc_encode_video(vt_ipc_latest(&queue, 0), 1, 7, &frame));
  CHECK(vt_ipc_flush(fd[0], &queue) == 0);
  CHECK(queue.active.sent > 0 && queue.active.sent < queue.active.length);
  pixels[0] = 0x2222;
  CHECK(vt_ipc_encode_video(vt_ipc_latest(&queue, 0), 1, 7, &frame));
  vt_ipc_drop(&queue, 0);
  CHECK(queue.dropped[0] == 1 && queue.active.length > 0 &&
        queue.latest[0].length == 0);
  vt_ipc_rx media_rx = {0};
  int done = 0;
  while (done == 0) {
    CHECK(vt_ipc_flush(fd[0], &queue) >= 0);
    done = vt_ipc_read(fd[1], &media_rx, VT_IPC_CAMERA, VT_IPC_CAMERA);
    CHECK(done >= 0);
  }
  CHECK(done == 1 && !vt_ipc_pending(&queue) &&
        vt_get64(media_rx.payload) == 7);
  vt_manifest manifest = {.width = 640, .height = 360};
  vt_video decoded;
  uint16_t *out = calloc(640 * 360, sizeof(*out));
  CHECK(out &&
        vt_ipc_decode_video(&media_rx, &manifest, out, 640 * 360, &decoded) &&
        out[0] == 0x1111);
  free(out);
  /* With no bytes sent the helper must still be able to reclaim a SHM slot. */
  while (write(fd[0], pixels, 4096) > 0) {
  }
  while (write(fd[0], pixels, 1) > 0) {
  }
  CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
  CHECK(vt_ipc_encode_video_shm(vt_ipc_latest(&queue, 0), 1, 0, &frame));
  CHECK(vt_ipc_flush(fd[0], &queue) == 0);
  CHECK(!queue.active.length && queue.latest[0].length);
  vt_ipc_drop(&queue, 0);
  CHECK(!vt_ipc_pending(&queue) && queue.dropped[0] == 2);
  CHECK(!vt_ipc_enqueue_stream_ordered(&queue, SIZE_MAX));
  free(pixels);
  vt_ipc_rx_free(&media_rx);
  vt_ipc_queue_free(&queue);
  close(fd[0]);
  close(fd[1]);

  /* touch input encode/decode round-trip */
  uint8_t raw_input[VT_IPC_INPUT_MAX] = {0};
  vt_input touch_in = {
      .seat = 1,
      .endpoint = 2,
      .device = VT_DEVICE_TOUCH,
      .sequence = 77,
      .state.touch = {.x = -12345, .y = 23456, .pressed = true},
  };
  vt_input touch_out = {0};
  CHECK(vt_ipc_encode_input(raw_input, &touch_in) == VT_IPC_INPUT_SIZE);
  CHECK(vt_ipc_decode_input(raw_input, VT_IPC_INPUT_SIZE, &touch_out));
  CHECK(touch_out.seat == 1 && touch_out.endpoint == 2 &&
        touch_out.device == VT_DEVICE_TOUCH && touch_out.sequence == 77 &&
        touch_out.state.touch.x == -12345 && touch_out.state.touch.y == 23456 &&
        touch_out.state.touch.pressed);

  /* relative pointer stays 32 bytes; absolute/wheel uses 40-byte extension */
  vt_input rel_ptr = {
      .seat = 1,
      .endpoint = 2,
      .device = VT_DEVICE_POINTER,
      .sequence = 78,
      .state.pointer = {.dx = -15, .dy = 22, .buttons = 3},
  };
  vt_input ptr_out = {0};
  CHECK(vt_ipc_encode_input(raw_input, &rel_ptr) == VT_IPC_INPUT_SIZE);
  CHECK(vt_ipc_decode_input(raw_input, VT_IPC_INPUT_SIZE, &ptr_out));
  CHECK(ptr_out.device == VT_DEVICE_POINTER &&
        ptr_out.state.pointer.dx == -15 && ptr_out.state.pointer.dy == 22 &&
        ptr_out.state.pointer.buttons == 3 && !ptr_out.state.pointer.absolute &&
        ptr_out.state.pointer.wheel_x == 0 &&
        ptr_out.state.pointer.wheel_y == 0);

  vt_input abs_ptr = {
      .seat = 1,
      .endpoint = 2,
      .device = VT_DEVICE_POINTER,
      .sequence = 79,
      .state.pointer = {.buttons = 1,
                        .wheel_x = -120,
                        .wheel_y = 240,
                        .x = 32768,
                        .y = 65535,
                        .absolute = true},
  };
  CHECK(vt_ipc_encode_input(raw_input, &abs_ptr) == VT_IPC_INPUT_MAX);
  CHECK(vt_ipc_decode_input(raw_input, VT_IPC_INPUT_MAX, &ptr_out));
  CHECK(ptr_out.device == VT_DEVICE_POINTER && ptr_out.sequence == 79 &&
        ptr_out.state.pointer.buttons == 1 &&
        ptr_out.state.pointer.wheel_x == -120 &&
        ptr_out.state.pointer.wheel_y == 240 &&
        ptr_out.state.pointer.x == 32768 && ptr_out.state.pointer.y == 65535 &&
        ptr_out.state.pointer.absolute);
  /* reserved pointer flags must fail decode */
  raw_input[38] = 2;
  CHECK(!vt_ipc_decode_input(raw_input, VT_IPC_INPUT_MAX, &ptr_out));

  /* gamepad without analog axes stays 32 bytes; analog axes use 40 bytes */
  vt_input pad_digital = {
      .seat = 1,
      .endpoint = 1,
      .device = VT_DEVICE_GAMEPAD,
      .sequence = 80,
      .state.pad_buttons = 0x05a5,
  };
  vt_input pad_out = {0};
  CHECK(vt_ipc_encode_input(raw_input, &pad_digital) == VT_IPC_INPUT_SIZE);
  CHECK(vt_ipc_decode_input(raw_input, VT_IPC_INPUT_SIZE, &pad_out));
  CHECK(pad_out.device == VT_DEVICE_GAMEPAD && pad_out.sequence == 80 &&
        pad_out.state.pad_buttons == 0x05a5 &&
        pad_out.state.pad_axes.left_x == 0 &&
        pad_out.state.pad_axes.left_y == 0 &&
        pad_out.state.pad_axes.right_x == 0 &&
        pad_out.state.pad_axes.right_y == 0 &&
        pad_out.state.pad_axes.left_trigger == 0 &&
        pad_out.state.pad_axes.right_trigger == 0);

  vt_input pad_analog = {
      .seat = 1,
      .endpoint = 1,
      .device = VT_DEVICE_GAMEPAD,
      .sequence = 81,
      .state.pad_buttons = 0x0013,
      .state.pad_axes = {.left_x = -32768,
                         .left_y = 16384,
                         .right_x = 32767,
                         .right_y = -8192,
                         .left_trigger = 12345,
                         .right_trigger = 32767},
  };
  CHECK(vt_ipc_encode_input(raw_input, &pad_analog) == VT_IPC_INPUT_MAX);
  CHECK(vt_ipc_decode_input(raw_input, VT_IPC_INPUT_MAX, &pad_out));
  CHECK(pad_out.device == VT_DEVICE_GAMEPAD && pad_out.sequence == 81 &&
        pad_out.state.pad_buttons == 0x0013 &&
        pad_out.state.pad_axes.left_x == -32768 &&
        pad_out.state.pad_axes.left_y == 16384 &&
        pad_out.state.pad_axes.right_x == 32767 &&
        pad_out.state.pad_axes.right_y == -8192 &&
        pad_out.state.pad_axes.left_trigger == 12345 &&
        pad_out.state.pad_axes.right_trigger == 32767);
  /* reserved trailing gamepad bytes must fail decode */
  raw_input[39] = 1;
  CHECK(!vt_ipc_decode_input(raw_input, VT_IPC_INPUT_MAX, &pad_out));

  /* pen without extended axes stays 32 bytes; extended axes use 40 bytes */
  vt_input pen_base = {
      .seat = 1,
      .endpoint = 3,
      .device = VT_DEVICE_PEN,
      .sequence = 82,
      .state.pen = {.x = 32768,
                    .y = 49152,
                    .pressure = 40000,
                    .tilt_x = -3525,
                    .tilt_y = 6050,
                    .flags =
                        VT_PEN_IN_PROXIMITY | VT_PEN_DOWN | VT_PEN_BUTTON_1},
  };
  vt_input pen_out = {0};
  CHECK(vt_ipc_encode_input(raw_input, &pen_base) == VT_IPC_INPUT_SIZE);
  CHECK(vt_ipc_decode_input(raw_input, VT_IPC_INPUT_SIZE, &pen_out));
  CHECK(pen_out.device == VT_DEVICE_PEN && pen_out.sequence == 82 &&
        pen_out.state.pen.x == 32768 && pen_out.state.pen.y == 49152 &&
        pen_out.state.pen.pressure == 40000 &&
        pen_out.state.pen.tilt_x == -3525 && pen_out.state.pen.tilt_y == 6050 &&
        pen_out.state.pen.flags ==
            (VT_PEN_IN_PROXIMITY | VT_PEN_DOWN | VT_PEN_BUTTON_1) &&
        pen_out.state.pen.distance == 0 && pen_out.state.pen.rotation == 0 &&
        pen_out.state.pen.slider == 0 &&
        pen_out.state.pen.tangential_pressure == 0);

  vt_input pen_ext = pen_base;
  pen_ext.sequence = 83;
  pen_ext.state.pen.flags |= VT_PEN_ERASER;
  pen_ext.state.pen.distance = 12000;
  pen_ext.state.pen.rotation = -13500;
  pen_ext.state.pen.slider = 50000;
  pen_ext.state.pen.tangential_pressure = 25000;
  CHECK(vt_ipc_encode_input(raw_input, &pen_ext) == VT_IPC_INPUT_MAX);
  CHECK(vt_ipc_decode_input(raw_input, VT_IPC_INPUT_MAX, &pen_out));
  CHECK(pen_out.device == VT_DEVICE_PEN && pen_out.sequence == 83 &&
        pen_out.state.pen.flags == (VT_PEN_IN_PROXIMITY | VT_PEN_DOWN |
                                    VT_PEN_BUTTON_1 | VT_PEN_ERASER) &&
        pen_out.state.pen.distance == 12000 &&
        pen_out.state.pen.rotation == -13500 &&
        pen_out.state.pen.slider == 50000 &&
        pen_out.state.pen.tangential_pressure == 25000);
  /* reserved pen flags and out-of-range tilt/rotation must fail decode */
  uint8_t bad_pen[VT_IPC_INPUT_MAX];
  memcpy(bad_pen, raw_input, sizeof(bad_pen));
  vt_put16(bad_pen + 30, 0x0100);
  CHECK(!vt_ipc_decode_input(bad_pen, VT_IPC_INPUT_MAX, &pen_out));
  memcpy(bad_pen, raw_input, sizeof(bad_pen));
  vt_put16(bad_pen + 26, (uint16_t)(int16_t)9001);
  CHECK(!vt_ipc_decode_input(bad_pen, VT_IPC_INPUT_MAX, &pen_out));
  memcpy(bad_pen, raw_input, sizeof(bad_pen));
  vt_put16(bad_pen + 34, (uint16_t)(int16_t)-18001);
  CHECK(!vt_ipc_decode_input(bad_pen, VT_IPC_INPUT_MAX, &pen_out));

  /* session manifest with VT_DEVICE_PEN endpoint round-trips */
  vt_manifest pen_manifest = {
      .width = 640,
      .height = 360,
      .ticks_per_second = 60,
      .endpoint_count = 2,
      .endpoints = {{1, 1, VT_DEVICE_KEYBOARD}, {1, 2, VT_DEVICE_PEN}},
  };
  uint8_t pen_mwire[VT_SESSION_MANIFEST_MAX];
  size_t pen_mlen = vt_encode_session_manifest(pen_mwire, &pen_manifest);
  vt_manifest pen_mdec = {0};
  CHECK(vt_decode_session_manifest(pen_mwire, pen_mlen, &pen_mdec));
  CHECK(pen_mdec.endpoint_count == 2 &&
        pen_mdec.endpoints[1].device == VT_DEVICE_PEN);

  /* router rejects out-of-range pen tilt/rotation and reserved flags */
  vt_router pen_router = {.generation = 1, .manifest = pen_manifest};
  vt_grant pen_grant = {0};
  CHECK(vt_router_claim(&pen_router, 10, 1, &pen_grant));
  vt_input bad_router_pen = {
      .seat = 1,
      .endpoint = 2,
      .device = VT_DEVICE_PEN,
      .sequence = 1,
      .state.pen = {.tilt_x = VT_PEN_TILT_MAX + 1,
                    .flags = VT_PEN_IN_PROXIMITY},
  };
  CHECK(!vt_router_input(&pen_router, 10, &pen_grant, &bad_router_pen));
  bad_router_pen.state.pen.tilt_x = 0;
  bad_router_pen.state.pen.rotation = -VT_PEN_ROTATION_MAX - 1;
  CHECK(!vt_router_input(&pen_router, 10, &pen_grant, &bad_router_pen));
  bad_router_pen.state.pen.rotation = 0;
  bad_router_pen.state.pen.flags = 0x0100;
  CHECK(!vt_router_input(&pen_router, 10, &pen_grant, &bad_router_pen));
  bad_router_pen.state.pen.flags = VT_PEN_IN_PROXIMITY | VT_PEN_DOWN;
  CHECK(vt_router_input(&pen_router, 10, &pen_grant, &bad_router_pen));

  /* multi_media manifest flag and VT_IPC_CAMERA_H264 round-trip */
  vt_manifest mm_in = {
      .width = 640,
      .height = 360,
      .ticks_per_second = 30,
      .audio_rate = 48000,
      .endpoint_count = 2,
      .endpoints = {{1, 1, VT_DEVICE_GAMEPAD}, {2, 2, VT_DEVICE_GAMEPAD}},
      .camera = true,
      .microphone = true,
      .multi_media = true,
      .camera_bitrate_kbps = 3000,
  };
  uint8_t mm_wire[VT_SESSION_MANIFEST_MAX];
  size_t mm_len = vt_encode_session_manifest(mm_wire, &mm_in);
  vt_manifest mm_out = {0};
  CHECK(vt_decode_session_manifest(mm_wire, mm_len, &mm_out));
  CHECK(mm_out.multi_media && mm_out.camera && mm_out.microphone &&
        mm_out.camera_bitrate_kbps == 3000);

  vt_ipc_tx cam_tx = {0};
  uint8_t fake_h264[8] = {0, 0, 0, 1, 0x65, 0xaa, 0xbb, 0xcc};
  vt_video cam_in = {
      .width = 1280,
      .height = 720,
      .pts_ns = 987654321,
      .format = VT_PIXFMT_H264,
      .encoded = fake_h264,
      .encoded_size = sizeof(fake_h264),
      .keyframe = true,
  };
  CHECK(vt_ipc_encode_camera_h264(&cam_tx, 3, 2, 2, &cam_in));
  vt_ipc_rx cam_rx = {
      .header = {.kind = VT_IPC_CAMERA_H264,
                 .length = (uint32_t)(cam_tx.length - VT_IPC_HEADER),
                 .generation = 3},
      .payload = cam_tx.bytes + VT_IPC_HEADER,
  };
  uint32_t cam_seat = 0;
  vt_video cam_out = {0};
  CHECK(vt_ipc_decode_camera_h264(&cam_rx, &cam_seat, &cam_out));
  CHECK(cam_seat == 2 && cam_out.width == 1280 && cam_out.height == 720 &&
        cam_out.pts_ns == 987654321 && cam_out.keyframe &&
        cam_out.format == VT_PIXFMT_H264 &&
        cam_out.encoded_size == sizeof(fake_h264) &&
        memcmp(cam_out.encoded, fake_h264, sizeof(fake_h264)) == 0);
  free(cam_tx.bytes);

  /* VT_IPC_MICROPHONE_SEAT preserves full 64-bit lease and seat */
  vt_ipc_tx mic_tx = {0};
  int16_t mic_pcm[8] = {100, -100, 200, -200, 300, -300, 400, -400};
  vt_audio mic_in = {
      .samples = mic_pcm,
      .frame_count = 4,
      .first_sample = 960,
      .pts_ns = 123456789,
  };
  uint64_t big_lease = UINT64_C(0x123456789abcdef0);
  CHECK(vt_ipc_encode_mic_seat(&mic_tx, 7, big_lease, 3, &mic_in));
  vt_ipc_rx mic_rx = {
      .header = {.kind = VT_IPC_MICROPHONE_SEAT,
                 .length = (uint32_t)(mic_tx.length - VT_IPC_HEADER),
                 .generation = 7},
      .payload = mic_tx.bytes + VT_IPC_HEADER,
  };
  uint32_t mic_seat = 0;
  int16_t mic_dec_pcm[8] = {0};
  vt_audio mic_out = {0};
  CHECK(vt_get64(mic_rx.payload) == big_lease);
  CHECK(vt_ipc_decode_mic_seat(&mic_rx, &mic_seat, mic_dec_pcm, &mic_out));
  CHECK(mic_seat == 3 && mic_out.frame_count == 4 &&
        mic_out.first_sample == 960 && mic_out.pts_ns == 123456789 &&
        memcmp(mic_dec_pcm, mic_pcm, sizeof(mic_pcm)) == 0);
  free(mic_tx.bytes);

  /* optional echoes (echo_count == 0) accepted even with endpoints declared */
  vt_ipc_tx noecho_tx = {0};
  uint16_t tiny_px[4] = {1, 2, 3, 4};
  vt_manifest ep_manifest = {
      .width = 2,
      .height = 2,
      .ticks_per_second = 60,
      .endpoint_count = 2,
      .endpoints = {{1, 1, VT_DEVICE_GAMEPAD}, {2, 2, VT_DEVICE_GAMEPAD}},
  };
  vt_video noecho_in = {
      .pixels = tiny_px,
      .width = 2,
      .height = 2,
      .pitch_bytes = 4,
      .index = 9,
      .pts_ns = 42,
      .echo_count = 0,
      .format = VT_PIXFMT_RGB565,
  };
  CHECK(vt_ipc_encode_video(&noecho_tx, 1, 0, &noecho_in));
  vt_ipc_rx noecho_rx = {
      .header = {.kind = VT_IPC_VIDEO,
                 .length = (uint32_t)(noecho_tx.length - VT_IPC_HEADER),
                 .generation = 1},
      .payload = noecho_tx.bytes + VT_IPC_HEADER,
  };
  uint16_t noecho_px[4] = {0};
  vt_video noecho_out = {0};
  CHECK(
      vt_ipc_decode_video(&noecho_rx, &ep_manifest, noecho_px, 4, &noecho_out));
  CHECK(noecho_out.echo_count == 0 && noecho_out.index == 9 &&
        memcmp(noecho_px, tiny_px, sizeof(tiny_px)) == 0);
  free(noecho_tx.bytes);
}

static void compare_manifest(const vt_manifest *native,
                             const vt_manifest *child) {
  uint8_t first[VT_IPC_MANIFEST_MAX], second[VT_IPC_MANIFEST_MAX];
  size_t length = vt_ipc_encode_manifest(first, sizeof(first), native, false);
  CHECK(vt_ipc_encode_manifest(second, sizeof(second), child, false) ==
            length &&
        memcmp(first, second, length) == 0);
}

static void compare_output(vt_session *native, vt_session *child,
                           uint64_t offset, uint64_t tick,
                           uint16_t camera_pixel, bool camera,
                           bool microphone) {
  uint64_t generation;
  const vt_video *first = vt_session_take_video(native, &generation);
  CHECK(first && generation == 1);
  const vt_video *second = vt_session_take_video(child, &generation);
  CHECK(second && generation == 2);
  CHECK(first->index == tick && second->index == tick &&
        second->pts_ns - first->pts_ns == offset);
  CHECK(first->width == second->width && first->height == second->height &&
        first->pitch_bytes == second->pitch_bytes &&
        first->echo_count == second->echo_count);
  CHECK(!memcmp(first->pixels, second->pixels,
                first->pitch_bytes * first->height));
  for (size_t i = 0; i < first->echo_count; i++) {
    CHECK(first->echoes[i].endpoint == second->echoes[i].endpoint);
    CHECK(first->echoes[i].sequence == second->echoes[i].sequence);
  }
  if (camera) {
    CHECK(second->pixels[(size_t)second->width * second->height - 1] ==
          camera_pixel);
  } else {
    CHECK(second->pixels[(size_t)second->width * second->height - 1] !=
          camera_pixel);
  }
  const vt_audio *pcm = vt_session_take_audio(native, &generation);
  CHECK(pcm && generation == 1);
  const vt_audio *other = vt_session_take_audio(child, &generation);
  CHECK(other && generation == 2);
  CHECK(pcm->first_sample == tick * 800 &&
        pcm->first_sample == other->first_sample &&
        pcm->frame_count == other->frame_count &&
        other->pts_ns - pcm->pts_ns == offset);
  CHECK(!memcmp(pcm->samples, other->samples, pcm->frame_count * 4));
  CHECK((other->samples[0] == -1234 && other->samples[1] == 5678) ==
        microphone);
}

static void check_replay(vt_config config) {
  char helper[PATH_MAX];
  vt_config uds_config = config;
  uds_config.helper_path = vt_test_app_helper(helper);
  CHECK(uds_config.helper_path != NULL);
  vt_catalog_entry entries[] = {
      {"pattern", &vt_test_app_ops, config},
      {"pattern-uds", &vt_uds_ops, uds_config},
  };
  vt_session *native = vt_session_create(entries, 2);
  vt_session *child = vt_session_create(entries, 2);
  CHECK(native && child);
  CHECK(vt_session_select(native, "pattern") == VT_SELECT_OK);
  CHECK(vt_session_select(child, "pattern") == VT_SELECT_OK);
  bool dual_pad =
      !config.config_text || !strstr(config.config_text, "keyboard-pointer");
  vt_grant old;
  CHECK(vt_session_claim(child, 1, 1, &old));
  vt_input held = {.seat = 1, .endpoint = 1, .sequence = 1};
  if (dual_pad) {
    held.device = VT_DEVICE_GAMEPAD;
    held.state.pad_buttons = 1;
  } else {
    held.device = VT_DEVICE_KEYBOARD;
    held.state.key.code = 7;
    held.state.key.pressed = true;
  }
  CHECK(vt_session_input(child, 1, &old, &held));
  uint64_t next, generation;
  CHECK(vt_session_step(child, 0, &next) == 0);
  CHECK(vt_session_select(child, "pattern-uds") == VT_SELECT_OK);
  CHECK(!vt_session_take_video(child, &generation) &&
        !vt_session_take_audio(child, &generation));
  CHECK(!vt_session_input(child, 1, &old, &held));
  compare_manifest(vt_session_status(native).manifest,
                   vt_session_status(child).manifest);

  vt_session *sessions[] = {native, child};
  vt_grant pad[2], second[2];
  vt_media_grant camera[2], mic[2];
  enum { CAMERA_PIXEL = 0x5678 };
  uint16_t *pixels =
      calloc((size_t)config.width * config.height, sizeof(*pixels));
  CHECK(pixels);
  pixels[0] = CAMERA_PIXEL;
  int16_t samples[] = {-1234, 5678};
  vt_media_input picture = {.endpoint = VT_MEDIA_CAMERA,
                            .data.video = {
                                .pixels = pixels,
                                .width = config.width,
                                .height = config.height,
                                .pitch_bytes = 2 * config.width,
                                .index = 7,
                                .pts_ns = 42,
                            }};
  vt_media_input sound = {.endpoint = VT_MEDIA_MICROPHONE,
                          .data.audio = {samples, 1, 10, 42}};
  for (size_t i = 0; i < 2; i++) {
    CHECK(vt_session_claim(sessions[i], 1, 1, &pad[i]));
    if (dual_pad) {
      CHECK(vt_session_claim(sessions[i], 2, 2, &second[i]));
    } else {
      second[i] = pad[i];
    }
    CHECK(vt_session_claim_media(sessions[i], 3, VT_MEDIA_CAMERA, &camera[i]));
    CHECK(vt_session_claim_media(sessions[i], 4, VT_MEDIA_MICROPHONE, &mic[i]));
    vt_media_grant duplicate;
    CHECK(!vt_session_claim_media(sessions[i], 1, VT_MEDIA_CAMERA, &duplicate));
    CHECK(!vt_session_media(sessions[i], 4, &camera[i], &picture));
    CHECK(!vt_session_media(sessions[i], 3, &camera[i], &sound));
  }

  uint64_t offset = 1700000000;
  uint64_t now[] = {5000000, 5000000 + offset};
  for (uint64_t tick = 0; tick < 62; tick++) {
    for (size_t i = 0; i < 2; i++) {
      vt_input other = {.seat = 2,
                        .endpoint = 2,
                        .device = VT_DEVICE_GAMEPAD,
                        .sequence = 2,
                        .state.pad_buttons = 0x8000};
      uint64_t other_owner = 2;
      if (!dual_pad) {
        other = (vt_input){.seat = 1,
                           .endpoint = 2,
                           .device = VT_DEVICE_POINTER,
                           .sequence = 2,
                           .state.pointer = {.dx = 35, .dy = -8, .buttons = 1}};
        other_owner = 1;
      }
      if (tick == 1) {
        CHECK(vt_session_input(sessions[i], 1, &pad[i], &held));
        CHECK(vt_session_input(sessions[i], other_owner, &second[i], &other));
      }
      if (tick == 2) {
        CHECK(vt_session_media(sessions[i], 3, &camera[i], &picture));
        CHECK(vt_session_media(sessions[i], 4, &mic[i], &sound));
      }
      if (tick == 3) {
        CHECK(vt_session_media(sessions[i], 3, &camera[i], &picture));
        CHECK(vt_session_media(sessions[i], 4, &mic[i], &sound));
        CHECK(vt_session_release_media(sessions[i], 3, &camera[i]));
        vt_session_disconnect(sessions[i], 4);
        CHECK(!vt_session_media(sessions[i], 3, &camera[i], &picture));
        CHECK(!vt_session_media(sessions[i], 4, &mic[i], &sound));
        CHECK(vt_session_release(sessions[i], 1, &pad[i]));
        CHECK(vt_session_claim(sessions[i], 1, 1, &pad[i]));
      }
      CHECK(vt_session_step(sessions[i], now[i], &next) == 0 && next > now[i]);
      now[i] = next;
    }
    CHECK(now[1] - now[0] == offset);
    compare_output(native, child, offset, tick, CAMERA_PIXEL, tick == 2,
                   tick == 2);
  }
  CHECK(vt_session_input(child, 1, &pad[1], &held));
  CHECK(vt_session_step(child, now[1], &next) == 0);
  now[1] = next;
  CHECK(vt_session_claim_media(child, 3, VT_MEDIA_CAMERA, &camera[1]));
  CHECK(vt_session_media(child, 3, &camera[1], &picture));
  CHECK(vt_session_select(child, "pattern") == VT_SELECT_OK);
  CHECK(!vt_session_take_video(child, &generation) &&
        !vt_session_take_audio(child, &generation));
  held.sequence++;
  CHECK(!vt_session_input(child, 1, &pad[1], &held));
  CHECK(!vt_session_media(child, 3, &camera[1], &picture));
  CHECK(vt_session_step(child, now[1], &next) == 0);
  const vt_video *video = vt_session_take_video(child, &generation);
  CHECK(video && video->index == 0 && video->echoes[0].sequence == 0 &&
        generation == 3);
  CHECK(video->pixels[(size_t)video->width * video->height - 1] !=
        CAMERA_PIXEL);
  vt_session_destroy(child);
  vt_session_destroy(native);
  free(pixels);
}

static void check_stalled_reader(void) {
  char helper[PATH_MAX];
  const vt_catalog_entry entry = {
      "pattern-uds",
      &vt_uds_ops,
      {.width = 640, .height = 360, .helper_path = vt_test_app_helper(helper)},
  };
  vt_session *session = vt_session_create(&entry, 1);
  CHECK(session && vt_session_select(session, entry.id) == VT_SELECT_OK);
  vt_grant grant;
  CHECK(vt_session_claim(session, 1, 1, &grant));
  vt_input input = {.seat = 1,
                    .endpoint = 1,
                    .device = VT_DEVICE_GAMEPAD,
                    .sequence = 1,
                    .state.pad_buttons = 1};
  CHECK(vt_session_input(session, 1, &grant, &input));
  /* several large pictures arrive without a single host read */
  CHECK(poll(NULL, 0, 225) == 0);
  CHECK(vt_session_release(session, 1, &grant));
  CHECK(vt_session_claim(session, 2, 1, &grant));
  input.sequence = 5;
  input.state.pad_buttons = 2;
  CHECK(vt_session_input(session, 2, &grant, &input));
  uint64_t deadline = vt_ipc_deadline();
  bool fresh = false;
  bool gap = false;
  uint64_t last = 0;
  bool have_frame = false;
  do {
    uint64_t next, generation;
    CHECK(vt_session_step(session, vt_ipc_now(), &next) == 0);
    const vt_video *frame = vt_session_take_video(session, &generation);
    if (frame) {
      gap |= (have_frame && frame->index > last + 1) ||
             (!have_frame && frame->index > 0);
      have_frame = true;
      last = frame->index;
      fresh |= frame->echoes[0].sequence == 5 && frame->pixels[0] == 0;
    }
    poll(NULL, 0, 2);
  } while ((!fresh || !gap) && vt_ipc_poll_ms(deadline));
  CHECK(fresh && gap);
  vt_session_destroy(session);
}

static void peer_read(vt_ipc_rx *rx, vt_ipc_kind kind) {
  uint64_t deadline = vt_ipc_deadline();
  int ready;
  do {
    ready = vt_ipc_read(VT_IPC_CONTROL_FD, rx, kind, kind);
    if (ready == 0) {
      struct pollfd fd = {VT_IPC_CONTROL_FD, POLLIN, 0};
      CHECK(poll(&fd, 1, vt_ipc_poll_ms(deadline)) > 0);
    }
  } while (ready == 0);
  CHECK(ready == 1);
}

static void peer_reply(vt_ipc_rx *rx, vt_ipc_kind kind, uint64_t generation,
                       const uint8_t *data, uint32_t length) {
  peer_read(rx, kind);
  if (kind != VT_IPC_REPLY) {
    CHECK(vt_ipc_send(VT_IPC_CONTROL_FD,
                      (vt_ipc_header){VT_IPC_REPLY, length, generation,
                                      rx->header.request},
                      data, vt_ipc_deadline()) == 0);
  }
  vt_ipc_consume(rx);
}

typedef struct {
  vt_stream_source *streams;
  uint64_t generation, next;
} burst_app;

static int burst_emit(burst_app *app) {
  static const uint8_t payload[48 * 1024] = {42};
  while (app->next <= 256) {
    vt_stream_post_result posted =
        vt_stream_source_post_ex(app->streams, app->generation, 0, app->next, 0,
                                 false, payload, sizeof(payload));
    if (posted == VT_STREAM_POST_FULL) {
      break;
    }
    if (posted != VT_STREAM_POST_OK) {
      return -1;
    }
    app->next++;
  }
  return 0;
}

static int burst_open(const vt_config *cfg, const vt_outputs *outputs,
                      vt_app **out) {
  burst_app *app = calloc(1, sizeof(*app));
  if (!app)
    return -1;
  app->streams = cfg->streams;
  app->generation = outputs->generation;
  app->next = 1;
  vt_stream_offer offer = {.name = "events/burst",
                           .stream = "events/main",
                           .label = "Burst",
                           .purpose = "events",
                           .schema = "events-v1",
                           .type = QLINQ_CONTENT_DATA,
                           .delivery = QLINQ_DELIVERY_RELIABLE,
                           .queue_mode = VT_STREAM_QUEUE_ORDERED};
  if (!vt_stream_source_declare(app->streams, app->generation, &offer, 1) ||
      burst_emit(app) != 0) {
    free(app);
    return -1;
  }
  *out = (vt_app *)app;
  return 0;
}
static int burst_describe(vt_app *app, vt_manifest *manifest) {
  (void)app;
  *manifest = (vt_manifest){0};
  return 0;
}
static bool burst_input(vt_app *app, const vt_input *input) {
  (void)app;
  (void)input;
  return true;
}
static int burst_reset(vt_app *app, uint32_t seat) {
  (void)app;
  (void)seat;
  return 0;
}
static int burst_step(vt_app *app, uint64_t now, uint64_t *next) {
  *next = now + 1000000;
  return burst_emit((burst_app *)app);
}
static void burst_close(vt_app *app) { free(app); }
static const vt_app_ops_v1 burst_ops = {.version = VT_APP_VERSION,
                                        .open = burst_open,
                                        .describe = burst_describe,
                                        .input = burst_input,
                                        .reset_seat = burst_reset,
                                        .step = burst_step,
                                        .close = burst_close};

/* A private fd wakes the second step. A descendant keeps the reporting FIFO
 * open until the adapter cleans up the process group. */
typedef struct {
  int wake[2], report;
  bool armed;
} wake_app;

static int wake_open(const vt_config *cfg, const vt_outputs *outputs,
                     vt_app **out) {
  (void)outputs;
  wake_app *app = calloc(1, sizeof(*app));
  CHECK(app && pipe(app->wake) == 0);
  app->report = open(cfg->config_text, O_WRONLY | O_NONBLOCK);
  CHECK(app->report >= 0);
  *out = (vt_app *)app;
  return 0;
}

static int wake_step(vt_app *opaque, uint64_t now, uint64_t *next) {
  wake_app *app = (wake_app *)opaque;
  *next = now + UINT64_C(30000000000);
  if (!app->armed) {
    CHECK(write(app->wake[1], "w", 1) == 1);
    app->armed = true;
  } else {
    char byte;
    CHECK(read(app->wake[0], &byte, 1) == 1);
    CHECK(write(app->report, &byte, 1) == 1);
  }
  return 0;
}

static int wake_fd(vt_app *opaque) { return ((wake_app *)opaque)->wake[0]; }

static void wake_close(vt_app *opaque) {
  wake_app *app = (wake_app *)opaque;
  pid_t child = fork();
  CHECK(child >= 0);
  if (!child) {
    poll(NULL, 0, 5000);
    _exit(0);
  }
  close(app->wake[0]);
  close(app->wake[1]);
  close(app->report);
  free(app);
}

static void check_wake_and_descendant_cleanup(void) {
  char directory[] = "/tmp/vultitap-wake.XXXXXX";
  char executable[1024], helper[128], report[128];
  CHECK(mkdtemp(directory) &&
        vt_executable_path(executable, sizeof(executable)));
  snprintf(helper, sizeof(helper), "%s/wake-helper", directory);
  snprintf(report, sizeof(report), "%s/report", directory);
  CHECK(symlink(executable, helper) == 0 && mkfifo(report, 0600) == 0);
  struct pollfd reader = {open(report, O_RDONLY | O_NONBLOCK | O_CLOEXEC),
                          POLLIN, 0};
  CHECK(reader.fd >= 0);
  vt_catalog_entry entry = {
      "wake", &vt_uds_ops, {.helper_path = helper, .config_text = report}};
  vt_session *session = vt_session_create(&entry, 1);
  CHECK(session && vt_session_select(session, "wake") == VT_SELECT_OK);
  char byte;
  CHECK(poll(&reader, 1, 2000) == 1 && read(reader.fd, &byte, 1) == 1 &&
        byte == 'w');
  vt_session_destroy(session);
  /* macos poll() on FIFOs can miss POLLHUP after writer close; verify EOF */
  uint64_t eof_deadline = vt_ipc_now() + UINT64_C(2000000000);
  bool saw_eof = false;
  while (vt_ipc_poll_ms(eof_deadline) > 0) {
    ssize_t got = read(reader.fd, &byte, 1);
    if (got == 0) {
      saw_eof = true;
      break;
    }
    CHECK(got < 0 &&
          (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR));
    poll(NULL, 0, 5);
  }
  CHECK(saw_eof);
  CHECK(close(reader.fd) == 0 && unlink(helper) == 0 && unlink(report) == 0 &&
        rmdir(directory) == 0);
}

static void check_burst_replay(bool manual) {
  char directory[] = "/tmp/vultitap-burst.XXXXXX";
  CHECK(mkdtemp(directory));
  char executable[1024], path[1024];
  CHECK(vt_executable_path(executable, sizeof(executable)));
  snprintf(path, sizeof(path), "%s/burst-helper", directory);
  CHECK(symlink(executable, path) == 0);
  vt_stream_source *streams = vt_stream_source_create();
  CHECK(streams);
  vt_catalog_entry entry = {
      "burst",
      &vt_uds_ops,
      {.helper_path = path, .manual_clock = manual, .streams = streams}};
  vt_session *session = vt_session_create(&entry, 1);
  CHECK(session && vt_session_select(session, "burst") == VT_SELECT_OK);
  uint64_t next;
  if (manual) {
    /* Leave the source full for several ticks. Control must still complete. */
    for (unsigned i = 0; i < 3; i++) {
      CHECK(vt_session_step(session, i * 1000000, &next) == 0);
    }
  } else {
    /* A full FIFO must disable readable wakes until the consumer catches up. */
    uint64_t deadline = vt_ipc_deadline();
    while (vt_session_wait_fd(session) >= 0) {
      CHECK(vt_ipc_poll_ms(deadline) > 0);
      CHECK(vt_session_step(session, vt_ipc_now(), &next) == 0);
      poll(NULL, 0, 1);
    }
    uint64_t now = vt_ipc_now();
    CHECK(vt_session_step(session, now, &next) == 0 && next > now &&
          next < deadline && vt_session_wait_fd(session) < 0);
  }
  size_t received = 0;
  uint64_t generation = vt_session_status(session).generation;
  uint64_t drain_deadline = vt_ipc_now() + UINT64_C(10000000000);
  uint64_t manual_step = 0;
  while (received < 256 && vt_ipc_poll_ms(drain_deadline) > 0) {
    vt_stream_sample_buf batch[VT_STREAM_ORDERED_QUEUE] = {0};
    size_t count = vt_stream_source_take_ordered(streams, generation, 0, batch,
                                                 VT_STREAM_ORDERED_QUEUE);
    for (size_t j = 0; j < count; j++) {
      /* VTS1 sequence follows its generation and binding fields */
      CHECK(vt_get64(batch[j].bytes + 24) == received + 1);
      received++;
      free(batch[j].bytes);
    }
    if (received >= 256) {
      break;
    }
    uint64_t tick = manual ? (manual_step++ + 3) * 1000000 : vt_ipc_now();
    CHECK(vt_session_step(session, tick, &next) == 0);
    if (!count) {
      int fd = vt_session_wait_fd(session);
      if (fd >= 0) {
        struct pollfd event = {fd, POLLIN, 0};
        (void)poll(&event, 1, 2);
      } else {
        poll(NULL, 0, 1);
      }
    }
  }
  CHECK(received == 256 && (manual || vt_session_wait_fd(session) >= 0));
  vt_session_destroy(session);
  vt_stream_source_destroy(streams);
  CHECK(unlink(path) == 0 && rmdir(directory) == 0);
}

typedef struct {
  vt_outputs outputs;
  bool emitted;
} audio_pair_app;
static int audio_pair_open(const vt_config *cfg, const vt_outputs *outputs,
                           vt_app **out) {
  (void)cfg;
  audio_pair_app *app = calloc(1, sizeof(*app));
  CHECK(app);
  app->outputs = *outputs;
  *out = (vt_app *)app;
  return 0;
}
static int audio_pair_describe(vt_app *app, vt_manifest *manifest) {
  (void)app;
  *manifest = (vt_manifest){.audio_rate = 48000};
  return 0;
}
static int audio_pair_step(vt_app *opaque, uint64_t now, uint64_t *next) {
  audio_pair_app *app = (audio_pair_app *)opaque;
  *next = now + 20000000;
  if (!app->emitted) {
    int16_t samples[960] = {0};
    for (unsigned i = 0; i < 2; i++) {
      vt_audio audio = {
          .samples = samples, .frame_count = 480, .first_sample = i * 480};
      app->outputs.audio(app->outputs.context, app->outputs.generation, &audio);
    }
    app->emitted = true;
  }
  return 0;
}
static void audio_pair_received(void *context, uint64_t generation,
                                const vt_audio *audio) {
  unsigned *count = context;
  CHECK(generation == 1 && *count < 2);
  CHECK(audio->frame_count == 480 && audio->first_sample == *count * 480);
  (*count)++;
}
static void check_audio_pair(void) {
  char directory[] = "/tmp/vultitap-audio-pair.XXXXXX";
  CHECK(mkdtemp(directory));
  char executable[1024], path[1024];
  CHECK(vt_executable_path(executable, sizeof(executable)));
  snprintf(path, sizeof(path), "%s/audio-pair-helper", directory);
  CHECK(symlink(executable, path) == 0);
  unsigned count = 0;
  vt_outputs outputs = {
      .context = &count, .generation = 1, .audio = audio_pair_received};
  vt_config config = {.helper_path = path, .manual_clock = true};
  vt_app *app = NULL;
  CHECK(vt_uds_ops.open(&config, &outputs, &app) == 0);
  vt_manifest manifest;
  CHECK(vt_uds_ops.describe(app, &manifest) == 0);
  for (unsigned i = 0; i < 100 && count < 2; i++) {
    uint64_t next;
    CHECK(vt_uds_ops.step(app, vt_ipc_now(), &next) == 0);
    poll(NULL, 0, 1);
  }
  CHECK(count == 2);
  vt_uds_ops.close(app);
  CHECK(unlink(path) == 0 && rmdir(directory) == 0);
}

static void fake_peer(const char *name) {
  if (strstr(name, "audio-pair-helper")) {
    vt_app_ops_v1 ops = burst_ops;
    ops.open = audio_pair_open;
    ops.describe = audio_pair_describe;
    ops.step = audio_pair_step;
    exit(vt_helper_run(&ops, 2));
  }
  if (strstr(name, "wake-helper")) {
    vt_app_ops_v1 ops = burst_ops;
    ops.open = wake_open;
    ops.step = wake_step;
    ops.wait_fd = wake_fd;
    ops.close = wake_close;
    exit(vt_helper_run(&ops, 2));
  }
  if (strstr(name, "burst-helper")) {
    exit(vt_helper_run(&burst_ops, 2));
  }
  if (strstr(name, "timeout")) {
    poll(NULL, 0, -1);
    return;
  }
  if (strstr(name, "version")) {
    uint8_t bytes[VT_IPC_HEADER] = {0};
    vt_put32(bytes, 4);
    vt_put16(bytes + 4, VT_IPC_VERSION + 1);
    vt_put16(bytes + 6, VT_IPC_REGISTER);
    CHECK(write(VT_IPC_CONTROL_FD, bytes, sizeof(bytes)) == sizeof(bytes));
    poll(NULL, 0, -1);
    return;
  }

  uint8_t bytes[4 + VT_IPC_MANIFEST_MAX] = {0};
  vt_put32(bytes, 1);
  CHECK(vt_ipc_send(VT_IPC_CONTROL_FD,
                    (vt_ipc_header){VT_IPC_REGISTER, 4, 0, 1}, bytes,
                    vt_ipc_deadline()) == 0);
  vt_ipc_rx rx = {0};
  peer_reply(&rx, VT_IPC_REPLY, 0, NULL, 0);
  uint64_t generation = rx.header.generation;
  vt_put32(bytes, 0);
  peer_reply(&rx, VT_IPC_OPEN, generation, bytes, 4);
  vt_manifest manifest = {.width = 256,
                          .height = 224,
                          .ticks_per_second = 60,
                          .audio_rate = 48000,
                          .endpoint_count = 1,
                          .endpoints = {{1, 1, VT_DEVICE_GAMEPAD}}};
  size_t length =
      vt_ipc_encode_manifest(bytes + 4, sizeof(bytes) - 4, &manifest, false);
  CHECK(length);
  if (strstr(name, "early-pcm")) {
    /* make the first audio block readable before the host can consume
     * DESCRIBE, independently of how the processes were scheduled */
    peer_read(&rx, VT_IPC_DESCRIBE);
    int16_t samples[] = {123, -456};
    vt_audio first = {samples, 1, 0, 0};
    vt_ipc_tx tx = {0};
    CHECK(vt_ipc_encode_audio(&tx, generation, 0, &first));
    CHECK(vt_ipc_write(VT_IPC_MEDIA_FD, &tx) == 1);
    free(tx.bytes);
    vt_ipc_header reply = {VT_IPC_REPLY, 4 + (uint32_t)length, generation,
                           rx.header.request};
    CHECK(vt_ipc_send(VT_IPC_CONTROL_FD, reply, bytes, vt_ipc_deadline()) == 0);
    vt_ipc_consume(&rx);
    peer_reply(&rx, VT_IPC_RESET_SEAT, generation, bytes, 4);
    peer_read(&rx, VT_IPC_CLOSE);
    vt_ipc_tx ntx = {0};
    CHECK(vt_ipc_encode_notice(&ntx, generation, VT_NOTICE_WARN,
                               "helper close notice"));
    CHECK(vt_ipc_write(VT_IPC_MEDIA_FD, &ntx) == 1);
    free(ntx.bytes);
    vt_ipc_header close_reply = {VT_IPC_REPLY, 4, generation,
                                 rx.header.request};
    CHECK(vt_ipc_send(VT_IPC_CONTROL_FD, close_reply, bytes,
                      vt_ipc_deadline()) == 0);
    vt_ipc_consume(&rx);
    vt_ipc_rx_free(&rx);
    return;
  }
  peer_reply(&rx, VT_IPC_DESCRIBE, generation, bytes, 4 + (uint32_t)length);
  vt_ipc_rx_free(&rx);
  if (strstr(name, "stall")) {
    poll(NULL, 0, -1);
    return;
  }
  uint8_t partial[VT_IPC_HEADER + 9] = {0};
  vt_put32(partial, 28 + 256 * 224 * 2);
  vt_put16(partial + 4, VT_IPC_VERSION);
  vt_put16(partial + 6, VT_IPC_VIDEO);
  vt_put64(partial + 8, generation);
  CHECK(write(VT_IPC_MEDIA_FD, partial, sizeof(partial)) == sizeof(partial));
}

static void check_helper_lifecycle(void) {
  char directory[] = "/tmp/vultitap-peers.XXXXXX";
  CHECK(mkdtemp(directory));
  char executable[1024];
  CHECK(vt_executable_path(executable, sizeof(executable)));
  const char *modes[] = {"timeout", "version", "partial", "stall", "early-pcm"};
  enum { peer_count = sizeof(modes) / sizeof(modes[0]) };
  char paths[peer_count][128];
  char helper[PATH_MAX];
  vt_catalog_entry entries[peer_count + 2];
  entries[0] = vt_test_catalog[0];
  for (size_t index = 0; index < peer_count; index++) {
    snprintf(paths[index], sizeof(paths[index]), "%s/%s", directory,
             modes[index]);
    CHECK(symlink(executable, paths[index]) == 0);
    entries[index + 1] = (vt_catalog_entry){
        modes[index],
        &vt_uds_ops,
        {.width = 256, .height = 224, .helper_path = paths[index]},
    };
  }
  entries[peer_count + 1] = (vt_catalog_entry){
      "bad-open",
      &vt_uds_ops,
      {.width = 320, .height = 224, .helper_path = vt_test_app_helper(helper)},
  };
  vt_session *session = vt_session_create(entries, peer_count + 2);
  CHECK(session);
  for (size_t index = 0; index < 2; index++) {
    CHECK(vt_session_select(session, modes[index]) == VT_SELECT_FAILED);
    CHECK(!vt_session_status(session).app_id);
    CHECK(vt_session_select(session, entries[0].id) == VT_SELECT_OK);
  }
  CHECK(vt_session_select(session, "bad-open") == VT_SELECT_FAILED);
  CHECK(!vt_session_status(session).app_id);
  CHECK(vt_session_select(session, entries[0].id) == VT_SELECT_OK);
  CHECK(vt_session_select(session, "partial") == VT_SELECT_OK);
  uint64_t deadline = vt_ipc_deadline(), next, generation;
  while (vt_session_step(session, vt_ipc_now(), &next) == 0) {
    CHECK(vt_ipc_poll_ms(deadline) > 0);
    poll(NULL, 0, 1);
  }
  CHECK(!vt_session_status(session).app_id &&
        !vt_session_take_video(session, &generation));
  CHECK(vt_session_select(session, "early-pcm") == VT_SELECT_OK);
  CHECK(vt_session_step(session, vt_ipc_now(), &next) == 0);
  const vt_audio *first = vt_session_take_audio(session, &generation);
  CHECK(first && first->frame_count == 1 && first->samples[0] == 123 &&
        first->samples[1] == -456);
  CHECK(vt_session_unload(session));
  vt_notice_level nlevel = VT_NOTICE_INFO;
  char nmsg[VT_NOTICE_MAX + 1] = {0};
  CHECK(vt_session_take_notice(session, &nlevel, nmsg, sizeof(nmsg)));
  CHECK(nlevel == VT_NOTICE_WARN &&
        !strcmp(nmsg, "[early-pcm] helper close notice"));
  CHECK(vt_session_select(session, "stall") == VT_SELECT_OK);
  vt_grant grant;
  CHECK(vt_session_claim(session, 1, 1, &grant));
  bool overflowed = false;
  for (uint64_t seq = 1; seq <= 16384; seq++) {
    vt_input input = {.seat = 1,
                      .endpoint = 1,
                      .device = VT_DEVICE_GAMEPAD,
                      .sequence = seq,
                      .state.pad_buttons = 1};
    if (!vt_session_input(session, 1, &grant, &input)) {
      overflowed = true;
      break;
    }
  }
  CHECK(overflowed && !vt_session_status(session).app_id);
  CHECK(vt_session_select(session, entries[0].id) == VT_SELECT_OK);
  vt_session_destroy(session);
  check_no_children();
  for (size_t index = 0; index < peer_count; index++) {
    CHECK(unlink(paths[index]) == 0);
  }
  CHECK(rmdir(directory) == 0);
}

static void check_optional_media_manifests(void) {
  uint8_t bytes[VT_IPC_MANIFEST_MAX];
  vt_manifest out;

  /* no video, no audio, no tick rate */
  vt_manifest empty = {0};
  size_t len = vt_ipc_encode_manifest(bytes, sizeof(bytes), &empty, false);
  CHECK(vt_ipc_decode_manifest(bytes, len, &out, NULL));
  CHECK(!out.width && !out.height && !out.ticks_per_second && !out.audio_rate &&
        !out.endpoint_count);

  /* video only (no audio) */
  vt_manifest video_only = {
      .width = 256, .height = 224, .ticks_per_second = 60};
  len = vt_ipc_encode_manifest(bytes, sizeof(bytes), &video_only, false);
  CHECK(vt_ipc_decode_manifest(bytes, len, &out, NULL));
  CHECK(out.width == 256 && out.height == 224 && out.audio_rate == 0);

  /* audio only (no video) */
  vt_manifest audio_only = {.audio_rate = 48000};
  len = vt_ipc_encode_manifest(bytes, sizeof(bytes), &audio_only, false);
  CHECK(vt_ipc_decode_manifest(bytes, len, &out, NULL));
  CHECK(!out.width && !out.height && out.audio_rate == 48000);

  /* half-specified video dimensions must fail */
  vt_manifest half = {.width = 256, .height = 0};
  len = vt_ipc_encode_manifest(bytes, sizeof(bytes), &half, false);
  CHECK(!vt_ipc_decode_manifest(bytes, len, &out, NULL));

  /* camera without video and microphone without audio must fail */
  vt_manifest bad_cam = {.camera = true};
  len = vt_ipc_encode_manifest(bytes, sizeof(bytes), &bad_cam, false);
  CHECK(!vt_ipc_decode_manifest(bytes, len, &out, NULL));

  vt_manifest bad_mic = {.microphone = true};
  len = vt_ipc_encode_manifest(bytes, sizeof(bytes), &bad_mic, false);
  CHECK(!vt_ipc_decode_manifest(bytes, len, &out, NULL));
}

static void check_codec(void) {
  uint8_t buf[512];
  vt_config cfg = {
      .width = 256,
      .height = 192,
      .app_id = "demo-app",
      .save_dir = "/tmp/demo-saves",
      .config_text = "mode=raw\nflag=1\n",
      .manual_clock = true,
  };
  size_t olen = vt_ipc_encode_open(buf, sizeof(buf), &cfg);
  CHECK(olen > 24);
  vt_ipc_open dec = {0};
  CHECK(vt_ipc_decode_open(buf, olen, &dec));
  CHECK(dec.width == 256 && dec.height == 192 && dec.manual_clock &&
        !strcmp(dec.app_id, "demo-app") &&
        !strcmp(dec.save_dir, "/tmp/demo-saves") && dec.config_text &&
        !strcmp(dec.config_text, "mode=raw\nflag=1\n"));
  free(dec.config_text);

  vt_manifest m = {
      .ticks_per_second = 60,
      .audio_rate = 32000,
      .native_video_fps = 30,
      .checkpoints = true,
      .reconfigure = true,
      .microphone = true,
      .profile = "dual-screen-v1",
  };
  size_t mlen = vt_ipc_encode_manifest(buf, sizeof(buf), &m, false);
  CHECK(mlen > 24);
  vt_manifest mout = {0};
  CHECK(!vt_ipc_decode_manifest(buf, 24, &mout, NULL));
  CHECK(vt_ipc_decode_manifest(buf, mlen, &mout, NULL));
  CHECK(mout.native_video_fps == 30 && mout.checkpoints && mout.reconfigure &&
        !strcmp(mout.profile, "dual-screen-v1"));

  int fd[2];
  CHECK(vt_socketpair_nonblock(fd));
  vt_ipc_queue q = {0};
  CHECK(vt_ipc_encode_notice(vt_ipc_enqueue_ordered(&q), 7, VT_NOTICE_WARN,
                             "disk space low"));
  const char sample_payload[] = "{\"v\":42}";
  CHECK(vt_ipc_encode_stream_sample(vt_ipc_latest(&q, 2), 7, 0, 99, 12345, true,
                                    sample_payload,
                                    sizeof(sample_payload) - 1));
  CHECK(vt_ipc_flush(fd[0], &q) == 1);

  vt_ipc_rx rx = {0};
  CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_VIDEO, VT_IPC_VIDEO_HEVC) == 1);
  CHECK(rx.header.kind == VT_IPC_NOTICE);
  vt_notice_level lvl = VT_NOTICE_INFO;
  char msg[64] = {0};
  CHECK(vt_ipc_decode_notice(&rx, &lvl, msg, sizeof(msg)));
  CHECK(lvl == VT_NOTICE_WARN && !strcmp(msg, "disk space low"));
  vt_ipc_consume(&rx);

  CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_VIDEO, VT_IPC_VIDEO_HEVC) == 1);
  CHECK(rx.header.kind == VT_IPC_STREAM_SAMPLE);
  uint32_t slot = 9;
  uint64_t seq = 0, pts = 0;
  bool key = false;
  const uint8_t *data = NULL;
  size_t dlen = 0;
  CHECK(
      vt_ipc_decode_stream_sample(&rx, &slot, &seq, &pts, &key, &data, &dlen));
  CHECK(slot == 0 && seq == 99 && pts == 12345 && key &&
        dlen == sizeof(sample_payload) - 1 &&
        !memcmp(data, sample_payload, dlen));
  vt_ipc_rx_free(&rx);
  vt_ipc_queue_free(&q);
  close(fd[0]);
  close(fd[1]);
}

static void check_ordered_queue(void) {
  int fd[2];
  CHECK(vt_socketpair_nonblock(fd));
  vt_ipc_queue q = {0};

  /* bounded ordered stream queue rejects past VT_IPC_STREAM_ORDERED_SLOTS */
  for (uint64_t seq = 1; seq <= VT_IPC_STREAM_ORDERED_SLOTS; seq++) {
    uint8_t payload[8];
    vt_put64(payload, seq);
    vt_ipc_tx *tx = vt_ipc_enqueue_stream_ordered(&q, VT_IPC_HEADER + 32);
    CHECK(tx);
    CHECK(vt_ipc_encode_stream_sample(tx, 5, 0, seq, seq * 100, false, payload,
                                      sizeof(payload)));
    vt_ipc_commit_stream_ordered(&q, tx->length);
  }
  CHECK(!vt_ipc_enqueue_stream_ordered(&q, VT_IPC_HEADER + 32));

  /* a redeclaration follows every sample already accepted under old slots */
  vt_stream_catalog *cat = calloc(1, sizeof(*cat));
  CHECK(cat);
  cat->generation = 5;
  cat->revision = 1;
  cat->count = 1;
  cat->tracks[0] = (vt_stream_offer){
      .name = "events/log",
      .stream = "events/main",
      .label = "Events",
      .purpose = "events",
      .schema = "events-v1",
      .type = QLINQ_CONTENT_DATA,
      .delivery = QLINQ_DELIVERY_RELIABLE,
      .queue_mode = VT_STREAM_QUEUE_ORDERED,
  };
  vt_ipc_tx *decl = vt_ipc_enqueue_ordered(&q);
  CHECK(decl && vt_ipc_encode_catalog_declare(decl, 5, cat));
  CHECK(vt_ipc_flush(fd[0], &q) == 1);

  vt_ipc_rx rx = {0};
  for (uint64_t seq = 1; seq <= VT_IPC_STREAM_ORDERED_SLOTS; seq++) {
    CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_VIDEO, VT_IPC_VIDEO_HEVC) == 1);
    CHECK(rx.header.kind == VT_IPC_STREAM_SAMPLE);
    uint32_t slot = 9;
    uint64_t got_seq = 0, pts = 0;
    bool key = true;
    const uint8_t *data = NULL;
    size_t dlen = 0;
    CHECK(vt_ipc_decode_stream_sample(&rx, &slot, &got_seq, &pts, &key, &data,
                                      &dlen));
    CHECK(slot == 0 && got_seq == seq && pts == seq * 100 && !key &&
          dlen == 8 && vt_get64(data) == seq);
    vt_ipc_consume(&rx);
  }

  CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_VIDEO, VT_IPC_VIDEO_HEVC) == 1);
  CHECK(rx.header.kind == VT_IPC_STREAMS_DECLARE);
  vt_ipc_consume(&rx);
  CHECK(!q.active.capacity);
  for (size_t i = 0; i < VT_IPC_STREAM_ORDERED_SLOTS; i++) {
    CHECK(!q.stream_ordered[i].capacity);
  }

  /* drop_streams clears queued ordered samples while keeping notice */
  vt_ipc_tx *tx = vt_ipc_enqueue_stream_ordered(&q, VT_IPC_HEADER + 32);
  CHECK(tx && vt_ipc_encode_stream_sample(tx, 5, 0, 999, 0, false, "x", 1));
  vt_ipc_commit_stream_ordered(&q, tx->length);
  CHECK(vt_ipc_encode_notice(vt_ipc_enqueue_ordered(&q), 5, VT_NOTICE_INFO,
                             "kept"));
  vt_ipc_drop_streams(&q);
  CHECK(vt_ipc_flush(fd[0], &q) == 1);
  CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_VIDEO, VT_IPC_VIDEO_HEVC) == 1);
  CHECK(rx.header.kind == VT_IPC_NOTICE);
  vt_ipc_consume(&rx);
  CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_VIDEO, VT_IPC_VIDEO_HEVC) == 0);

  cat->tracks[0].queue_mode = VT_STREAM_QUEUE_LATEST;
  decl = vt_ipc_enqueue_ordered(&q);
  CHECK(decl && vt_ipc_encode_catalog_declare(decl, 5, cat));
  free(cat);
  CHECK(vt_ipc_flush(fd[0], &q) == 1);
  CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_VIDEO, VT_IPC_NOTICE) == 1);
  CHECK(rx.header.kind == VT_IPC_STREAMS_DECLARE);
  vt_ipc_rx_free(&rx);
  vt_ipc_queue_free(&q);
  close(fd[0]);
  close(fd[1]);
}

static void check_ordered_fairness(void) {
  int fd[2];
  CHECK(vt_socketpair_nonblock(fd));
  vt_ipc_queue q = {0};
  for (uint64_t seq = 1; seq <= 32; seq++) {
    vt_ipc_tx *tx = vt_ipc_enqueue_stream_ordered(&q, VT_IPC_HEADER + 25);
    CHECK(tx && vt_ipc_encode_stream_sample(tx, 5, 0, seq, 0, false, "x", 1));
    vt_ipc_commit_stream_ordered(&q, tx->length);
  }
  CHECK(vt_ipc_encode_notice(vt_ipc_latest(&q, 0), 5, VT_NOTICE_INFO, "video"));
  CHECK(vt_ipc_encode_notice(vt_ipc_latest(&q, 1), 5, VT_NOTICE_INFO, "audio"));
  CHECK(
      vt_ipc_encode_notice(vt_ipc_latest(&q, 2), 5, VT_NOTICE_INFO, "latest"));
  CHECK(vt_ipc_flush(fd[0], &q) == 1);
  vt_ipc_rx rx = {0};
  unsigned media = 0;
  uint64_t sequence = 0;
  for (unsigned i = 0; i < 35; i++) {
    CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_VIDEO, VT_IPC_VIDEO_HEVC) == 1);
    if (rx.header.kind == VT_IPC_NOTICE) {
      media++;
      CHECK(i <= 26);
    } else {
      CHECK(rx.header.kind == VT_IPC_STREAM_SAMPLE);
      CHECK(vt_get64(rx.payload + 8) == ++sequence);
    }
    vt_ipc_consume(&rx);
  }
  CHECK(media == 3 && sequence == 32);
  vt_ipc_rx_free(&rx);
  vt_ipc_queue_free(&q);
  close(fd[0]);
  close(fd[1]);
}

static void check_audio_fifo_fairness(void) {
  int fd[2];
  CHECK(vt_socketpair_nonblock(fd));
  vt_ipc_queue q = {0};
  int16_t pcm[2] = {123, 456};
  vt_audio block = {.samples = pcm, .frame_count = 1};
  for (unsigned i = 0; i < VT_IPC_AUDIO_SLOTS; i++) {
    block.first_sample = i;
    CHECK(vt_ipc_encode_audio(vt_ipc_enqueue_audio(&q), 5, 0, &block));
  }
  CHECK(!vt_ipc_enqueue_audio(&q));
  /* audio cannot consume declaration capacity or hold back native samples */
  CHECK(vt_ipc_encode_notice(vt_ipc_enqueue_ordered(&q), 5, VT_NOTICE_INFO,
                             "declaration"));
  CHECK(vt_ipc_encode_stream_sample(vt_ipc_latest(&q, 2), 5, 0, 1, 0, false,
                                    "x", 1));
  CHECK(vt_ipc_flush(fd[0], &q) == 1);
  vt_ipc_rx rx = {0};
  unsigned audio = 0;
  bool native = false;
  for (unsigned i = 0; i < VT_IPC_AUDIO_SLOTS + 2; i++) {
    CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_VIDEO, VT_IPC_VIDEO_HEVC) == 1);
    if (i == 0)
      CHECK(rx.header.kind == VT_IPC_NOTICE);
    if (rx.header.kind == VT_IPC_AUDIO) {
      vt_audio decoded;
      CHECK(vt_ipc_decode_audio(&rx, pcm, &decoded));
      CHECK(decoded.first_sample == audio++);
    } else if (rx.header.kind == VT_IPC_STREAM_SAMPLE) {
      CHECK(i <= 2);
      native = true;
    }
    vt_ipc_consume(&rx);
  }
  CHECK(native && audio == VT_IPC_AUDIO_SLOTS);
  vt_ipc_rx_free(&rx);
  vt_ipc_queue_free(&q);
  close(fd[0]);
  close(fd[1]);
}

static void check_helper_utils(void) {
  char tiny[2];
  CHECK(!vt_executable_path(tiny, sizeof(tiny)));
  const char *cfg = "# comment\n"
                    "  # pause\n"
                    "small = 42\n"
                    "big = 18446744073709551615\n"
                    "overflow = 18446744073709551616\n"
                    "neg = -5\n"
                    "bad = 12abc\n"
                    "paused = 1\n"
                    "  resume   reset\r\n";
  uint64_t v64 = 0;
  uint32_t v32 = 0;
  CHECK(vt_app_config_u64(cfg, "small", &v64) && v64 == 42);
  CHECK(vt_app_config_u64(cfg, "big", &v64) && v64 == UINT64_MAX);
  CHECK(!vt_app_config_u64(cfg, "overflow", &v64));
  CHECK(!vt_app_config_u64(cfg, "neg", &v64));
  CHECK(!vt_app_config_u64(cfg, "bad", &v64));
  CHECK(!vt_app_config_u64(cfg, "missing", &v64));
  CHECK(vt_app_config_u32(cfg, "small", &v32) && v32 == 42);
  CHECK(!vt_app_config_u32(cfg, "big", &v32));

  CHECK(!vt_app_config_has_word(cfg, "pause"));
  CHECK(!vt_app_config_has_word(cfg, "paused"));
  CHECK(vt_app_config_has_word(cfg, "resume"));
  CHECK(vt_app_config_has_word(cfg, "reset"));
  CHECK(!vt_app_config_has_word(cfg, "res"));
  CHECK(!vt_app_config_has_word(cfg, ""));
  CHECK(!vt_app_config_has_word(NULL, "resume"));

  char out[PATH_MAX];
  CHECK(!vt_app_bundle_path(NULL, out, sizeof(out)));
  CHECK(!vt_app_bundle_path("", out, sizeof(out)));
  CHECK(!vt_app_bundle_path("/etc/passwd", out, sizeof(out)));
  CHECK(!vt_app_bundle_path("../Makefile", out, sizeof(out)));
  CHECK(!vt_app_bundle_path("assets/../../etc/passwd", out, sizeof(out)));
  CHECK(!vt_app_bundle_path("definitely-missing-file", out, sizeof(out)));
  /* ipc-test sits in BUILD_DIR alongside vultitap-test-app */
  CHECK(vt_app_bundle_path("vultitap-test-app", out, sizeof(out)));
  CHECK(access(out, R_OK) == 0);
}

static void write_ape_stub(const char *path, const char *magic,
                           const char *real_helper) {
  FILE *fp = fopen(path, "wb");
  CHECK(fp != NULL);
  CHECK(fprintf(fp, "%s\n'\nexec '%s' \"$@\"\n", magic, real_helper) > 0);
  /* pad to at least 64 bytes like a real APE header */
  CHECK(fputs("# --------------------------------------------------------\n",
              fp) >= 0);
  CHECK(fclose(fp) == 0);
  CHECK(chmod(path, 0555) == 0);
}

static void check_ape_launch(void) {
  char directory[] = "/tmp/vultitap-ape.XXXXXX";
  CHECK(mkdtemp(directory));
  char helper[PATH_MAX];
  vt_test_app_helper(helper);

  char mz_path[512], jart_path[512], plain_path[512], loader_path[512];
  snprintf(mz_path, sizeof(mz_path), "%s/app-mz.com", directory);
  snprintf(jart_path, sizeof(jart_path), "%s/app-jart.com", directory);
  snprintf(plain_path, sizeof(plain_path), "%s/plain-script", directory);
  snprintf(loader_path, sizeof(loader_path), "%s/ape-loader", directory);

  write_ape_stub(mz_path, "MZqFpD='", helper);
  write_ape_stub(jart_path, "jartsr='", helper);

  /* a plain text file without shebang or APE magic must still fail ENOEXEC */
  FILE *fp = fopen(plain_path, "wb");
  CHECK(fp != NULL);
  CHECK(fprintf(fp, "exec '%s'\n", helper) > 0);
  CHECK(fclose(fp) == 0);
  CHECK(chmod(plain_path, 0555) == 0);

  /* custom loader simulates /usr/bin/ape handling an APE binary directly */
  fp = fopen(loader_path, "wb");
  CHECK(fp != NULL);
  CHECK(fputs("#!/bin/sh\nexec /bin/sh \"$1\"\n", fp) >= 0);
  CHECK(fclose(fp) == 0);
  CHECK(chmod(loader_path, 0755) == 0);

  vt_catalog_entry entries[3] = {
      {"ape-mz",
       &vt_uds_ops,
       {.width = 256, .height = 224, .helper_path = mz_path}},
      {"ape-jart",
       &vt_uds_ops,
       {.width = 256, .height = 224, .helper_path = jart_path}},
      {"not-ape",
       &vt_uds_ops,
       {.width = 256, .height = 224, .helper_path = plain_path}},
  };
  vt_session *session = vt_session_create(entries, 3);
  CHECK(session);

  /* exercise default ENOEXEC -> /bin/sh polyglot launch for both APE magics */
  unsetenv("VULTITAP_APE_LOADER");
  const char *ape_ids[2] = {"ape-mz", "ape-jart"};
  for (size_t i = 0; i < 2; i++) {
    CHECK(vt_session_select(session, ape_ids[i]) == VT_SELECT_OK);
    uint64_t next = 0, generation = 0;
    const vt_video *frame = NULL;
    uint64_t deadline = vt_ipc_now() + UINT64_C(2000000000);
    while (!frame && vt_ipc_now() < deadline) {
      CHECK(vt_session_step(session, vt_ipc_now(), &next) == 0);
      frame = vt_session_take_video(session, &generation);
      if (!frame) {
        poll(NULL, 0, 2);
      }
    }
    CHECK(frame && frame->width == 256 && frame->height == 224);
  }

  /* exercise explicit VULTITAP_APE_LOADER override */
  CHECK(setenv("VULTITAP_APE_LOADER", loader_path, 1) == 0);
  CHECK(vt_session_select(session, "ape-mz") == VT_SELECT_OK);
  uint64_t next = 0, generation = 0;
  const vt_video *frame = NULL;
  uint64_t deadline = vt_ipc_now() + UINT64_C(2000000000);
  while (!frame && vt_ipc_now() < deadline) {
    CHECK(vt_session_step(session, vt_ipc_now(), &next) == 0);
    frame = vt_session_take_video(session, &generation);
    if (!frame) {
      poll(NULL, 0, 2);
    }
  }
  CHECK(frame && frame->width == 256 && frame->height == 224);
  unsetenv("VULTITAP_APE_LOADER");

  /* non-APE ENOEXEC script must not fall back to /bin/sh */
  CHECK(vt_session_select(session, "not-ape") == VT_SELECT_FAILED);
  vt_session_destroy(session);
  check_no_children();

  CHECK(unlink(mz_path) == 0);
  CHECK(unlink(jart_path) == 0);
  CHECK(unlink(plain_path) == 0);
  CHECK(unlink(loader_path) == 0);
  CHECK(rmdir(directory) == 0);
}

static void check_app_messages(void) {
  char helper[PATH_MAX];
  vt_catalog_entry entry = {
      "msg-app",
      &vt_uds_ops,
      {.width = 256, .height = 224, .helper_path = vt_test_app_helper(helper)},
  };
  vt_session *session = vt_session_create(&entry, 1);
  CHECK(session);
  CHECK(vt_session_select(session, "msg-app") == VT_SELECT_OK);
  CHECK(vt_session_status(session).manifest->app_messages);

  uint8_t reply[VT_APP_MSG_MAX];
  size_t rlen = sizeof(reply);
  CHECK(vt_session_message(session, (const uint8_t *)"ping", 4, reply, &rlen));
  CHECK(rlen == 4 && memcmp(reply, "pong", 4) == 0);

  rlen = sizeof(reply);
  CHECK(vt_session_message(session, (const uint8_t *)"echo hello world", 16,
                           reply, &rlen));
  CHECK(rlen == 11 && memcmp(reply, "hello world", 11) == 0);

  /* rejected message returns error detail without killing the helper */
  rlen = sizeof(reply);
  CHECK(
      !vt_session_message(session, (const uint8_t *)"bogus", 5, reply, &rlen));
  CHECK(rlen == 15 && memcmp(reply, "unknown command", 15) == 0);
  CHECK(vt_session_status(session).app_id != NULL);

  rlen = sizeof(reply);
  CHECK(vt_session_message(session, (const uint8_t *)"ping", 4, reply, &rlen));
  CHECK(rlen == 4 && memcmp(reply, "pong", 4) == 0);

  vt_session_destroy(session);
  check_no_children();
}

static unsigned expired_cb_count;
static uint64_t expired_cb_owner;
static uint64_t expired_cb_binding;

static void on_test_input_expired(void *ctx, uint64_t owner,
                                  const vt_binding_grant *grant,
                                  const char *name) {
  (void)ctx;
  (void)name;
  expired_cb_count++;
  expired_cb_owner = owner;
  expired_cb_binding = grant->binding;
}

static void check_declared_inputs(void) {
  char helper[PATH_MAX];
  vt_stream_source *streams = vt_stream_source_create();
  CHECK(streams);
  vt_catalog_entry entry = {
      "input-app",
      &vt_uds_ops,
      {.width = 256,
       .height = 224,
       .helper_path = vt_test_app_helper(helper),
       .config_text = "inputs=1\n",
       .streams = streams},
  };
  vt_session *session = vt_session_create(&entry, 1);
  CHECK(session);
  CHECK(vt_session_select(session, "input-app") == VT_SELECT_OK);

  vt_session_view view = vt_session_status(session);
  vt_stream_catalog declared = {0};
  vt_stream_sample_buf samples[VT_CATALOG_TRACKS] = {0};
  bool changed = false;
  size_t sample_count = 0;
  CHECK(vt_stream_source_take(streams, view.generation, 0, &changed, &declared,
                              samples, &sample_count));
  CHECK(changed && declared.input_count == 1 && declared.command_count == 1);
  CHECK(!strcmp(declared.inputs[0].name, "assist/hold") &&
        declared.inputs[0].contract == VT_INPUT_CONTRACT_HELD &&
        declared.inputs[0].expiry_ms == 120 &&
        declared.inputs[0].max_bytes == 32);
  CHECK(!strcmp(declared.commands[0].name, "ping"));
  uint64_t binding = declared.inputs[0].binding;
  CHECK(binding > VT_CATALOG_TRACKS);

  vt_session_sync_inputs(session, declared.inputs, declared.input_count, NULL,
                         NULL);

  /* single writer claim */
  uint64_t now = 1000000000ULL;
  vt_binding_grant grant1 = {0}, grant2 = {0};
  CHECK(vt_session_claim_input(session, 101, binding, now, &grant1));
  CHECK(grant1.generation == view.generation && grant1.binding == binding &&
        grant1.lease > 0);
  CHECK(!vt_session_claim_input(session, 202, binding, now, &grant2));

  /* deliver opaque payload over UDS; reject duplicate sequence and oversize */
  CHECK(vt_session_input_data(session, 101, &grant1, 1, (const uint8_t *)"UP",
                              2, now + 10000000ULL));
  CHECK(!vt_session_input_data(session, 101, &grant1, 1,
                               (const uint8_t *)"DOWN", 4, now + 20000000ULL));
  uint8_t too_big[40] = {0};
  CHECK(!vt_session_input_data(session, 101, &grant1, 2, too_big,
                               sizeof(too_big), now + 25000000ULL));
  CHECK(!vt_session_input_data(session, 202, &grant1, 2, (const uint8_t *)"X",
                               1, now + 25000000ULL));

  uint8_t reply[128];
  size_t rlen = sizeof(reply);
  CHECK(vt_session_message(session, (const uint8_t *)"input_state", 11, reply,
                           &rlen));
  reply[rlen] = '\0';
  CHECK(!strcmp((const char *)reply, "UP|1|0"));

  /* app-rejected held update must not refresh the held expiry deadline */
  CHECK(!vt_session_input_data(session, 101, &grant1, 2,
                               (const uint8_t *)"REJECT", 6,
                               now + 90000000ULL));

  /* held-control expiry resets app state via UDS and invalidates old lease */
  expired_cb_count = 0;
  uint64_t wake = vt_session_expire_input_grants(session, now + 95000000ULL,
                                                 on_test_input_expired, NULL);
  CHECK(expired_cb_count == 0 && wake == now + 130000000ULL);
  wake = vt_session_expire_input_grants(session, now + 130000000ULL,
                                        on_test_input_expired, NULL);
  CHECK(expired_cb_count == 1 && expired_cb_owner == 101 &&
        expired_cb_binding == binding && wake == UINT64_MAX);
  CHECK(!vt_session_input_data(session, 101, &grant1, 3,
                               (const uint8_t *)"STALE", 5,
                               now + 135000000ULL));

  rlen = sizeof(reply);
  CHECK(vt_session_message(session, (const uint8_t *)"input_state", 11, reply,
                           &rlen));
  reply[rlen] = '\0';
  CHECK(!strcmp((const char *)reply, "|1|1"));

  /* new writer can claim and disconnect triggers reset */
  CHECK(vt_session_claim_input(session, 202, binding, now + 140000000ULL,
                               &grant2));
  CHECK(grant2.lease != grant1.lease);
  CHECK(vt_session_input_data(session, 202, &grant2, 1,
                              (const uint8_t *)"RIGHT", 5, now + 145000000ULL));
  vt_session_disconnect(session, 202);
  rlen = sizeof(reply);
  CHECK(vt_session_message(session, (const uint8_t *)"input_state", 11, reply,
                           &rlen));
  reply[rlen] = '\0';
  CHECK(!strcmp((const char *)reply, "|1|2"));

  vt_session_destroy(session);
  vt_stream_source_destroy(streams);
  check_no_children();

  /* quoted argument escaping preserves both double quotes and apostrophes */
  char qbuf[128];
  snprintf(qbuf, sizeof(qbuf), "message \"{\\\"label\\\": \\\"O'Brien\\\"}\"");
  char *qargv[4] = {0};
  CHECK(vt_split_quoted_args(qbuf, qargv, 4) == 2);
  CHECK(!strcmp(qargv[0], "message") &&
        !strcmp(qargv[1], "{\"label\": \"O'Brien\"}"));

  /* threaded runner held-input expiry must not extend on rejected updates */
  vt_stream_source *tstreams = vt_stream_source_create();
  CHECK(tstreams != NULL);
  vt_catalog_entry tapp = {
      .id = "held-threaded",
      .ops = &vt_uds_ops,
      .config =
          {
              .width = 256,
              .height = 224,
              .helper_path = helper,
              .config_text = "inputs=1\n",
              .streams = tstreams,
          },
  };
  vt_session *tsess = vt_session_create(&tapp, 1);
  CHECK(tsess != NULL);
  vt_wake twake;
  CHECK(vt_wake_open(&twake));
  vt_session_use_app_thread(tsess, twake.write_fd);
  CHECK(vt_session_select(tsess, "held-threaded") == VT_SELECT_OK);
  vt_stream_catalog tcat = {0};
  vt_stream_sample_buf tbufs[VT_CATALOG_TRACKS] = {0};
  bool tchanged = false;
  size_t tscount = 0;
  uint64_t twait = vt_ipc_now() + UINT64_C(2000000000);
  while (vt_ipc_now() < twait) {
    uint64_t tn = 0;
    CHECK(vt_session_step(tsess, vt_ipc_now(), &tn) == 0);
    (void)vt_stream_source_take(tstreams, 1, 0, &tchanged, &tcat, tbufs,
                                &tscount);
    if (tcat.input_count > 0) {
      break;
    }
    struct timespec ts = {0, 2000000};
    nanosleep(&ts, NULL);
  }
  CHECK(tcat.input_count == 1);
  vt_session_sync_inputs(tsess, tcat.inputs, tcat.input_count, NULL, NULL);
  uint64_t tbind = tcat.inputs[0].binding;
  uint64_t tnow = UINT64_C(2000000000);
  vt_binding_grant tgrant = {0};
  CHECK(vt_session_claim_input(tsess, 303, tbind, tnow, &tgrant));
  CHECK(vt_session_input_data(tsess, 303, &tgrant, 1, (const uint8_t *)"UP", 2,
                              tnow + 10000000ULL));
  /* wait for worker callback to finish via synchronous message barrier */
  uint8_t treply[128];
  size_t trlen = sizeof(treply);
  CHECK(vt_session_message(tsess, (const uint8_t *)"input_state", 11, treply,
                           &trlen));
  treply[trlen] = '\0';
  CHECK(!strcmp((const char *)treply, "UP|1|0"));
  uint64_t tnext = 0;
  CHECK(vt_session_step(tsess, tnow + 20000000ULL, &tnext) == 0);

  /* send app-rejected update at +90ms; must NOT extend expiry beyond +130ms */
  CHECK(vt_session_input_data(tsess, 303, &tgrant, 2, (const uint8_t *)"REJECT",
                              6, tnow + 90000000ULL));
  trlen = sizeof(treply);
  CHECK(vt_session_message(tsess, (const uint8_t *)"input_state", 11, treply,
                           &trlen));
  expired_cb_count = 0;
  uint64_t tw = vt_session_expire_input_grants(tsess, tnow + 95000000ULL,
                                               on_test_input_expired, NULL);
  CHECK(expired_cb_count == 0 && tw == tnow + 130000000ULL);
  tw = vt_session_expire_input_grants(tsess, tnow + 130000000ULL,
                                      on_test_input_expired, NULL);
  CHECK(expired_cb_count == 1 && expired_cb_owner == 303 &&
        expired_cb_binding == tbind && tw == UINT64_MAX);

  vt_session_destroy(tsess);
  vt_wake_close(&twake);
  vt_stream_source_destroy(tstreams);
}

static void check_camera_h264_and_seat_drop(void) {
  int fd[2];
  CHECK(vt_socketpair_nonblock(fd));
  vt_ipc_queue q = {0};
  uint8_t nal[4] = {0, 0, 0, 1};

  /* 4096x2160 exceeds VT_VIDEO_MAX_PIXELS and must be rejected */
  vt_video bad_cam = {
      .width = 4096,
      .height = 2160,
      .format = VT_PIXFMT_H264,
      .encoded = nal,
      .encoded_size = sizeof(nal),
      .keyframe = true,
  };
  vt_ipc_tx tmp = {0};
  CHECK(!vt_ipc_encode_camera_h264(&tmp, 1, 10, 1, &bad_cam));
  free(tmp.bytes);

  /* queue seat 1 and seat 2 multi-media records, then drop seat 1 */
  vt_video good_cam = {
      .width = 3840,
      .height = 2160,
      .format = VT_PIXFMT_H264,
      .encoded = nal,
      .encoded_size = sizeof(nal),
      .keyframe = true,
  };
  int16_t pcm[2] = {12, -12};
  vt_audio mic = {.samples = pcm, .frame_count = 1};
  vt_ipc_tx *t1 = vt_ipc_enqueue_stream_ordered(&q, VT_IPC_HEADER + 33u);
  CHECK(t1 && vt_ipc_encode_camera_h264(t1, 1, 10, 1, &good_cam));
  vt_ipc_commit_stream_ordered(&q, t1->length);
  vt_ipc_tx *t2 = vt_ipc_enqueue_stream_ordered(&q, VT_IPC_HEADER + 36u);
  CHECK(t2 && vt_ipc_encode_mic_seat(t2, 1, 20, 2, &mic));
  vt_ipc_commit_stream_ordered(&q, t2->length);
  vt_ipc_tx *t3 = vt_ipc_enqueue_stream_ordered(&q, VT_IPC_HEADER + 36u);
  CHECK(t3 && vt_ipc_encode_mic_seat(t3, 1, 10, 1, &mic));
  vt_ipc_commit_stream_ordered(&q, t3->length);
  size_t expect_bytes = t2->length;

  vt_ipc_drop_stream_ordered_seat(&q, 1);
  CHECK(q.stream_ordered_count == 1 && q.stream_ordered_bytes == expect_bytes);
  CHECK(vt_ipc_flush(fd[0], &q) == 1);

  vt_ipc_rx rx = {0};
  CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_CAMERA, VT_IPC_MICROPHONE_SEAT) == 1);
  CHECK(rx.header.kind == VT_IPC_MICROPHONE_SEAT);
  uint32_t seat = 0;
  int16_t out_pcm[2] = {0};
  vt_audio out_mic = {0};
  CHECK(vt_ipc_decode_mic_seat(&rx, &seat, out_pcm, &out_mic) && seat == 2);
  vt_ipc_consume(&rx);
  CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_CAMERA, VT_IPC_MICROPHONE_SEAT) == 0);

  /* 12-byte VT_IPC_RESET_SEAT carrying revoked lease frames cleanly */
  uint8_t reset_payload[12];
  vt_put32(reset_payload, 1);
  vt_put64(reset_payload + 4, 10);
  CHECK(vt_ipc_send(fd[0], (vt_ipc_header){VT_IPC_RESET_SEAT, 12, 1, 42},
                    reset_payload, vt_ipc_deadline()) == 0);
  CHECK(vt_ipc_read(fd[1], &rx, VT_IPC_OPEN, VT_IPC_INPUT_RESET) == 1);
  CHECK(rx.header.kind == VT_IPC_RESET_SEAT && rx.header.length == 12 &&
        vt_get32(rx.payload) == 1 && vt_get64(rx.payload + 4) == 10);
  vt_ipc_rx_free(&rx);
  vt_ipc_queue_free(&q);
  close(fd[0]);
  close(fd[1]);
}

int main(int argc, char **argv) {
  if (argc == 1) {
    fake_peer(argv[0]);
    return 0;
  }
  check_audio_pair();
  check_helper_utils();
  check_framing();
  check_optional_media_manifests();
  check_codec();
  check_camera_h264_and_seat_drop();
  check_ordered_queue();
  check_ordered_fairness();
  check_audio_fifo_fairness();
  check_burst_replay(true);
  check_burst_replay(false);
  check_wake_and_descendant_cleanup();
  const char *layouts[] = {"layout=dual-pad\n", "layout=keyboard-pointer\n"};
  for (size_t index = 0; index < 2; index++) {
    check_replay((vt_config){.width = 256,
                             .height = 224,
                             .config_text = layouts[index],
                             .manual_clock = true});
    check_replay((vt_config){.width = 640,
                             .height = 360,
                             .config_text = layouts[index],
                             .manual_clock = true});
  }
  check_stalled_reader();
  check_helper_lifecycle();
  check_ape_launch();
  check_app_messages();
  check_declared_inputs();
  puts("UDS replay, inbound media, backpressure and helper recovery passed.");
  return 0;
}
