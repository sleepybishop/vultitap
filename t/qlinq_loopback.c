#define _POSIX_C_SOURCE 200809L

#include "fabric/qlinq_session.h"
#include "ipc/adapter.h"
#include "ipc/wire.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);        \
            exit(EXIT_FAILURE);                                                 \
        }                                                                       \
    } while (0)

typedef struct {
    qlinq_endpoint_t *endpoint;
    qlinq_stream_t *request;
    uint64_t id, next_request, send_sequence;
    uint32_t ready_peer;
    vt_net_state state;
    vt_net_decision decision;
    bool saw_video, saw_audio;
    uint64_t echo;
    uint16_t pixel;
    bool retain_old;
    qlinq_event_t retained_video, retained_audio;
} client;

typedef struct {
    qlinq_context_t *context;
    vt_session *session;
    vt_net_host *host;
    client clients[2];
    unsigned media_joins;
    unsigned host_disconnects;
    bool expect_disconnect;
    uint64_t next_tick;
} loopback;

static bool receive(client *viewer, qlinq_event_t *event)
{
    if (event->type == QLINQ_EVENT_PEER_READY) {
        CHECK(!viewer->ready_peer);
        qlinq_peer_info_t info;
        CHECK(qlinq_endpoint_get_peer(viewer->endpoint, event->peer_id, &info));
        CHECK(info.ready && info.authenticated);
        viewer->ready_peer = event->peer_id;
    } else if (event->type == QLINQ_EVENT_RECORD) {
        if (event->content_type == QLINQ_CONTENT_DATA) {
            vt_net_state state;
            vt_net_decision decision;
            if (vt_net_decode_state(&event->record, &state)) {
                CHECK(state.generation >= viewer->state.generation);
                if (state.generation != viewer->state.generation) {
                    viewer->saw_video = viewer->saw_audio = false;
                }
                viewer->state = state;
            } else {
                CHECK(vt_net_decode_decision(&event->record, &decision));
                if (decision.participant == viewer->id) {
                    viewer->decision = decision;
                }
            }
        } else if (vt_net_media_current(&viewer->state, event)) {
            const uint8_t *payload = (const uint8_t *)event->record.data + VT_IPC_HEADER;
            size_t length = event->record.size - VT_IPC_HEADER;
            qlinq_event_t *retain;
            if (event->content_type == QLINQ_CONTENT_VIDEO) {
                CHECK(length == 28 + 24 + 256 * 224 * 2);
                CHECK(vt_get32(payload) == 256 && vt_get32(payload + 4) == 224);
                CHECK(vt_get32(payload + 24) == 2 && vt_get32(payload + 28) == 1);
                viewer->echo = vt_get64(payload + 32);
                viewer->pixel = vt_get16(payload + 52);
                viewer->saw_video = true;
                retain = &viewer->retained_video;
            } else {
                CHECK(length == 20 + 800 * 4 && vt_get32(payload) == 800);
                viewer->saw_audio = true;
                retain = &viewer->retained_audio;
            }
            if (viewer->retain_old && !retain->record.data) {
                *retain = *event;
                return true; /* transfer the event out of the pump */
            }
        }
    }
    return false;
}

static uint16_t loopback_port(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("open loopback UDP socket");
        exit(EXIT_FAILURE);
    }
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    CHECK(bind(fd, (void *)&address, size) == 0 && getsockname(fd, (void *)&address, &size) == 0);
    CHECK(close(fd) == 0);
    return ntohs(address.sin_port);
}

static void pump(loopback *test)
{
    CHECK(qlinq_service(test->context, 5) >= QLINQ_STATUS_OK);
    qlinq_event_t event;
    while (qlinq_next_event(test->context, &event)) {
        CHECK(event.type != QLINQ_EVENT_PEER_REJECTED && event.type != QLINQ_EVENT_ERROR);
        CHECK(test->expect_disconnect || event.type != QLINQ_EVENT_PEER_DISCONNECTED);
        bool retained = false;
        if (test->clients[0].endpoint && event.endpoint == test->clients[0].endpoint) {
            retained = receive(&test->clients[0], &event);
        } else if (test->clients[1].endpoint && event.endpoint == test->clients[1].endpoint) {
            retained = receive(&test->clients[1], &event);
        } else {
            vt_net_host_event(test->host, &event);
            if (event.type == QLINQ_EVENT_SUBSCRIBER_JOINED &&
                (event.content_type == QLINQ_CONTENT_VIDEO || event.content_type == QLINQ_CONTENT_AUDIO)) {
                test->media_joins++;
            } else if (event.type == QLINQ_EVENT_PEER_DISCONNECTED) {
                test->host_disconnects++;
            }
        }
        if (!retained) {
            qlinq_event_release(&event);
        }
    }
    CHECK(vt_net_host_publish(test->host) == 0);
}

static void wait_state(loopback *test, const char *name, uint64_t generation)
{
    uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
    while (test->clients[0].state.generation != generation ||
           test->clients[1].state.generation != generation || test->media_joins < 4) {
        CHECK(vt_ipc_now() < deadline);
        pump(test);
    }
    for (size_t i = 0; i < 2; i++) {
        CHECK(test->clients[i].ready_peer);
        CHECK(!strcmp(test->clients[i].state.app_id, name));
    }
}

static vt_net_decision request(loopback *test, client *sender, vt_net_request operation)
{
    operation.participant = sender->id;
    if (!operation.id) {
        operation.id = ++sender->next_request;
    }
    sender->decision = (vt_net_decision){0};
    uint8_t bytes[VT_NET_REQUEST_SIZE];
    vt_net_encode_request(bytes, &operation);
    uint64_t next_send = 0;
    uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
    while (sender->decision.id != operation.id) {
        uint64_t now = vt_ipc_now();
        CHECK(now < deadline);
        if (now >= next_send) {
            qlinq_record_t record = {
                .sequence = ++sender->send_sequence, .data = bytes, .size = sizeof(bytes),
            };
            qlinq_send_result_t result = qlinq_stream_send(sender->request, &record);
            CHECK(result != QLINQ_SEND_INVALID && result != QLINQ_SEND_FAILED);
            next_send = now + 50000000;
        }
        pump(test);
    }
    return sender->decision;
}

static void wait_media_clients(loopback *test, size_t count, uint64_t echo, uint16_t pixel)
{
    for (size_t i = 0; i < count; i++) {
        test->clients[i].saw_video = test->clients[i].saw_audio = false;
    }
    uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000), next_produce = 0;
    for (;;) {
        uint64_t now = vt_ipc_now();
        if (now >= deadline) {
            for (size_t i = 0; i < count; i++) {
                const client *viewer = &test->clients[i];
                fprintf(stderr, "Peer %zu generation %llu: video=%d audio=%d echo=%llu (wanted %llu)\n",
                        i, (unsigned long long)viewer->state.generation, viewer->saw_video,
                        viewer->saw_audio, (unsigned long long)viewer->echo, (unsigned long long)echo);
            }
            CHECK(now < deadline);
        }
        if (now >= next_produce) {
            CHECK(vt_session_step(test->session, test->next_tick, &test->next_tick) == 0);
            CHECK(vt_net_host_publish(test->host) == 0);
            next_produce = now + 25000000;
        }
        pump(test);
        bool ready = true;
        for (size_t i = 0; i < count; i++) {
            const client *viewer = &test->clients[i];
            if (!viewer->saw_video || !viewer->saw_audio || viewer->echo != echo) {
                ready = false;
                break;
            }
        }
        if (ready) {
            for (size_t i = 0; i < count; i++) {
                CHECK(test->clients[i].pixel == pixel);
            }
            return;
        }
    }
}

static void wait_media(loopback *test, uint64_t echo, uint16_t pixel)
{
    wait_media_clients(test, 2, echo, pixel);
}

int main(int argc, char **argv)
{
    CHECK(argc == 4);
    static const char secret[] = "vultitap-loopback-test";
    const uint16_t port = loopback_port();
    qlinq_endpoint_config_t config = {
        .bind_addresses = {"127.0.0.1"}, .bind_address_count = 1, .port = port,
        .security = {.certificate_file = argv[1], .private_key_file = argv[2],
                     .trust_store_file = argv[1], .verify_peer = true,
                     .shared_secret = secret, .shared_secret_size = sizeof(secret) - 1},
    };
    vt_catalog_entry catalog[] = {
        vt_builtin_catalog[0],
        {"pattern-uds", &vt_uds_ops, {.width = 256, .height = 224, .manual_clock = true}},
        {"broken-helper", &vt_uds_ops, {.width = 256, .height = 224, .helper_path = argv[3]}},
    };
    loopback test = {.context = qlinq_context_create(NULL), .session = vt_session_create(catalog, 3)};
    CHECK(test.context && test.session);
    CHECK(vt_session_select(test.session, "dual-pad") == VT_SELECT_OK);
    test.host = vt_net_host_open(test.context, &config, test.session);
    CHECK(test.host);
    config.remote_addresses[0] = "127.0.0.1";
    config.remote_address_count = 1;
    for (size_t i = 0; i < 2; i++) {
        client *viewer = &test.clients[i];
        viewer->id = i + 1;
        viewer->endpoint = qlinq_connect(test.context, &config);
        CHECK(viewer->endpoint);
        viewer->request = qlinq_publish(viewer->endpoint, &vt_net_request_stream);
        CHECK(viewer->request && qlinq_subscribe(viewer->endpoint, &vt_net_state_stream) &&
              qlinq_subscribe(viewer->endpoint, &vt_net_video_stream) &&
              qlinq_subscribe(viewer->endpoint, &vt_net_audio_stream));
    }
    client *player = &test.clients[0], *spectator = &test.clients[1];
    wait_state(&test, "dual-pad", 1);

    vt_net_request claim = {.operation = VT_NET_CLAIM, .grant = {.generation = 1, .seat = 1}};
    vt_net_decision granted = request(&test, player, claim);
    CHECK(granted.accepted && granted.grant.lease && granted.grant.generation == 1);
    claim.id = granted.id;
    vt_net_decision retry = request(&test, player, claim);
    CHECK(retry.accepted && retry.grant.lease == granted.grant.lease);
    claim.id = 0;
    CHECK(!request(&test, spectator, claim).accepted); /* seat already occupied */
    vt_net_request held = {
        .operation = VT_NET_INPUT, .grant = granted.grant,
        .input = {.seat = 1, .endpoint = 1, .device = VT_DEVICE_GAMEPAD,
                  .sequence = 1, .state.pad_buttons = 1},
    };
    CHECK(!request(&test, spectator, held).accepted);
    CHECK(request(&test, player, held).accepted);
    player->retain_old = true;
    wait_media(&test, 1, 0x07e0);

    /* reject embedded NUL in app_id */
    uint8_t bad_state[15] = {0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 2, 0, 'x'};
    vt_net_state parsed;
    CHECK(!vt_net_decode_state(&(qlinq_record_t){.data = bad_state, .size = sizeof(bad_state)},
                               &parsed));

    /* leave a native frame and PCM block queued on the host as it switches */
    CHECK(vt_session_step(test.session, test.next_tick, &test.next_tick) == 0);
    CHECK(vt_session_select(test.session, "pattern-uds") == VT_SELECT_OK);
    wait_state(&test, "pattern-uds", 2);
    CHECK(player->retained_video.record.data && player->retained_audio.record.data);
    CHECK(!vt_net_media_current(&player->state, &player->retained_video) &&
          !vt_net_media_current(&player->state, &player->retained_audio));
    qlinq_event_release(&player->retained_video);
    qlinq_event_release(&player->retained_audio);
    player->retain_old = false;
    CHECK(!request(&test, player, held).accepted);
    wait_media(&test, 0, 0);
    claim.grant.generation = 2;
    granted = request(&test, player, claim);
    CHECK(granted.accepted && granted.grant.generation == 2);
    held.grant = granted.grant;
    CHECK(request(&test, player, held).accepted);
    wait_media(&test, 1, 0x07e0);

    CHECK(vt_session_select(test.session, "dual-pad") == VT_SELECT_OK);
    wait_state(&test, "dual-pad", 3);
    CHECK(!request(&test, player, held).accepted);
    wait_media(&test, 0, 0);

    CHECK(vt_session_select(test.session, "broken-helper") == VT_SELECT_OK);
    wait_state(&test, "broken-helper", 4);
    uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000), next;
    while (vt_session_step(test.session, vt_ipc_now(), &next) == 0) {
        CHECK(vt_ipc_now() < deadline);
        pump(&test);
    }
    wait_state(&test, "", 5);
    claim.grant.generation = 5;
    CHECK(!request(&test, player, claim).accepted);
    CHECK(vt_session_select(test.session, "dual-pad") == VT_SELECT_OK);
    wait_state(&test, "dual-pad", 6);
    wait_media(&test, 0, 0);
    claim.grant.generation = 6;
    granted = request(&test, player, claim);
    CHECK(granted.accepted && granted.grant.generation == 6);
    held.grant = granted.grant;
    held.input.sequence = 1;
    CHECK(request(&test, player, held).accepted);
    wait_media(&test, 1, 0x07e0);

    /* explicit release clears held input and allows the other participant to claim */
    CHECK(request(&test, player, (vt_net_request){
        .operation = VT_NET_RELEASE, .grant = granted.grant,
    }).accepted);
    wait_media(&test, 0, 0);
    granted = request(&test, spectator, claim);
    CHECK(granted.accepted && granted.grant.generation == 6);
    held.grant = granted.grant;
    held.input.sequence = 1;
    CHECK(request(&test, spectator, held).accepted);
    wait_media(&test, 1, 0x07e0);

    /* disconnecting with a held button clears the seat while the other client stays connected */
    test.expect_disconnect = true;
    CHECK(qlinq_endpoint_shutdown(spectator->endpoint, "loopback complete") == QLINQ_STATUS_OK);
    deadline = vt_ipc_now() + UINT64_C(3000000000);
    while (test.host_disconnects < 1 || !qlinq_endpoint_is_drained(spectator->endpoint)) {
        CHECK(vt_ipc_now() < deadline);
        pump(&test);
    }
    qlinq_endpoint_close(spectator->endpoint);
    spectator->endpoint = NULL;
    wait_media_clients(&test, 1, 0, 0);
    CHECK(request(&test, player, claim).accepted);

    vt_net_host_close(test.host);
    qlinq_context_destroy(test.context);
    vt_session_destroy(test.session);
    puts("Authenticated QLINQ loopback kept both participants connected through switches and helper failure.");
    return 0;
}
