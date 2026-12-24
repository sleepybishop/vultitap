#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "ipc/wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);        \
            exit(EXIT_FAILURE);                                                 \
        }                                                                       \
    } while (0)

static void expired(const char *trust, const char *path)
{
    vt_invites invites;
    vt_invite invite;
    uint64_t now = UINT64_C(4500000000000);
    CHECK(vt_invites_init(&invites, "127.0.0.1", 12345, "127.0.0.1", trust));
    CHECK(vt_invites_issue(&invites, "dual-pad", path, now));
    CHECK(vt_invite_read(path, &invite));
    CHECK(!vt_invites_redeem(&invites, invite.credential, sizeof(invite.credential),
                             now + UINT64_C(900000000000)));
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "expiry")) {
        expired(argv[2], argv[3]);
        return EXIT_SUCCESS;
    }
    CHECK(argc == 3);
    bool watch = !strcmp(argv[1], "watch");
    CHECK(watch || !strcmp(argv[1], "reject"));

    vt_invite invite;
    CHECK(vt_invite_read(argv[2], &invite));
    qlinq_endpoint_config_t config = {
        .bind_addresses = {"127.0.0.1"}, .bind_address_count = 1,
        .remote_addresses = {invite.address}, .remote_address_count = 1, .port = invite.port,
        .security = {.trust_store_pem = {invite.trust, invite.trust_size}, .verify_peer = true,
                     .tls_server_name = invite.tls_name,
                     .shared_secret = invite.credential, .shared_secret_size = sizeof(invite.credential)},
    };
    qlinq_context_t *context = qlinq_context_create(NULL);
    CHECK(context);
    qlinq_endpoint_t *peer = qlinq_connect(context, &config);
    CHECK(peer);
    qlinq_stream_t *requests = qlinq_publish(peer, &vt_net_request_stream);
    CHECK(requests && qlinq_subscribe(peer, &vt_net_state_stream) &&
          qlinq_subscribe(peer, &vt_net_video_stream) && qlinq_subscribe(peer, &vt_net_audio_stream));

    vt_net_state state = {0};
    uint64_t next_send = 0, transport_sequence = 0;
    bool ready = false, rejected = false, denied = false;
    uint64_t deadline = vt_ipc_now() + UINT64_C(5000000000);
    while (!denied && vt_ipc_now() < deadline) {
        CHECK(qlinq_service(context, 5) >= QLINQ_STATUS_OK);
        qlinq_event_t event;
        while (qlinq_next_event(context, &event)) {
            if (event.type == QLINQ_EVENT_PEER_READY) {
                CHECK(watch);
                ready = true;
            } else if (event.type == QLINQ_EVENT_PEER_REJECTED ||
                       event.type == QLINQ_EVENT_PEER_DISCONNECTED) {
                CHECK(!watch && !ready);
                rejected = true;
            } else if (event.type == QLINQ_EVENT_RECORD) {
                CHECK(watch && ready); /* includes early subscriptions on the rejected path */
                vt_net_decision decision;
                if (vt_net_decode_state(&event.record, &state)) {
                    CHECK(!strcmp(state.app_id, invite.app_id));
                } else if (vt_net_decode_decision(&event.record, &decision) &&
                           decision.participant == 1001 && decision.id == 1) {
                    CHECK(!decision.accepted && !decision.grant.lease);
                    denied = true;
                }
            }
            qlinq_event_release(&event);
        }
        if (rejected) {
            /* continue servicing briefly to detect records queued after rejection */
            uint64_t settle = vt_ipc_now() + 100000000;
            if (deadline > settle) {
                deadline = settle;
            }
        }
        if (!denied && state.generation && vt_ipc_now() >= next_send) {
            uint8_t bytes[VT_NET_REQUEST_SIZE];
            vt_net_encode_request(bytes, &(vt_net_request){
                .operation = VT_NET_CLAIM, .participant = 1001, .id = 1,
                .grant = {.generation = state.generation, .seat = 1},
            });
            qlinq_record_t record = {.sequence = ++transport_sequence, .data = bytes, .size = sizeof(bytes)};
            qlinq_send_result_t sent = qlinq_stream_send(requests, &record);
            CHECK(sent != QLINQ_SEND_FAILED && sent != QLINQ_SEND_INVALID);
            next_send = vt_ipc_now() + 50000000;
        }
    }
    CHECK(watch ? denied : rejected);
    qlinq_context_destroy(context);
    return EXIT_SUCCESS;
}
