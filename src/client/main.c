#define _GNU_SOURCE

#include "fabric/invite.h"
#include "fabric/frame_worker.h"
#include "fabric/qlinq_session.h"
#include "client/pad_latch.h"
#include "ipc/codec.h"
#include "media/codecs.h"

#include <SDL3/SDL.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

enum { INPUT_QUEUE = 64, AUDIO_QUEUE_MS = 100, PREDICTIVE_QUEUE = 8 };

static const struct {
    SDL_GamepadButton button;
    SDL_Scancode key;
} pad_bindings[] = {
    {SDL_GAMEPAD_BUTTON_SOUTH, SDL_SCANCODE_Z},
    {SDL_GAMEPAD_BUTTON_EAST, SDL_SCANCODE_X},
    {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_SCANCODE_C},
    {SDL_GAMEPAD_BUTTON_WEST, SDL_SCANCODE_A},
    {SDL_GAMEPAD_BUTTON_NORTH, SDL_SCANCODE_S},
    {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDL_SCANCODE_D},
    {SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_SCANCODE_UP},
    {SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_SCANCODE_DOWN},
    {SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_SCANCODE_LEFT},
    {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_SCANCODE_RIGHT},
    {SDL_GAMEPAD_BUTTON_START, SDL_SCANCODE_RETURN},
    {SDL_GAMEPAD_BUTTON_BACK, SDL_SCANCODE_RSHIFT},
};

enum { PAD_BUTTONS = sizeof(pad_bindings) / sizeof(*pad_bindings) };

typedef struct {
    vt_net_state state;
    vt_video_codec codec_mode;
    uint64_t epoch, sequence, arrival_ns;
    size_t length;
    uint8_t bytes[VT_IPC_HEADER + VT_NET_VIDEO_PAYLOAD_MAX];
} video_record;

typedef struct {
    vt_net_state state;
    vt_video_codec codec_mode;
    uint64_t epoch, sequence, arrival_ns;
    size_t length;
    uint8_t *bytes;
} queued_predictive;

typedef struct {
    uint64_t frame, sequence, arrival_ns, decode_start_ns, decode_end_ns;
    size_t payload_bytes;
    vt_video_codec codec_mode;
    bool keyframe;
} video_timing;

typedef struct {
    uint64_t epoch;
    video_timing timing;
    bool waiting_for_keyframe;
    vt_video frame;
    uint16_t pixels[VT_VIDEO_PIXELS];
} decoded_video;

typedef struct {
    SDL_Window *window;
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    SDL_AudioStream *audio;
    SDL_Gamepad *pad;
    qlinq_context_t *context;
    qlinq_endpoint_t *endpoint;
    qlinq_stream_t *requests, *pad_stream, *events_stream;
    qlinq_stream_t *video_stream, *audio_stream;
    vt_net_state state;
    vt_net_catalog catalog;
    size_t catalog_cursor;
    char target_app[VT_INVITE_APP_SIZE];
    vt_grant grant;
    vt_net_request pending;
    uint64_t id, request_id, send_id, sequence;
    uint64_t retry_at, claim_at, connect_deadline, frame_deadline, pad_at;
    uint64_t video_index, video_epoch, video_record_sequence, frames, blocks;
    uint64_t last_received_sequence, video_missing, video_received;
    uint64_t next_audio_sample, audio_missing_samples, audio_clears;
    bool have_audio_sample;
    FILE *trace;
    video_timing presentation;
    uint64_t echo[VT_MAX_ENDPOINTS];
    struct { uint64_t sequence, queued_ns; bool changed; } samples[INPUT_QUEUE];
    double latency_ms;
    bool have_latency, have_video, new_frame, have_state, dirty, ready, focused, release;
    bool invited, joined, show_catalog, catalog_announced;
    uint32_t seat;
    bool observe, follow, mute, compact_video, pixel_art;
    vt_video_codec codec_mode;
    uint64_t last_key_request, predictive_epoch, predictive_last_decoded;
    vt_predictive *predictive_decoder;
    vt_opus *opus_decoder;
    const char *sample_file;
    uint64_t sample_interval, next_sample, played_generation;
    vt_input inputs[INPUT_QUEUE];
    size_t head, count;
    uint64_t desktop_at;
    vt_pad_latch pad_latch;
    uint8_t keys[VT_NET_KEY_BYTES];
    uint16_t pad_mask, pointer_buttons;
    vt_frame_worker *decoder;
    queued_predictive predictive_queue[PREDICTIVE_QUEUE];
    size_t predictive_head, predictive_count;
    uint8_t video_scratch[VT_NET_VIDEO_PAYLOAD_MAX];
    int16_t pcm[VT_AUDIO_FRAMES * 2];
} client;

static volatile sig_atomic_t stop_requested;

static void stop_client(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static bool uses_predictive(const client *viewer)
{
    const vt_manifest *manifest = &viewer->state.manifest;
    return vt_predictive_dimensions_supported(viewer->codec_mode, manifest->width, manifest->height);
}

static const qlinq_stream_config_t *video_stream_config(const client *viewer)
{
    if (uses_predictive(viewer)) {
        return viewer->codec_mode == VT_VIDEO_ZMBV ? &vt_net_zmbv_stream : &vt_net_h264_stream;
    }
    return viewer->compact_video ? &vt_net_compact_video_stream : &vt_net_video_stream;
}

static bool uses_opus(const client *viewer)
{
    unsigned rate = viewer->state.manifest.audio_rate;
    return viewer->codec_mode != VT_VIDEO_RAW && rate >= 8000 && rate <= 192000;
}

static bool wants_app(const client *viewer)
{
    return viewer->state.app_id[0] && !viewer->show_catalog &&
           (!viewer->target_app[0] || !strcmp(viewer->target_app, viewer->state.app_id));
}

static void json_string(const char *value)
{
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

static bool save_sample(const char *path, const vt_video *frame)
{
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

static void observe_state(const vt_net_state *state)
{
    printf("{\"v\":1,\"event\":\"state\",\"generation\":%" PRIu64
           ",\"revision\":%" PRIu64 ",\"occupied\":%u,\"width\":%u,\"height\":%u,\"app\":",
           state->generation, state->revision, state->occupied_endpoints,
           state->manifest.width, state->manifest.height);
    json_string(state->app_id);
    puts("}");
}

static bool observe_frame(client *viewer, const vt_video *frame, uint64_t sequence)
{
    if (viewer->have_video && sequence > viewer->video_record_sequence + 1) {
        printf("{\"v\":1,\"event\":\"gap\",\"generation\":%" PRIu64
               ",\"after\":%" PRIu64 ",\"before\":%" PRIu64 "}\n",
               viewer->state.generation, viewer->video_index, frame->index);
    }
    viewer->video_index = frame->index;
    viewer->video_record_sequence = sequence;
    viewer->have_video = true;
    viewer->frames++;
    if (frame->pts_ns < viewer->next_sample) {
        return true;
    }
    viewer->next_sample = frame->pts_ns + viewer->sample_interval;
    if (viewer->sample_file && !save_sample(viewer->sample_file, frame)) {
        perror("Write observer image");
        return false;
    }
    printf("{\"v\":1,\"event\":\"frame\",\"generation\":%" PRIu64
           ",\"frame\":%" PRIu64 ",\"pts_us\":%" PRIu64,
           viewer->state.generation, frame->index, frame->pts_ns / 1000);
    printf(",\"stream\":\"%s\",\"app\":",
           video_stream_config(viewer)->name);
    json_string(viewer->state.app_id);
    if (viewer->sample_file) {
        printf(",\"image\":");
        json_string(viewer->sample_file);
    }
    puts("}");
    return true;
}

static bool subscribe_video(client *viewer)
{
    viewer->video_stream = qlinq_subscribe(viewer->endpoint, video_stream_config(viewer));
    return viewer->video_stream != NULL;
}

static bool apply_texture_scale(client *viewer)
{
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
        printf("SDL PixelArt scaling enabled (%s)\n", SDL_GetRendererName(viewer->renderer));
        fflush(stdout);
    }
    return true;
}

static void clear_predictive_queue(client *viewer)
{
    for (size_t i = 0; i < viewer->predictive_count; i++) {
        size_t slot = (viewer->predictive_head + i) % PREDICTIVE_QUEUE;
        free(viewer->predictive_queue[slot].bytes);
        viewer->predictive_queue[slot].bytes = NULL;
    }
    viewer->predictive_head = viewer->predictive_count = 0;
}

static bool refresh_playback(client *viewer)
{
    viewer->have_latency = viewer->have_video = viewer->new_frame = false;
    viewer->video_epoch++;
    clear_predictive_queue(viewer);
    viewer->last_received_sequence = 0;
    viewer->have_audio_sample = false;
    viewer->last_key_request = 0;
    vt_opus_close(&viewer->opus_decoder);
    if (viewer->observe) {
        viewer->next_sample = 0;
        return viewer->video_stream || subscribe_video(viewer);
    }
    memset(viewer->echo, 0, sizeof(viewer->echo));
    if (viewer->texture) {
        SDL_DestroyTexture(viewer->texture);
        viewer->texture = NULL;
    }
    if (viewer->audio) {
        SDL_DestroyAudioStream(viewer->audio);
        viewer->audio = NULL;
    }
    viewer->dirty = true;
    if (!wants_app(viewer)) {
        if (viewer->video_stream) {
            qlinq_stream_close(viewer->video_stream);
            viewer->video_stream = NULL;
        }
        if (viewer->audio_stream) {
            qlinq_stream_close(viewer->audio_stream);
            viewer->audio_stream = NULL;
        }
        return SDL_SetRenderLogicalPresentation(viewer->renderer, 768, 672,
                                                SDL_LOGICAL_PRESENTATION_LETTERBOX);
    }
    if (!viewer->video_stream && !subscribe_video(viewer)) {
        return false;
    }
    if (!viewer->mute && !viewer->audio_stream) {
        const qlinq_stream_config_t *config = uses_opus(viewer) ? &vt_net_opus_stream : &vt_net_audio_stream;
        viewer->audio_stream = qlinq_subscribe(viewer->endpoint, config);
        if (!viewer->audio_stream) {
            return false;
        }
    }
    const vt_manifest *manifest = &viewer->state.manifest;
    if (!SDL_SetRenderLogicalPresentation(viewer->renderer, (int)manifest->width,
            (int)manifest->height, SDL_LOGICAL_PRESENTATION_LETTERBOX)) {
        return false;
    }
    viewer->texture = SDL_CreateTexture(viewer->renderer, SDL_PIXELFORMAT_RGB565,
                        SDL_TEXTUREACCESS_STREAMING, (int)manifest->width, (int)manifest->height);
    return viewer->texture && apply_texture_scale(viewer);
}

static const vt_endpoint *input_endpoint(const client *viewer, vt_device_type device)
{
    for (size_t i = 0; i < viewer->state.manifest.endpoint_count; i++) {
        const vt_endpoint *endpoint = &viewer->state.manifest.endpoints[i];
        if (endpoint->seat == viewer->seat && endpoint->device == device) {
            return endpoint;
        }
    }
    return NULL;
}

static void queue_input(client *viewer, vt_input input)
{
    const vt_endpoint *endpoint = input_endpoint(viewer, input.device);
    if (!endpoint || !viewer->grant.lease || !viewer->focused || viewer->release) {
        return;
    }
    if (input.device == VT_DEVICE_POINTER && viewer->count) {
        size_t last = (viewer->head + viewer->count - 1) % INPUT_QUEUE;
        vt_input *tail = &viewer->inputs[last];
        if (tail->device == VT_DEVICE_POINTER && tail->state.pointer.buttons == input.state.pointer.buttons) {
            int64_t dx = (int64_t)tail->state.pointer.dx + input.state.pointer.dx;
            int64_t dy = (int64_t)tail->state.pointer.dy + input.state.pointer.dy;
            tail->state.pointer.dx = (int32_t)SDL_clamp(dx, INT32_MIN, INT32_MAX);
            tail->state.pointer.dy = (int32_t)SDL_clamp(dy, INT32_MIN, INT32_MAX);
            return;
        }
    }
    if (viewer->count == INPUT_QUEUE) {
        /* recover to neutral rather than losing a key-up or button-up event */
        viewer->count = 0;
        viewer->release = true;
        return;
    }
    input.endpoint = endpoint->endpoint;
    input.seat = endpoint->seat;
    input.sequence = ++viewer->sequence;
    size_t slot = (viewer->head + viewer->count++) % INPUT_QUEUE;
    viewer->inputs[slot] = input;
    slot = input.sequence % INPUT_QUEUE;
    viewer->samples[slot].sequence = input.sequence;
    viewer->samples[slot].queued_ns = vt_ipc_now();
    viewer->samples[slot].changed = true;
}

static uint16_t gamepad_mask(const client *viewer, uint64_t now)
{
    const bool *keyboard = SDL_GetKeyboardState(NULL);
    uint16_t held = 0;
    for (size_t i = 0; i < PAD_BUTTONS; i++) {
        if (keyboard[pad_bindings[i].key] ||
            (viewer->pad && SDL_GetGamepadButton(viewer->pad, pad_bindings[i].button))) {
            held |= (uint16_t)(1u << i);
        }
    }
    return vt_pad_latch_mask(&viewer->pad_latch, held, now);
}

static void latch_pad_press(client *viewer, SDL_Scancode key, SDL_GamepadButton button)
{
    if (!viewer->focused || !viewer->grant.lease || viewer->release) {
        return;
    }
    for (size_t i = 0; i < PAD_BUTTONS; i++) {
        if (pad_bindings[i].key == key || pad_bindings[i].button == button) {
            viewer->pad_latch.pressed |= (uint16_t)(1u << i);
            break;
        }
    }
}

static void clear_grant(client *viewer)
{
    viewer->grant = (vt_grant){0};
    viewer->release = false;
    viewer->count = 0;
    viewer->pointer_buttons = 0;
    viewer->pad_at = viewer->desktop_at = 0;
    memset(viewer->keys, 0, sizeof(viewer->keys));
    viewer->pad_mask = 0;
    viewer->pad_latch = (vt_pad_latch){0};
}

static int32_t pointer_delta(float delta)
{
    /* SDL reports floating point motion; clamp before converting to wire type */
    return (int32_t)SDL_clamp(delta, -32767.0f, 32767.0f);
}

static bool local_events(client *viewer, bool *quit)
{
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        switch (event.type) {
        case SDL_EVENT_QUIT:
            *quit = true;
            return true;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            viewer->focused = true;
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            viewer->focused = false;
            viewer->release = true;
            viewer->count = 0;
            viewer->pointer_buttons = 0;
            break;
        case SDL_EVENT_WINDOW_EXPOSED:
        case SDL_EVENT_WINDOW_RESIZED:
            viewer->dirty = true;
            break;
        case SDL_EVENT_GAMEPAD_ADDED:
            if (!viewer->pad) {
                viewer->pad = SDL_OpenGamepad(event.gdevice.which);
            }
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            if (viewer->pad && SDL_GetGamepadID(viewer->pad) == event.gbutton.which) {
                latch_pad_press(viewer, SDL_SCANCODE_UNKNOWN, (SDL_GamepadButton)event.gbutton.button);
            }
            break;
        case SDL_EVENT_GAMEPAD_REMOVED:
            if (viewer->pad && SDL_GetGamepadID(viewer->pad) == event.gdevice.which) {
                SDL_CloseGamepad(viewer->pad);
                viewer->pad = NULL;
            }
            break;
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            if (event.key.scancode == SDL_SCANCODE_ESCAPE && event.key.down) {
                *quit = true;
                return true;
            }
#if SDL_VERSION_ATLEAST(3, 4, 0)
            if (event.key.scancode == SDL_SCANCODE_F4 && SDL_GetVersion() >= SDL_VERSIONNUM(3, 4, 0)) {
                if (event.key.down && !event.key.repeat) {
                    bool previous = viewer->pixel_art;
                    viewer->pixel_art = !previous;
                    if (viewer->texture && !apply_texture_scale(viewer)) {
                        fprintf(stderr, "Could not toggle PixelArt scaling: %s\n", SDL_GetError());
                        viewer->pixel_art = previous;
                        SDL_ClearError();
                    }
                    viewer->dirty = true;
                }
                break;
            }
#endif
            if (viewer->invited && event.key.scancode >= SDL_SCANCODE_F1 &&
                event.key.scancode <= SDL_SCANCODE_F3) {
                if (event.key.down && !event.key.repeat) {
                    if (event.key.scancode == SDL_SCANCODE_F1) {
                        viewer->show_catalog = true;
                        viewer->catalog_announced = false;
                        viewer->release = true;
                        viewer->count = 0;
                        if (!refresh_playback(viewer)) {
                            return false;
                        }
                    } else {
                        uint32_t seat = event.key.scancode == SDL_SCANCODE_F2 ? 1 : 2;
                        if (viewer->seat != seat) {
                            viewer->release = viewer->grant.lease != 0 || viewer->pending.id != 0;
                            viewer->count = 0;
                            viewer->seat = seat;
                        }
                        viewer->claim_at = 0;
                        viewer->dirty = true;
                    }
                }
                break;
            }
            if (viewer->show_catalog) {
                if (!event.key.down || !viewer->catalog.count) {
                    break;
                }
                if (event.key.scancode == SDL_SCANCODE_UP && viewer->catalog_cursor) {
                    viewer->catalog_cursor--;
                } else if (event.key.scancode == SDL_SCANCODE_DOWN &&
                           viewer->catalog_cursor + 1 < viewer->catalog.count) {
                    viewer->catalog_cursor++;
                } else if (event.key.scancode == SDL_SCANCODE_RETURN && !event.key.repeat) {
                    strcpy(viewer->target_app, viewer->catalog.entries[viewer->catalog_cursor]);
                    viewer->show_catalog = false;
                    viewer->catalog_announced = false;
                    if (!refresh_playback(viewer)) {
                        return false;
                    }
                }
                viewer->dirty = true;
                break;
            }
            if (event.key.down && !event.key.repeat) {
                latch_pad_press(viewer, event.key.scancode, SDL_GAMEPAD_BUTTON_INVALID);
            }
            if (!event.key.repeat && (unsigned)event.key.scancode <= UINT8_MAX) {
                unsigned code = (unsigned)event.key.scancode;
                if (viewer->focused && viewer->grant.lease && !viewer->release &&
                    input_endpoint(viewer, VT_DEVICE_KEYBOARD)) {
                    uint8_t bit = (uint8_t)(1u << (code % 8));
                    if (event.key.down) {
                        viewer->keys[code / 8] |= bit;
                    } else {
                        viewer->keys[code / 8] &= (uint8_t)~bit;
                    }
                }
                queue_input(viewer, (vt_input){.device = VT_DEVICE_KEYBOARD,
                    .state.key = {(uint8_t)event.key.scancode, event.key.down}});
            }
            break;
        case SDL_EVENT_MOUSE_MOTION:
            if (SDL_GetWindowRelativeMouseMode(viewer->window) &&
                SDL_ConvertEventToRenderCoordinates(viewer->renderer, &event)) {
                queue_input(viewer, (vt_input){.device = VT_DEVICE_POINTER,
                    .state.pointer = {pointer_delta(event.motion.xrel),
                                      pointer_delta(event.motion.yrel),
                                      viewer->pointer_buttons}});
            }
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (SDL_GetWindowRelativeMouseMode(viewer->window) &&
                event.button.button >= 1 && event.button.button <= 16) {
                uint16_t bit = (uint16_t)SDL_BUTTON_MASK(event.button.button);
                if (event.button.down) {
                    viewer->pointer_buttons |= bit;
                } else {
                    viewer->pointer_buttons &= (uint16_t)~bit;
                }
                queue_input(viewer, (vt_input){.device = VT_DEVICE_POINTER,
                    .state.pointer.buttons = viewer->pointer_buttons});
            }
            break;
        default:
            break;
        }
    }
    return true;
}

static void begin_request(client *viewer, vt_net_request request, uint64_t now)
{
    request.id = ++viewer->request_id;
    request.participant = viewer->id;
    viewer->pending = request;
    viewer->retry_at = now;
}

static uint64_t seat_lease(const vt_net_state *state, uint32_t seat)
{
    for (size_t i = 0; i < state->manifest.endpoint_count; i++) {
        if (state->manifest.endpoints[i].seat == seat) {
            return state->leases[i];
        }
    }
    return 0;
}

static bool service_requests(client *viewer)
{
    uint64_t now = vt_ipc_now();
    if (!viewer->ready) {
        return true;
    }
    if (!viewer->pending.id) {
        if (viewer->release && viewer->grant.lease) {
            begin_request(viewer, (vt_net_request){.operation = VT_NET_RELEASE,
                                                 .grant = viewer->grant}, now);
        } else if (!viewer->grant.lease && viewer->focused && viewer->seat &&
                   wants_app(viewer) && !seat_lease(&viewer->state, viewer->seat) &&
                   now >= viewer->claim_at) {
            viewer->release = false;
            begin_request(viewer, (vt_net_request){.operation = VT_NET_CLAIM,
                .grant = {.generation = viewer->state.generation, .seat = viewer->seat}}, now);
        }
    }
    if (!viewer->pending.id) {
        return true;
    }
    if (now >= viewer->retry_at) {
        uint8_t bytes[VT_NET_REQUEST_SIZE];
        vt_net_encode_request(bytes, &viewer->pending);
        qlinq_record_t record = {.sequence = ++viewer->send_id, .data = bytes, .size = sizeof(bytes)};
        qlinq_send_result_t result = qlinq_stream_send(viewer->requests, &record);
        if (result == QLINQ_SEND_INVALID || result == QLINQ_SEND_FAILED) {
            fputs("Could not send Vultitap seat request.\n", stderr);
            return false;
        }
        viewer->retry_at = now + (result == QLINQ_SEND_WOULD_BLOCK ||
                                 result == QLINQ_SEND_NO_SUBSCRIBERS ? 20000000 : 250000000);
    }
    return true;
}

static bool service_input(client *viewer)
{
    if (!viewer->ready || !viewer->grant.lease || viewer->release || !viewer->focused) {
        return true;
    }
    const vt_endpoint *endpoint = input_endpoint(viewer, VT_DEVICE_GAMEPAD);
    uint64_t now = vt_ipc_now();
    uint16_t mask = endpoint ? gamepad_mask(viewer, now) : 0;
    bool changed = endpoint && (!viewer->pad_at || mask != viewer->pad_mask || viewer->pad_latch.pressed);
    if (changed || now >= viewer->pad_at) {
        uint64_t sequence = ++viewer->sequence;
        qlinq_send_result_t result;
        if (endpoint) {
            vt_input input = {
                .device = VT_DEVICE_GAMEPAD, .seat = endpoint->seat, .endpoint = endpoint->endpoint,
                .sequence = sequence, .state.pad_buttons = mask,
            };
            result = vt_net_send_input(viewer->pad_stream, &viewer->grant, &input);
        } else {
            result = vt_net_send_refresh(viewer->pad_stream, &viewer->grant, sequence);
        }
        if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
            return false;
        }
        if (result != QLINQ_SEND_WOULD_BLOCK && result != QLINQ_SEND_NO_SUBSCRIBERS) {
            if (endpoint && (changed || viewer->trace)) {
                size_t slot = sequence % INPUT_QUEUE;
                viewer->samples[slot].sequence = sequence;
                viewer->samples[slot].queued_ns = now;
                viewer->samples[slot].changed = changed;
            }
            if (endpoint) {
                uint16_t pressed = (uint16_t)((mask & ~viewer->pad_mask) | viewer->pad_latch.pressed);
                vt_pad_latch_sent(&viewer->pad_latch, pressed, now, now >= viewer->pad_at);
            }
            viewer->pad_mask = mask;
            viewer->pad_at = now + VT_NET_INPUT_INTERVAL_NS;
        }
    }
    while (viewer->count) {
        qlinq_send_result_t result = vt_net_send_input(viewer->events_stream, &viewer->grant,
                                                      &viewer->inputs[viewer->head]);
        if (result == QLINQ_SEND_WOULD_BLOCK || result == QLINQ_SEND_NO_SUBSCRIBERS) {
            break;
        }
        if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
            return false;
        }
        viewer->head = (viewer->head + 1) % INPUT_QUEUE;
        viewer->count--;
    }
    if (!endpoint && !viewer->count && now >= viewer->desktop_at) {
        qlinq_send_result_t result = vt_net_send_desktop_state(viewer->events_stream, &viewer->grant,
                                                              ++viewer->sequence, viewer->keys,
                                                              viewer->pointer_buttons);
        if (result == QLINQ_SEND_FAILED || result == QLINQ_SEND_INVALID) {
            return false;
        }
        if (result != QLINQ_SEND_WOULD_BLOCK && result != QLINQ_SEND_NO_SUBSCRIBERS) {
            viewer->desktop_at = now + 4 * VT_NET_INPUT_INTERVAL_NS;
        }
    }
    return true;
}

static void apply_decision(client *viewer, const vt_net_decision *decision)
{
    if (!viewer->pending.id || decision->id != viewer->pending.id ||
        decision->participant != viewer->id) {
        return;
    }
    if (viewer->pending.operation == VT_NET_CLAIM) {
        if (decision->accepted && decision->grant.generation == viewer->state.generation &&
            decision->grant.lease == seat_lease(&viewer->state, decision->grant.seat)) {
            viewer->grant = decision->grant;
            if (viewer->seat != viewer->grant.seat || !wants_app(viewer)) {
                viewer->release = true;
            }
            viewer->pad_at = 0;
            printf("Claimed seat %u in generation %" PRIu64 "\n",
                   viewer->grant.seat, viewer->grant.generation);
        } else {
            viewer->claim_at = vt_ipc_now() + UINT64_C(750000000);
        }
    } else if (viewer->pending.operation == VT_NET_RELEASE) {
        clear_grant(viewer);
    }
    viewer->pending.id = 0;
    viewer->dirty = true;
}

static bool apply_state(client *viewer, const vt_net_state *state)
{
    if (viewer->have_state) {
        if (state->revision <= viewer->state.revision || state->generation < viewer->state.generation) {
            return true;
        }
        if (state->generation == viewer->state.generation) {
            if (seat_lease(&viewer->state, viewer->seat) && !seat_lease(state, viewer->seat)) {
                viewer->claim_at = 0;
            }
            if (viewer->grant.lease &&
                viewer->grant.lease != seat_lease(state, viewer->grant.seat)) {
                clear_grant(viewer);
                if (viewer->pending.operation == VT_NET_RELEASE) {
                    viewer->pending.id = 0;
                }
            }
            viewer->state = *state;
            if (viewer->observe) {
                observe_state(state);
            }
            viewer->dirty = true;
            return true;
        }
    }
    bool was_predictive = uses_predictive(viewer);
    bool was_opus = uses_opus(viewer);
    viewer->state = *state;
    if (viewer->video_stream && was_predictive != uses_predictive(viewer)) {
        qlinq_stream_close(viewer->video_stream);
        viewer->video_stream = NULL;
    }
    if (viewer->audio_stream && was_opus != uses_opus(viewer)) {
        qlinq_stream_close(viewer->audio_stream);
        viewer->audio_stream = NULL;
    }
    if (viewer->observe) {
        observe_state(state);
    }
    viewer->have_state = true;
    clear_grant(viewer);
    viewer->pending.id = 0;
    viewer->claim_at = 0;
    return refresh_playback(viewer);
}

static bool decode_predictive(client *viewer, const video_record *record, decoded_video *decoded)
{
    const uint8_t *payload;
    size_t length;
    bool key;
    if (!vt_net_predictive_payload(&record->state, record->bytes, record->length,
                             &decoded->frame, &payload, &length, &key)) {
        return false;
    }
    if (viewer->predictive_epoch != record->epoch ||
        (viewer->predictive_last_decoded && record->sequence != viewer->predictive_last_decoded + 1)) {
        vt_predictive_close(&viewer->predictive_decoder);
        viewer->predictive_epoch = record->epoch;
        viewer->predictive_last_decoded = 0;
    }
    if ((key || viewer->predictive_decoder) &&
        vt_predictive_decode(&viewer->predictive_decoder, decoded->timing.codec_mode,
                             decoded->frame.width, decoded->frame.height,
                       payload, length, decoded->pixels)) {
        viewer->predictive_last_decoded = record->sequence;
        decoded->frame.pixels = decoded->pixels;
        decoded->timing.keyframe = key;
        return true;
    }
    vt_predictive_close(&viewer->predictive_decoder);
    viewer->predictive_last_decoded = 0;
    decoded->waiting_for_keyframe = true;
    return true;
}

static bool decode_video(void *opaque, const void *input, void *output)
{
    client *viewer = opaque;
    const video_record *record = input;
    decoded_video *decoded = output;
    decoded->epoch = record->epoch;
    decoded->waiting_for_keyframe = false;
    decoded->timing = (video_timing){
        .sequence = record->sequence, .arrival_ns = record->arrival_ns,
        .decode_start_ns = vt_ipc_now(), .payload_bytes = record->length,
        .codec_mode = record->codec_mode,
    };
    qlinq_event_t event = {
        .type = QLINQ_EVENT_RECORD, .content_type = QLINQ_CONTENT_VIDEO,
        .record = {.data = record->bytes, .size = record->length},
    };
    bool ok = decoded->timing.codec_mode != VT_VIDEO_RAW ? decode_predictive(viewer, record, decoded) :
        vt_net_decode_video(&record->state, &event, viewer->video_scratch, decoded->pixels, &decoded->frame);
    decoded->timing.decode_end_ns = vt_ipc_now();
    if (ok && !decoded->waiting_for_keyframe) {
        decoded->timing.frame = decoded->frame.index;
    }
    return ok;
}

static void trace_presentation(const client *viewer, const video_timing *timing)
{
    if (!viewer->trace) {
        return;
    }
    vt_frame_worker_stats worker = vt_frame_worker_get_stats(viewer->decoder);
    fprintf(viewer->trace,
            "{\"event\":\"video_rx\",\"generation\":%" PRIu64 ",\"frame\":%" PRIu64
            ",\"sequence\":%" PRIu64 ",\"arrival_ns\":%" PRIu64 ",\"decode_start_ns\":%" PRIu64
            ",\"decode_end_ns\":%" PRIu64 ",\"present_ns\":%" PRIu64 ",\"payload_bytes\":%zu"
            ",\"codec\":\"%s\",\"keyframe\":%s"
            ",\"observer\":%s,\"video_received\":%" PRIu64 ",\"video_sequence_missing\":%" PRIu64
            ",\"decoder_input_replaced\":%" PRIu64 ",\"decoder_output_replaced\":%" PRIu64
            ",\"audio_blocks\":%" PRIu64 ",\"audio_missing_samples\":%" PRIu64
            ",\"audio_queue_clears\":%" PRIu64 "}\n",
            viewer->state.generation, timing->frame, timing->sequence, timing->arrival_ns,
            timing->decode_start_ns, timing->decode_end_ns, vt_ipc_now(), timing->payload_bytes,
            timing->codec_mode == VT_VIDEO_ZMBV ? "zmbv" :
            timing->codec_mode != VT_VIDEO_RAW ? "h264" : "rgb565", timing->keyframe ? "true" : "false",
            viewer->observe ? "true" : "false", viewer->video_received, viewer->video_missing,
            worker.input_replaced, worker.output_replaced,
            viewer->blocks, viewer->audio_missing_samples, viewer->audio_clears);
}

static bool present_decoded_video(client *viewer)
{
    bool ok;
    const decoded_video *decoded = vt_frame_worker_take(viewer->decoder, &ok);
    if (!decoded || decoded->epoch != viewer->video_epoch) {
        return true;
    }
    if (!ok) {
        return false;
    }
    if (decoded->waiting_for_keyframe) {
        uint64_t now = vt_ipc_now();
        if (viewer->requests && (!viewer->last_key_request || now - viewer->last_key_request >= 100000000)) {
            viewer->last_key_request = now;
            vt_net_request_keyframe(viewer->requests, ++viewer->send_id, viewer->state.generation);
            if (viewer->trace) {
                fprintf(viewer->trace, "{\"event\":\"keyframe_request\",\"at_ns\":%" PRIu64
                        ",\"sequence\":%" PRIu64 "}\n", now, decoded->timing.sequence);
            }
        }
        return true;
    }
    const vt_video *frame = &decoded->frame;
    if (viewer->have_video && frame->index <= viewer->video_index) {
        return true;
    }
    if (viewer->observe) {
        trace_presentation(viewer, &decoded->timing);
        return observe_frame(viewer, frame, decoded->timing.sequence);
    }
    viewer->video_index = frame->index;
    viewer->presentation = decoded->timing;
    viewer->have_video = viewer->new_frame = viewer->dirty = true;
    for (size_t i = 0; i < frame->echo_count; i++) {
        viewer->echo[i] = frame->echoes[i].sequence;
    }
    return SDL_UpdateTexture(viewer->texture, NULL, frame->pixels, (int)frame->pitch_bytes);
}

static void submit_video(client *viewer, const vt_net_state *state, vt_video_codec codec_mode,
                         uint64_t epoch, uint64_t sequence, uint64_t arrival_ns,
                         const uint8_t *bytes, size_t length)
{
    video_record *record = vt_frame_worker_input(viewer->decoder);
    record->state = *state;
    record->codec_mode = codec_mode;
    record->epoch = epoch;
    record->sequence = sequence;
    record->arrival_ns = arrival_ns;
    record->length = length;
    memcpy(record->bytes, bytes, length);
    vt_frame_worker_submit(viewer->decoder);
}

static void pump_predictive_queue(client *viewer)
{
    while (viewer->predictive_count && !vt_frame_worker_input_pending(viewer->decoder)) {
        queued_predictive *item = &viewer->predictive_queue[viewer->predictive_head];
        viewer->predictive_head = (viewer->predictive_head + 1) % PREDICTIVE_QUEUE;
        viewer->predictive_count--;
        if (item->epoch == viewer->video_epoch) {
            submit_video(viewer, &item->state, item->codec_mode, item->epoch, item->sequence,
                         item->arrival_ns, item->bytes, item->length);
        }
        free(item->bytes);
        item->bytes = NULL;
    }
}

static bool receive_media(client *viewer, const qlinq_event_t *event)
{
    if (event->content_type == QLINQ_CONTENT_VIDEO) {
        if (event->record.size > sizeof(((video_record *)0)->bytes)) {
            return false;
        }
        uint64_t sequence = event->record.sequence;
        if (sequence <= viewer->last_received_sequence) {
            return true;
        }
        if (viewer->last_received_sequence && sequence > viewer->last_received_sequence + 1) {
            viewer->video_missing += sequence - viewer->last_received_sequence - 1;
        }
        viewer->last_received_sequence = sequence;
        viewer->video_received++;
        uint64_t arrival = vt_ipc_now();
        const uint8_t *bytes = event->record.data;
        uint16_t kind = vt_get16(bytes + 6);
        vt_video_codec codec_mode = kind == VT_NET_ZMBV_KIND ? VT_VIDEO_ZMBV :
            kind == VT_NET_H264_KIND
                ? (viewer->codec_mode == VT_VIDEO_H264_444 ? VT_VIDEO_H264_444 : VT_VIDEO_H264)
                : VT_VIDEO_RAW;
        if (codec_mode != VT_VIDEO_RAW) {
            pump_predictive_queue(viewer);
            if (!viewer->predictive_count && !vt_frame_worker_input_pending(viewer->decoder)) {
                submit_video(viewer, &viewer->state, codec_mode, viewer->video_epoch, sequence,
                             arrival, bytes, event->record.size);
                return true;
            }
            vt_video probe;
            const uint8_t *payload;
            size_t payload_length;
            bool key = false;
            bool is_key = vt_net_predictive_payload(&viewer->state, bytes, event->record.size,
                                              &probe, &payload, &payload_length, &key) && key;
            if (is_key) {
                clear_predictive_queue(viewer);
                submit_video(viewer, &viewer->state, codec_mode, viewer->video_epoch, sequence,
                             arrival, bytes, event->record.size);
                return true;
            }
            if (viewer->predictive_count == PREDICTIVE_QUEUE) {
                clear_predictive_queue(viewer);
            }
            uint8_t *copy = malloc(event->record.size);
            if (!copy) {
                return false;
            }
            memcpy(copy, bytes, event->record.size);
            size_t slot = (viewer->predictive_head + viewer->predictive_count++) % PREDICTIVE_QUEUE;
            viewer->predictive_queue[slot] = (queued_predictive){
                .state = viewer->state, .codec_mode = codec_mode, .epoch = viewer->video_epoch,
                .sequence = sequence, .arrival_ns = arrival, .length = event->record.size,
                .bytes = copy,
            };
            return true;
        }
        submit_video(viewer, &viewer->state, VT_VIDEO_RAW, viewer->video_epoch, sequence,
                     arrival, bytes, event->record.size);
        return true;
    }
    const uint8_t *bytes = event->record.data;
    bool opus = vt_get16(bytes + 6) == VT_NET_OPUS_KIND;
    vt_audio block;
    uint64_t missing = 0;
    if (opus) {
        size_t metadata = VT_IPC_HEADER + 8;
        if (event->record.size <= metadata || event->record.size > metadata + VT_OPUS_PACKET_MAX) {
            return false;
        }
        uint64_t first = vt_get64(bytes + VT_IPC_HEADER);
        if (viewer->have_audio_sample && first < viewer->next_audio_sample) {
            return true;
        }
        if (viewer->have_audio_sample) {
            missing = first - viewer->next_audio_sample;
        }
        if (missing > 3 * VT_OPUS_SAMPLES || missing % VT_OPUS_SAMPLES) {
            vt_opus_close(&viewer->opus_decoder);
        }
        block = (vt_audio){.samples = viewer->pcm, .frame_count = VT_OPUS_SAMPLES, .first_sample = first};
    } else {
        vt_ipc_rx rx = {
            .header = {.kind = VT_IPC_AUDIO, .length = vt_get32(bytes)},
            .payload = (uint8_t *)bytes + VT_IPC_HEADER,
        };
        if (rx.header.length < 20 || !vt_ipc_decode_audio(&rx, viewer->pcm, &block)) {
            return false;
        }
        if (viewer->have_audio_sample && block.first_sample > viewer->next_audio_sample) {
            missing = block.first_sample - viewer->next_audio_sample;
        }
    }
    uint32_t audio_rate = opus ? VT_OPUS_RATE : viewer->state.manifest.audio_rate;
    if (!audio_rate || audio_rate > 192000) {
        return false;
    }
    if (!viewer->audio) {
        SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, (int)audio_rate};
        viewer->audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
        if (!viewer->audio || !SDL_ResumeAudioStreamDevice(viewer->audio)) {
            return false;
        }
    }
    int queued = SDL_GetAudioStreamQueued(viewer->audio);
    uint64_t max_queued = (uint64_t)audio_rate * 4 * AUDIO_QUEUE_MS / 1000;
    if (queued > 0 && (uint64_t)queued > max_queued) {
        viewer->audio_clears++;
        SDL_ClearAudioStream(viewer->audio);
    }
    if (opus) {
        if (missing && missing <= 3 * VT_OPUS_SAMPLES && missing % VT_OPUS_SAMPLES == 0) {
            for (uint64_t skipped = 0; skipped < missing; skipped += VT_OPUS_SAMPLES) {
                if (!vt_opus_decode(&viewer->opus_decoder, NULL, 0, viewer->pcm) ||
                    !SDL_PutAudioStreamData(viewer->audio, viewer->pcm, VT_OPUS_SAMPLES * 4)) {
                    return false;
                }
            }
        }
        if (!vt_opus_decode(&viewer->opus_decoder, bytes + VT_IPC_HEADER + 8,
                            event->record.size - VT_IPC_HEADER - 8, viewer->pcm)) {
            return false;
        }
    }
    viewer->blocks++;
    viewer->audio_missing_samples += missing;
    viewer->have_audio_sample = true;
    viewer->next_audio_sample = block.first_sample + block.frame_count;
    if (!SDL_PutAudioStreamData(viewer->audio, block.samples, (int)(block.frame_count * 4))) {
        return false;
    }
    if (viewer->trace) {
        fprintf(viewer->trace, "{\"event\":\"audio_rx\",\"generation\":%" PRIu64
                ",\"at_ns\":%" PRIu64 ",\"codec\":\"%s\",\"sample_rate\":%u"
                ",\"first_sample\":%" PRIu64 ",\"samples\":%zu,\"missing_samples\":%" PRIu64
                ",\"queued_bytes_before\":%d,\"queue_clears\":%" PRIu64 "}\n",
                viewer->state.generation, vt_ipc_now(), opus ? "opus" : "pcm", audio_rate,
                block.first_sample, block.frame_count, missing, queued, viewer->audio_clears);
    }
    return true;
}

static bool receive(client *viewer, const qlinq_event_t *event)
{
    if (event->type == QLINQ_EVENT_PEER_READY) {
        viewer->ready = viewer->joined = viewer->dirty = true;
        puts(viewer->observe ? "{\"v\":1,\"event\":\"connected\"}" : "QLINQ connected");
    } else if (event->type == QLINQ_EVENT_PEER_DISCONNECTED && viewer->invited &&
               viewer->joined && (!event->disconnect.reason ||
                                 (strcmp(event->disconnect.reason, "membership removed") &&
                                  strcmp(event->disconnect.reason, "membership reattached")))) {
        if (viewer->ready) {
            viewer->ready = viewer->have_state = false;
            viewer->connect_deadline = vt_ipc_now() + UINT64_C(15000000000);
            if (viewer->frame_deadline && viewer->frame_deadline < viewer->connect_deadline) {
                viewer->frame_deadline = viewer->connect_deadline;
            }
            if (!apply_state(viewer, &(vt_net_state){0})) {
                return false;
            }
            viewer->have_state = false;
            puts(viewer->observe ? "{\"v\":1,\"event\":\"reconnecting\"}" : "QLINQ reconnecting");
        }
    } else if (event->type == QLINQ_EVENT_PEER_REJECTED || event->type == QLINQ_EVENT_PEER_DISCONNECTED ||
               event->type == QLINQ_EVENT_ERROR) {
        fprintf(stderr, "QLINQ connection ended%s%s\n",
                event->message ? ": " : "", event->message ? event->message : "");
        return false;
    } else if (event->type == QLINQ_EVENT_RECORD) {
        if (event->content_type == QLINQ_CONTENT_DATA) {
            vt_net_state state;
            vt_net_decision decision;
            vt_video_codec mode = vt_net_advertised_codec(&event->record);
            if (mode != VT_VIDEO_RAW) {
                if (viewer->codec_mode != mode && vt_predictive_can_decode(mode)) {
                    viewer->codec_mode = mode;
                    if (viewer->video_stream) {
                        qlinq_stream_close(viewer->video_stream);
                        viewer->video_stream = NULL;
                    }
                    if (viewer->audio_stream) {
                        qlinq_stream_close(viewer->audio_stream);
                        viewer->audio_stream = NULL;
                    }
                    if (viewer->have_state) {
                        return refresh_playback(viewer);
                    }
                }
                return true;
            }
            if (vt_net_advertises_compact_video(&event->record)) {
                if (!viewer->compact_video) {
                    viewer->compact_video = true;
                    if (viewer->video_stream && !uses_predictive(viewer)) {
                        qlinq_stream_close(viewer->video_stream);
                        viewer->video_epoch++;
                        viewer->last_received_sequence = 0;
                        return subscribe_video(viewer);
                    }
                }
                return true;
            }
            if (vt_net_decode_state(&event->record, &state)) {
                return apply_state(viewer, &state);
            }
            if (vt_net_decode_decision(&event->record, &decision)) {
                apply_decision(viewer, &decision);
            } else if (vt_net_decode_catalog(&event->record, &viewer->catalog)) {
                if (viewer->catalog_cursor >= viewer->catalog.count) {
                    viewer->catalog_cursor = 0;
                }
                viewer->dirty = true;
                if (viewer->show_catalog && !viewer->catalog_announced) {
                    viewer->catalog_announced = true;
                    puts("App catalog opened");
                }
            }
        } else if ((event->stream == viewer->video_stream || event->stream == viewer->audio_stream) &&
                   wants_app(viewer) && vt_net_media_current(&viewer->state, event)) {
            return receive_media(viewer, event);
        }
    }
    return true;
}

static bool paint_catalog(client *viewer)
{
    SDL_Renderer *renderer = viewer->renderer;
    SDL_SetRenderDrawColor(renderer, 236, 239, 244, 255);
    if (!SDL_SetRenderScale(renderer, 2.0f, 2.0f) ||
        !SDL_RenderDebugText(renderer, 24, 24, "Session apps")) {
        return false;
    }
    for (size_t i = 0; i < viewer->catalog.count; i++) {
        bool active = !strcmp(viewer->catalog.entries[i], viewer->state.app_id);
        float row = 48.0f + (float)i * 15.0f;
        if (i == viewer->catalog_cursor) {
            SDL_FRect box = {20, row - 3, 345, 14};
            SDL_SetRenderDrawColor(renderer, 59, 66, 82, 255);
            if (!SDL_RenderFillRect(renderer, &box)) {
                return false;
            }
        }
        SDL_SetRenderDrawColor(renderer, active ? 136 : 216, active ? 192 : 222,
                               active ? 208 : 233, 255);
        if (!SDL_RenderDebugTextFormat(renderer, 24, row, "%.31s%s", viewer->catalog.entries[i],
                                       active ? "  LIVE" : "")) {
            return false;
        }
    }
    SDL_SetRenderDrawColor(renderer, 216, 222, 233, 255);
    bool ok = SDL_RenderDebugText(renderer, 24, 304,
                                  viewer->catalog.count ? "Up/Down and Enter to open" : "Waiting for catalog");
    return SDL_SetRenderScale(renderer, 1.0f, 1.0f) && ok;
}

static bool present(client *viewer)
{
    SDL_SetRenderDrawColor(viewer->renderer, 46, 52, 64, 255);
    if (!SDL_RenderClear(viewer->renderer) ||
        (viewer->show_catalog && !paint_catalog(viewer)) ||
        (viewer->have_video && !SDL_RenderTexture(viewer->renderer, viewer->texture, NULL, NULL)) ||
        !SDL_RenderPresent(viewer->renderer)) {
        return false;
    }
    if (viewer->new_frame) {
        trace_presentation(viewer, &viewer->presentation);
        viewer->frames++;
        viewer->new_frame = false;
        if (viewer->follow && viewer->played_generation != viewer->state.generation) {
            viewer->played_generation = viewer->state.generation;
            printf("Playing %s (generation %" PRIu64 ")\n", viewer->state.app_id,
                   viewer->state.generation);
            fflush(stdout);
        }
    }
    for (size_t i = 0; i < viewer->state.manifest.endpoint_count && viewer->grant.lease; i++) {
        if (viewer->state.manifest.endpoints[i].seat != viewer->grant.seat) {
            continue;
        }
        uint64_t echo = viewer->echo[i];
        size_t slot = echo % INPUT_QUEUE;
        if (echo && viewer->samples[slot].sequence == echo) {
            double elapsed = (vt_ipc_now() - viewer->samples[slot].queued_ns) / 1000000.0;
            bool changed = viewer->samples[slot].changed;
            if (changed) {
                viewer->latency_ms = elapsed;
                viewer->have_latency = true;
            }
            viewer->samples[slot].sequence = 0;
            if (viewer->trace) {
                fprintf(viewer->trace, "{\"event\":\"input_to_frame\",\"generation\":%" PRIu64
                        ",\"input_sequence\":%" PRIu64 ",\"frame\":%" PRIu64
                        ",\"changed\":%s,\"latency_ms\":%.3f}\n",
                        viewer->state.generation, echo, viewer->presentation.frame,
                        changed ? "true" : "false", elapsed);
            }
        }
    }
    char title[192];
    const char *app = viewer->show_catalog ? "Session apps" : wants_app(viewer) ? viewer->state.app_id
                    : viewer->target_app[0] ? viewer->target_app : "Waiting for app";
    char mode[80] = "Spectator";
    if (!viewer->ready) {
        strcpy(mode, "Connecting");
    } else if (!viewer->show_catalog && !wants_app(viewer)) {
        strcpy(mode, "Waiting for app (F1: catalog)");
    } else if (viewer->seat) {
        snprintf(mode, sizeof(mode), "Seat %u%s", viewer->seat,
                 viewer->grant.lease ? "" :
                 seat_lease(&viewer->state, viewer->seat) ? " (occupied)" : " (available)");
    } else if (viewer->state.manifest.endpoint_count) {
        size_t used = strlen(mode);
        bool listed = false;
        for (size_t i = 0; i < viewer->state.manifest.endpoint_count; i++) {
            uint32_t seat = viewer->state.manifest.endpoints[i].seat;
            size_t j = 0;
            while (j < i && viewer->state.manifest.endpoints[j].seat != seat) {
                j++;
            }
            if (j == i && !(viewer->state.occupied_endpoints & (UINT32_C(1) << i)) &&
                used < sizeof(mode)) {
                int written = snprintf(mode + used, sizeof(mode) - used,
                                       "%s%u", listed ? ", " : " | Free seats ", seat);
                if (written > 0) {
                    used += (size_t)written < sizeof(mode) - used ? (size_t)written
                                                                  : sizeof(mode) - used - 1;
                }
                listed = true;
            }
        }
        if (!listed && used < sizeof(mode)) {
            snprintf(mode + used, sizeof(mode) - used, " | No free seats");
        }
    }
    const char *scaling = viewer->pixel_art ? " | PixelArt" : "";
    if (viewer->have_latency) {
        snprintf(title, sizeof(title), "Vultitap | %s | %s%s | input to frame %.1f ms",
                 app, mode, scaling, viewer->latency_ms);
    } else {
        snprintf(title, sizeof(title), "Vultitap | %s | %s%s", app, mode, scaling);
    }
    SDL_SetWindowTitle(viewer->window, title);
    viewer->dirty = false;
    return true;
}

static bool run(client *viewer, uint64_t frame_limit)
{
    uint64_t deadline = vt_ipc_now() + UINT64_C(10000000000);
    viewer->connect_deadline = deadline;
    viewer->frame_deadline = frame_limit ? deadline : 0;
    while (!stop_requested) {
        bool quit = false;
        if (!viewer->observe && !local_events(viewer, &quit)) {
            return false;
        }
        if (quit) {
            return frame_limit == 0;
        }

        if (!service_input(viewer)) {
            fputs("Could not publish Vultitap input.\n", stderr);
            return false;
        }
        if (qlinq_service(viewer->context, viewer->predictive_count ? 1 : 4) < QLINQ_STATUS_OK) {
            if (stop_requested) {
                break;
            }
            fputs("QLINQ service failed.\n", stderr);
            return false;
        }
        qlinq_event_t event;
        while (qlinq_next_event(viewer->context, &event)) {
            bool ok = receive(viewer, &event);
            qlinq_event_release(&event);
            if (!ok) {
                return false;
            }
        }
        pump_predictive_queue(viewer);
        if (!present_decoded_video(viewer)) {
            return false;
        }
        pump_predictive_queue(viewer);
        if (!viewer->observe) {
            bool relative = viewer->focused && viewer->grant.lease && !viewer->release &&
                            input_endpoint(viewer, VT_DEVICE_POINTER);
            if (relative != SDL_GetWindowRelativeMouseMode(viewer->window)) {
                SDL_SetWindowRelativeMouseMode(viewer->window, relative);
            }
            if (!service_requests(viewer) || (viewer->dirty && !present(viewer))) {
                return false;
            }
        }
        if (frame_limit && viewer->frames >= frame_limit && (viewer->observe || viewer->mute || viewer->blocks)) {
            if (!viewer->observe) {
                printf("Presented %" PRIu64 " frames and received %" PRIu64 " %s blocks.\n",
                       viewer->frames, viewer->blocks, uses_opus(viewer) ? "Opus" : "PCM");
            }
            return true;
        }
        if ((!viewer->ready && vt_ipc_now() >= viewer->connect_deadline) ||
            (frame_limit && vt_ipc_now() >= viewer->frame_deadline)) {
            fputs("Timed out waiting for QLINQ playback.\n", stderr);
            return false;
        }
    }
    return frame_limit == 0;
}

static bool connect_qlinq(client *viewer, const qlinq_endpoint_config_t *config)
{
    viewer->context = qlinq_context_create(NULL);
    if (!viewer->context ||
        !(viewer->endpoint = qlinq_connect(viewer->context, config))) {
        return false;
    }
    viewer->requests = qlinq_publish(viewer->endpoint, &vt_net_request_stream);
    if (viewer->observe) {
        return viewer->requests && qlinq_subscribe(viewer->endpoint, &vt_net_state_stream) != NULL;
    }
    viewer->pad_stream = qlinq_publish(viewer->endpoint, &vt_net_pad_stream);
    viewer->events_stream = qlinq_publish(viewer->endpoint, &vt_net_events_stream);
    return viewer->requests && viewer->pad_stream && viewer->events_stream &&
           qlinq_subscribe(viewer->endpoint, &vt_net_state_stream);
}

static bool fill_random(uint8_t *bytes, size_t size)
{
    size_t filled = 0;
    while (filled < size) {
        ssize_t count = getrandom(bytes + filled, size - filled, 0);
        if (count > 0) {
            filled += (size_t)count;
        } else if (count < 0 && errno != EINTR) {
            return false;
        }
    }
    return true;
}

static bool random_id(uint64_t *id)
{
    if (!fill_random((uint8_t *)id, sizeof(*id))) {
        return false;
    }
    if (!*id) {
        *id = 1;
    }
    return true;
}

static unsigned long number(const char *text)
{
    char *end;
    unsigned long value = strtoul(text, &end, 10);
    return end != text && *end == '\0' && *text >= '0' && *text <= '9' ? value : 0;
}

int main(int argc, char **argv)
{
    vt_invite invite = {0};
    uint8_t authorization[VT_INVITE_AUTH_SIZE] = {0};
    int options = 6;
    bool from_file = argc > 1 && !strcmp(argv[1], "--invite-file");
    bool from_token = argc > 1 && !strncmp(argv[1], "VT1-", 4);
    bool invited = from_file || from_token;
    const char *bind_address = getenv("VULTITAP_BIND_ADDRESS");
    qlinq_endpoint_config_t config = {
        .bind_addresses = {bind_address && *bind_address ? bind_address : "0.0.0.0"},
        .bind_address_count = 1, .remote_address_count = 1,
    };
    if (invited) {
        bool parsed = from_file ? argc > 2 && vt_invite_read(argv[2], &invite)
                                : vt_invite_decode(argv[1], &invite);
        if (!parsed) {
            fputs("Invalid VT1 invite.\n", stderr);
            return EXIT_FAILURE;
        }
        options = from_file ? 3 : 2;
        config.remote_addresses[0] = invite.address;
        config.port = invite.port;
        config.reconnect_enabled = true;
        config.idle_timeout_ms = 5000;
        memcpy(authorization, invite.credential, VT_INVITE_KEY_SIZE);
        if (!fill_random(authorization + VT_INVITE_KEY_SIZE, VT_INVITE_KEY_SIZE)) {
            explicit_bzero(authorization, sizeof(authorization));
            explicit_bzero(&invite, sizeof(invite));
            fputs("Could not generate the reconnect credential.\n", stderr);
            return EXIT_FAILURE;
        }
        config.security = (qlinq_security_config_t){
            .trust_store_pem = {invite.trust, invite.trust_size},
            .tls_server_name = invite.tls_name, .verify_peer = true,
            .shared_secret = authorization, .shared_secret_size = sizeof(authorization),
        };
    } else if (argc >= 6) {
        unsigned long port = number(argv[2]);
        const char *secret = getenv("VULTITAP_SESSION_SECRET");
        const char *server_name = getenv("VULTITAP_TLS_SERVER_NAME");
        if (!port || port > UINT16_MAX || !secret || !*secret) {
            goto usage;
        }
        config.remote_addresses[0] = argv[1];
        config.port = (uint16_t)port;
        config.security = (qlinq_security_config_t){
            .certificate_file = argv[3], .private_key_file = argv[4],
            .trust_store_file = argv[5], .verify_peer = true,
            .tls_server_name = server_name && *server_name ? server_name : NULL,
            .shared_secret = secret, .shared_secret_size = strlen(secret),
        };
    } else {
        goto usage;
    }

    uint64_t frame_limit = 0;
    uint32_t seat = invite.seat_hint;
    bool mute = false, observe = false, follow = false, pixel_art = false;
    unsigned long sample_hz = 0;
    const char *sample_file = NULL;
    for (int i = options; i < argc; i++) {
        if (!strcmp(argv[i], "--observe")) {
            observe = true;
        } else if (!strcmp(argv[i], "--follow")) {
            follow = true;
        } else if (!strcmp(argv[i], "--pixel-art")) {
            pixel_art = true;
        } else if (!strcmp(argv[i], "--sample-file") && i + 1 < argc) {
            sample_file = argv[++i];
        } else if (!strcmp(argv[i], "--sample-hz") && i + 1 < argc) {
            sample_hz = number(argv[++i]);
            if (!sample_hz || sample_hz > 60) {
                goto usage;
            }
        } else if (!strcmp(argv[i], "--mute")) {
            mute = true;
        } else if (!strcmp(argv[i], "--seat") && i + 1 < argc) {
            unsigned long choice = number(argv[++i]);
            seat = choice <= 2 ? (uint32_t)choice : 0;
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
    if ((observe && (!invited || seat || pixel_art)) || (!observe && (sample_file || sample_hz))) {
        goto usage;
    }
    if (pixel_art && (!SDL_VERSION_ATLEAST(3, 4, 0) || SDL_GetVersion() < SDL_VERSIONNUM(3, 4, 0))) {
        fputs("PixelArt scaling requires SDL 3.4 or newer.\n", stderr);
        goto usage;
    }
    client *viewer = calloc(1, sizeof(*viewer));
    if (!viewer) {
        explicit_bzero(authorization, sizeof(authorization));
        explicit_bzero(&invite, sizeof(invite));
        return EXIT_FAILURE;
    }
    viewer->seat = seat;
    viewer->invited = invited;
    viewer->observe = observe;
    viewer->mute = mute;
    viewer->follow = follow;
    viewer->pixel_art = pixel_art;
    viewer->sample_file = sample_file;
    viewer->sample_interval = UINT64_C(1000000000) / (sample_hz ? sample_hz : 2);
    viewer->show_catalog = invited && !invite.app_id[0] && !follow && !observe;
    if (!follow && !observe) {
        memcpy(viewer->target_app, invite.app_id, sizeof(viewer->target_app));
    }
    if (observe) {
        setvbuf(stdout, NULL, _IOLBF, 0);
    }
    struct sigaction action = {.sa_handler = stop_client};
    bool ok = sigemptyset(&action.sa_mask) == 0 &&
              sigaction(SIGINT, &action, NULL) == 0 && sigaction(SIGTERM, &action, NULL) == 0 &&
              random_id(&viewer->id) &&
              (observe || (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | (mute ? 0 : SDL_INIT_AUDIO)) &&
              SDL_CreateWindowAndRenderer("Vultitap", 768, 672, SDL_WINDOW_RESIZABLE,
                                         &viewer->window, &viewer->renderer)));
    if (ok) {
        viewer->focused = !observe && (SDL_GetWindowFlags(viewer->window) & SDL_WINDOW_INPUT_FOCUS) != 0;
        ok = connect_qlinq(viewer, &config);
    }
    explicit_bzero(authorization, sizeof(authorization));
    explicit_bzero(&invite, sizeof(invite));
    const char *trace = getenv("VULTITAP_TRACE_FILE");
    if (ok && trace && *trace) {
        viewer->trace = fopen(trace, "w");
        if (!viewer->trace) {
            perror(trace);
            ok = false;
        }
    }
    if (ok) {
        viewer->decoder = vt_frame_worker_open(sizeof(video_record), sizeof(decoded_video),
                                               decode_video, viewer);
        ok = viewer->decoder && run(viewer, frame_limit);
    }
    if (!ok) {
        const char *detail = viewer->observe ? "" : SDL_GetError();
        fprintf(stderr, "Vultitap client stopped%s%s\n", *detail ? ": " : "", detail);
    }
    if (viewer->endpoint && viewer->ready &&
        qlinq_endpoint_shutdown(viewer->endpoint, "client closed") == QLINQ_STATUS_OK) {
        uint64_t deadline = vt_ipc_now() + 500000000;
        while (!qlinq_endpoint_is_drained(viewer->endpoint) && vt_ipc_now() < deadline) {
            if (qlinq_service(viewer->context, 5) < QLINQ_STATUS_OK) {
                break;
            }
            qlinq_event_t event;
            while (qlinq_next_event(viewer->context, &event)) {
                qlinq_event_release(&event);
            }
        }
    }
    if (viewer->context) {
        qlinq_context_destroy(viewer->context);
    }
    vt_frame_worker_close(viewer->decoder);
    clear_predictive_queue(viewer);
    vt_predictive_close(&viewer->predictive_decoder);
    vt_opus_close(&viewer->opus_decoder);
    if (viewer->trace) {
        fclose(viewer->trace);
    }
    if (viewer->pad) {
        SDL_CloseGamepad(viewer->pad);
    }
    if (viewer->audio) {
        SDL_DestroyAudioStream(viewer->audio);
    }
    if (!observe) {
        SDL_DestroyTexture(viewer->texture);
        SDL_DestroyRenderer(viewer->renderer);
        SDL_DestroyWindow(viewer->window);
        SDL_Quit();
    }
    free(viewer);
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;

usage:
    explicit_bzero(authorization, sizeof(authorization));
    explicit_bzero(&invite, sizeof(invite));
    fprintf(stderr, "usage: %s VT1-... | --invite-file <path> [--seat 1|2] [--mute] [--follow] [--pixel-art] [--frames N]\n"
                    "observer: use a watch invite with --observe [--sample-hz N] [--sample-file PATH]\n"
                    "legacy: set VULTITAP_SESSION_SECRET and run %s <IPv4 host> <port> <cert> <key>"
                    " <trust> [--seat 1|2] [--mute] [--pixel-art] [--frames N]\n", argv[0], argv[0]);
    return EXIT_FAILURE;
}
