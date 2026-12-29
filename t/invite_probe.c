#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "ipc/wire.h"
#include "media/compact.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);          \
      exit(EXIT_FAILURE);                                                      \
    }                                                                          \
  } while (0)

static void expired(const char *trust, const char *path) {
  vt_invites invites;
  vt_invite invite;
  uint64_t now = UINT64_C(4500000000000);
  CHECK(vt_invites_init(&invites, "127.0.0.1", 12345, "127.0.0.1", trust));
  char token[VT_INVITE_TEXT_SIZE];
  CHECK(vt_invites_create(&invites, "quad-pad", false, 0, NULL, 0, now, token,
                          NULL));
  CHECK(vt_invite_write_file(path, token));
  CHECK(vt_invite_read(path, &invite));
  CHECK(!vt_invites_admit(&invites, 1, invite.credential,
                          sizeof(invite.credential),
                          now + UINT64_C(900000000000)));

  uint32_t id1 = 0, id2 = 0;
  CHECK(vt_invites_create(&invites, "quad-pad", true, 2, "Mike",
                          UINT64_C(300000000000), now, token, &id1));
  CHECK(id1 > 1 && vt_invite_decode(token, &invite) && invite.seat_hint == 2);
  CHECK(vt_invites_admit(&invites, 42, invite.credential,
                         sizeof(invite.credential), now + 1000));
  const vt_membership *member = vt_invites_member(&invites, 42);
  CHECK(member && member->player && !strcmp(member->nickname, "Mike"));
  CHECK(vt_invites_set_nickname(&invites, member->id, "Michael"));
  CHECK(!strcmp(member->nickname, "Michael"));

  CHECK(vt_invites_create(&invites, "", false, 0, "Sarah",
                          UINT64_C(300000000000), now, token, &id2));
  CHECK(id2 == id1 + 1 && vt_invite_decode(token, &invite));
  CHECK(vt_invites_revoke_id(&invites, id2, now + 1000));
  CHECK(!vt_invites_admit(&invites, 43, invite.credential,
                          sizeof(invite.credential), now + 2000));

  /* seats 3 and 4 are valid player hints; seat 5 is rejected */
  CHECK(vt_invites_create(&invites, "quad-pad", true, 3, "P3",
                          UINT64_C(300000000000), now, token, NULL));
  CHECK(vt_invite_decode(token, &invite) && invite.seat_hint == 3);
  CHECK(vt_invites_create(&invites, "quad-pad", true, 4, "P4",
                          UINT64_C(300000000000), now, token, NULL));
  CHECK(vt_invite_decode(token, &invite) && invite.seat_hint == 4);
  CHECK(!vt_invites_create(&invites, "quad-pad", true, 5, "P5",
                           UINT64_C(300000000000), now, token, NULL));
  vt_invites_clear(&invites);
}

typedef struct {
  qlinq_context_t *context;
  qlinq_endpoint_t *peer;
  qlinq_stream_t *requests, *pad;
} connection;

static connection connect_probe(const qlinq_endpoint_config_t *config,
                                const qlinq_stream_config_t *video) {
  connection conn = {.context = qlinq_context_create(NULL)};
  CHECK(conn.context);
  conn.peer = qlinq_connect(conn.context, config);
  CHECK(conn.peer);
  conn.requests = qlinq_publish(conn.peer, &vt_net_request_stream);
  conn.pad = qlinq_publish(conn.peer, &vt_net_pad_stream);
  CHECK(conn.requests && conn.pad &&
        qlinq_subscribe(conn.peer, &vt_net_state_stream) &&
        qlinq_subscribe(conn.peer, video) &&
        qlinq_subscribe(conn.peer, &vt_net_audio_stream));
  return conn;
}

static void close_probe(connection conn) {
  CHECK(qlinq_endpoint_shutdown(conn.peer, "test reconnect") ==
        QLINQ_STATUS_OK);
  uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (!qlinq_endpoint_is_drained(conn.peer)) {
    CHECK(vt_ipc_now() < deadline &&
          qlinq_service(conn.context, 5) >= QLINQ_STATUS_OK);
    qlinq_event_t event;
    while (qlinq_next_event(conn.context, &event)) {
      qlinq_event_release(&event);
    }
  }
  qlinq_context_destroy(conn.context);
}

static void send_request(connection conn, uint64_t sequence,
                         vt_net_request request) {
  uint8_t bytes[VT_NET_REQUEST_SIZE];
  if (!request.participant) {
    request.participant = 1001;
  }
  vt_net_encode_request(bytes, &request);
  qlinq_record_t record = {
      .sequence = sequence, .data = bytes, .size = sizeof(bytes)};
  qlinq_send_result_t sent = qlinq_stream_send(conn.requests, &record);
  CHECK(sent != QLINQ_SEND_FAILED && sent != QLINQ_SEND_INVALID);
}

static vt_grant play_seat_two(connection conn, vt_grant old_grant) {
  static uint8_t scratch[VT_NET_VIDEO_PAYLOAD_MAX];
  static uint16_t pixels[VT_VIDEO_PIXELS];
  vt_net_state state = {0};
  vt_grant grant = {0};
  vt_net_welcome welcome = {0};
  const char *expected_nick = old_grant.lease ? "Player2Renamed" : "Player2";
  bool ready = false, saw_echo = false, neutral = false, have_welcome = false,
       saw_nick = false;
  uint64_t transport_sequence = 0, next_send = 0;
  uint64_t deadline = vt_ipc_now() + UINT64_C(5000000000);
  vt_net_request request = {
      .operation = VT_NET_CLAIM, .id = 1, .grant.seat = 2};
  while (!saw_echo || !have_welcome || !saw_nick) {
    if (vt_ipc_now() >= deadline) {
      fprintf(stderr,
              "Seat 2 timeout: previous=%llu ready=%d app=%s "
              "neutral=%d lease=%llu sent=%llu nick=%d\n",
              (unsigned long long)old_grant.lease, ready, state.app_id, neutral,
              (unsigned long long)grant.lease,
              (unsigned long long)transport_sequence, saw_nick);
      exit(EXIT_FAILURE);
    }
    CHECK(qlinq_service(conn.context, 5) >= QLINQ_STATUS_OK);
    qlinq_event_t event;
    while (qlinq_next_event(conn.context, &event)) {
      if (event.type == QLINQ_EVENT_PEER_REJECTED ||
          event.type == QLINQ_EVENT_PEER_DISCONNECTED) {
        fprintf(stderr, "Seat 2 disconnected (previous lease %llu): %s\n",
                (unsigned long long)old_grant.lease,
                event.disconnect.reason ? event.disconnect.reason
                                        : "authentication rejected");
        exit(EXIT_FAILURE);
      }
      if (event.type == QLINQ_EVENT_PEER_READY) {
        ready = true;
      } else if (event.type == QLINQ_EVENT_RECORD) {
        CHECK(ready);
        vt_net_decision decision;
        vt_net_roster roster;
        if (vt_net_decode_roster(&event.record, &roster)) {
          for (size_t i = 0; i < roster.count; i++) {
            if (!strcmp(roster.entries[i].nickname, expected_nick) &&
                roster.entries[i].online) {
              saw_nick = true;
            }
          }
        } else if (vt_net_decode_welcome(&event.record, &welcome) &&
                   welcome.participant == 1001) {
          CHECK(welcome.can_play && welcome.invited && welcome.member_id != 0);
          have_welcome = true;
        } else if (vt_net_decode_state(&event.record, &state)) {
          CHECK(!strcmp(state.app_id, "quad-pad"));
        } else if (vt_net_decode_decision(&event.record, &decision) &&
                   decision.participant == 1001 && decision.id == request.id) {
          CHECK(decision.accepted && decision.grant.seat == 2 &&
                decision.grant.lease);
          grant = decision.grant;
          CHECK(grant.lease != old_grant.lease);
          next_send = 0;
        } else if (event.content_type == QLINQ_CONTENT_VIDEO &&
                   vt_net_media_current(&state, &event)) {
          vt_video video;
          CHECK(vt_net_decode_video(&state, &event, scratch, pixels,
                                    VT_VIDEO_PIXELS, &video));
          CHECK(video.width == 256 && video.height == 224);
          for (size_t i = 0; i < video.echo_count; i++) {
            if (video.echoes[i].endpoint == 2) {
              uint64_t echo = video.echoes[i].sequence;
              neutral |= echo == 0;
              saw_echo |= grant.lease && echo && video.pixels[128] == 0x07e0;
            }
          }
        }
      }
      qlinq_event_release(&event);
    }
    if (ready && (!have_welcome || !saw_nick) && vt_ipc_now() >= next_send) {
      CHECK(vt_net_send_hello(conn.requests, ++transport_sequence, 1001, false,
                              expected_nick) != QLINQ_SEND_FAILED);
      if (!state.generation || !neutral) {
        next_send = vt_ipc_now() + 50000000;
      }
    }
    if (state.generation && neutral && vt_ipc_now() >= next_send) {
      if (grant.lease) {
        vt_input input = {.seat = 2,
                          .endpoint = 2,
                          .device = VT_DEVICE_GAMEPAD,
                          .sequence = ++transport_sequence,
                          .state.pad_buttons = 1};
        qlinq_send_result_t sent = vt_net_send_input(conn.pad, &grant, &input);
        CHECK(sent != QLINQ_SEND_FAILED && sent != QLINQ_SEND_INVALID);
      } else {
        request.grant.generation = state.generation;
        send_request(conn, ++transport_sequence, request);
      }
      next_send = vt_ipc_now() + 50000000;
    }
  }
  CHECK(have_welcome && saw_nick);
  return grant;
}

static void wait_removed(connection conn) {
  uint64_t deadline = vt_ipc_now() + UINT64_C(10000000000);
  for (;;) {
    CHECK(vt_ipc_now() < deadline &&
          qlinq_service(conn.context, 5) >= QLINQ_STATUS_OK);
    qlinq_event_t event;
    while (qlinq_next_event(conn.context, &event)) {
      bool removed = event.type == QLINQ_EVENT_PEER_DISCONNECTED;
      if (removed) {
        CHECK(event.disconnect.remote && event.disconnect.was_ready);
      }
      qlinq_event_release(&event);
      if (removed) {
        return;
      }
    }
  }
}

static void check_watch(connection conn, bool admitted, uint32_t seat) {
  vt_net_state state = {0};
  vt_net_welcome welcome = {0};
  uint64_t participant = seat == 2 ? 1002 : 1001;
  uint64_t next_send = 0, transport_sequence = 0;
  bool ready = false, rejected = false, denied = false, have_welcome = false;
  uint64_t deadline = vt_ipc_now() + UINT64_C(5000000000);
  while ((!denied || !have_welcome) && vt_ipc_now() < deadline) {
    CHECK(qlinq_service(conn.context, 5) >= QLINQ_STATUS_OK);
    qlinq_event_t event;
    while (qlinq_next_event(conn.context, &event)) {
      if (event.type == QLINQ_EVENT_PEER_READY) {
        CHECK(admitted);
        ready = true;
      } else if (event.type == QLINQ_EVENT_PEER_REJECTED ||
                 event.type == QLINQ_EVENT_PEER_DISCONNECTED) {
        CHECK(!admitted && !ready);
        rejected = true;
      } else if (event.type == QLINQ_EVENT_RECORD) {
        CHECK(admitted &&
              ready); /* includes early subscriptions on the rejected path */
        vt_net_decision decision;
        if (vt_net_decode_welcome(&event.record, &welcome) &&
            welcome.participant == participant) {
          CHECK(welcome.invited && welcome.member_id != 0);
          CHECK(welcome.can_play == (seat == 2));
          have_welcome = true;
        } else if (vt_net_decode_decision(&event.record, &decision) &&
                   decision.participant == participant && decision.id == 1) {
          CHECK(!decision.accepted && !decision.grant.lease);
          denied = true;
        } else {
          vt_net_decode_state(&event.record, &state);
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
    if (ready && (!denied || !have_welcome) && vt_ipc_now() >= next_send) {
      if (!have_welcome) {
        CHECK(vt_net_send_hello(conn.requests, ++transport_sequence,
                                participant, false,
                                "Watcher") != QLINQ_SEND_FAILED);
      }
      if (!denied && state.generation) {
        send_request(
            conn, ++transport_sequence,
            (vt_net_request){
                .operation = VT_NET_CLAIM,
                .participant = participant,
                .id = 1,
                .grant = {.generation = state.generation, .seat = seat},
            });
      }
      next_send = vt_ipc_now() + 50000000;
    }
  }
  CHECK(admitted ? (denied && have_welcome) : rejected);
}

int main(int argc, char **argv) {
  if (argc == 4 && !strcmp(argv[1], "expiry")) {
    expired(argv[2], argv[3]);
    return EXIT_SUCCESS;
  }
  CHECK(argc == 3);
  bool demo = !strcmp(argv[1], "demo");
  bool player = demo || !strcmp(argv[1], "player");
  bool watch = !strcmp(argv[1], "watch");
  bool busy = !strcmp(argv[1], "busy");
  CHECK(player || watch || busy || !strcmp(argv[1], "reject"));

  vt_invite invite;
  CHECK(vt_invite_read(argv[2], &invite));
  uint8_t authorization[VT_INVITE_AUTH_SIZE];
  memcpy(authorization, invite.credential, VT_INVITE_KEY_SIZE);
  /* unique per invite and constant across this probe's two connections */
  for (size_t i = 0; i < VT_INVITE_KEY_SIZE; i++) {
    authorization[VT_INVITE_KEY_SIZE + i] =
        (uint8_t)(invite.credential[i] ^ 0xff);
  }
  qlinq_endpoint_config_t config = {
      .bind_addresses = {!strcmp(invite.address, "127.0.0.1") ? "127.0.0.1"
                                                              : "0.0.0.0"},
      .bind_address_count = 1,
      .remote_addresses = {invite.address},
      .remote_address_count = 1,
      .port = invite.port,
      .security = {.trust_store_pem = {invite.trust, invite.trust_size},
                   .verify_peer = true,
                   .tls_server_name = invite.tls_name,
                   .shared_secret = authorization,
                   .shared_secret_size =
                       player ? sizeof(authorization) : VT_INVITE_KEY_SIZE},
  };
  const qlinq_stream_config_t *video = vt_compact_available()
                                           ? &vt_net_compact_video_stream
                                           : &vt_net_video_stream;
  connection conn = connect_probe(&config, video);
  if (player) {
    vt_grant first = play_seat_two(conn, (vt_grant){0});
    close_probe(conn);
    if (demo) {
      puts("Seat 2 input echoed in the live video");
      return EXIT_SUCCESS;
    }
    /* rejoin on the raw track while the SDL spectator uses its preferred track;
     * both must make progress even when raw needs multiple send attempts */
    conn = connect_probe(&config, &vt_net_video_stream);
    play_seat_two(conn, first);
    puts("Seat 2 input echoed after reconnect with a fresh grant");
    fflush(stdout);
    wait_removed(conn);
    qlinq_context_destroy(conn.context);
    conn = connect_probe(&config, video);
    check_watch(conn, false, 0);
  } else {
    check_watch(conn, watch || busy, busy ? 2 : 1);
    if (watch || busy) {
      close_probe(conn);
      return EXIT_SUCCESS;
    }
  }
  qlinq_context_destroy(conn.context);
  return EXIT_SUCCESS;
}
