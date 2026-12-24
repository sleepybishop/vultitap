#include "apps/pattern/pattern.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

enum {
    TICKS_PER_SECOND = 60,
    AUDIO_RATE = 48000,
    SAMPLES_PER_TICK = AUDIO_RATE / TICKS_PER_SECOND,
    KEY_COUNT = UINT8_MAX + 1,
    GRID_COLUMNS = 16,
};

struct vt_app {
    vt_manifest manifest;
    vt_outputs outputs;
    uint16_t *pixels;
    uint64_t input_sequences[VT_MAX_ENDPOINTS];
    uint16_t pad_buttons[VT_MAX_ENDPOINTS];
    bool keys[KEY_COUNT];
    struct {
        uint32_t x;
        uint32_t y;
        uint16_t buttons;
        bool visible;
    } pointer;
    uint64_t tick;
    uint64_t next_wake_ns;
    bool started;
    uint64_t camera_lease;
    uint64_t microphone_lease;
    bool camera_ready;
    bool microphone_ready;
    uint16_t camera_pixel;
    int16_t microphone_samples[2];
};

static int pattern_open(const vt_config *config, const vt_outputs *outputs,
                        vt_app **result)
{
    *result = NULL;
    bool supported_size = (config->width == 256 && config->height == 224) ||
                          (config->width == 640 && config->height == 360);
    bool supported_layout = config->layout == VT_LAYOUT_DUAL_PAD ||
                            config->layout == VT_LAYOUT_KEYBOARD_POINTER;
    if (!supported_size || !supported_layout) {
        return -1;
    }

    vt_app *app = calloc(1, sizeof(*app));
    if (!app) {
        return -1;
    }
    app->pixels = malloc((size_t)config->width * config->height * sizeof(*app->pixels));
    if (!app->pixels) {
        free(app);
        return -1;
    }

    app->manifest = (vt_manifest){
        .width = config->width,
        .height = config->height,
        .ticks_per_second = TICKS_PER_SECOND,
        .audio_rate = AUDIO_RATE,
        .endpoint_count = 2,
        .camera = true,
        .microphone = true,
        .endpoints = {{1, 1, VT_DEVICE_GAMEPAD}, {2, 2, VT_DEVICE_GAMEPAD}},
    };
    if (config->layout == VT_LAYOUT_KEYBOARD_POINTER) {
        app->manifest.endpoints[0] = (vt_endpoint){1, 1, VT_DEVICE_KEYBOARD};
        app->manifest.endpoints[1] = (vt_endpoint){1, 2, VT_DEVICE_POINTER};
    }
    app->outputs = *outputs;
    *result = app;
    return 0;
}

static int pattern_describe(vt_app *app, vt_manifest *manifest)
{
    *manifest = app->manifest;
    return 0;
}

static uint32_t move_pointer(uint32_t position, int32_t delta, uint32_t limit)
{
    int64_t next = (int64_t)position + delta;
    if (next < 0) {
        return 0;
    }
    if (next >= limit) {
        return limit - 1;
    }
    return (uint32_t)next;
}

static bool pattern_input(vt_app *app, const vt_input *input)
{
    if (input->endpoint == 0 || input->endpoint > app->manifest.endpoint_count ||
        input->sequence == 0) {
        return false;
    }
    size_t index = input->endpoint - 1;
    const vt_endpoint *endpoint = &app->manifest.endpoints[index];
    if (input->seat != endpoint->seat || input->device != endpoint->device) {
        return false;
    }

    switch (input->device) {
    case VT_DEVICE_GAMEPAD:
        app->pad_buttons[index] = input->state.pad_buttons;
        break;
    case VT_DEVICE_KEYBOARD:
        app->keys[input->state.key.code] = input->state.key.pressed;
        break;
    case VT_DEVICE_POINTER:
        app->pointer.x = move_pointer(app->pointer.x, input->state.pointer.dx,
                                      app->manifest.width);
        app->pointer.y = move_pointer(app->pointer.y, input->state.pointer.dy,
                                      app->manifest.height);
        app->pointer.buttons = input->state.pointer.buttons;
        app->pointer.visible = true;
        break;
    }
    app->input_sequences[index] = input->sequence;
    return true;
}

static int pattern_reset_seat(vt_app *app, uint32_t seat)
{
    for (size_t index = 0; index < app->manifest.endpoint_count; index++) {
        const vt_endpoint *endpoint = &app->manifest.endpoints[index];
        if (endpoint->seat != seat) {
            continue;
        }
        app->input_sequences[index] = 0;
        switch (endpoint->device) {
        case VT_DEVICE_GAMEPAD:
            app->pad_buttons[index] = 0;
            break;
        case VT_DEVICE_KEYBOARD:
            memset(app->keys, 0, sizeof(app->keys));
            break;
        case VT_DEVICE_POINTER:
            memset(&app->pointer, 0, sizeof(app->pointer));
            break;
        }
    }
    return 0;
}

static int pattern_bind_media(vt_app *app, vt_media_endpoint endpoint, uint64_t lease)
{
    switch (endpoint) {
    case VT_MEDIA_CAMERA:
        app->camera_lease = lease;
        app->camera_ready = false;
        return 0;
    case VT_MEDIA_MICROPHONE:
        app->microphone_lease = lease;
        app->microphone_ready = false;
        return 0;
    }
    return -1;
}

static bool pattern_media(vt_app *app, uint64_t lease, const vt_media_input *media)
{
    if (lease == 0) {
        return false;
    }
    switch (media->endpoint) {
    case VT_MEDIA_CAMERA:
        if (lease != app->camera_lease) {
            return false;
        }
        app->camera_pixel = media->data.video.pixels[0];
        app->camera_ready = true;
        return true;
    case VT_MEDIA_MICROPHONE:
        if (lease != app->microphone_lease) {
            return false;
        }
        memcpy(app->microphone_samples, media->data.audio.samples,
               sizeof(app->microphone_samples));
        app->microphone_ready = true;
        return true;
    }
    return false;
}

static void paint_rect(vt_app *app, uint32_t x, uint32_t y, uint32_t width,
                       uint32_t height, uint16_t color)
{
    uint32_t pitch = app->manifest.width;
    for (uint32_t row = y; row < y + height && row < app->manifest.height; row++) {
        for (uint32_t col = x; col < x + width && col < pitch; col++) {
            app->pixels[(size_t)row * pitch + col] = color;
        }
    }
}

static void emit_video(vt_app *app, uint64_t pts_ns, bool flash)
{
    uint32_t width = app->manifest.width;
    uint32_t height = app->manifest.height;

    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            app->pixels[(size_t)y * width + x] =
                ((x + app->tick) / 16 + y / 16) % 2 ? 0x39e7 : 0x18c3;
        }
    }
    if (flash) {
        paint_rect(app, 0, 16, width, 16, 0xffff);
    }
    if (app->manifest.endpoints[0].device == VT_DEVICE_GAMEPAD) {
        uint32_t cell = width / 32;
        for (uint32_t pad = 0; pad < 2; pad++) {
            for (uint32_t bit = 0; bit < 16; bit++) {
                uint16_t color = (app->pad_buttons[pad] & (1u << bit)) ? 0x07e0 : 0;
                paint_rect(app, (pad * 16 + bit) * cell, 0, cell, 16, color);
            }
        }
    } else {
        for (uint32_t key = 0; key < KEY_COUNT; key++) {
            uint16_t color = app->keys[key] ? 0x07e0 : 0;
            paint_rect(app, key % GRID_COLUMNS * 4, 32 + key / GRID_COLUMNS * 4,
                       4, 4, color);
        }
        if (app->pointer.visible) {
            uint16_t color = app->pointer.buttons ? 0xf800 : 0xffe0;
            paint_rect(app, app->pointer.x, app->pointer.y, 5, 5, color);
        }
    }
    /* show the low 32 bits of the tick as a row of binary indicators */
    for (uint32_t bit = 0; bit < 32; bit++) {
        uint16_t color = (app->tick & (UINT64_C(1) << bit)) ? 0xffff : 0;
        paint_rect(app, bit * 4, height - 4, 4, 4, color);
    }

    if (app->camera_ready) {
        app->pixels[(size_t)width * height - 1] = app->camera_pixel;
        app->camera_ready = false;
    }
    vt_video frame = {
        .pixels = app->pixels,
        .width = width,
        .height = height,
        .pitch_bytes = width * sizeof(*app->pixels),
        .index = app->tick,
        .pts_ns = pts_ns,
        .echo_count = app->manifest.endpoint_count,
    };
    for (size_t index = 0; index < frame.echo_count; index++) {
        frame.echoes[index] = (vt_input_echo){app->manifest.endpoints[index].endpoint,
                                             app->input_sequences[index]};
    }
    app->outputs.video(app->outputs.context, app->outputs.generation, &frame);
}

static void emit_audio(vt_app *app, uint64_t pts_ns, bool flash)
{
    int16_t samples[SAMPLES_PER_TICK * 2] = {0};
    if (flash) {
        for (size_t frame = 0; frame < 48; frame++) {
            int16_t click = frame < 24 ? 10000 : -10000;
            samples[frame * 2] = click;
            samples[frame * 2 + 1] = click;
        }
    }

    if (app->microphone_ready) {
        memcpy(samples, app->microphone_samples, sizeof(app->microphone_samples));
        app->microphone_ready = false;
    }
    vt_audio block = {samples, SAMPLES_PER_TICK, app->tick * SAMPLES_PER_TICK, pts_ns};
    app->outputs.audio(app->outputs.context, app->outputs.generation, &block);
}

static int pattern_step(vt_app *app, uint64_t now_ns, uint64_t *next_wake_ns)
{
    if (!app->started) {
        app->next_wake_ns = now_ns;
        app->started = true;
    }

    if (now_ns >= app->next_wake_ns) {
        /* 60 Hz advances by 50 ms every three ticks without rounding drift */
        uint64_t interval_ns = 16666666 + (app->tick % 3 != 0);
        if (app->next_wake_ns > UINT64_MAX - interval_ns) {
            return -1;
        }
        bool flash = app->tick % TICKS_PER_SECOND == 0;
        if (app->outputs.video) {
            emit_video(app, app->next_wake_ns, flash);
        }
        if (app->outputs.audio) {
            emit_audio(app, app->next_wake_ns, flash);
        }
        app->tick++;
        app->next_wake_ns += interval_ns;
    }

    *next_wake_ns = app->next_wake_ns;
    return 0;
}

static void pattern_close(vt_app *app)
{
    free(app->pixels);
    free(app);
}

const vt_app_ops_v1 vt_pattern_ops = {
    .version = VT_APP_VERSION,
    .open = pattern_open,
    .describe = pattern_describe,
    .input = pattern_input,
    .reset_seat = pattern_reset_seat,
    .bind_media = pattern_bind_media,
    .media = pattern_media,
    .step = pattern_step,
    .close = pattern_close,
};
