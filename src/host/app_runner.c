#define _POSIX_C_SOURCE 200809L

#include "host/app_runner.h"
#include "ipc/wire.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>

enum { INPUT_SLOTS = 512, AUDIO_SLOTS = 4 };

typedef struct {
    vt_video frame;
    uint16_t pixels[VT_VIDEO_PIXELS];
} picture;

typedef struct {
    vt_audio block;
    int16_t samples[VT_AUDIO_FRAMES * 2];
} sound;

typedef struct {
    uint64_t lease;
    vt_media_endpoint endpoint;
    const vt_media_input *input;
    bool ok;
} app_call;

typedef struct {
    void *data;
    size_t length;
    uint64_t restored_ns;
    bool load, ok;
} app_checkpoint;

struct vt_app_runner {
    const vt_catalog_entry *entry;
    vt_manifest_validator validate;
    vt_app *app;
    vt_manifest manifest;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    int fd;
    uint64_t generation;
    bool opened, initialized, stopping, failed;
    picture video[2];
    unsigned write_picture;
    bool video_ready;
    sound audio[AUDIO_SLOTS], borrowed_audio;
    size_t audio_head, audio_count;
    vt_input inputs[INPUT_SLOTS];
    size_t input_count;
    uint32_t resets[VT_MAX_ENDPOINTS];
    size_t reset_count;
    app_call *control;
    app_checkpoint *checkpoint;
    vt_app_thread_stats stats;
};

static void notify(const vt_app_runner *runner)
{
    int result;
    do {
        result = eventfd_write(runner->fd, 1);
    } while (result < 0 && errno == EINTR);
}

static void output_video(void *context, uint64_t generation, const vt_video *frame)
{
    vt_app_runner *runner = context;
    if (generation != runner->generation || !frame || !frame->pixels ||
        !frame->width || !frame->height || frame->width > VT_VIDEO_PIXELS / frame->height ||
        frame->width != runner->manifest.width || frame->height != runner->manifest.height ||
        frame->pitch_bytes != frame->width * sizeof(*frame->pixels) ||
        frame->echo_count > VT_MAX_ENDPOINTS) {
        return;
    }
    uint64_t captured = vt_ipc_now();
    pthread_mutex_lock(&runner->lock);
    if (runner->video_ready) {
        runner->stats.video_replaced++;
    }
    picture *slot = &runner->video[runner->write_picture];
    memcpy(slot->pixels, frame->pixels, frame->pitch_bytes * frame->height);
    slot->frame = *frame;
    slot->frame.pixels = slot->pixels;
    slot->frame.captured_ns = captured;
    runner->video_ready = true;
    pthread_mutex_unlock(&runner->lock);
    notify(runner);
}

static void output_audio(void *context, uint64_t generation, const vt_audio *block)
{
    vt_app_runner *runner = context;
    if (generation != runner->generation || !block || !block->samples ||
        !block->frame_count || block->frame_count > VT_AUDIO_FRAMES) {
        return;
    }
    pthread_mutex_lock(&runner->lock);
    if (runner->audio_count == AUDIO_SLOTS) {
        runner->audio_head = (runner->audio_head + 1) % AUDIO_SLOTS;
        runner->audio_count--;
        runner->stats.audio_dropped++;
    }
    sound *slot = &runner->audio[(runner->audio_head + runner->audio_count++) % AUDIO_SLOTS];
    memcpy(slot->samples, block->samples, block->frame_count * 2 * sizeof(*block->samples));
    slot->block = *block;
    slot->block.samples = slot->samples;
    pthread_mutex_unlock(&runner->lock);
    notify(runner);
}

static void remove_seat_inputs(vt_app_runner *runner, uint32_t seat)
{
    size_t kept = 0;
    for (size_t i = 0; i < runner->input_count; i++) {
        if (runner->inputs[i].seat != seat) {
            runner->inputs[kept++] = runner->inputs[i];
        }
    }
    runner->input_count = kept;
}

static void add_reset(vt_app_runner *runner, uint32_t seat)
{
    remove_seat_inputs(runner, seat);
    for (size_t i = 0; i < runner->reset_count; i++) {
        if (runner->resets[i] == seat) {
            return;
        }
    }
    if (runner->reset_count < VT_MAX_ENDPOINTS) {
        runner->resets[runner->reset_count++] = seat;
    }
}

static void close_app(vt_app_runner *runner)
{
    if (runner->app) {
        if (runner->opened) {
            for (size_t i = 0; i < runner->manifest.endpoint_count && i < VT_MAX_ENDPOINTS; i++) {
                uint32_t seat = runner->manifest.endpoints[i].seat;
                size_t j = 0;
                while (j < i && runner->manifest.endpoints[j].seat != seat) {
                    j++;
                }
                if (j == i) {
                    runner->entry->ops->reset_seat(runner->app, seat);
                }
            }
        }
        runner->entry->ops->close(runner->app);
    }
}

static bool run_control(vt_app_runner *runner, const app_call *call)
{
    const vt_app_ops_v1 *ops = runner->entry->ops;
    return call->input ? ops->media(runner->app, call->lease, call->input)
                       : ops->bind_media(runner->app, call->endpoint, call->lease) == 0;
}

static void *run_app(void *opaque)
{
    vt_app_runner *runner = opaque;
    const vt_app_ops_v1 *ops = runner->entry->ops;
    vt_outputs outputs = {runner, output_video, output_audio, runner->generation};
    if (ops->open(&runner->entry->config, &outputs, &runner->app) != 0) {
        runner->app = NULL;
    }
    bool ok = runner->app && ops->describe(runner->app, &runner->manifest) == 0 &&
              (!runner->validate || runner->validate(runner->entry, &runner->manifest));
    pthread_mutex_lock(&runner->lock);
    runner->opened = ok;
    runner->initialized = true;
    pthread_cond_broadcast(&runner->wake);
    uint64_t deadline = 0;
    while (ok && !runner->stopping) {
        uint64_t now = vt_ipc_now();
        if (!runner->reset_count && !runner->input_count && !runner->control &&
            !runner->checkpoint && now < deadline) {
            if (deadline == UINT64_MAX) {
                pthread_cond_wait(&runner->wake, &runner->lock);
            } else {
                struct timespec at = {.tv_sec = (time_t)(deadline / 1000000000),
                                      .tv_nsec = (long)(deadline % 1000000000)};
                pthread_cond_timedwait(&runner->wake, &runner->lock, &at);
            }
            continue;
        }
        size_t reset_count = runner->reset_count, input_count = runner->input_count;
        uint32_t resets[VT_MAX_ENDPOINTS];
        vt_input inputs[INPUT_SLOTS];
        memcpy(resets, runner->resets, reset_count * sizeof(*resets));
        memcpy(inputs, runner->inputs, input_count * sizeof(*inputs));
        runner->reset_count = runner->input_count = 0;
        app_call *call = runner->control;
        app_checkpoint *checkpoint = runner->checkpoint;
        pthread_mutex_unlock(&runner->lock);

        for (size_t i = 0; ok && i < reset_count; i++) {
            ok = ops->reset_seat(runner->app, resets[i]) == 0;
        }
        for (size_t i = 0; ok && i < input_count; i++) {
            ok = ops->input(runner->app, &inputs[i]);
        }
        bool control_ok = ok && call && run_control(runner, call);
        if (checkpoint) {
            if (ok && checkpoint->load) {
                checkpoint->ok = ops->restore(runner->app, checkpoint->data, checkpoint->length);
            } else if (ok) {
                checkpoint->data = ops->snapshot(runner->app, &checkpoint->length);
                checkpoint->ok = checkpoint->data != NULL;
            }
            pthread_mutex_lock(&runner->lock);
            if (checkpoint->ok && checkpoint->load) {
                checkpoint->restored_ns = vt_ipc_now();
                runner->video_ready = false;
                runner->audio_head = runner->audio_count = 0;
            }
            runner->checkpoint = NULL;
            pthread_cond_broadcast(&runner->wake);
            pthread_mutex_unlock(&runner->lock);
        }
        now = vt_ipc_now();
        bool step = ok && (now >= deadline ||
                           (deadline == UINT64_MAX && (input_count || reset_count || call)));
        uint64_t step_ns = 0, late = 0;
        if (step) {
            late = deadline && now >= deadline ? now - deadline : 0;
            ok = ops->step(runner->app, now, &deadline) == 0;
            step_ns = vt_ipc_now() - now;
        }

        pthread_mutex_lock(&runner->lock);
        if (call) {
            call->ok = control_ok;
            runner->control = NULL;
            pthread_cond_broadcast(&runner->wake);
        }
        if (step) {
            runner->stats.steps++;
            runner->stats.step_ns += step_ns;
            if (late > runner->stats.late_ns_max) {
                runner->stats.late_ns_max = late;
            }
        }
    }
    runner->failed = !ok;
    pthread_cond_broadcast(&runner->wake);
    pthread_mutex_unlock(&runner->lock);
    notify(runner);
    close_app(runner);
    return NULL;
}

vt_app_runner *vt_app_runner_open(const vt_catalog_entry *entry, uint64_t generation, int wake_fd,
                                  vt_manifest_validator validate, vt_manifest *manifest)
{
    vt_app_runner *runner = calloc(1, sizeof(*runner));
    if (!runner) {
        return NULL;
    }
    runner->entry = entry;
    runner->validate = validate;
    runner->generation = generation;
    runner->fd = wake_fd;
    if (pthread_mutex_init(&runner->lock, NULL) != 0) {
        free(runner);
        return NULL;
    }
    pthread_condattr_t attr;
    bool have_attr = pthread_condattr_init(&attr) == 0;
    bool have_cond = have_attr && pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
                     pthread_cond_init(&runner->wake, &attr) == 0;
    if (have_attr) {
        pthread_condattr_destroy(&attr);
    }
    if (!have_cond) {
        pthread_mutex_destroy(&runner->lock);
        free(runner);
        return NULL;
    }
    if (pthread_create(&runner->thread, NULL, run_app, runner) != 0) {
        pthread_cond_destroy(&runner->wake);
        pthread_mutex_destroy(&runner->lock);
        free(runner);
        return NULL;
    }
    pthread_mutex_lock(&runner->lock);
    while (!runner->initialized) {
        pthread_cond_wait(&runner->wake, &runner->lock);
    }
    bool opened = runner->opened;
    *manifest = runner->manifest;
    pthread_mutex_unlock(&runner->lock);
    if (!opened) {
        vt_app_runner_close(runner);
        return NULL;
    }
    return runner;
}

void vt_app_runner_close(vt_app_runner *runner)
{
    if (!runner) {
        return;
    }
    pthread_mutex_lock(&runner->lock);
    runner->stopping = true;
    pthread_cond_broadcast(&runner->wake);
    pthread_mutex_unlock(&runner->lock);
    pthread_join(runner->thread, NULL);
    pthread_cond_destroy(&runner->wake);
    pthread_mutex_destroy(&runner->lock);
    free(runner);
}

bool vt_app_runner_failed(vt_app_runner *runner)
{
    pthread_mutex_lock(&runner->lock);
    bool failed = runner->failed;
    pthread_mutex_unlock(&runner->lock);
    return failed;
}

bool vt_app_runner_inputs(vt_app_runner *runner, const vt_input *inputs, size_t count)
{
    pthread_mutex_lock(&runner->lock);
    bool accepted = !runner->failed && count <= INPUT_SLOTS - runner->input_count;
    if (accepted) {
        memcpy(runner->inputs + runner->input_count, inputs, count * sizeof(*inputs));
        runner->input_count += count;
    } else if (!runner->failed) {
        runner->stats.input_dropped += count;
        add_reset(runner, inputs[0].seat);
    }
    pthread_cond_broadcast(&runner->wake);
    pthread_mutex_unlock(&runner->lock);
    return accepted;
}

bool vt_app_runner_reset(vt_app_runner *runner, uint32_t seat)
{
    pthread_mutex_lock(&runner->lock);
    bool up = !runner->failed;
    if (up) {
        add_reset(runner, seat);
        pthread_cond_broadcast(&runner->wake);
    }
    pthread_mutex_unlock(&runner->lock);
    return up;
}

static bool call_app(vt_app_runner *runner, app_call *call)
{
    pthread_mutex_lock(&runner->lock);
    if (!runner->failed) {
        runner->control = call;
        pthread_cond_broadcast(&runner->wake);
        while (runner->control && !runner->failed) {
            pthread_cond_wait(&runner->wake, &runner->lock);
        }
        runner->control = NULL;
    }
    pthread_mutex_unlock(&runner->lock);
    return call->ok;
}

bool vt_app_runner_bind_media(vt_app_runner *runner, vt_media_endpoint endpoint, uint64_t lease)
{
    return call_app(runner, &(app_call){.endpoint = endpoint, .lease = lease});
}

bool vt_app_runner_media(vt_app_runner *runner, uint64_t lease, const vt_media_input *input)
{
    return call_app(runner, &(app_call){.lease = lease, .input = input});
}

bool vt_app_runner_checkpoint(vt_app_runner *runner, void **data, size_t *length, bool load,
                              uint64_t *restored_ns)
{
    app_checkpoint checkpoint = {.data = *data, .length = *length, .load = load};
    pthread_mutex_lock(&runner->lock);
    if (!runner->failed) {
        runner->checkpoint = &checkpoint;
        pthread_cond_broadcast(&runner->wake);
        while (runner->checkpoint && !runner->failed) {
            pthread_cond_wait(&runner->wake, &runner->lock);
        }
        runner->checkpoint = NULL;
    }
    pthread_mutex_unlock(&runner->lock);
    *data = checkpoint.data;
    *length = checkpoint.length;
    if (restored_ns) {
        *restored_ns = checkpoint.restored_ns;
    }
    return checkpoint.ok;
}

const vt_video *vt_app_runner_take_video(vt_app_runner *runner)
{
    const vt_video *frame = NULL;
    pthread_mutex_lock(&runner->lock);
    if (runner->video_ready) {
        frame = &runner->video[runner->write_picture].frame;
        runner->write_picture ^= 1;
        runner->video_ready = false;
    }
    pthread_mutex_unlock(&runner->lock);
    return frame;
}

const vt_audio *vt_app_runner_take_audio(vt_app_runner *runner)
{
    const vt_audio *block = NULL;
    pthread_mutex_lock(&runner->lock);
    if (runner->audio_count) {
        runner->borrowed_audio = runner->audio[runner->audio_head];
        runner->borrowed_audio.block.samples = runner->borrowed_audio.samples;
        block = &runner->borrowed_audio.block;
        runner->audio_head = (runner->audio_head + 1) % AUDIO_SLOTS;
        runner->audio_count--;
    }
    pthread_mutex_unlock(&runner->lock);
    return block;
}

bool vt_app_runner_audio_pending(vt_app_runner *runner)
{
    pthread_mutex_lock(&runner->lock);
    bool pending = runner->audio_count != 0;
    pthread_mutex_unlock(&runner->lock);
    return pending;
}

vt_app_thread_stats vt_app_runner_get_stats(vt_app_runner *runner)
{
    pthread_mutex_lock(&runner->lock);
    vt_app_thread_stats stats = runner->stats;
    pthread_mutex_unlock(&runner->lock);
    return stats;
}
