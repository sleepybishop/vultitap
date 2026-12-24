#include "fabric/qlinq_session.h"
#include "ipc/codec.h"

#include <stdlib.h>
#include <string.h>
#include <zstd.h>

enum {
    VERSION = 3, STATE = 1, DECISION = 2, CATALOG = 3, INPUT = 4, REFRESH = 5,
    COMPACT_VIDEO = 6, VIDEO_ZSTD_KIND = 0x8001,
    STATE_PREFIX = 21 + 8 * VT_MAX_ENDPOINTS, REFRESH_SIZE = 32,
};
static const uint64_t neutral_after_ns = UINT64_C(150000000);
static const uint64_t revoke_after_ns = UINT64_C(2000000000);

const qlinq_stream_config_t vt_net_state_stream = {
    .name = "session/state", .content_type = QLINQ_CONTENT_DATA, .delivery = QLINQ_DELIVERY_RELIABLE,
};
const qlinq_stream_config_t vt_net_request_stream = {
    .name = "session/request", .content_type = QLINQ_CONTENT_DATA, .delivery = QLINQ_DELIVERY_RELIABLE,
};
const qlinq_stream_config_t vt_net_pad_stream = {
    .name = "input/state", .content_type = QLINQ_CONTENT_DATA, .delivery = QLINQ_DELIVERY_DATAGRAM,
};
const qlinq_stream_config_t vt_net_events_stream = {
    .name = "input/events", .content_type = QLINQ_CONTENT_DATA, .delivery = QLINQ_DELIVERY_RELIABLE,
};
const qlinq_stream_config_t vt_net_video_stream = {
    .name = "video/main", .content_type = QLINQ_CONTENT_VIDEO, .delivery = QLINQ_DELIVERY_RELIABLE,
};
const qlinq_stream_config_t vt_net_compact_video_stream = {
    .name = "video/compact", .content_type = QLINQ_CONTENT_VIDEO, .delivery = QLINQ_DELIVERY_RELIABLE,
};
const qlinq_stream_config_t vt_net_audio_stream = {
    .name = "audio/main", .content_type = QLINQ_CONTENT_AUDIO, .delivery = QLINQ_DELIVERY_RELIABLE,
};

typedef struct {
    uint32_t peer_id;
    bool pending;
    vt_net_decision decision;
} participant;

typedef struct {
    vt_grant grant;
    uint64_t owner, refreshed_at, refresh_sequence;
    bool neutralized;
} input_lease;

struct vt_net_host {
    vt_session *session;
    qlinq_endpoint_t *listener;
    qlinq_stream_t *state, *request, *pad, *events, *video, *compact_video, *audio;
    participant peers[QLINQ_MAX_CONNECTIONS];
    input_lease input_leases[VT_MAX_ENDPOINTS];
    uint64_t published_revision;
    uint64_t state_sequence, video_sequence, audio_sequence;
    bool state_pending;
    bool catalog_pending, compact_pending;
    vt_invites *invites;
    vt_ipc_tx media;
    ZSTD_CCtx *compressor;
    uint8_t *compressed;
};

static bool admit_member(void *context, uint32_t peer_id, qlinq_bytes_t credential)
{
    return vt_invites_admit(context, peer_id, credential.data, credential.size, vt_ipc_now());
}

static vt_net_host *open_host(qlinq_context_t *context, const qlinq_endpoint_config_t *config,
                              vt_session *session, vt_invites *invites)
{
    vt_net_host *host = calloc(1, sizeof(*host));
    if (!host) {
        return NULL;
    }
    host->session = session;
    host->state_pending = true;
    host->invites = invites;
    host->catalog_pending = invites != NULL;
    host->compact_pending = true;
    host->listener = invites ? qlinq_listen_with_admission(context, config, admit_member, invites)
                             : qlinq_listen(context, config);
    if (host->listener) {
        host->state = qlinq_publish(host->listener, &vt_net_state_stream);
        host->request = qlinq_subscribe(host->listener, &vt_net_request_stream);
        host->pad = qlinq_subscribe(host->listener, &vt_net_pad_stream);
        host->events = qlinq_subscribe(host->listener, &vt_net_events_stream);
        host->video = qlinq_publish(host->listener, &vt_net_video_stream);
        host->compact_video = qlinq_publish(host->listener, &vt_net_compact_video_stream);
        host->audio = qlinq_publish(host->listener, &vt_net_audio_stream);
    }
    if (!host->state || !host->request || !host->pad || !host->events || !host->video || !host->compact_video ||
        !host->audio) {
        vt_net_host_close(host);
        return NULL;
    }
    return host;
}

vt_net_host *vt_net_host_open(qlinq_context_t *context, const qlinq_endpoint_config_t *config,
                              vt_session *session)
{
    return open_host(context, config, session, NULL);
}

vt_net_host *vt_net_host_open_invites(qlinq_context_t *context, const qlinq_endpoint_config_t *config,
                                     vt_session *session, vt_invites *invites)
{
    return invites ? open_host(context, config, session, invites) : NULL;
}

void vt_net_host_close(vt_net_host *host)
{
    if (host) {
        if (host->listener) {
            for (size_t i = 0; i < QLINQ_MAX_CONNECTIONS; i++) {
                vt_session_disconnect(host->session, host->peers[i].peer_id);
                if (host->invites) {
                    vt_invites_detach(host->invites, host->peers[i].peer_id);
                }
            }
            qlinq_endpoint_close(host->listener);
        }
        free(host->media.bytes);
        ZSTD_freeCCtx(host->compressor);
        free(host->compressed);
        free(host);
    }
}

static void put_grant(uint8_t *bytes, const vt_grant *grant)
{
    vt_put64(bytes, grant->generation);
    vt_put32(bytes + 8, grant->seat);
    vt_put64(bytes + 12, grant->lease);
}

static vt_grant get_grant(const uint8_t *bytes)
{
    return (vt_grant){
        .generation = vt_get64(bytes), .seat = vt_get32(bytes + 8), .lease = vt_get64(bytes + 12),
    };
}

void vt_net_encode_request(uint8_t bytes[VT_NET_REQUEST_SIZE], const vt_net_request *request)
{
    memset(bytes, 0, VT_NET_REQUEST_SIZE);
    vt_put16(bytes, VERSION);
    vt_put16(bytes + 2, (uint16_t)request->operation);
    vt_put64(bytes + 4, request->participant);
    vt_put64(bytes + 12, request->id);
    put_grant(bytes + 20, &request->grant);
}

static bool decode_request(const qlinq_record_t *record, vt_net_request *request)
{
    const uint8_t *bytes = record->data;
    if (!bytes || record->size != VT_NET_REQUEST_SIZE || vt_get16(bytes) != VERSION) {
        return false;
    }
    *request = (vt_net_request){
        .operation = (vt_net_operation)vt_get16(bytes + 2), .participant = vt_get64(bytes + 4),
        .id = vt_get64(bytes + 12), .grant = get_grant(bytes + 20),
    };
    if (!request->id || !request->participant) {
        return false;
    }
    switch (request->operation) {
    case VT_NET_CLAIM:
        return !request->grant.lease;
    case VT_NET_RELEASE:
        return true;
    }
    return false;
}

qlinq_send_result_t vt_net_send_input(qlinq_stream_t *stream, const vt_grant *grant,
                                      const vt_input *input)
{
    uint8_t bytes[VT_NET_INPUT_SIZE];
    vt_put16(bytes, VERSION);
    vt_put16(bytes + 2, INPUT);
    put_grant(bytes + 4, grant);
    vt_ipc_encode_input(bytes + 24, input);
    qlinq_record_t record = {
        .sequence = input->sequence, .group_id = grant->generation,
        .data = bytes, .size = sizeof(bytes),
    };
    return qlinq_stream_send(stream, &record);
}

qlinq_send_result_t vt_net_send_refresh(qlinq_stream_t *stream, const vt_grant *grant,
                                        uint64_t sequence)
{
    uint8_t bytes[REFRESH_SIZE];
    vt_put16(bytes, VERSION);
    vt_put16(bytes + 2, REFRESH);
    put_grant(bytes + 4, grant);
    vt_put64(bytes + 24, sequence);
    qlinq_record_t record = {
        .sequence = sequence, .group_id = grant->generation,
        .data = bytes, .size = sizeof(bytes),
    };
    return qlinq_stream_send(stream, &record);
}

bool vt_net_decode_decision(const qlinq_record_t *record, vt_net_decision *decision)
{
    const uint8_t *bytes = record->data;
    if (!bytes || record->size != VT_NET_DECISION_SIZE || vt_get16(bytes) != VERSION ||
        vt_get16(bytes + 2) != DECISION || vt_get32(bytes + 40) > 1) {
        return false;
    }
    *decision = (vt_net_decision){
        .participant = vt_get64(bytes + 4), .id = vt_get64(bytes + 12),
        .grant = get_grant(bytes + 20), .accepted = vt_get32(bytes + 40) == 1,
    };
    return true;
}

bool vt_net_decode_catalog(const qlinq_record_t *record, vt_net_catalog *catalog)
{
    const uint8_t *bytes = record->data;
    if (!bytes || record->size < 5 || vt_get16(bytes) != VERSION ||
        vt_get16(bytes + 2) != CATALOG || bytes[4] > VT_NET_CATALOG_MAX) {
        return false;
    }
    vt_net_catalog decoded = {.count = bytes[4]};
    size_t offset = 5;
    for (size_t i = 0; i < decoded.count; i++) {
        if (offset == record->size) {
            return false;
        }
        size_t length = bytes[offset++];
        if (!length || length > VT_NET_APP_ID_MAX || length > record->size - offset ||
            memchr(bytes + offset, 0, length)) {
            return false;
        }
        for (size_t j = 0; j < length; j++) {
            if (bytes[offset + j] < 32 || bytes[offset + j] > 126) {
                return false;
            }
        }
        memcpy(decoded.entries[i], bytes + offset, length);
        offset += length;
    }
    if (offset != record->size) {
        return false;
    }
    *catalog = decoded;
    return true;
}

bool vt_net_advertises_compact_video(const qlinq_record_t *record)
{
    const uint8_t *bytes = record->data;
    return bytes && record->size == 4 && vt_get16(bytes) == VERSION &&
           vt_get16(bytes + 2) == COMPACT_VIDEO;
}

bool vt_net_decode_state(const qlinq_record_t *record, vt_net_state *state)
{
    const uint8_t *bytes = record->data;
    if (!bytes || record->size < STATE_PREFIX || vt_get16(bytes) != VERSION ||
        vt_get16(bytes + 2) != STATE) {
        return false;
    }
    size_t length = bytes[20];
    if (length > VT_NET_APP_ID_MAX || length > record->size - STATE_PREFIX ||
        memchr(bytes + STATE_PREFIX, '\0', length)) {
        return false;
    }
    *state = (vt_net_state){
        .generation = vt_get64(bytes + 4), .revision = vt_get64(bytes + 12),
    };
    memcpy(state->app_id, bytes + STATE_PREFIX, length);
    size_t offset = STATE_PREFIX + length;
    if (length ? !vt_ipc_decode_manifest(bytes + offset, record->size - offset, &state->manifest)
               : record->size != offset) {
        return false;
    }
    for (size_t i = 0; i < state->manifest.endpoint_count; i++) {
        state->leases[i] = vt_get64(bytes + 21 + i * 8);
        if (state->leases[i]) {
            state->occupied_endpoints |= UINT32_C(1) << i;
        }
    }
    return true;
}

bool vt_net_media_current(const vt_net_state *state, const qlinq_event_t *event)
{
    const uint8_t *bytes = event->record.data;
    if (event->type != QLINQ_EVENT_RECORD || !state->app_id[0] || !bytes ||
        event->record.size < VT_IPC_HEADER || vt_get16(bytes + 4) != VT_IPC_VERSION ||
        vt_get64(bytes + 8) != state->generation || vt_get64(bytes + 16) != 0 ||
        vt_get32(bytes) != event->record.size - VT_IPC_HEADER) {
        return false;
    }
    uint16_t kind = vt_get16(bytes + 6);
    return (event->content_type == QLINQ_CONTENT_VIDEO && (kind == VT_IPC_VIDEO || kind == VIDEO_ZSTD_KIND)) ||
           (event->content_type == QLINQ_CONTENT_AUDIO && kind == VT_IPC_AUDIO);
}

bool vt_net_decode_video(const vt_net_state *state, const qlinq_event_t *event,
                         uint8_t scratch[VT_NET_VIDEO_PAYLOAD_MAX], uint16_t *pixels, vt_video *frame)
{
    const vt_manifest *manifest = &state->manifest;
    if (event->content_type != QLINQ_CONTENT_VIDEO || !vt_net_media_current(state, event) ||
        !manifest->width || !manifest->height || manifest->width > VT_VIDEO_PIXELS / manifest->height ||
        manifest->endpoint_count > VT_MAX_ENDPOINTS) {
        return false;
    }
    const uint8_t *bytes = event->record.data;
    vt_ipc_rx rx = {.header.kind = VT_IPC_VIDEO, .header.length = vt_get32(bytes),
                    .payload = (uint8_t *)bytes + VT_IPC_HEADER};
    size_t expected = 28 + 12 * manifest->endpoint_count +
                      2 * (size_t)manifest->width * manifest->height;
    if (vt_get16(bytes + 6) == VIDEO_ZSTD_KIND) {
        if (rx.header.length >= expected ||
            ZSTD_decompress(scratch, expected, rx.payload, rx.header.length) != expected) {
            return false;
        }
        rx.payload = scratch;
        rx.header.length = (uint32_t)expected;
    }
    return rx.header.length == expected && vt_ipc_decode_video(&rx, manifest, pixels, frame);
}

static participant *find_peer(vt_net_host *host, uint32_t id)
{
    if (id) {
        for (size_t i = 0; i < QLINQ_MAX_CONNECTIONS; i++) {
            if (host->peers[i].peer_id == id) {
                return &host->peers[i];
            }
        }
    }
    return NULL;
}

static void close_peer(vt_net_host *host, uint32_t peer_id, const char *reason)
{
    if (peer_id) {
        qlinq_endpoint_disconnect_peer(host->listener, peer_id, reason);
        vt_session_disconnect(host->session, peer_id);
        participant *peer = find_peer(host, peer_id);
        if (peer) {
            *peer = (participant){0};
        }
    }
}

static void close_displaced_peers(vt_net_host *host)
{
    if (host->invites) {
        for (size_t i = 0; i < VT_MEMBERSHIP_CAPACITY; i++) {
            vt_membership *member = &host->invites->members[i];
            if (member->displaced_peer) {
                close_peer(host, member->displaced_peer, "membership reattached");
                member->displaced_peer = 0;
            }
        }
    }
}

bool vt_net_host_remove_member(vt_net_host *host, uint32_t member_id)
{
    if (!host || !host->invites) {
        return false;
    }
    close_displaced_peers(host);
    uint32_t peer_id;
    if (!vt_invites_remove(host->invites, member_id, &peer_id)) {
        return false;
    }
    close_peer(host, peer_id, "membership removed");
    return true;
}

static bool can_play(const vt_net_host *host, uint32_t peer_id)
{
    const vt_membership *member = host->invites ? vt_invites_member(host->invites, peer_id) : NULL;
    return !host->invites || (member && member->player);
}

static size_t seat_index(vt_session_view view, uint32_t seat)
{
    if (view.manifest) {
        for (size_t i = 0; i < view.manifest->endpoint_count; i++) {
            if (view.manifest->endpoints[i].seat == seat) {
                return i;
            }
        }
    }
    return VT_MAX_ENDPOINTS;
}

uint64_t vt_net_host_expire_inputs(vt_net_host *host, uint64_t now_ns)
{
    uint64_t wake = UINT64_MAX;
    for (size_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
        input_lease *lease = &host->input_leases[i];
        if (!lease->owner) {
            continue;
        }
        vt_session_view view = vt_session_status(host->session);
        if (lease->grant.generation != view.generation || lease->grant.lease != view.leases[i]) {
            *lease = (input_lease){0};
            continue;
        }

        uint64_t revoke_at = lease->refreshed_at + revoke_after_ns;
        uint64_t neutral_at = lease->refreshed_at + neutral_after_ns;
        if (now_ns >= revoke_at) {
            vt_session_release(host->session, lease->owner, &lease->grant);
            *lease = (input_lease){0};
        } else {
            if (!lease->neutralized && now_ns >= neutral_at) {
                if (!vt_session_neutralize(host->session, lease->owner, &lease->grant)) {
                    *lease = (input_lease){0};
                    continue;
                }
                lease->neutralized = true;
            }
            uint64_t deadline = lease->neutralized ? revoke_at : neutral_at;
            if (deadline < wake) {
                wake = deadline;
            }
        }
    }
    return wake;
}

static bool seat_has_pad(vt_session_view view, uint32_t seat)
{
    for (size_t i = 0; i < view.manifest->endpoint_count; i++) {
        const vt_endpoint *endpoint = &view.manifest->endpoints[i];
        if (endpoint->seat == seat && endpoint->device == VT_DEVICE_GAMEPAD) {
            return true;
        }
    }
    return false;
}

static void handle_input(vt_net_host *host, const qlinq_event_t *event, uint64_t now_ns)
{
    const uint8_t *bytes = event->record.data;
    if (!find_peer(host, event->peer_id) || !can_play(host, event->peer_id) ||
        !bytes || event->record.size < REFRESH_SIZE || vt_get16(bytes) != VERSION) {
        return;
    }
    vt_grant grant = get_grant(bytes + 4);
    vt_session_view view = vt_session_status(host->session);
    size_t index = seat_index(view, grant.seat);
    if (index == VT_MAX_ENDPOINTS || grant.generation != view.generation ||
        !grant.lease || grant.lease != view.leases[index]) {
        return;
    }
    input_lease *lease = &host->input_leases[index];
    if (lease->owner != event->peer_id) {
        return;
    }

    uint16_t kind = vt_get16(bytes + 2);
    if (kind == REFRESH) {
        if (event->stream == host->pad && event->record.size == REFRESH_SIZE &&
            !seat_has_pad(view, grant.seat)) {
            uint64_t sequence = vt_get64(bytes + 24);
            if (sequence > lease->refresh_sequence) {
                lease->refresh_sequence = sequence;
                lease->refreshed_at = now_ns;
                lease->neutralized = false;
            }
        }
        return;
    }

    vt_input input;
    if (kind != INPUT || event->record.size != VT_NET_INPUT_SIZE ||
        !vt_ipc_decode_input(bytes + 24, &input)) {
        return;
    }
    bool gamepad = input.device == VT_DEVICE_GAMEPAD;
    if ((event->stream == host->pad) != gamepad || (lease->neutralized && !gamepad)) {
        return;
    }
    if (vt_session_input(host->session, event->peer_id, &grant, &input) && gamepad) {
        lease->refreshed_at = now_ns;
        lease->neutralized = false;
    }
}

static void handle_request(vt_net_host *host, const qlinq_event_t *event, uint64_t now_ns)
{
    vt_net_request request;
    if (!decode_request(&event->record, &request)) {
        return;
    }
    participant *peer = find_peer(host, event->peer_id);
    if (!peer || (peer->decision.participant && peer->decision.participant != request.participant) ||
        request.id < peer->decision.id) {
        return;
    }
    if (request.id == peer->decision.id) {
        peer->pending = true;
        return;
    }
    if (peer->pending) {
        return; /* one outstanding decision per authenticated peer */
    }
    for (size_t i = 0; i < QLINQ_MAX_CONNECTIONS; i++) {
        if (&host->peers[i] != peer && host->peers[i].decision.participant == request.participant) {
            return;
        }
    }

    bool player = can_play(host, event->peer_id);
    vt_grant grant = request.grant;
    bool accepted = false;
    switch (request.operation) {
    case VT_NET_CLAIM: {
        vt_session_view view = vt_session_status(host->session);
        size_t index = seat_index(view, grant.seat);
        accepted = player && index < VT_MAX_ENDPOINTS && grant.generation == view.generation &&
                   vt_session_claim(host->session, event->peer_id, grant.seat, &grant);
        if (accepted) {
            host->input_leases[index] = (input_lease){
                .grant = grant, .owner = event->peer_id, .refreshed_at = now_ns,
            };
        }
        break;
    }
    case VT_NET_RELEASE:
        accepted = player && vt_session_release(host->session, event->peer_id, &grant);
        break;
    }
    peer->decision = (vt_net_decision){
        request.participant, request.id, accepted ? grant : (vt_grant){0}, accepted,
    };
    peer->pending = true;
}

void vt_net_host_event(vt_net_host *host, const qlinq_event_t *event)
{
    if (event->endpoint != host->listener || !event->peer_id) {
        return;
    }
    if (event->type == QLINQ_EVENT_PEER_READY) {
        close_displaced_peers(host);
        if (!find_peer(host, event->peer_id)) {
            for (size_t i = 0; i < QLINQ_MAX_CONNECTIONS; i++) {
                if (!host->peers[i].peer_id) {
                    host->peers[i].peer_id = event->peer_id;
                    break;
                }
            }
        }
    } else if (event->type == QLINQ_EVENT_PEER_DISCONNECTED) {
        if (host->invites) {
            vt_invites_detach(host->invites, event->peer_id);
        }
        participant *peer = find_peer(host, event->peer_id);
        if (peer) {
            vt_session_disconnect(host->session, event->peer_id);
            *peer = (participant){0};
        }
    } else if (event->type == QLINQ_EVENT_SUBSCRIBER_JOINED && event->stream == host->state) {
        host->state_pending = true;
        host->catalog_pending = host->invites != NULL;
        host->compact_pending = true;
    } else if (event->type == QLINQ_EVENT_RECORD) {
        uint64_t now_ns = vt_ipc_now();
        vt_net_host_expire_inputs(host, now_ns);
        if (event->stream == host->request) {
            handle_request(host, event, now_ns);
        } else if (event->stream == host->pad || event->stream == host->events) {
            handle_input(host, event, now_ns);
        }
    }
}

/* only WOULD_BLOCK can be retried with the same sequence; a new subscriber
 * triggers a fresh snapshot even if nobody listened on the first attempt */
static int send_control(vt_net_host *host, const uint8_t *bytes, size_t length, uint64_t generation)
{
    uint64_t sequence = host->state_sequence + 1;
    qlinq_record_t record = {
        .sequence = sequence, .group_id = generation, .data = bytes, .size = length,
    };
    switch (qlinq_stream_send(host->state, &record)) {
    case QLINQ_SEND_SENT: case QLINQ_SEND_BUFFERED:
    case QLINQ_SEND_PARTIAL: case QLINQ_SEND_NO_SUBSCRIBERS:
        host->state_sequence = sequence;
        return 1;
    case QLINQ_SEND_WOULD_BLOCK:
        return 0;
    default:
        return -1;
    }
}

static int publish_state(vt_net_host *host, vt_session_view view)
{
    uint8_t bytes[STATE_PREFIX + VT_NET_APP_ID_MAX + VT_IPC_CONTROL_MAX] = {0};
    size_t length = view.app_id ? strlen(view.app_id) : 0;
    if (length > VT_NET_APP_ID_MAX) {
        return -1;
    }
    vt_put16(bytes, VERSION);
    vt_put16(bytes + 2, STATE);
    vt_put64(bytes + 4, view.generation);
    vt_put64(bytes + 12, view.revision);
    bytes[20] = (uint8_t)length;
    for (size_t i = 0; i < VT_MAX_ENDPOINTS; i++) {
        vt_put64(bytes + 21 + i * 8, view.leases[i]);
    }
    size_t size = STATE_PREFIX + length;
    if (length) {
        memcpy(bytes + STATE_PREFIX, view.app_id, length);
        size += vt_ipc_encode_manifest(bytes + size, view.manifest);
    }
    return send_control(host, bytes, size, view.generation);
}

static int publish_catalog(vt_net_host *host, uint64_t generation)
{
    uint8_t bytes[5 + (1 + VT_NET_APP_ID_MAX) * VT_NET_CATALOG_MAX];
    size_t count;
    const vt_catalog_entry *entries = vt_session_catalog(host->session, &count);
    vt_put16(bytes, VERSION);
    vt_put16(bytes + 2, CATALOG);
    bytes[4] = 0;
    size_t size = 5;
    for (size_t i = 0; i < count && bytes[4] < VT_NET_CATALOG_MAX; i++) {
        const char *id = entries[i].id;
        size_t length = id ? strlen(id) : 0;
        if (length && length <= VT_NET_APP_ID_MAX) {
            bytes[size++] = (uint8_t)length;
            memcpy(bytes + size, id, length);
            size += length;
            bytes[4]++;
        }
    }
    return send_control(host, bytes, size, generation);
}

static int publish_decisions(vt_net_host *host, uint64_t generation)
{
    for (size_t i = 0; i < QLINQ_MAX_CONNECTIONS; i++) {
        participant *peer = &host->peers[i];
        if (!peer->pending) {
            continue;
        }
        vt_net_decision *decision = &peer->decision;
        uint8_t bytes[VT_NET_DECISION_SIZE];
        vt_put16(bytes, VERSION);
        vt_put16(bytes + 2, DECISION);
        vt_put64(bytes + 4, decision->participant);
        vt_put64(bytes + 12, decision->id);
        put_grant(bytes + 20, &decision->grant);
        vt_put32(bytes + 40, (uint32_t)decision->accepted);
        int sent = send_control(host, bytes, sizeof(bytes), generation);
        if (sent <= 0) {
            return sent;
        }
        peer->pending = false;
    }
    return 1;
}

static bool has_subscribers(qlinq_stream_t *stream)
{
    qlinq_stream_stats_t stats;
    return qlinq_stream_get_stats(stream, &stats) && stats.subscribers;
}

static bool send_media(qlinq_stream_t *stream, const uint8_t *bytes, size_t length,
                       uint64_t sequence, uint64_t generation)
{
    qlinq_record_t record = {
        .sequence = sequence, .group_id = generation,
        .data = bytes, .size = length, .keyframe = true,
    };
    qlinq_send_result_t result = qlinq_stream_send_independent(stream, &record);
    /* media has no application backlog; the following tick supersedes it */
    return result != QLINQ_SEND_INVALID && result != QLINQ_SEND_FAILED;
}

static bool send_video(vt_net_host *host, uint64_t generation, const vt_video *video)
{
    bool raw = has_subscribers(host->video);
    bool compact = has_subscribers(host->compact_video);
    if (!raw && !compact) {
        return true;
    }
    if (!vt_ipc_encode_video(&host->media, generation, 0, video)) {
        return false;
    }
    uint64_t sequence = ++host->video_sequence;
    if (raw && !send_media(host->video, host->media.bytes, host->media.length, sequence, generation)) {
        return false;
    }
    if (!compact) {
        return true;
    }
    if (!host->compressor) {
        host->compressor = ZSTD_createCCtx();
    }
    if (!host->compressed) {
        host->compressed = malloc(VT_IPC_HEADER + VT_NET_VIDEO_PAYLOAD_MAX);
    }
    if (!host->compressor || !host->compressed) {
        return false;
    }
    const uint8_t *bytes = host->media.bytes;
    size_t length = host->media.length;
    size_t payload = length - VT_IPC_HEADER;
    size_t size = ZSTD_compressCCtx(host->compressor, host->compressed + VT_IPC_HEADER, payload,
                                   bytes + VT_IPC_HEADER, payload, 1);
    if (!ZSTD_isError(size) && size < payload) {
        memcpy(host->compressed, bytes, VT_IPC_HEADER);
        vt_put32(host->compressed, (uint32_t)size);
        vt_put16(host->compressed + 6, VIDEO_ZSTD_KIND);
        bytes = host->compressed;
        length = VT_IPC_HEADER + size;
    }
    return send_media(host->compact_video, bytes, length, sequence, generation);
}

int vt_net_host_publish(vt_net_host *host)
{
    close_displaced_peers(host);
    vt_session_view view = vt_session_status(host->session);
    if (host->compact_pending) {
        uint8_t bytes[4];
        vt_put16(bytes, VERSION);
        vt_put16(bytes + 2, COMPACT_VIDEO);
        int sent = send_control(host, bytes, sizeof(bytes), view.generation);
        if (sent < 0) {
            return -1;
        }
        if (sent) {
            host->compact_pending = false;
        }
    }
    if (host->state_pending || host->published_revision != view.revision) {
        int sent = publish_state(host, view);
        if (sent < 0) {
            return -1;
        }
        if (sent) {
            host->published_revision = view.revision;
            host->state_pending = false;
        }
    }
    if (host->catalog_pending) {
        int sent = publish_catalog(host, view.generation);
        if (sent < 0) {
            return -1;
        }
        if (sent) {
            host->catalog_pending = false;
        }
    }
    if (!host->state_pending && host->published_revision == view.revision &&
        publish_decisions(host, view.generation) < 0) {
        return -1;
    }
    uint64_t generation;
    const vt_video *video = vt_session_take_video(host->session, &generation);
    if (video && generation == view.generation && !send_video(host, generation, video)) {
        return -1;
    }
    const vt_audio *audio = vt_session_take_audio(host->session, &generation);
    if (audio && generation == view.generation && has_subscribers(host->audio) &&
        (!vt_ipc_encode_audio(&host->media, generation, 0, audio) ||
         !send_media(host->audio, host->media.bytes, host->media.length, ++host->audio_sequence, generation))) {
        return -1;
    }
    return 0;
}
