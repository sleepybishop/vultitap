#define _POSIX_C_SOURCE 200809L

#include "dual_screen_fixture.h"
#include "fabric/stream_source.h"
#include "ipc/wire.h"

#include <stdlib.h>
#include <string.h>
#include <zstd.h>

enum {
  DF_W = 256,
  DF_H = 192,
  DF_BYTES = DF_W * DF_H * 2,
  DF_FPS = 30,
  DF_AUDIO_RATE = 32000,
  DF_AUDIO_BLOCK = DF_AUDIO_RATE / DF_FPS,
};

struct vt_app {
  vt_stream_source *streams;
  const vt_dual_fixture_config *config;
  vt_outputs outputs;
  uint64_t generation, tick, next_wake_ns, first_sample;
  uint16_t buttons;
  int16_t touch_x, touch_y;
  bool touch_pressed;
  uint64_t mic_lease;
  uint16_t mic_peak;
  uint64_t mic_blocks;
  uint8_t top[DF_BYTES];
  uint8_t bottom[DF_BYTES];
  uint8_t compressed[ZSTD_COMPRESSBOUND(DF_BYTES)];
  int16_t pcm[DF_AUDIO_BLOCK * 2];
};

static int df_open(const vt_config *config, const vt_outputs *outputs,
                   vt_app **result) {
  *result = NULL;
  if (!config || !config->streams || !outputs) {
    return -1;
  }
  vt_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  app->streams = config->streams;
  app->config = config->options;
  app->outputs = *outputs;
  app->generation = outputs->generation;

  vt_stream_offer offers[4] = {
      {.name = "screen/top/zstd",
       .stream = "screen/top",
       .label = "Top display",
       .purpose = "display",
       .schema = "video-v1",
       .codec = "zstd",
       .type = QLINQ_CONTENT_VIDEO,
       .delivery = QLINQ_DELIVERY_FIXEDRATE,
       .width = DF_W,
       .height = DF_H},
      {.name = "screen/top/raw",
       .stream = "screen/top",
       .label = "Top display",
       .purpose = "display",
       .schema = "video-v1",
       .codec = "rgb565",
       .type = QLINQ_CONTENT_VIDEO,
       .delivery = QLINQ_DELIVERY_FIXEDRATE,
       .width = DF_W,
       .height = DF_H},
      {.name = "screen/bottom/zstd",
       .stream = "screen/bottom",
       .label = "Bottom display",
       .purpose = "display",
       .schema = "video-v1",
       .codec = "zstd",
       .type = QLINQ_CONTENT_VIDEO,
       .delivery = QLINQ_DELIVERY_FIXEDRATE,
       .width = DF_W,
       .height = DF_H},
      {.name = "screen/bottom/raw",
       .stream = "screen/bottom",
       .label = "Bottom display",
       .purpose = "display",
       .schema = "video-v1",
       .codec = "rgb565",
       .type = QLINQ_CONTENT_VIDEO,
       .delivery = QLINQ_DELIVERY_FIXEDRATE,
       .width = DF_W,
       .height = DF_H},
  };
  if (!vt_stream_source_declare(app->streams, app->generation, offers, 4)) {
    free(app);
    return -1;
  }
  *result = app;
  return 0;
}

static int df_describe(vt_app *app, vt_manifest *manifest) {
  (void)app;
  *manifest = (vt_manifest){
      .ticks_per_second = DF_FPS,
      .audio_rate = DF_AUDIO_RATE,
      .endpoint_count = 2,
      .endpoints =
          {
              {.seat = 1, .endpoint = 1, .device = VT_DEVICE_GAMEPAD},
              {.seat = 1, .endpoint = 2, .device = VT_DEVICE_TOUCH},
          },
      .microphone = true,
      .native_video_fps = DF_FPS,
      .profile = "dual-screen-v1",
  };
  return 0;
}

static bool df_input(vt_app *app, const vt_input *input) {
  if (input->device == VT_DEVICE_GAMEPAD) {
    app->buttons = input->state.pad_buttons;
    return true;
  }
  if (input->device == VT_DEVICE_TOUCH) {
    app->touch_x = input->state.touch.x;
    app->touch_y = input->state.touch.y;
    app->touch_pressed = input->state.touch.pressed;
    return true;
  }
  return false;
}

static int df_reset_seat(vt_app *app, uint32_t seat) {
  if (seat == 1) {
    app->buttons = 0;
    app->touch_pressed = false;
    app->touch_x = 0;
    app->touch_y = 0;
  }
  return 0;
}

static int df_bind_media(vt_app *app, vt_media_endpoint ep, uint64_t lease) {
  if (ep != VT_MEDIA_MICROPHONE) {
    return -1;
  }
  app->mic_lease = lease;
  if (!lease) {
    app->mic_peak = 0;
  }
  return 0;
}

static bool df_media(vt_app *app, uint64_t lease, const vt_media_input *input) {
  if (!input || input->endpoint != VT_MEDIA_MICROPHONE || !lease ||
      lease != app->mic_lease) {
    return false;
  }
  uint16_t peak = 0;
  for (size_t i = 0; i < input->data.audio.frame_count * 2; i++) {
    int32_t s = input->data.audio.samples[i];
    uint16_t a = (uint16_t)(s < 0 ? -s : s);
    if (a > peak) {
      peak = a;
    }
  }
  app->mic_peak = peak;
  app->mic_blocks++;
  return true;
}

static int df_step(vt_app *app, uint64_t now_ns, uint64_t *next_wake_ns) {
  const uint64_t interval = UINT64_C(1000000000) / DF_FPS;
  if (!app->next_wake_ns || now_ns - app->next_wake_ns >= interval) {
    app->next_wake_ns = now_ns;
  }
  if (now_ns >= app->next_wake_ns) {
    app->next_wake_ns += interval;
    app->tick++;
    memset(app->top, 0x22, sizeof(app->top));
    memset(app->bottom, 0x44, sizeof(app->bottom));
    vt_put16(app->top, app->buttons);
    vt_put16(app->top + 2, app->mic_peak);
    vt_put16(app->top + 4, (uint16_t)(app->mic_blocks & 0xffff));

    int px = (int)(((int32_t)app->touch_x + 32768) * (DF_W - 1) / 65535);
    int py = (int)(((int32_t)app->touch_y + 32768) * (DF_H - 1) / 65535);
    vt_put16(app->bottom, app->touch_pressed ? 0xffff : 0);
    vt_put16(app->bottom + 2, (uint16_t)px);
    vt_put16(app->bottom + 4, (uint16_t)py);

    size_t tz = ZSTD_compress(app->compressed, sizeof(app->compressed),
                              app->top, sizeof(app->top), 1);
    if (!ZSTD_isError(tz)) {
      vt_stream_source_post(app->streams, app->generation, 0, app->tick, now_ns,
                            true, app->compressed, tz);
    }
    vt_stream_source_post(app->streams, app->generation, 1, app->tick, now_ns,
                          true, app->top, sizeof(app->top));
    if (!app->config || !atomic_load(&app->config->pause_bottom)) {
      size_t bz = ZSTD_compress(app->compressed, sizeof(app->compressed),
                                app->bottom, sizeof(app->bottom), 1);
      if (!ZSTD_isError(bz)) {
        vt_stream_source_post(app->streams, app->generation, 2, app->tick,
                              now_ns, true, app->compressed, bz);
      }
      vt_stream_source_post(app->streams, app->generation, 3, app->tick, now_ns,
                            true, app->bottom, sizeof(app->bottom));
    }
    if (app->outputs.audio) {
      vt_audio block = {app->pcm, DF_AUDIO_BLOCK, app->first_sample, now_ns};
      app->first_sample += DF_AUDIO_BLOCK;
      app->outputs.audio(app->outputs.context, app->generation, &block);
    }
  }
  *next_wake_ns = app->next_wake_ns;
  return 0;
}

static void df_close(vt_app *app) { free(app); }

const vt_app_ops_v1 vt_dual_fixture_ops = {
    .version = VT_APP_VERSION,
    .open = df_open,
    .describe = df_describe,
    .input = df_input,
    .reset_seat = df_reset_seat,
    .bind_media = df_bind_media,
    .media = df_media,
    .step = df_step,
    .close = df_close,
};
