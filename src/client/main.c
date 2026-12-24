#define _GNU_SOURCE

#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "ipc/codec.h"

#include <SDL3/SDL.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>

enum { INPUT_QUEUE = 64, AUDIO_QUEUE_MS = 100 };

typedef struct {
    SDL_Window *window;
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    SDL_AudioStream *audio;
    SDL_Gamepad *pad;
    qlinq_context_t *context;
    qlinq_endpoint_t *endpoint;
    qlinq_stream_t *requests;
    qlinq_stream_t *video_stream, *audio_stream;
    vt_net_state state;
    vt_net_catalog catalog;
    size_t catalog_cursor;
    char target_app[VT_INVITE_APP_SIZE];
    vt_grant grant;
    vt_net_request pending;
    uint64_t id, request_id, send_id, sequence;
    uint64_t retry_at, expires_at, claim_at, connect_deadline;
    uint64_t video_index, frames, blocks;
    uint64_t echo[VT_MAX_ENDPOINTS];
    struct { uint64_t sequence, queued_ns; } samples[INPUT_QUEUE];
    double latency_ms;
    bool have_latency, have_video, new_frame, have_state, dirty, ready, focused, release;
    bool invited, show_catalog, catalog_announced;
    uint32_t seat;
    vt_input inputs[INPUT_QUEUE];
    size_t head, count;
    uint16_t pad_mask, pointer_buttons;
    uint16_t pixels[VT_VIDEO_PIXELS];
    int16_t pcm[VT_AUDIO_FRAMES * 2];
} client;

static volatile sig_atomic_t stop_requested;

static void stop_client(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static bool wants_app(const client *viewer)
{
    return viewer->state.app_id[0] && !viewer->show_catalog &&
           (!viewer->target_app[0] || !strcmp(viewer->target_app, viewer->state.app_id));
}

static bool refresh_playback(client *viewer)
{
    viewer->have_latency = viewer->have_video = viewer->new_frame = false;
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
    if (!viewer->video_stream) {
        viewer->video_stream = qlinq_subscribe(viewer->endpoint, &vt_net_video_stream);
        viewer->audio_stream = qlinq_subscribe(viewer->endpoint, &vt_net_audio_stream);
        if (!viewer->video_stream || !viewer->audio_stream) {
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
    return viewer->texture && SDL_SetTextureScaleMode(viewer->texture, SDL_SCALEMODE_NEAREST);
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
}

static uint16_t gamepad_mask(SDL_Gamepad *pad)
{
    static const SDL_GamepadButton buttons[] = {
        SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,
        SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
        SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT,
        SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_START, SDL_GAMEPAD_BUTTON_BACK,
    };
    static const SDL_Scancode keys[] = {
        SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_C, SDL_SCANCODE_A, SDL_SCANCODE_S,
        SDL_SCANCODE_D, SDL_SCANCODE_UP, SDL_SCANCODE_DOWN, SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT,
        SDL_SCANCODE_RETURN, SDL_SCANCODE_RSHIFT,
    };
    const bool *keyboard = SDL_GetKeyboardState(NULL);
    uint16_t mask = 0;
    for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); i++) {
        if (keyboard[keys[i]] || (pad && SDL_GetGamepadButton(pad, buttons[i]))) {
            mask = (uint16_t)(mask | (1u << i));
        }
    }
    return mask;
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
            if (!event.key.repeat && (unsigned)event.key.scancode <= UINT8_MAX) {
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
    if (viewer->focused && viewer->grant.lease && input_endpoint(viewer, VT_DEVICE_GAMEPAD)) {
        uint16_t mask = gamepad_mask(viewer->pad);
        if (mask != viewer->pad_mask) {
            viewer->pad_mask = mask;
            queue_input(viewer, (vt_input){.device = VT_DEVICE_GAMEPAD, .state.pad_buttons = mask});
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
    viewer->expires_at = now + UINT64_C(3000000000);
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
                   wants_app(viewer) && now >= viewer->claim_at) {
            viewer->release = false;
            begin_request(viewer, (vt_net_request){.operation = VT_NET_CLAIM,
                .grant = {.generation = viewer->state.generation, .seat = viewer->seat}}, now);
        } else if (!viewer->release && viewer->grant.lease && viewer->count) {
            vt_input input = viewer->inputs[viewer->head];
            viewer->head = (viewer->head + 1) % INPUT_QUEUE;
            viewer->count--;
            begin_request(viewer, (vt_net_request){.operation = VT_NET_INPUT,
                                                 .grant = viewer->grant, .input = input}, now);
        }
    }
    if (!viewer->pending.id) {
        return true;
    }
    if (now >= viewer->expires_at) {
        fputs("Vultitap request timed out.\n", stderr);
        return false;
    }
    if (now >= viewer->retry_at) {
        uint8_t bytes[VT_NET_REQUEST_SIZE];
        vt_net_encode_request(bytes, &viewer->pending);
        qlinq_record_t record = {.sequence = ++viewer->send_id, .data = bytes, .size = sizeof(bytes)};
        qlinq_send_result_t result = qlinq_stream_send(viewer->requests, &record);
        if (result == QLINQ_SEND_INVALID || result == QLINQ_SEND_FAILED) {
            fputs("Could not send Vultitap input or seat request.\n", stderr);
            return false;
        }
        viewer->retry_at = now + (result == QLINQ_SEND_WOULD_BLOCK ||
                                 result == QLINQ_SEND_NO_SUBSCRIBERS ? 20000000 : 250000000);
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
        if (decision->accepted && decision->grant.generation == viewer->state.generation) {
            viewer->grant = decision->grant;
            if (viewer->seat != viewer->grant.seat || !wants_app(viewer)) {
                viewer->release = true;
            }
            viewer->pad_mask = 0;
            printf("Claimed seat %u in generation %" PRIu64 "\n",
                   viewer->grant.seat, viewer->grant.generation);
        } else {
            viewer->claim_at = vt_ipc_now() + UINT64_C(750000000);
        }
    } else if (viewer->pending.operation == VT_NET_RELEASE || !decision->accepted) {
        viewer->grant = (vt_grant){0};
        viewer->release = false;
        viewer->count = 0;
    }
    viewer->pending.id = 0;
    viewer->dirty = true;
}

static bool apply_state(client *viewer, const vt_net_state *state)
{
    if (viewer->have_state && state->generation <= viewer->state.generation) {
        return true;
    }
    viewer->state = *state;
    viewer->have_state = true;
    viewer->pointer_buttons = 0;
    viewer->grant = (vt_grant){0};
    viewer->pending.id = 0;
    viewer->count = 0;
    viewer->claim_at = 0;
    return refresh_playback(viewer);
}

static bool receive_media(client *viewer, const qlinq_event_t *event, bool mute)
{
    const uint8_t *bytes = event->record.data;
    vt_ipc_rx rx = {
        .header = {.kind = (vt_ipc_kind)vt_get16(bytes + 6), .length = vt_get32(bytes)},
        .payload = (uint8_t *)bytes + VT_IPC_HEADER,
    };
    if (rx.header.kind == VT_IPC_VIDEO) {
        vt_video frame;
        if (rx.header.length < 28 || !vt_ipc_decode_video(&rx, &viewer->state.manifest,
                                                         viewer->pixels, &frame)) {
            return false;
        }
        if (viewer->have_video && frame.index <= viewer->video_index) {
            return true;
        }
        viewer->video_index = frame.index;
        viewer->have_video = viewer->new_frame = viewer->dirty = true;
        for (size_t i = 0; i < frame.echo_count; i++) {
            viewer->echo[i] = frame.echoes[i].sequence;
        }
        return SDL_UpdateTexture(viewer->texture, NULL, frame.pixels, (int)frame.pitch_bytes);
    }
    vt_audio block;
    if (rx.header.length < 20 || !vt_ipc_decode_audio(&rx, viewer->pcm, &block)) {
        return false;
    }
    viewer->blocks++;
    if (mute) {
        return true;
    }
    uint32_t audio_rate = viewer->state.manifest.audio_rate;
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
        SDL_ClearAudioStream(viewer->audio);
    }
    return SDL_PutAudioStreamData(viewer->audio, block.samples, (int)(block.frame_count * 4));
}

static bool receive(client *viewer, const qlinq_event_t *event, bool mute)
{
    if (event->type == QLINQ_EVENT_PEER_READY) {
        viewer->ready = true;
        puts("QLINQ connected");
    } else if (event->type == QLINQ_EVENT_PEER_DISCONNECTED && viewer->invited &&
               viewer->ready && (!event->disconnect.reason ||
                                 (strcmp(event->disconnect.reason, "membership removed") &&
                                  strcmp(event->disconnect.reason, "membership reattached")))) {
        viewer->ready = false;
        viewer->connect_deadline = vt_ipc_now() + UINT64_C(15000000000);
        if (!apply_state(viewer, &(vt_net_state){.generation = viewer->state.generation + 1})) {
            return false;
        }
        viewer->have_state = false;
        puts("QLINQ reconnecting");
    } else if (event->type == QLINQ_EVENT_PEER_REJECTED || event->type == QLINQ_EVENT_PEER_DISCONNECTED ||
               event->type == QLINQ_EVENT_ERROR) {
        fprintf(stderr, "QLINQ connection ended%s%s\n",
                event->message ? ": " : "", event->message ? event->message : "");
        return false;
    } else if (event->type == QLINQ_EVENT_RECORD) {
        if (event->content_type == QLINQ_CONTENT_DATA) {
            vt_net_state state;
            vt_net_decision decision;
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
        } else if (wants_app(viewer) && vt_net_media_current(&viewer->state, event)) {
            return receive_media(viewer, event, mute);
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
        viewer->frames++;
        viewer->new_frame = false;
    }
    for (size_t i = 0; i < viewer->state.manifest.endpoint_count && viewer->grant.lease; i++) {
        if (viewer->state.manifest.endpoints[i].seat != viewer->grant.seat) {
            continue;
        }
        uint64_t echo = viewer->echo[i];
        size_t slot = echo % INPUT_QUEUE;
        if (echo && viewer->samples[slot].sequence == echo) {
            viewer->latency_ms = (vt_ipc_now() - viewer->samples[slot].queued_ns) / 1000000.0;
            viewer->have_latency = true;
            viewer->samples[slot].sequence = 0;
        }
    }
    char title[144];
    const char *app = viewer->show_catalog ? "Session apps" : wants_app(viewer) ? viewer->state.app_id
                    : viewer->target_app[0] ? viewer->target_app : "Waiting for app";
    char mode[32] = "Spectator";
    if (!viewer->ready) {
        strcpy(mode, "Connecting");
    } else if (!viewer->show_catalog && !wants_app(viewer)) {
        strcpy(mode, "Waiting for app (F1: catalog)");
    } else if (viewer->seat) {
        snprintf(mode, sizeof(mode), "Seat %u%s", viewer->seat,
                 viewer->grant.lease ? "" : " (watching)");
    }
    if (viewer->have_latency) {
        snprintf(title, sizeof(title), "Vultitap | %s | %s | input to frame %.1f ms",
                 app, mode, viewer->latency_ms);
    } else {
        snprintf(title, sizeof(title), "Vultitap | %s | %s", app, mode);
    }
    SDL_SetWindowTitle(viewer->window, title);
    viewer->dirty = false;
    return true;
}

static bool run(client *viewer, uint64_t frame_limit, bool mute)
{
    uint64_t deadline = vt_ipc_now() + UINT64_C(10000000000);
    viewer->connect_deadline = deadline;
    while (!stop_requested) {
        bool quit = false;
        if (!local_events(viewer, &quit)) {
            return false;
        }
        if (quit) {
            return frame_limit == 0;
        }

        if (qlinq_service(viewer->context, 4) < QLINQ_STATUS_OK) {
            if (stop_requested) {
                break;
            }
            fputs("QLINQ service failed.\n", stderr);
            return false;
        }
        qlinq_event_t event;
        while (qlinq_next_event(viewer->context, &event)) {
            bool ok = receive(viewer, &event, mute);
            qlinq_event_release(&event);
            if (!ok) {
                return false;
            }
        }
        bool relative = viewer->focused && viewer->grant.lease && !viewer->release &&
                        input_endpoint(viewer, VT_DEVICE_POINTER);
        if (relative != SDL_GetWindowRelativeMouseMode(viewer->window)) {
            SDL_SetWindowRelativeMouseMode(viewer->window, relative);
        }
        if (!service_requests(viewer) || (viewer->dirty && !present(viewer))) {
            return false;
        }
        if (frame_limit && viewer->frames >= frame_limit && viewer->blocks) {
            printf("Presented %" PRIu64 " frames and received %" PRIu64 " PCM blocks.\n",
                   viewer->frames, viewer->blocks);
            return true;
        }
        if ((!viewer->ready && vt_ipc_now() >= viewer->connect_deadline) ||
            (frame_limit && vt_ipc_now() >= deadline)) {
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
    return viewer->requests && qlinq_subscribe(viewer->endpoint, &vt_net_state_stream);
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
    bool mute = false;
    for (int i = options; i < argc; i++) {
        if (!strcmp(argv[i], "--mute")) {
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
    client *viewer = calloc(1, sizeof(*viewer));
    if (!viewer) {
        explicit_bzero(authorization, sizeof(authorization));
        explicit_bzero(&invite, sizeof(invite));
        return EXIT_FAILURE;
    }
    viewer->seat = seat;
    viewer->invited = invited;
    viewer->show_catalog = invited && !invite.app_id[0];
    memcpy(viewer->target_app, invite.app_id, sizeof(viewer->target_app));
    struct sigaction action = {.sa_handler = stop_client};
    bool ok = sigemptyset(&action.sa_mask) == 0 &&
              sigaction(SIGINT, &action, NULL) == 0 && sigaction(SIGTERM, &action, NULL) == 0 &&
              random_id(&viewer->id) &&
              SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | (mute ? 0 : SDL_INIT_AUDIO)) &&
              SDL_CreateWindowAndRenderer("Vultitap", 768, 672, SDL_WINDOW_RESIZABLE,
                                         &viewer->window, &viewer->renderer);
    if (ok) {
        viewer->focused = (SDL_GetWindowFlags(viewer->window) & SDL_WINDOW_INPUT_FOCUS) != 0;
        ok = connect_qlinq(viewer, &config);
    }
    explicit_bzero(authorization, sizeof(authorization));
    explicit_bzero(&invite, sizeof(invite));
    if (ok) {
        ok = run(viewer, frame_limit, mute);
    }
    if (!ok) {
        const char *detail = SDL_GetError();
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
    if (viewer->pad) {
        SDL_CloseGamepad(viewer->pad);
    }
    if (viewer->audio) {
        SDL_DestroyAudioStream(viewer->audio);
    }
    SDL_DestroyTexture(viewer->texture);
    SDL_DestroyRenderer(viewer->renderer);
    SDL_DestroyWindow(viewer->window);
    SDL_Quit();
    free(viewer);
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;

usage:
    explicit_bzero(authorization, sizeof(authorization));
    explicit_bzero(&invite, sizeof(invite));
    fprintf(stderr, "usage: %s VT1-... | --invite-file <path> [--seat 1|2] [--mute] [--frames N]\n"
                    "legacy: set VULTITAP_SESSION_SECRET and run %s <IPv4 host> <port> <cert> <key>"
                    " <trust> [--seat 1|2] [--mute] [--frames N]\n", argv[0], argv[0]);
    return EXIT_FAILURE;
}
