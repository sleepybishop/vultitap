#include "fabric/qlinq_session.h"
#include "ipc/codec.h"

#include <stdlib.h>
#include <string.h>

enum { VERSION = 1, STATE = 1, DECISION = 2, STATE_PREFIX = 13 };

const qlinq_stream_config_t vt_net_state_stream = {
    .name = "session/state", .content_type = QLINQ_CONTENT_DATA, .delivery = QLINQ_DELIVERY_RELIABLE,
};
const qlinq_stream_config_t vt_net_request_stream = {
    .name = "session/request", .content_type = QLINQ_CONTENT_DATA, .delivery = QLINQ_DELIVERY_RELIABLE,
};
const qlinq_stream_config_t vt_net_video_stream = {
    .name = "video/main", .content_type = QLINQ_CONTENT_VIDEO, .delivery = QLINQ_DELIVERY_RELIABLE,
};
const qlinq_stream_config_t vt_net_audio_stream = {
    .name = "audio/main", .content_type = QLINQ_CONTENT_AUDIO, .delivery = QLINQ_DELIVERY_RELIABLE,
};

typedef struct {
    uint32_t peer_id;
    bool pending;
    vt_net_decision decision;
} participant;

struct vt_net_host {
    vt_session *session;
    qlinq_endpoint_t *listener;
    qlinq_stream_t *state, *request, *video, *audio;
    participant peers[QLINQ_MAX_CONNECTIONS];
    uint64_t published_generation;
    uint64_t state_sequence, video_sequence, audio_sequence;
    bool state_pending;
    bool watch_only;
    vt_ipc_tx media;
};

static vt_net_host *open_host(qlinq_context_t *context, const qlinq_endpoint_config_t *config,
                              vt_session *session, qlinq_admission_callback_t admission,
                              void *user_data)
{
    vt_net_host *host = calloc(1, sizeof(*host));
    if (!host) {
        return NULL;
    }
    host->session = session;
    host->state_pending = true;
    host->watch_only = admission != NULL;
    host->listener = admission ? qlinq_listen_with_admission(context, config, admission, user_data)
                               : qlinq_listen(context, config);
    if (host->listener) {
        host->state = qlinq_publish(host->listener, &vt_net_state_stream);
        host->request = qlinq_subscribe(host->listener, &vt_net_request_stream);
        host->video = qlinq_publish(host->listener, &vt_net_video_stream);
        host->audio = qlinq_publish(host->listener, &vt_net_audio_stream);
    }
    if (!host->state || !host->request || !host->video || !host->audio) {
        vt_net_host_close(host);
        return NULL;
    }
    return host;
}

vt_net_host *vt_net_host_open(qlinq_context_t *context, const qlinq_endpoint_config_t *config,
                              vt_session *session)
{
    return open_host(context, config, session, NULL, NULL);
}

vt_net_host *vt_net_host_open_invites(qlinq_context_t *context, const qlinq_endpoint_config_t *config,
                                     vt_session *session, qlinq_admission_callback_t admission,
                                     void *user_data)
{
    return admission ? open_host(context, config, session, admission, user_data) : NULL;
}

void vt_net_host_close(vt_net_host *host)
{
    if (host) {
        if (host->listener) {
            for (size_t i = 0; i < QLINQ_MAX_CONNECTIONS; i++) {
                vt_session_disconnect(host->session, host->peers[i].peer_id);
            }
            qlinq_endpoint_close(host->listener);
        }
        free(host->media.bytes);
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
    if (request->operation == VT_NET_INPUT) {
        vt_ipc_encode_input(bytes + 40, &request->input);
    }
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
    case VT_NET_INPUT:
        return vt_ipc_decode_input(bytes + 40, &request->input);
    case VT_NET_RELEASE:
        return true;
    }
    return false;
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

bool vt_net_decode_state(const qlinq_record_t *record, vt_net_state *state)
{
    const uint8_t *bytes = record->data;
    if (!bytes || record->size < STATE_PREFIX || vt_get16(bytes) != VERSION ||
        vt_get16(bytes + 2) != STATE) {
        return false;
    }
    size_t length = bytes[12];
    if (length > VT_NET_APP_ID_MAX || length > record->size - STATE_PREFIX ||
        memchr(bytes + STATE_PREFIX, '\0', length)) {
        return false;
    }
    *state = (vt_net_state){.generation = vt_get64(bytes + 4)};
    memcpy(state->app_id, bytes + STATE_PREFIX, length);
    size_t offset = STATE_PREFIX + length;
    return length ? vt_ipc_decode_manifest(bytes + offset, record->size - offset, &state->manifest)
                  : record->size == offset;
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
    return (event->content_type == QLINQ_CONTENT_VIDEO && kind == VT_IPC_VIDEO) ||
           (event->content_type == QLINQ_CONTENT_AUDIO && kind == VT_IPC_AUDIO);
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

static void handle_request(vt_net_host *host, const qlinq_event_t *event)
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

    vt_grant grant = request.grant;
    bool accepted = false;
    switch (request.operation) {
    case VT_NET_CLAIM:
        accepted = !host->watch_only && grant.generation == vt_session_status(host->session).generation &&
                   vt_session_claim(host->session, event->peer_id, grant.seat, &grant);
        break;
    case VT_NET_INPUT:
        accepted = !host->watch_only && vt_session_input(host->session, event->peer_id, &grant, &request.input);
        break;
    case VT_NET_RELEASE:
        accepted = !host->watch_only && vt_session_release(host->session, event->peer_id, &grant);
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
        if (!find_peer(host, event->peer_id)) {
            for (size_t i = 0; i < QLINQ_MAX_CONNECTIONS; i++) {
                if (!host->peers[i].peer_id) {
                    host->peers[i].peer_id = event->peer_id;
                    break;
                }
            }
        }
    } else if (event->type == QLINQ_EVENT_PEER_DISCONNECTED) {
        participant *peer = find_peer(host, event->peer_id);
        if (peer) {
            vt_session_disconnect(host->session, event->peer_id);
            *peer = (participant){0};
        }
    } else if (event->type == QLINQ_EVENT_SUBSCRIBER_JOINED && event->stream == host->state) {
        host->state_pending = true;
    } else if (event->type == QLINQ_EVENT_RECORD && event->stream == host->request) {
        handle_request(host, event);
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
    bytes[12] = (uint8_t)length;
    size_t size = STATE_PREFIX + length;
    if (length) {
        memcpy(bytes + STATE_PREFIX, view.app_id, length);
        size += vt_ipc_encode_manifest(bytes + size, view.manifest);
    }
    return send_control(host, bytes, size, view.generation);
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

static int send_media(vt_net_host *host, qlinq_stream_t *stream, uint64_t *sequence,
                      uint64_t generation)
{
    qlinq_record_t record = {
        .sequence = ++*sequence, .group_id = generation,
        .data = host->media.bytes, .size = host->media.length, .keyframe = true,
    };
    qlinq_send_result_t result = qlinq_stream_send(stream, &record);
    /* media has no application backlog; the following tick supersedes it */
    return result == QLINQ_SEND_INVALID || result == QLINQ_SEND_FAILED ? -1 : 0;
}

int vt_net_host_publish(vt_net_host *host)
{
    vt_session_view view = vt_session_status(host->session);
    if (host->state_pending || host->published_generation != view.generation) {
        int sent = publish_state(host, view);
        if (sent <= 0) {
            return sent;
        }
        host->published_generation = view.generation;
        host->state_pending = false;
    }
    if (publish_decisions(host, view.generation) < 0) {
        return -1;
    }
    uint64_t generation;
    const vt_video *video = vt_session_take_video(host->session, &generation);
    if (video && generation == view.generation &&
        (!vt_ipc_encode_video(&host->media, generation, 0, video) ||
         send_media(host, host->video, &host->video_sequence, generation) != 0)) {
        return -1;
    }
    const vt_audio *audio = vt_session_take_audio(host->session, &generation);
    if (audio && generation == view.generation &&
        (!vt_ipc_encode_audio(&host->media, generation, 0, audio) ||
         send_media(host, host->audio, &host->audio_sequence, generation) != 0)) {
        return -1;
    }
    return 0;
}
