#define _POSIX_C_SOURCE 200809L

#include "apps/app.h"

#include <dlfcn.h>
#include <libretro.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { SNES_FILE_LIMIT = 16 * 1024 * 1024 };

struct vt_app {
    void *library;
    void (*deinit)(void);
    void (*unload_game)(void);
    void (*run)(void);
    size_t (*serialize_size)(void);
    bool (*serialize)(void *, size_t);
    bool (*unserialize)(const void *, size_t);
    bool initialized, loaded, have_video, failed;
    void *rom;
    vt_outputs outputs;
    vt_manifest manifest;
    enum retro_pixel_format pixel_format;
    double frame_ns, next_ns;
    uint64_t origin_ns, frame, first_sample;
    size_t samples;
    uint16_t buttons[2];
    uint64_t sequence[2];
    uint16_t pixels[VT_VIDEO_PIXELS];
    int16_t pcm[VT_AUDIO_FRAMES * 2];
};

/* libretro callbacks have no context and the host runs one active app. */
static vt_app *active;

static bool environment(unsigned command, void *data)
{
    switch (command) {
    case RETRO_ENVIRONMENT_GET_CAN_DUPE:
        *(bool *)data = true;
        return true;
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
        enum retro_pixel_format format = *(enum retro_pixel_format *)data;
        if (format != RETRO_PIXEL_FORMAT_RGB565 && format != RETRO_PIXEL_FORMAT_0RGB1555 &&
            format != RETRO_PIXEL_FORMAT_XRGB8888) {
            return false;
        }
        active->pixel_format = format;
        return true;
    }
    default:
        return false;
    }
}

static void video(const void *data, unsigned width, unsigned height, size_t pitch)
{
    if (!data) {
        return; /* core repeats the previous frame */
    }
    vt_app *app = active;
    unsigned bytes = app->pixel_format == RETRO_PIXEL_FORMAT_XRGB8888 ? 4 : 2;
    if (!width || !height || width > 1024 || height > 1024 || pitch < width * bytes) {
        app->failed = true;
        return;
    }
    unsigned out_width = app->manifest.width, out_height = app->manifest.height;
    if (!out_width || !out_height) {
        return;
    }
    if (width == out_width && height == out_height && app->pixel_format == RETRO_PIXEL_FORMAT_RGB565) {
        for (unsigned y = 0; y < height; y++) {
            memcpy(app->pixels + y * width, (const uint8_t *)data + y * pitch,
                   width * sizeof(*app->pixels));
        }
        app->have_video = true;
        return;
    }
    for (unsigned y = 0; y < out_height; y++) {
        const uint8_t *row = (const uint8_t *)data + (y * height / out_height) * pitch;
        for (unsigned x = 0; x < out_width; x++) {
            const uint8_t *pixel = row + (x * width / out_width) * bytes;
            uint16_t rgb;
            if (bytes == 4) {
                uint32_t xrgb;
                memcpy(&xrgb, pixel, sizeof(xrgb));
                rgb = (uint16_t)(((xrgb >> 8) & 0xf800) | ((xrgb >> 5) & 0x07e0) |
                                 ((xrgb >> 3) & 0x001f));
            } else {
                memcpy(&rgb, pixel, sizeof(rgb));
                if (app->pixel_format == RETRO_PIXEL_FORMAT_0RGB1555) {
                    rgb = (uint16_t)(((rgb & 0x7fe0) << 1) | ((rgb >> 4) & 0x20) | (rgb & 0x1f));
                }
            }
            app->pixels[y * out_width + x] = rgb;
        }
    }
    app->have_video = true;
}

static size_t audio_batch(const int16_t *data, size_t frames)
{
    if (frames > VT_AUDIO_FRAMES - active->samples) {
        active->failed = true;
        return 0;
    }
    memcpy(active->pcm + active->samples * 2, data, frames * 2 * sizeof(*data));
    active->samples += frames;
    return frames;
}

static void audio_sample(int16_t left, int16_t right)
{
    int16_t samples[] = {left, right};
    audio_batch(samples, 1);
}

static void input_poll(void) {}

static int16_t input_state(unsigned port, unsigned device, unsigned index, unsigned id)
{
    static const unsigned ids[] = {
        RETRO_DEVICE_ID_JOYPAD_B, RETRO_DEVICE_ID_JOYPAD_A, RETRO_DEVICE_ID_JOYPAD_R,
        RETRO_DEVICE_ID_JOYPAD_Y, RETRO_DEVICE_ID_JOYPAD_X, RETRO_DEVICE_ID_JOYPAD_L,
        RETRO_DEVICE_ID_JOYPAD_UP, RETRO_DEVICE_ID_JOYPAD_DOWN, RETRO_DEVICE_ID_JOYPAD_LEFT,
        RETRO_DEVICE_ID_JOYPAD_RIGHT, RETRO_DEVICE_ID_JOYPAD_START, RETRO_DEVICE_ID_JOYPAD_SELECT,
    };
    if (port < 2 && device == RETRO_DEVICE_JOYPAD && !index) {
        for (size_t i = 0; i < sizeof(ids) / sizeof(*ids); i++) {
            if (id == ids[i]) {
                return (int16_t)((active->buttons[port] >> i) & 1);
            }
        }
    }
    return 0;
}

static void close_snes(vt_app *app)
{
    if (app->loaded) {
        app->unload_game();
    }
    if (app->initialized) {
        app->deinit();
    }
    if (app->library) {
        dlclose(app->library);
    }
    active = NULL;
    free(app->rom);
    free(app);
}

static void *read_file(const char *path, size_t max_size, size_t *length)
{
    FILE *file = fopen(path, "rb");
    if (!file) {
        return NULL;
    }
    void *bytes = NULL;
    long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    if (size > 0 && (size_t)size <= max_size && fseek(file, 0, SEEK_SET) == 0) {
        bytes = malloc((size_t)size);
        if (bytes && fread(bytes, 1, (size_t)size, file) != (size_t)size) {
            free(bytes);
            bytes = NULL;
        }
    }
    fclose(file);
    if (bytes) {
        *length = (size_t)size;
    }
    return bytes;
}

static void *serialize_state(vt_app *app, size_t *length)
{
    if (!app->serialize_size || !app->serialize) {
        return NULL;
    }
    size_t size = app->serialize_size();
    if (!size || size > SNES_FILE_LIMIT) {
        return NULL;
    }
    void *state = malloc(size);
    if (!state || !app->serialize(state, size)) {
        free(state);
        return NULL;
    }
    *length = size;
    return state;
}

static bool write_state(const char *path, const void *state, size_t size)
{
    static const char suffix[] = ".tmp.XXXXXX";
    size_t length = strlen(path);
    char *temp = malloc(length + sizeof(suffix));
    if (!temp) {
        return false;
    }
    memcpy(temp, path, length);
    memcpy(temp + length, suffix, sizeof(suffix));
    int fd = mkstemp(temp);
    if (fd < 0) {
        free(temp);
        return false;
    }
    FILE *file = fdopen(fd, "wb");
    bool saved = false;
    if (file) {
        saved = fwrite(state, 1, size, file) == size && fflush(file) == 0 && fsync(fd) == 0;
        saved = fclose(file) == 0 && saved;
        saved = saved && rename(temp, path) == 0;
    } else {
        close(fd);
    }
    if (!saved) {
        unlink(temp);
    }
    free(temp);
    return saved;
}

static bool save_state(vt_app *app, const char *path)
{
    if (app->failed || !path || !*path) {
        return false;
    }
    size_t size;
    void *state = serialize_state(app, &size);
    bool saved = state && write_state(path, state, size);
    free(state);
    return saved;
}

static bool load_state(vt_app *app, const char *path)
{
    if (app->failed || !app->unserialize || !path || !*path) {
        return false;
    }
    size_t size, prior_size;
    void *state = read_file(path, SNES_FILE_LIMIT, &size);
    void *prior = state ? serialize_state(app, &prior_size) : NULL;
    bool attempted = prior && size <= prior_size;
    bool loaded = attempted && app->unserialize(state, size);
    if (loaded) {
        app->have_video = false;
        app->samples = 0;
    } else if (attempted && !app->unserialize(prior, prior_size)) {
        app->failed = true;
    }
    free(prior);
    free(state);
    return loaded;
}

static bool load_rom(vt_app *app, struct retro_game_info *game)
{
    app->rom = read_file(game->path, SNES_FILE_LIMIT, &game->size);
    game->data = app->rom;
    return game->data != NULL;
}

static int open_snes(const vt_config *config, const vt_outputs *outputs, vt_app **result)
{
    *result = NULL;
    if (!config->core_path || !*config->core_path || !config->rom_path || !*config->rom_path) {
        return -1;
    }
    vt_app *app = calloc(1, sizeof(*app));
    if (!app || active) {
        free(app);
        return -1;
    }
    active = app;
    app->outputs = *outputs;
    app->library = dlopen(config->core_path, RTLD_NOW | RTLD_LOCAL);
    if (!app->library) {
        fprintf(stderr, "SNES core load failed: %s\n", dlerror());
        goto fail;
    }
    unsigned (*api_version)(void);
    void (*init)(void);
    void (*set_environment)(retro_environment_t);
    void (*set_video_refresh)(retro_video_refresh_t);
    void (*set_audio_sample)(retro_audio_sample_t);
    void (*set_audio_sample_batch)(retro_audio_sample_batch_t);
    void (*set_input_poll)(retro_input_poll_t);
    void (*set_input_state)(retro_input_state_t);
    void (*set_controller_port_device)(unsigned, unsigned);
    void (*get_system_info)(struct retro_system_info *);
    void (*get_system_av_info)(struct retro_system_av_info *);
    bool (*load_game)(const struct retro_game_info *);
#define FIND(symbol, function) do {                                     \
    void *entry = dlsym(app->library, "retro_" #symbol);                  \
    _Static_assert(sizeof(function) == sizeof(entry), "dlsym size");     \
    memcpy(&function, &entry, sizeof(function));                         \
} while (0)
#define LOAD(symbol, function) do {                                     \
    FIND(symbol, function);                                             \
    if (!(function)) {                                                  \
        fprintf(stderr, "SNES core lacks retro_%s\n", #symbol);          \
        goto fail;                                                     \
    }                                                                  \
} while (0)
    LOAD(api_version, api_version);
    LOAD(init, init);
    LOAD(deinit, app->deinit);
    LOAD(run, app->run);
    LOAD(unload_game, app->unload_game);
    LOAD(set_environment, set_environment);
    LOAD(set_video_refresh, set_video_refresh);
    LOAD(set_audio_sample, set_audio_sample);
    LOAD(set_audio_sample_batch, set_audio_sample_batch);
    LOAD(set_input_poll, set_input_poll);
    LOAD(set_input_state, set_input_state);
    LOAD(set_controller_port_device, set_controller_port_device);
    LOAD(get_system_info, get_system_info);
    LOAD(get_system_av_info, get_system_av_info);
    LOAD(load_game, load_game);
    FIND(serialize_size, app->serialize_size);
    FIND(serialize, app->serialize);
    FIND(unserialize, app->unserialize);
#undef LOAD
#undef FIND
    if (api_version() != RETRO_API_VERSION) {
        goto fail;
    }
    set_environment(environment);
    set_video_refresh(video);
    set_audio_sample(audio_sample);
    set_audio_sample_batch(audio_batch);
    set_input_poll(input_poll);
    set_input_state(input_state);
    init();
    app->initialized = true;
    struct retro_system_info info = {0};
    struct retro_game_info game = {.path = config->rom_path};
    get_system_info(&info);
    if ((!info.need_fullpath && !load_rom(app, &game)) || !load_game(&game)) {
        fprintf(stderr, "SNES cartridge load failed: %s\n", game.path);
        goto fail;
    }
    app->loaded = true;
    struct retro_system_av_info av = {0};
    get_system_av_info(&av);
    if (!(av.timing.fps >= 30 && av.timing.fps <= 120 &&
          av.timing.sample_rate >= 8000 && av.timing.sample_rate <= 48000) ||
        !av.geometry.base_width || !av.geometry.base_height ||
        av.geometry.base_width > VT_VIDEO_PIXELS / av.geometry.base_height) {
        fputs("Unsupported SNES core media format.\n", stderr);
        goto fail;
    }
    app->manifest = (vt_manifest){
        .width = av.geometry.base_width, .height = av.geometry.base_height,
        .ticks_per_second = (uint32_t)(av.timing.fps + 0.5),
        .audio_rate = (uint32_t)(av.timing.sample_rate + 0.5),
        .endpoint_count = 2,
        .endpoints = {{1, 1, VT_DEVICE_GAMEPAD}, {2, 2, VT_DEVICE_GAMEPAD}},
    };
    app->frame_ns = 1000000000.0 / av.timing.fps;
    set_controller_port_device(0, RETRO_DEVICE_JOYPAD);
    set_controller_port_device(1, RETRO_DEVICE_JOYPAD);
    if (config->state_path && *config->state_path) {
        size_t length;
        void *state = read_file(config->state_path, SNES_FILE_LIMIT, &length);
        bool restored = state && app->unserialize && app->unserialize(state, length);
        free(state);
        if (!restored) {
            fprintf(stderr, "SNES save state could not be restored: %s\n", config->state_path);
            goto fail;
        }
        puts("Restored SNES save state");
    }
    *result = app;
    return 0;

fail:
    close_snes(app);
    return -1;
}

static int describe(vt_app *app, vt_manifest *manifest)
{
    *manifest = app->manifest;
    return 0;
}

static bool input(vt_app *app, const vt_input *event)
{
    if (event->device != VT_DEVICE_GAMEPAD || event->seat < 1 || event->seat > 2) {
        return false;
    }
    app->buttons[event->seat - 1] = event->state.pad_buttons;
    app->sequence[event->seat - 1] = event->sequence;
    return true;
}

static int reset_seat(vt_app *app, uint32_t seat)
{
    if (seat < 1 || seat > 2) {
        return -1;
    }
    app->buttons[seat - 1] = 0;
    app->sequence[seat - 1] = 0;
    return 0;
}

static int step(vt_app *app, uint64_t now, uint64_t *wake)
{
    if (app->failed) {
        return -1;
    }
    if (!app->frame) {
        app->origin_ns = now;
    }
    uint64_t elapsed = now - app->origin_ns;
    if (elapsed < (uint64_t)app->next_ns) {
        *wake = app->origin_ns + (uint64_t)app->next_ns;
        return 0;
    }
    if ((double)elapsed > app->next_ns + app->frame_ns) {
        app->next_ns = (double)elapsed;
    }
    app->samples = 0;
    app->run();
    if (app->failed) {
        return -1;
    }
    if (app->have_video && app->outputs.video) {
        vt_video frame = {
            .pixels = app->pixels, .width = app->manifest.width, .height = app->manifest.height,
            .pitch_bytes = app->manifest.width * sizeof(*app->pixels),
            .index = app->frame, .pts_ns = (uint64_t)app->next_ns,
            .echo_count = 2, .echoes = {{1, app->sequence[0]}, {2, app->sequence[1]}},
        };
        app->outputs.video(app->outputs.context, app->outputs.generation, &frame);
    }
    if (app->samples && app->outputs.audio) {
        vt_audio audio = {.samples = app->pcm, .frame_count = app->samples,
                          .first_sample = app->first_sample, .pts_ns = (uint64_t)app->next_ns};
        app->outputs.audio(app->outputs.context, app->outputs.generation, &audio);
        app->first_sample += app->samples;
    }
    app->frame++;
    app->next_ns += app->frame_ns;
    *wake = app->origin_ns + (uint64_t)app->next_ns;
    return 0;
}

const vt_app_ops_v1 vt_snes_ops = {
    .version = VT_APP_VERSION, .open = open_snes, .describe = describe, .input = input,
    .reset_seat = reset_seat, .step = step, .close = close_snes,
    .save_state = save_state, .load_state = load_state,
};
