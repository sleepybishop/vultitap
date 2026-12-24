#include "host/session.h"

#include <stdlib.h>
#include <string.h>

struct vt_session {
    const vt_catalog_entry *catalog;
    size_t catalog_count;
    const vt_catalog_entry *entry;
    vt_app *app;
    vt_router router;
    uint64_t revision;

    bool video_pending;
    bool audio_pending;
    vt_video video;
    vt_audio audio;
    uint16_t pixels[VT_VIDEO_PIXELS];
    int16_t samples[VT_AUDIO_FRAMES * 2];
};

static bool valid_dimensions(uint32_t width, uint32_t height)
{
    return width != 0 && height != 0 && width <= VT_VIDEO_PIXELS / height;
}

static bool valid_manifest(const vt_manifest *manifest)
{
    if (!valid_dimensions(manifest->width, manifest->height) ||
        manifest->ticks_per_second == 0 || manifest->audio_rate == 0 ||
        manifest->endpoint_count > VT_MAX_ENDPOINTS) {
        return false;
    }
    for (size_t index = 0; index < manifest->endpoint_count; index++) {
        const vt_endpoint *endpoint = &manifest->endpoints[index];
        if (endpoint->seat == 0 || endpoint->endpoint == 0 ||
            endpoint->device < VT_DEVICE_GAMEPAD || endpoint->device > VT_DEVICE_POINTER) {
            return false;
        }
        for (size_t prior = 0; prior < index; prior++) {
            if (manifest->endpoints[prior].endpoint == endpoint->endpoint) {
                return false;
            }
        }
    }
    return true;
}

static void queue_video(void *context, uint64_t generation, const vt_video *frame)
{
    vt_session *session = context;
    const vt_manifest *manifest = &session->router.manifest;
    if (!session->entry || generation != session->router.generation || !frame ||
        !frame->pixels || frame->width != manifest->width || frame->height != manifest->height ||
        frame->pitch_bytes != frame->width * sizeof(*frame->pixels) ||
        frame->echo_count > VT_MAX_ENDPOINTS) {
        return;
    }
    memcpy(session->pixels, frame->pixels, frame->pitch_bytes * frame->height);
    session->video = *frame;
    session->video.pixels = session->pixels;
    session->video_pending = true;
}

static void queue_audio(void *context, uint64_t generation, const vt_audio *block)
{
    vt_session *session = context;
    if (!session->entry || generation != session->router.generation || !block ||
        !block->samples || block->frame_count == 0 || block->frame_count > VT_AUDIO_FRAMES) {
        return;
    }
    memcpy(session->samples, block->samples, block->frame_count * 2 * sizeof(*block->samples));
    session->audio = *block;
    session->audio.samples = session->samples;
    session->audio_pending = true;
}

static void retire_app(vt_session *session, uint64_t generation)
{
    const vt_app_ops_v1 *ops = session->entry ? session->entry->ops : NULL;
    vt_app *app = session->app;
    const vt_manifest manifest = session->router.manifest;

    session->entry = NULL;
    session->app = NULL;
    session->router = (vt_router){.generation = generation};
    session->revision++;
    session->video_pending = false;
    session->audio_pending = false;
    if (!ops) {
        return;
    }
    for (size_t index = 0; index < manifest.endpoint_count; index++) {
        uint32_t seat = manifest.endpoints[index].seat;
        size_t prior = 0;
        while (prior < index && manifest.endpoints[prior].seat != seat) {
            prior++;
        }
        if (prior == index) {
            ops->reset_seat(app, seat);
        }
    }
    ops->close(app);
}

static void fail_app(vt_session *session)
{
    uint64_t generation = session->router.generation;
    retire_app(session, generation + (generation < UINT64_MAX));
}

vt_session *vt_session_create(const vt_catalog_entry *catalog, size_t count)
{
    vt_session *session = calloc(1, sizeof(*session));
    if (session) {
        session->catalog = catalog;
        session->catalog_count = count;
    }
    return session;
}

void vt_session_destroy(vt_session *session)
{
    if (!session) {
        return;
    }
    retire_app(session, session->router.generation);
    free(session);
}

vt_session_view vt_session_status(const vt_session *session)
{
    const vt_router *router = &session->router;
    vt_session_view view = {.generation = router->generation, .revision = session->revision};
    if (session->entry) {
        view.app_id = session->entry->id;
        view.manifest = &router->manifest;
        for (size_t i = 0; i < router->manifest.endpoint_count; i++) {
            uint32_t seat = router->manifest.endpoints[i].seat;
            size_t first = 0;
            while (router->manifest.endpoints[first].seat != seat) {
                first++;
            }
            view.leases[i] = router->seats[first].lease;
        }
    }
    return view;
}

const vt_catalog_entry *vt_session_catalog(const vt_session *session, size_t *count)
{
    *count = session->catalog_count;
    return session->catalog;
}

vt_select_result vt_session_select(vt_session *session, const char *id)
{
    if (!id) {
        return VT_SELECT_UNKNOWN;
    }
    const vt_catalog_entry *entry = NULL;
    for (size_t index = 0; index < session->catalog_count; index++) {
        if (session->catalog[index].id && strcmp(id, session->catalog[index].id) == 0) {
            entry = &session->catalog[index];
            break;
        }
    }
    if (!entry) {
        return VT_SELECT_UNKNOWN;
    }

    const vt_app_ops_v1 *ops = entry->ops;
    if (!ops || ops->version != VT_APP_VERSION || !ops->open || !ops->describe ||
        !ops->input || !ops->reset_seat || !ops->step || !ops->close ||
        !valid_dimensions(entry->config.width, entry->config.height) ||
        session->router.generation == UINT64_MAX) {
        return VT_SELECT_INVALID;
    }

    uint64_t generation = session->router.generation + 1;
    retire_app(session, generation);

    const vt_outputs outputs = {session, queue_video, queue_audio, generation};
    vt_app *app = NULL;
    if (ops->open(&entry->config, &outputs, &app) != 0 || !app) {
        return VT_SELECT_FAILED;
    }
    vt_manifest manifest = {0};
    if (ops->describe(app, &manifest) != 0 || !valid_manifest(&manifest) ||
        ((manifest.camera || manifest.microphone) && (!ops->bind_media || !ops->media))) {
        ops->close(app);
        return VT_SELECT_FAILED;
    }

    session->router.manifest = manifest;
    session->app = app;
    session->entry = entry;
    return VT_SELECT_OK;
}

int vt_session_step(vt_session *session, uint64_t now_ns, uint64_t *next_wake_ns)
{
    *next_wake_ns = UINT64_MAX;
    if (!session->entry || session->entry->ops->step(session->app, now_ns, next_wake_ns) == 0) {
        return 0;
    }
    fail_app(session);
    *next_wake_ns = UINT64_MAX;
    return -1;
}

bool vt_session_claim(vt_session *session, uint64_t owner, uint32_t seat, vt_grant *grant)
{
    if (!vt_router_claim(&session->router, owner, seat, grant)) {
        return false;
    }
    session->revision++;
    return true;
}

static bool reset_input(vt_session *session, const vt_grant *grant)
{
    if (session->entry->ops->reset_seat(session->app, grant->seat) != 0) {
        fail_app(session);
        return false;
    }
    return true;
}

bool vt_session_neutralize(vt_session *session, uint64_t owner, const vt_grant *grant)
{
    return vt_router_owns_seat(&session->router, owner, grant) && reset_input(session, grant);
}

bool vt_session_release(vt_session *session, uint64_t owner, const vt_grant *grant)
{
    if (!vt_router_release(&session->router, owner, grant)) {
        return false;
    }
    session->revision++;
    return reset_input(session, grant);
}

bool vt_session_input(vt_session *session, uint64_t owner, const vt_grant *grant,
                      const vt_input *input)
{
    if (!vt_router_input(&session->router, owner, grant, input)) {
        return false;
    }
    if (!session->entry->ops->input(session->app, input)) {
        fail_app(session);
        return false;
    }
    return true;
}

bool vt_session_claim_media(vt_session *session, uint64_t owner, vt_media_endpoint endpoint,
                            vt_media_grant *grant)
{
    if (!vt_router_claim_media(&session->router, owner, endpoint, grant)) {
        return false;
    }
    if (session->entry->ops->bind_media(session->app, endpoint, grant->lease) != 0) {
        fail_app(session);
        return false;
    }
    return true;
}

bool vt_session_release_media(vt_session *session, uint64_t owner, const vt_media_grant *grant)
{
    if (!vt_router_release_media(&session->router, owner, grant)) {
        return false;
    }
    if (session->entry->ops->bind_media(session->app, grant->endpoint, 0) != 0) {
        fail_app(session);
        return false;
    }
    return true;
}

bool vt_session_media(vt_session *session, uint64_t owner, const vt_media_grant *grant,
                      const vt_media_input *input)
{
    return vt_router_media(&session->router, owner, grant, input) &&
           session->entry->ops->media(session->app, grant->lease, input);
}

void vt_session_disconnect(vt_session *session, uint64_t owner)
{
    if (!owner) {
        return;
    }
    vt_router *router = &session->router;
    for (size_t index = 0; index < router->manifest.endpoint_count; index++) {
        if (router->seats[index].owner == owner) {
            vt_grant grant = {router->generation, router->seats[index].lease,
                              router->manifest.endpoints[index].seat};
            if (!vt_session_release(session, owner, &grant)) {
                return;
            }
        }
    }
    for (size_t index = 0; index < 2; index++) {
        if (router->media[index].owner == owner) {
            vt_media_grant grant = {router->generation, router->media[index].lease,
                                    index == 0 ? VT_MEDIA_CAMERA : VT_MEDIA_MICROPHONE};
            if (!vt_session_release_media(session, owner, &grant)) {
                return;
            }
        }
    }
}

const vt_video *vt_session_take_video(vt_session *session, uint64_t *generation)
{
    if (!session->video_pending) {
        return NULL;
    }
    session->video_pending = false;
    *generation = session->router.generation;
    return &session->video;
}

const vt_audio *vt_session_take_audio(vt_session *session, uint64_t *generation)
{
    if (!session->audio_pending) {
        return NULL;
    }
    session->audio_pending = false;
    *generation = session->router.generation;
    return &session->audio;
}
