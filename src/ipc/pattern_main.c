#include "apps/pattern/pattern.h"
#include "ipc/codec.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>

typedef struct {
    uint64_t generation;
    vt_app *pattern;
    vt_manifest manifest;
    vt_ipc_rx control;
    vt_ipc_rx media;
    vt_ipc_queue output;
    uint64_t camera_lease;
    uint64_t microphone_lease;
    uint16_t *pixels;
    int16_t samples[VT_AUDIO_FRAMES * 2];
    bool manual_clock;
    bool running;
    bool closed;
    bool failed;
} helper;

static int reply(helper *app, uint64_t id, const uint8_t *bytes, uint32_t length)
{
    vt_ipc_header header = {VT_IPC_REPLY, length, app->generation, id};
    return vt_ipc_send(VT_IPC_CONTROL_FD, header, bytes, vt_ipc_deadline());
}

static int register_helper(helper *app)
{
    uint8_t data[4];
    vt_put32(data, 1); /* pattern adapter identifier */
    uint64_t deadline = vt_ipc_deadline();
    if (vt_ipc_send(VT_IPC_CONTROL_FD, (vt_ipc_header){VT_IPC_REGISTER, 4, 0, 1},
                    data, deadline) != 0) {
        return -1;
    }
    vt_ipc_rx *rx = &app->control;
    for (;;) {
        int ready = vt_ipc_read(VT_IPC_CONTROL_FD, rx, VT_IPC_REPLY, VT_IPC_REPLY);
        if (ready == 1) {
            if (!rx->header.generation || rx->header.request != 1 ||
                rx->header.length != 4 || vt_get32(rx->payload) != 0) {
                return -1;
            }
            app->generation = rx->header.generation;
            vt_ipc_consume(rx);
            return 0;
        }
        int timeout = vt_ipc_poll_ms(deadline);
        if (ready < 0 || timeout == 0) {
            break;
        }
        struct pollfd event = {VT_IPC_CONTROL_FD, POLLIN, 0};
        int polled = poll(&event, 1, timeout);
        if (polled == 0 || (polled < 0 && errno != EINTR)) {
            break;
        }
    }
    return -1;
}

static void output_video(void *context, uint64_t generation, const vt_video *video)
{
    helper *app = context;
    if (!vt_ipc_encode_video(vt_ipc_latest(&app->output, 0), generation, 0, video)) {
        app->failed = true;
    }
}

static void output_audio(void *context, uint64_t generation, const vt_audio *audio)
{
    helper *app = context;
    if (!vt_ipc_encode_audio(vt_ipc_latest(&app->output, 1), generation, 0, audio)) {
        app->failed = true;
    }
}

static int receive_media(helper *app)
{
    for (unsigned budget = 0; budget < 8; budget++) {
        vt_ipc_rx *rx = &app->media;
        int ready = vt_ipc_read(VT_IPC_MEDIA_FD, rx, VT_IPC_CAMERA, VT_IPC_MICROPHONE);
        if (ready <= 0) {
            return ready;
        }
        if (!app->running || rx->header.generation != app->generation || rx->header.request) {
            return -1;
        }
        uint64_t lease = vt_get64(rx->payload);
        if (rx->header.kind == VT_IPC_CAMERA && lease && lease == app->camera_lease) {
            vt_media_input input = {.endpoint = VT_MEDIA_CAMERA};
            if (!vt_ipc_decode_video(rx, &app->manifest, app->pixels, &input.data.video) ||
                !vt_pattern_ops.media(app->pattern, lease, &input)) {
                return -1;
            }
        }
        if (rx->header.kind == VT_IPC_MICROPHONE && lease && lease == app->microphone_lease) {
            vt_media_input input = {.endpoint = VT_MEDIA_MICROPHONE};
            if (!vt_ipc_decode_audio(rx, app->samples, &input.data.audio) ||
                !vt_pattern_ops.media(app->pattern, lease, &input)) {
                return -1;
            }
        }
        vt_ipc_consume(rx);
    }
    return 0;
}

static int replay_tick(helper *app, uint64_t now, uint64_t *next)
{
    if (receive_media(app) < 0 || vt_pattern_ops.step(app->pattern, now, next) != 0 ||
        app->failed) {
        return -1;
    }
    uint64_t deadline = vt_ipc_deadline();
    while (vt_ipc_pending(&app->output)) {
        int flushed = vt_ipc_flush(VT_IPC_MEDIA_FD, &app->output);
        if (flushed < 0) {
            return -1;
        }
        if (flushed == 1) {
            break;
        }
        int timeout = vt_ipc_poll_ms(deadline);
        if (timeout == 0) {
            return -1;
        }
        struct pollfd event = {VT_IPC_MEDIA_FD, POLLOUT, 0};
        int ready = poll(&event, 1, timeout);
        if (ready == 0 || (ready < 0 && errno != EINTR)) {
            return -1;
        }
    }
    return 0;
}

static int open_pattern(helper *app, const uint8_t *data)
{
    uint32_t mode = vt_get32(data + 12);
    if (app->pattern || mode > 1) {
        return -1;
    }
    vt_config config = {.width = vt_get32(data), .height = vt_get32(data + 4),
                        .layout = (vt_layout)vt_get32(data + 8), .manual_clock = mode != 0};
    vt_outputs outputs = {app, output_video, output_audio, app->generation};
    if (vt_pattern_ops.open(&config, &outputs, &app->pattern) != 0) {
        return -1;
    }
    if (vt_pattern_ops.describe(app->pattern, &app->manifest) != 0 ||
        !(app->pixels = malloc((size_t)app->manifest.width * app->manifest.height *
                               sizeof(*app->pixels)))) {
        vt_pattern_ops.close(app->pattern);
        app->pattern = NULL;
        return -1;
    }
    app->manual_clock = mode != 0;
    return 0;
}

static int control_request(helper *app, const vt_ipc_rx *rx)
{
    uint8_t data[VT_IPC_CONTROL_MAX] = {0};
    uint32_t length = 4;
    uint64_t id = rx->header.request;
    const uint8_t *payload = rx->payload;
    if (rx->header.generation != app->generation) {
        return -1;
    }
    if (rx->header.kind == VT_IPC_INPUT) {
        vt_input input;
        if (!app->running || id || !vt_ipc_decode_input(payload, &input)) {
            return -1;
        }
        return vt_pattern_ops.input(app->pattern, &input) ? 0 : -1;
    }
    if (!id) {
        return -1;
    }
    int status = -1;
    switch (rx->header.kind) {
    case VT_IPC_OPEN:
        status = open_pattern(app, payload);
        break;
    case VT_IPC_DESCRIBE:
        if (app->pattern && app->pixels) {
            length += (uint32_t)vt_ipc_encode_manifest(data + 4, &app->manifest);
            app->running = true;
            status = 0;
        }
        break;
    case VT_IPC_RESET_SEAT:
        if (app->running) {
            status = vt_pattern_ops.reset_seat(app->pattern, vt_get32(payload));
        }
        break;
    case VT_IPC_BIND_MEDIA:
        if (app->running) {
            uint32_t endpoint = vt_get32(payload);
            uint64_t lease = vt_get64(payload + 4);
            status = vt_pattern_ops.bind_media(app->pattern, (vt_media_endpoint)endpoint, lease);
            if (status == 0) {
                if (endpoint == VT_MEDIA_CAMERA) {
                    app->camera_lease = lease;
                } else {
                    app->microphone_lease = lease;
                }
            }
        }
        break;
    case VT_IPC_TICK:
        if (app->running && app->manual_clock) {
            uint64_t next;
            status = replay_tick(app, vt_get64(payload), &next);
            if (status == 0) {
                vt_put64(data + 4, next);
                length += 8;
            }
        }
        break;
    case VT_IPC_CLOSE:
        if (app->pattern) {
            vt_pattern_ops.close(app->pattern);
            app->pattern = NULL;
        }
        app->closed = true;
        status = 0;
        break;
    default:
        return -1;
    }
    vt_put32(data, status != 0);
    return reply(app, id, data, length);
}

static int run(helper *app)
{
    uint64_t next = UINT64_MAX;
    while (!app->closed) {
        for (unsigned budget = 0; budget < 16 && !app->closed; budget++) {
            vt_ipc_rx *rx = &app->control;
            int ready = vt_ipc_read(VT_IPC_CONTROL_FD, rx, VT_IPC_OPEN, VT_IPC_TICK);
            if (ready < 0 || (ready == 1 && control_request(app, rx) != 0)) {
                return -1;
            }
            if (!ready) {
                break;
            }
            vt_ipc_consume(rx);
        }
        if (app->closed) {
            break;
        }
        if (receive_media(app) < 0) {
            return -1;
        }
        if (app->running && !app->manual_clock &&
            (next == UINT64_MAX || vt_ipc_now() >= next) &&
            vt_pattern_ops.step(app->pattern, vt_ipc_now(), &next) != 0) {
            return -1;
        }
        if (app->failed || vt_ipc_flush(VT_IPC_MEDIA_FD, &app->output) < 0) {
            return -1;
        }
        struct pollfd events[] = {
            {VT_IPC_CONTROL_FD, POLLIN, 0},
            {VT_IPC_MEDIA_FD, POLLIN | (vt_ipc_pending(&app->output) ? POLLOUT : 0), 0},
        };
        if (poll(events, 2, vt_ipc_poll_ms(next)) < 0 && errno != EINTR) {
            return -1;
        }
    }
    return 0;
}

int main(void)
{
    helper app = {0};
    int status = register_helper(&app) == 0 ? run(&app) : -1;
    if (app.pattern) {
        vt_pattern_ops.close(app.pattern);
    }
    free(app.pixels);
    vt_ipc_rx_free(&app.control);
    vt_ipc_rx_free(&app.media);
    vt_ipc_queue_free(&app.output);
    return status == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
