#define _POSIX_C_SOURCE 200809L

#include "fabric/qlinq_session.h"
#include "ipc/adapter.h"
#include "ipc/wire.h"
#include "media/compact.h"
#include "test_app.h"
#include "test_catalog.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);          \
      exit(EXIT_FAILURE);                                                      \
    }                                                                          \
  } while (0)

typedef struct {
  qlinq_endpoint_t *endpoint;
  qlinq_stream_t *request, *pad, *events;
  qlinq_stream_t *catalog;
  unsigned states, catalogs;
  uint64_t catalog_generation;
  uint64_t video_binding, audio_binding;
  uint64_t id, next_request, send_sequence;
  uint32_t ready_peer;
  vt_net_state state;
  vt_net_decision decision;
  vt_net_welcome welcome;
  bool have_welcome;
  vt_net_roster roster;
  bool saw_video, saw_audio;
  uint64_t echo, pointer_echo, frames;
  uint16_t pixel, right_pixel, seat_two_pixel;
  bool retain_old;
  qlinq_event_t retained_video, retained_audio;
} client;

typedef struct {
  qlinq_context_t *context;
  vt_session *session;
  vt_net_host *host;
  client clients[3];
  unsigned media_joins, catalog_joins, catalog_leaves;
  unsigned host_disconnects;
  bool expect_disconnect;
  uint64_t next_tick;
  int relay_in, relay_out;
  struct sockaddr_in relay_client;
  bool drop_player;
} loopback;

static bool receive(client *viewer, qlinq_event_t *event) {
  if (event->type == QLINQ_EVENT_PEER_READY) {
    CHECK(!viewer->ready_peer);
    qlinq_peer_info_t info;
    CHECK(qlinq_endpoint_get_peer(viewer->endpoint, event->peer_id, &info));
    CHECK(info.ready && info.authenticated);
    viewer->ready_peer = event->peer_id;
  } else if (event->type == QLINQ_EVENT_RECORD) {
    if (viewer->catalog && event->stream == viewer->catalog) {
      vt_stream_catalog c;
      CHECK(vt_catalog_decode(event->record.data, event->record.size, &c));
      CHECK(c.generation == event->record.group_id && c.revision == 1);
      if (!c.generation || !c.count) {
        CHECK(!c.count);
        viewer->video_binding = viewer->audio_binding = 0;
      } else {
        /* Both the native and UDS patterns have the same v1 outputs. */
        bool raw = false, compact = false, pcm = false;
        viewer->video_binding = viewer->audio_binding = 0;
        for (size_t i = 0; i < c.count; i++) {
          const vt_stream_offer *o = &c.tracks[i];
          if (o->type == QLINQ_CONTENT_VIDEO) {
            CHECK(!strcmp(o->stream, "video/main") &&
                  !strcmp(o->purpose, "display") && o->width == 256 &&
                  o->height == 224);
            if (!strcmp(o->codec, "rgb565")) {
              raw = true;
              viewer->video_binding = o->binding;
            }
            compact |= !strcmp(o->codec, "zstd");
          } else {
            CHECK(o->type == QLINQ_CONTENT_AUDIO &&
                  !strcmp(o->stream, "audio/main") &&
                  !strcmp(o->purpose, "sound") && o->channels == 2);
            if (!strcmp(o->codec, "pcm16")) {
              CHECK(o->sample_rate == 48000);
              pcm = true;
              viewer->audio_binding = o->binding;
            }
          }
        }
        CHECK(raw && pcm && compact == vt_compact_available());
      }
      viewer->catalog_generation = c.generation;
      viewer->catalogs++;
    } else if (event->content_type == QLINQ_CONTENT_DATA) {
      vt_net_state state;
      vt_net_decision decision;
      vt_net_welcome welcome;
      if (vt_net_decode_state(&event->record, &state)) {
        CHECK(state.generation >= viewer->state.generation &&
              state.revision >= viewer->state.revision);
        if (state.generation != viewer->state.generation) {
          viewer->saw_video = viewer->saw_audio = false;
        }
        viewer->state = state;
        viewer->states++;
      } else if (vt_net_decode_roster(&event->record, &viewer->roster)) {
        return false;
      } else if (vt_net_decode_welcome(&event->record, &welcome)) {
        if (welcome.participant == viewer->id) {
          viewer->welcome = welcome;
          viewer->have_welcome = true;
        }
        return false;
      } else {
        CHECK(vt_net_decode_decision(&event->record, &decision));
        if (decision.participant == viewer->id) {
          viewer->decision = decision;
        }
      }
    } else if (viewer->state.generation &&
               viewer->catalog_generation == viewer->state.generation) {
      uint64_t binding = event->content_type == QLINQ_CONTENT_VIDEO
                             ? viewer->video_binding
                             : viewer->audio_binding;
      vt_stream_sample sample = {0};
      if (!binding ||
          !vt_stream_sample_decode(&event->record, viewer->state.generation,
                                   binding, &sample)) {
        return false;
      }
      qlinq_event_t *retain;
      if (event->content_type == QLINQ_CONTENT_VIDEO) {
        CHECK(sample.size == 256 * 224 * 2 && sample.has_frame_index);
        CHECK(sample.echo_count == viewer->state.manifest.endpoint_count &&
              sample.echoes[0].endpoint == 1);
        viewer->echo = sample.echoes[0].sequence;
        viewer->pointer_echo = sample.echoes[1].sequence;
        viewer->pixel = vt_get16(sample.data);
        viewer->right_pixel = vt_get16(sample.data + 9 * 8 * 2);
        viewer->seat_two_pixel = vt_get16(sample.data + 16 * 8 * 2);
        viewer->frames++;
        viewer->saw_video = true;
        retain = &viewer->retained_video;
      } else {
        int16_t pcm[VT_AUDIO_FRAMES * 2];
        vt_audio audio = {0};
        CHECK(vt_audio_v1_decode_pcm(&sample, pcm, VT_AUDIO_FRAMES, &audio));
        CHECK(audio.frame_count == 800);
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

static uint16_t loopback_port(void) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) {
    perror("open loopback UDP socket");
    exit(EXIT_FAILURE);
  }
  struct sockaddr_in address = {.sin_family = AF_INET,
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t size = sizeof(address);
  CHECK(bind(fd, (void *)&address, size) == 0 &&
        getsockname(fd, (void *)&address, &size) == 0);
  CHECK(close(fd) == 0);
  return ntohs(address.sin_port);
}

static uint16_t open_relay(loopback *test, uint16_t host_port) {
  test->relay_in = socket(AF_INET, SOCK_DGRAM, 0);
  test->relay_out = socket(AF_INET, SOCK_DGRAM, 0);
  CHECK(test->relay_in >= 0 && test->relay_out >= 0);
  struct sockaddr_in address = {.sin_family = AF_INET,
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t size = sizeof(address);
  CHECK(bind(test->relay_in, (void *)&address, size) == 0);
  CHECK(getsockname(test->relay_in, (void *)&address, &size) == 0);
  uint16_t relay_port = ntohs(address.sin_port);
  address.sin_port = htons(host_port);
  CHECK(connect(test->relay_out, (void *)&address, size) == 0);
  return relay_port;
}

static void forward_player(loopback *test) {
  if (test->relay_in < 0) {
    return;
  }
  uint8_t data[2048];
  for (;;) {
    socklen_t size = sizeof(test->relay_client);
    ssize_t length = recvfrom(test->relay_in, data, sizeof(data), MSG_DONTWAIT,
                              (void *)&test->relay_client, &size);
    if (length < 0) {
      CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
      break;
    }
    if (!test->drop_player) {
      CHECK(send(test->relay_out, data, (size_t)length, 0) == length);
    }
  }
  for (;;) {
    ssize_t length = recv(test->relay_out, data, sizeof(data), MSG_DONTWAIT);
    if (length < 0) {
      CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
      break;
    }
    if (!test->drop_player) {
      CHECK(sendto(test->relay_in, data, (size_t)length, 0,
                   (void *)&test->relay_client,
                   sizeof(test->relay_client)) == length);
    }
  }
}

static void pump(loopback *test) {
  forward_player(test);
  CHECK(qlinq_service(test->context, 5) >= QLINQ_STATUS_OK);
  forward_player(test);
  qlinq_event_t event;
  while (qlinq_next_event(test->context, &event)) {
    CHECK(event.type != QLINQ_EVENT_PEER_REJECTED &&
          event.type != QLINQ_EVENT_ERROR);
    CHECK(test->expect_disconnect ||
          event.type != QLINQ_EVENT_PEER_DISCONNECTED);
    bool retained = false;
    client *viewer = NULL;
    for (size_t i = 0; i < sizeof(test->clients) / sizeof(test->clients[0]);
         i++) {
      if (event.endpoint && event.endpoint == test->clients[i].endpoint) {
        viewer = &test->clients[i];
        break;
      }
    }
    if (viewer) {
      retained = receive(viewer, &event);
    } else {
      vt_net_host_event(test->host, &event);
      if (event.type == QLINQ_EVENT_SUBSCRIBER_JOINED &&
          (event.content_type == QLINQ_CONTENT_VIDEO ||
           event.content_type == QLINQ_CONTENT_AUDIO)) {
        test->media_joins++;
      } else if (event.type == QLINQ_EVENT_SUBSCRIBER_JOINED &&
                 !strcmp(event.stream_name, vt_net_catalog_stream.name)) {
        test->catalog_joins++;
      } else if (event.type == QLINQ_EVENT_SUBSCRIBER_LEFT &&
                 !strcmp(event.stream_name, vt_net_catalog_stream.name)) {
        test->catalog_leaves++;
      } else if (event.type == QLINQ_EVENT_PEER_DISCONNECTED) {
        test->host_disconnects++;
      }
    }
    if (!retained) {
      qlinq_event_release(&event);
    }
  }
  vt_net_host_expire_inputs(test->host, vt_ipc_now());
  CHECK(vt_net_host_publish(test->host) == 0);
}

static void wait_state(loopback *test, const char *name, uint64_t generation) {
  uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (test->clients[0].state.generation != generation ||
         test->clients[1].state.generation != generation ||
         test->clients[0].catalog_generation != generation ||
         test->clients[1].catalog_generation != generation ||
         test->media_joins < 4) {
    CHECK(vt_ipc_now() < deadline);
    pump(test);
  }
  for (size_t i = 0; i < 2; i++) {
    CHECK(test->clients[i].ready_peer);
    CHECK(!strcmp(test->clients[i].state.app_id, name));
  }
}

static vt_net_decision request(loopback *test, client *sender,
                               vt_net_request operation) {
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
          .sequence = ++sender->send_sequence,
          .data = bytes,
          .size = sizeof(bytes),
      };
      qlinq_send_result_t result = qlinq_stream_send(sender->request, &record);
      CHECK(result != QLINQ_SEND_INVALID && result != QLINQ_SEND_FAILED);
      next_send = now + 50000000;
    }
    pump(test);
  }
  return sender->decision;
}

static void send_pad(loopback *test, client *sender, vt_grant grant,
                     vt_input input) {
  uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
  for (;;) {
    qlinq_send_result_t result = vt_net_send_input(sender->pad, &grant, &input);
    CHECK(result != QLINQ_SEND_INVALID && result != QLINQ_SEND_FAILED);
    if (result != QLINQ_SEND_WOULD_BLOCK &&
        result != QLINQ_SEND_NO_SUBSCRIBERS) {
      pump(test);
      return;
    }
    CHECK(vt_ipc_now() < deadline);
    pump(test);
  }
}

static void wait_seats(loopback *test, uint64_t generation, uint64_t after,
                       uint32_t occupied) {
  uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
  for (size_t i = 0; i < 2; i++) {
    while (test->clients[i].state.revision <= after ||
           test->clients[i].state.occupied_endpoints != occupied) {
      CHECK(vt_ipc_now() < deadline);
      pump(test);
    }
    CHECK(test->clients[i].state.generation == generation);
  }
}

static void wait_media_clients(loopback *test, size_t count, uint64_t echo,
                               uint16_t pixel) {
  for (size_t i = 0; i < count; i++) {
    test->clients[i].saw_video = test->clients[i].saw_audio = false;
  }
  uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000), next_produce = 0;
  for (;;) {
    uint64_t now = vt_ipc_now();
    if (now >= deadline) {
      for (size_t i = 0; i < count; i++) {
        const client *viewer = &test->clients[i];
        fprintf(stderr,
                "Peer %zu generation %llu: video=%d audio=%d echo=%llu (wanted "
                "%llu)\n",
                i, (unsigned long long)viewer->state.generation,
                viewer->saw_video, viewer->saw_audio,
                (unsigned long long)viewer->echo, (unsigned long long)echo);
      }
      CHECK(now < deadline);
    }
    if (now >= next_produce) {
      CHECK(vt_session_step(test->session, test->next_tick, &test->next_tick) ==
            0);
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
        CHECK(pixel == UINT16_MAX || test->clients[i].pixel == pixel);
      }
      return;
    }
  }
}

static void wait_media(loopback *test, uint64_t echo, uint16_t pixel) {
  wait_media_clients(test, 2, echo, pixel);
}

static void check_lost_tap(loopback *test, vt_grant grant) {
  client *player = &test->clients[0], *viewer = &test->clients[1];
  const uint16_t right = 1u << 9;
  uint64_t now = vt_ipc_now();
  vt_input input = {.seat = 1,
                    .endpoint = 1,
                    .device = VT_DEVICE_GAMEPAD,
                    .sequence = 1,
                    .state.pad_buttons = right};
  /* pad transitions travel on reliable input/events so a brief tap does not
   * need client-side duration stretching to survive a dropped datagram */
  CHECK(vt_net_send_input(player->events, &grant, &input) == QLINQ_SEND_SENT);
  uint64_t deadline = now + UINT64_C(1000000000);
  while (viewer->echo != input.sequence) {
    CHECK(vt_ipc_now() < deadline);
    CHECK(vt_session_step(test->session, test->next_tick, &test->next_tick) ==
          0);
    pump(test);
  }
  CHECK(viewer->right_pixel == 0x07e0);
  input.sequence++;
  input.state.pad_buttons = 0;
  CHECK(vt_net_send_input(player->events, &grant, &input) == QLINQ_SEND_SENT);
  while (viewer->echo != input.sequence) {
    CHECK(vt_ipc_now() < deadline);
    CHECK(vt_session_step(test->session, test->next_tick, &test->next_tick) ==
          0);
    pump(test);
  }
  CHECK(viewer->right_pixel == 0);

  /* a newer datagram lease refresh arriving ahead of delayed reliable edges
   * must not advance the router sequence floor or drop a short tap */
  CHECK(vt_net_send_refresh(player->pad, &grant, 10) == QLINQ_SEND_SENT);
  uint64_t refresh_wait = vt_ipc_now() + UINT64_C(20000000);
  while (vt_ipc_now() < refresh_wait) {
    pump(test);
  }
  input.sequence = 3;
  input.state.pad_buttons = right;
  CHECK(vt_net_send_input(player->events, &grant, &input) == QLINQ_SEND_SENT);
  while (viewer->echo != input.sequence) {
    CHECK(vt_ipc_now() < deadline);
    CHECK(vt_session_step(test->session, test->next_tick, &test->next_tick) ==
          0);
    pump(test);
  }
  CHECK(viewer->right_pixel == 0x07e0);
  input.sequence = 4;
  input.state.pad_buttons = 0;
  CHECK(vt_net_send_input(player->events, &grant, &input) == QLINQ_SEND_SENT);
  while (viewer->echo != input.sequence) {
    CHECK(vt_ipc_now() < deadline);
    CHECK(vt_session_step(test->session, test->next_tick, &test->next_tick) ==
          0);
    pump(test);
  }
  CHECK(viewer->right_pixel == 0);

  /* out-of-order state-mutating input (e.g. B at seq 7 arriving ahead of
   * neutral at seq 5 and B at seq 6) must never rewind state or replay
   * phantom A -> B -> neutral -> B transitions */
  const uint16_t btn_b = 1u << 0;
  vt_input out_of_order = {.seat = 1,
                           .endpoint = 1,
                           .device = VT_DEVICE_GAMEPAD,
                           .sequence = 7,
                           .state.pad_buttons = btn_b};
  send_pad(test, player, grant, out_of_order);
  while (viewer->echo != out_of_order.sequence) {
    CHECK(vt_ipc_now() < deadline);
    CHECK(vt_session_step(test->session, test->next_tick, &test->next_tick) ==
          0);
    pump(test);
  }
  CHECK(viewer->pixel == 0x07e0);
  input.sequence = 5;
  input.state.pad_buttons = 0;
  CHECK(vt_net_send_input(player->events, &grant, &input) == QLINQ_SEND_SENT);
  input.sequence = 6;
  input.state.pad_buttons = right;
  CHECK(vt_net_send_input(player->events, &grant, &input) == QLINQ_SEND_SENT);
  for (int i = 0; i < 6; i++) {
    CHECK(vt_session_step(test->session, test->next_tick, &test->next_tick) ==
          0);
    pump(test);
  }
  CHECK(viewer->echo == 7 && viewer->pixel == 0x07e0 &&
        viewer->right_pixel == 0);
  /* leave seat 1 neutral for the outage test below */
  input.sequence = 8;
  input.state.pad_buttons = 0;
  CHECK(vt_net_send_input(player->events, &grant, &input) == QLINQ_SEND_SENT);
  while (viewer->echo != input.sequence) {
    CHECK(vt_ipc_now() < deadline);
    CHECK(vt_session_step(test->session, test->next_tick, &test->next_tick) ==
          0);
    pump(test);
  }
  CHECK(viewer->pixel == 0 && viewer->right_pixel == 0);
  puts("Reliable gamepad edge transitions arrived without tap-latching or "
       "reordered phantom presses.");
}

static void check_player_outage(loopback *test) {
  client *first = &test->clients[0], *second = &test->clients[1];
  uint64_t generation = first->state.generation;
  unsigned disconnects = test->host_disconnects;
  vt_net_request claim = {.operation = VT_NET_CLAIM,
                          .grant = {.generation = generation, .seat = 1}};
  vt_net_decision first_grant = request(test, first, claim);
  claim.grant.seat = 2;
  vt_net_decision second_grant = request(test, second, claim);
  CHECK(first_grant.accepted && second_grant.accepted);
  wait_seats(test, generation, 0, 3);
  check_lost_tap(test, first_grant.grant);

  vt_input right = {.seat = 1,
                    .endpoint = 1,
                    .device = VT_DEVICE_GAMEPAD,
                    .sequence = 11,
                    .state.pad_buttons = 1u << 9};
  vt_input second_pad = {.seat = 2,
                         .endpoint = 2,
                         .device = VT_DEVICE_GAMEPAD,
                         .sequence = 1,
                         .state.pad_buttons = 1};
  send_pad(test, first, first_grant.grant, right);
  send_pad(test, second, second_grant.grant, second_pad);
  uint64_t timeout = vt_ipc_now() + UINT64_C(1000000000);
  while (second->echo != right.sequence ||
         second->pointer_echo != second_pad.sequence) {
    CHECK(vt_ipc_now() < timeout);
    CHECK(vt_session_step(test->session, test->next_tick, &test->next_tick) ==
          0);
    pump(test);
  }
  CHECK(second->right_pixel == 0x07e0 && second->seat_two_pixel == 0x07e0);
  test->drop_player = true;
  uint64_t blocked_at = vt_ipc_now();
  uint64_t next_tick = blocked_at, last_frame_at = blocked_at;
  uint64_t last_frame = second->frames, last_echo = second->pointer_echo;
  uint64_t neutral_at = 0, released_at = 0;
  while (vt_ipc_now() - blocked_at < UINT64_C(2250000000)) {
    uint64_t now = vt_ipc_now();
    CHECK(second->state.generation == generation &&
          second->state.leases[1] == second_grant.grant.lease);
    if (now >= next_tick) {
      second_pad.sequence++;
      send_pad(test, second, second_grant.grant, second_pad);
      CHECK(vt_session_step(test->session, test->next_tick, &test->next_tick) ==
            0);
      next_tick = now + UINT64_C(25000000);
    }
    pump(test);
    if (second->frames != last_frame) {
      CHECK(second->seat_two_pixel == 0x07e0 &&
            second->pointer_echo >= last_echo);
      last_frame = second->frames;
      last_echo = second->pointer_echo;
      last_frame_at = now;
      if (!neutral_at && second->echo == 0) {
        CHECK(second->right_pixel == 0 &&
              second->state.leases[0] == first_grant.grant.lease);
        neutral_at = now;
      }
    }
    CHECK(now - last_frame_at < UINT64_C(200000000));
    if (!released_at && !second->state.leases[0]) {
      released_at = now;
    }
  }
  CHECK(neutral_at && neutral_at - blocked_at >= UINT64_C(90000000));
  CHECK(neutral_at - blocked_at < UINT64_C(280000000));
  CHECK(released_at && released_at - blocked_at >= UINT64_C(1900000000));
  CHECK(last_echo > 20 && test->host_disconnects == disconnects);
  puts("Player 1 outage neutralized and released its seat while Player 2 kept "
       "playing.");
}

static void check_desktop_recovery(loopback *test, client *player,
                                   vt_grant grant, bool state_first,
                                   unsigned device, uint64_t base) {
  uint8_t keys[VT_NET_KEY_BYTES] = {1u << 4};
  CHECK(vt_net_send_desktop_state(player->events, &grant, base + 14, keys, 1) ==
        QLINQ_SEND_SENT);
  CHECK(vt_net_send_refresh(player->pad, &grant, base + 15) == QLINQ_SEND_SENT);
  uint64_t deadline = vt_ipc_now() + UINT64_C(40000000);
  while (vt_ipc_now() < deadline) {
    pump(test);
  }
  test->drop_player = true;
  deadline = vt_ipc_now() + UINT64_C(210000000);
  while (vt_ipc_now() < deadline) {
    pump(test);
  }
  test->drop_player = false;
  wait_media_clients(test, 1, 0, UINT16_MAX);
  CHECK(player->pointer_echo == 0 && player->state.leases[0] == grant.lease);

  vt_input state = {.seat = 1,
                    .endpoint = device == VT_DEVICE_GAMEPAD ? 3 : 4,
                    .device = device,
                    .sequence = base + 18};
  if (state_first) {
    CHECK(vt_net_send_input(player->pad, &grant, &state) == QLINQ_SEND_SENT);
    deadline = vt_ipc_now() + UINT64_C(20000000);
    while (vt_ipc_now() < deadline) {
      pump(test);
    }
  }
  CHECK(vt_net_send_refresh(player->pad, &grant, base + 21) == QLINQ_SEND_SENT);
  deadline = vt_ipc_now() + UINT64_C(20000000);
  while (vt_ipc_now() < deadline) {
    pump(test);
  }
  if (!state_first) {
    CHECK(vt_net_send_input(player->pad, &grant, &state) == QLINQ_SEND_SENT);
  }
  vt_input stale = {.seat = 1,
                    .endpoint = 1,
                    .device = VT_DEVICE_KEYBOARD,
                    .sequence = base + 19,
                    .state.key = {5, true}};
  CHECK(vt_net_send_input(player->events, &grant, &stale) == QLINQ_SEND_SENT);
  CHECK(vt_net_send_desktop_state(player->events, &grant, base + 20, keys, 1) ==
        QLINQ_SEND_SENT);
  wait_media_clients(test, 1, 0, UINT16_MAX);
  CHECK(player->pointer_echo == 0);

  CHECK(vt_net_send_desktop_state(player->events, &grant, base + 22, keys, 1) ==
        QLINQ_SEND_SENT);
  deadline = vt_ipc_now() + UINT64_C(1000000000);
  while (player->echo != base + 22 || player->pointer_echo != base + 22) {
    CHECK(vt_ipc_now() < deadline);
    CHECK(vt_session_step(test->session, test->next_tick, &test->next_tick) ==
          0);
    pump(test);
  }
  CHECK(player->state.leases[0] == grant.lease);
  puts(
      "Desktop held controls recovered on the same seat after neutralization.");
}

static void open_client(loopback *test, client *viewer, uint64_t id,
                        const qlinq_endpoint_config_t *config) {
  *viewer = (client){.id = id};
  viewer->endpoint = qlinq_connect(test->context, config);
  CHECK(viewer->endpoint);
  viewer->request = qlinq_publish(viewer->endpoint, &vt_net_request_stream);
  viewer->pad = qlinq_publish(viewer->endpoint, &vt_net_pad_stream);
  viewer->events = qlinq_publish(viewer->endpoint, &vt_net_events_stream);
  viewer->catalog = qlinq_subscribe(viewer->endpoint, &vt_net_catalog_stream);
  CHECK(viewer->request && viewer->pad && viewer->events && viewer->catalog &&
        qlinq_subscribe(viewer->endpoint, &vt_net_state_stream) &&
        qlinq_subscribe(viewer->endpoint, &vt_net_video_stream) &&
        qlinq_subscribe(viewer->endpoint, &vt_net_audio_stream));
}

static void wait_snapshots(loopback *test, client *viewer, uint64_t generation,
                           unsigned states, unsigned catalogs) {
  uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (viewer->states < states || viewer->catalogs < catalogs ||
         vt_net_host_retry_at(test->host) != UINT64_MAX) {
    CHECK(vt_ipc_now() < deadline);
    pump(test);
  }
  CHECK(viewer->states == states && viewer->catalogs == catalogs &&
        viewer->state.generation == generation);
  CHECK(!viewer->catalog || !catalogs ||
        viewer->catalog_generation == generation);
}

static void check_discovery(qlinq_endpoint_config_t config) {
  loopback test = {
      .context = qlinq_context_create(NULL),
      .session = vt_session_create(vt_test_catalog, vt_test_catalog_count),
      .relay_in = -1,
  };
  CHECK(test.context && test.session);
  /* Force the second record per stream to block until QLINQ is serviced. */
  config.limits.max_stream_unsent_bytes = 1;
  test.host = vt_net_host_open(test.context, &config, test.session);
  CHECK(test.host);
  config.remote_addresses[0] = "127.0.0.1";
  config.remote_address_count = 1;
  client *first = &test.clients[0], *late = &test.clients[1];
  client *small = &test.clients[2];
  uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
  for (size_t i = 0; i < 3; i++) {
    client *v = &test.clients[i];
    /* Even an empty catalog must be withheld if a future full-size
     * replacement could exceed the peer's negotiated limit. */
    if (v == small) {
      config.limits.max_reliable_record_bytes = 116;
    }
    v->endpoint = qlinq_connect(test.context, &config);
    CHECK(v->endpoint && qlinq_subscribe(v->endpoint, &vt_net_state_stream));
    wait_snapshots(&test, v, 0, 1, 0);
    v->catalog = qlinq_subscribe(v->endpoint, &vt_net_catalog_stream);
    CHECK(v->catalog);
    while (test.catalog_joins < i + 1) {
      CHECK(vt_ipc_now() < deadline);
      pump(&test);
    }
    wait_snapshots(&test, v, 0, 1, v == small ? 0 : 1);
  }
  /* The small peer can receive state even when the roster grows past 116. */
  vt_net_host_info info;
  vt_net_host_get_info(test.host, &info);
  CHECK(info.roster.count == 3);
  for (size_t i = 0; i < info.roster.count; i++) {
    CHECK(vt_net_host_set_nickname(test.host, info.roster.entries[i].member_id,
                                   "1234567890123456789012345678901"));
  }
  CHECK(vt_net_host_publish(test.host) == 0);
  wait_snapshots(&test, small, 0, 1, 0);
  CHECK(vt_session_select(test.session, "dual-pad") == VT_SELECT_OK);
  wait_snapshots(&test, first, 1, 2, 2);
  wait_snapshots(&test, late, 1, 2, 2);
  wait_snapshots(&test, small, 1, 2, 0);

  qlinq_stream_close(late->catalog);
  late->catalog = NULL;
  deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (!test.catalog_leaves) {
    CHECK(vt_ipc_now() < deadline);
    pump(&test);
  }
  CHECK(vt_session_select(test.session, "dual-pad") == VT_SELECT_OK);
  wait_snapshots(&test, first, 2, 3, 3);
  wait_snapshots(&test, late, 2, 3, 2);
  wait_snapshots(&test, small, 2, 3, 0);
  late->catalog = qlinq_subscribe(late->endpoint, &vt_net_catalog_stream);
  CHECK(late->catalog);
  wait_snapshots(&test, late, 2, 3, 3);

  /* Queue generation 3, force backpressure on 4 and supersede it with 5.
   * All peers must catch up without any further control or media change. */
  for (unsigned generation = 3; generation <= 5; generation++) {
    CHECK(vt_session_select(test.session, "dual-pad") == VT_SELECT_OK);
    CHECK(vt_net_host_publish(test.host) == 0);
    CHECK((vt_net_host_retry_at(test.host) != UINT64_MAX) == (generation > 3));
  }
  wait_snapshots(&test, first, 5, 5, 5);
  wait_snapshots(&test, late, 5, 5, 5);
  wait_snapshots(&test, small, 5, 5, 0);
  /* this peer's 116-byte limit fits dual-pad but not quad-pad; skip
   * oversized state without losing subscription or busy retrying */
  CHECK(vt_session_select(test.session, "quad-pad") == VT_SELECT_OK);
  wait_snapshots(&test, first, 6, 6, 6);
  wait_snapshots(&test, late, 6, 6, 6);
  wait_snapshots(&test, small, 5, 5, 0);
  CHECK(vt_session_select(test.session, "dual-pad") == VT_SELECT_OK);
  wait_snapshots(&test, first, 7, 7, 7);
  wait_snapshots(&test, late, 7, 7, 7);
  wait_snapshots(&test, small, 7, 6, 0);
  CHECK(!test.media_joins);
  vt_net_host_close(test.host);
  qlinq_context_destroy(test.context);
  vt_session_destroy(test.session);
  puts(
      "Catalog-only viewers synchronized on late join, resubscribe and retry.");
}

static void check_host_cc(qlinq_endpoint_config_t base) {
  static const struct {
    const char *env;
    qlinq_congestion_control_t configured;
    qlinq_pacing_t pacing;
    bool experimental_cuback;
    const char *expected;
  } cases[] = {
      {NULL, QLINQ_CC_DEFAULT, QLINQ_PACING_DEFAULT, false, "bbr"},
      {NULL, QLINQ_CC_CUBIC, QLINQ_PACING_DEFAULT, false, "cubic"},
      {NULL, QLINQ_CC_DEFAULT, QLINQ_PACING_DISABLED, false, "reno"},
      {NULL, QLINQ_CC_DEFAULT, QLINQ_PACING_DEFAULT, true, "cuback"},
      {"default", QLINQ_CC_DEFAULT, QLINQ_PACING_DEFAULT, false, "reno"},
      {"reno", QLINQ_CC_BBR, QLINQ_PACING_DEFAULT, false, "reno"},
      {"reno", QLINQ_CC_DEFAULT, QLINQ_PACING_DEFAULT, true, "reno"},
      {"cubic", QLINQ_CC_DEFAULT, QLINQ_PACING_DEFAULT, false, "cubic"},
      {"bbr", QLINQ_CC_RENO, QLINQ_PACING_DISABLED, false, "bbr"},
  };
  CHECK(unsetenv("VULTITAP_LOSS_TOLERANT") == 0);
  for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
    if (cases[i].env) {
      CHECK(setenv("VULTITAP_CC", cases[i].env, 1) == 0);
    } else {
      CHECK(unsetenv("VULTITAP_CC") == 0);
    }
    qlinq_endpoint_config_t config = base;
    config.congestion_control = cases[i].configured;
    config.pacing = cases[i].pacing;
    config.experimental_cuback = cases[i].experimental_cuback;
    qlinq_context_t *ctx = qlinq_context_create(NULL);
    vt_session *session =
        vt_session_create(vt_test_catalog, vt_test_catalog_count);
    CHECK(ctx && session);
    vt_net_host *host = vt_net_host_open(ctx, &config, session);
    CHECK(host);
    qlinq_endpoint_config_t client_config = base;
    client_config.remote_addresses[0] = "127.0.0.1";
    client_config.remote_address_count = 1;
    qlinq_endpoint_t *guest = qlinq_connect(ctx, &client_config);
    CHECK(guest);
    bool host_ready = false, guest_ready = false;
    uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
    while (!host_ready || !guest_ready) {
      CHECK(vt_ipc_now() < deadline);
      CHECK(qlinq_service(ctx, 5) >= QLINQ_STATUS_OK);
      qlinq_event_t event;
      while (qlinq_next_event(ctx, &event)) {
        if (event.type == QLINQ_EVENT_PEER_READY) {
          qlinq_peer_info_t peer;
          CHECK(qlinq_endpoint_get_peer(event.endpoint, event.peer_id, &peer));
          if (event.endpoint == guest) {
            CHECK(!strcmp(peer.congestion_control, "reno"));
            guest_ready = true;
          } else {
            CHECK(!strcmp(peer.congestion_control, cases[i].expected));
            host_ready = true;
          }
        }
        qlinq_event_release(&event);
      }
    }
    vt_net_host_close(host);
    qlinq_context_destroy(ctx);
    vt_session_destroy(session);
  }
  CHECK(unsetenv("VULTITAP_CC") == 0);
  puts("Host congestion control defaults and overrides passed.");
}

int main(int argc, char **argv) {
  CHECK(argc == 4);
  static const char secret[] = "vultitap-loopback-test";
  const uint16_t port = loopback_port();
  const qlinq_endpoint_config_t base = {
      .bind_addresses = {"127.0.0.1"},
      .bind_address_count = 1,
      .port = port,
      .security = {.certificate_file = argv[1],
                   .private_key_file = argv[2],
                   .trust_store_file = argv[1],
                   .verify_peer = true,
                   .shared_secret = secret,
                   .shared_secret_size = sizeof(secret) - 1},
  };
  check_discovery(base);
  qlinq_endpoint_config_t config = base;
  char helper[PATH_MAX];
  vt_catalog_entry catalog[] = {
      vt_test_catalog[0],
      {"pattern-uds",
       &vt_uds_ops,
       {.width = 256,
        .height = 224,
        .helper_path = vt_test_app_helper(helper),
        .manual_clock = true}},
      {"broken-helper",
       &vt_uds_ops,
       {.width = 256, .height = 224, .helper_path = argv[3]}},
      {"keyboard-pointer",
       &vt_test_app_ops,
       {.width = 256,
        .height = 224,
        .config_text = "layout=keyboard-pointer\nmixed=1\n"}},
  };
  loopback test = {
      .context = qlinq_context_create(NULL),
      .session = vt_session_create(catalog, sizeof(catalog) / sizeof(*catalog)),
  };
  CHECK(test.context && test.session);
  CHECK(vt_session_select(test.session, "dual-pad") == VT_SELECT_OK);
  test.host = vt_net_host_open(test.context, &config, test.session);
  CHECK(test.host);
  config.remote_addresses[0] = "127.0.0.1";
  config.remote_address_count = 1;
  uint16_t relay_port = open_relay(&test, port);
  config.port = relay_port;
  open_client(&test, &test.clients[0], 1, &config);
  config.port = port;
  open_client(&test, &test.clients[1], 2, &config);
  client *player = &test.clients[0], *spectator = &test.clients[1];
  wait_state(&test, "dual-pad", 1);
  vt_net_request claim = {.operation = VT_NET_CLAIM,
                          .grant = {.generation = 1, .seat = 1}};
  vt_net_decision granted = request(&test, player, claim);
  CHECK(granted.accepted && granted.grant.lease &&
        granted.grant.generation == 1);
  claim.id = granted.id;
  vt_net_decision retry = request(&test, player, claim);
  CHECK(retry.accepted && retry.grant.lease == granted.grant.lease);
  claim.id = 0;
  CHECK(!request(&test, spectator, claim).accepted); /* seat already occupied */
  vt_input held = {.seat = 1,
                   .endpoint = 1,
                   .device = VT_DEVICE_GAMEPAD,
                   .sequence = 1,
                   .state.pad_buttons = 1};
  vt_grant input_grant = granted.grant;
  wait_seats(&test, 1, 1, 1);
  send_pad(&test, spectator, input_grant, held);
  wait_media(&test, 0, 0);
  send_pad(&test, player, input_grant, held);
  player->retain_old = true;
  wait_media(&test, held.sequence, 0x07e0);

  /* reject embedded NUL in app_id */
  uint8_t bad_state[23 + 8 * VT_MAX_ENDPOINTS] = {
      [1] = 1, [3] = 1, [11] = 1, [20] = 2, [22 + 8 * VT_MAX_ENDPOINTS] = 'x',
  };
  vt_net_state parsed;
  CHECK(!vt_net_decode_state(
      &(qlinq_record_t){.data = bad_state, .size = sizeof(bad_state)},
      &parsed));
  uint16_t found_ver = 0, expected_ver = 0;
  CHECK(!vt_net_record_version_mismatch(
      &(qlinq_record_t){.data = bad_state, .size = sizeof(bad_state)},
      &found_ver, &expected_ver));
  bad_state[1] = 99;
  CHECK(vt_net_record_version_mismatch(
            &(qlinq_record_t){.data = bad_state, .size = sizeof(bad_state)},
            &found_ver, &expected_ver) &&
        found_ver == 99 && expected_ver == 1);

  /* leave a native frame and PCM block queued on the host as it switches */
  CHECK(vt_session_step(test.session, test.next_tick, &test.next_tick) == 0);
  CHECK(vt_session_select(test.session, "pattern-uds") == VT_SELECT_OK);
  wait_state(&test, "pattern-uds", 2);
  CHECK(player->retained_video.record.data &&
        player->retained_audio.record.data);
  vt_stream_sample stale = {0};
  CHECK(!vt_stream_sample_decode(&player->retained_video.record,
                                 player->state.generation,
                                 player->video_binding, &stale) &&
        !vt_stream_sample_decode(&player->retained_audio.record,
                                 player->state.generation,
                                 player->audio_binding, &stale));
  qlinq_event_release(&player->retained_video);
  qlinq_event_release(&player->retained_audio);
  player->retain_old = false;
  send_pad(&test, player, input_grant, held);
  wait_media(&test, 0, 0);
  claim.grant.generation = 2;
  granted = request(&test, player, claim);
  CHECK(granted.accepted && granted.grant.generation == 2);
  input_grant = granted.grant;
  send_pad(&test, player, input_grant, held);
  wait_media(&test, held.sequence, 0x07e0);

  CHECK(vt_session_select(test.session, "dual-pad") == VT_SELECT_OK);
  wait_state(&test, "dual-pad", 3);
  send_pad(&test, player, input_grant, held);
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
  input_grant = granted.grant;
  held.sequence = 2;
  send_pad(&test, player, input_grant, held);
  vt_input released = held;
  released.sequence++;
  released.state.pad_buttons = 0;
  send_pad(&test, player, input_grant, released);
  send_pad(&test, player, input_grant,
           held); /* an older datagram must not re-press */
  wait_media(&test, released.sequence, 0);

  /* release updates both viewers while media stays on generation 6 */
  uint64_t occupied_revision = player->state.revision;
  CHECK(request(&test, player,
                (vt_net_request){
                    .operation = VT_NET_RELEASE,
                    .grant = granted.grant,
                })
            .accepted);
  wait_seats(&test, 6, occupied_revision, 0);
  wait_media(&test, 0, 0);
  granted = request(&test, spectator, claim);
  CHECK(granted.accepted && granted.grant.generation == 6);
  input_grant = granted.grant;
  held.sequence = released.sequence + 1;
  send_pad(&test, spectator, input_grant, held);
  wait_media(&test, held.sequence, 0x07e0);

  /* disconnecting with a held button clears the seat while the other client
   * stays connected */
  test.expect_disconnect = true;
  CHECK(qlinq_endpoint_shutdown(spectator->endpoint, "loopback complete") ==
        QLINQ_STATUS_OK);
  deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (test.host_disconnects < 1 ||
         !qlinq_endpoint_is_drained(spectator->endpoint)) {
    CHECK(vt_ipc_now() < deadline);
    pump(&test);
  }
  qlinq_endpoint_close(spectator->endpoint);
  spectator->endpoint = NULL;
  wait_media_clients(&test, 1, 0, 0);
  CHECK(request(&test, player, claim).accepted);

  CHECK(vt_session_select(test.session, "keyboard-pointer") == VT_SELECT_OK);
  deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (player->state.generation != 7) {
    CHECK(vt_ipc_now() < deadline);
    pump(&test);
  }
  claim.grant.generation = 7;
  granted = request(&test, player, claim);
  CHECK(granted.accepted);
  vt_input key = {.seat = 1,
                  .endpoint = 1,
                  .device = VT_DEVICE_KEYBOARD,
                  .sequence = 10,
                  .state.key = {4, true}};
  vt_input pointer = {.seat = 1,
                      .endpoint = 2,
                      .device = VT_DEVICE_POINTER,
                      .sequence = 11,
                      .state.pointer = {.dx = 3, .dy = -2, .buttons = 1}};
  CHECK(vt_net_send_input(player->events, &granted.grant, &key) ==
        QLINQ_SEND_SENT);
  CHECK(vt_net_send_input(player->events, &granted.grant, &pointer) ==
        QLINQ_SEND_SENT);
  key.sequence = 12;
  key.state.key.pressed = false;
  CHECK(vt_net_send_input(player->events, &granted.grant, &key) ==
        QLINQ_SEND_SENT);
  pointer.sequence = 13;
  pointer.state.pointer.buttons = 0;
  CHECK(vt_net_send_input(player->events, &granted.grant, &pointer) ==
        QLINQ_SEND_SENT);
  while (player->echo != key.sequence ||
         player->pointer_echo != pointer.sequence) {
    CHECK(vt_ipc_now() < deadline);
    CHECK(vt_session_step(test.session, test.next_tick, &test.next_tick) == 0);
    pump(&test);
  }

  check_desktop_recovery(&test, player, granted.grant, true, VT_DEVICE_GAMEPAD,
                         0);
  check_desktop_recovery(&test, player, granted.grant, false, VT_DEVICE_GAMEPAD,
                         32);
  check_desktop_recovery(&test, player, granted.grant, true, VT_DEVICE_TOUCH,
                         64);
  check_desktop_recovery(&test, player, granted.grant, false, VT_DEVICE_TOUCH,
                         96);

  CHECK(vt_session_select(test.session, "dual-pad") == VT_SELECT_OK);
  open_client(&test, spectator, 2, &config);
  wait_state(&test, "dual-pad", 8);
  test.expect_disconnect = false;

  /* hello nickname announcement, roster sync, and host seat release without
   * disconnect */
  CHECK(vt_net_send_hello(player->request, ++player->send_sequence, player->id,
                          false, "Joe") == QLINQ_SEND_SENT);
  CHECK(vt_net_send_hello(spectator->request, ++spectator->send_sequence,
                          spectator->id, true, "Recorder") == QLINQ_SEND_SENT);
  claim.grant.generation = 8;
  granted = request(&test, player, claim);
  CHECK(granted.accepted && granted.grant.seat == 1);
  deadline = vt_ipc_now() + UINT64_C(3000000000);
  for (;;) {
    CHECK(vt_ipc_now() < deadline);
    pump(&test);
    bool saw_joe = false, saw_rec = false;
    for (size_t i = 0; i < spectator->roster.count; i++) {
      const vt_net_participant *p = &spectator->roster.entries[i];
      if (!strcmp(p->nickname, "Joe") && p->online && p->seat == 1) {
        saw_joe = true;
      }
      if (!strcmp(p->nickname, "Recorder") && p->online && p->observer &&
          !p->seat) {
        saw_rec = true;
      }
    }
    if (saw_joe && saw_rec && player->have_welcome && spectator->have_welcome) {
      break;
    }
  }
  CHECK(player->welcome.participant == player->id && player->welcome.can_play &&
        player->welcome.member_id != 0);
  CHECK(spectator->welcome.participant == spectator->id &&
        spectator->welcome.can_play && spectator->welcome.member_id != 0);
  /* spoofed HELLO using another peer's participant ID must be ignored */
  uint32_t player_member = player->welcome.member_id;
  player->have_welcome = false;
  CHECK(vt_net_send_hello(spectator->request, ++spectator->send_sequence,
                          player->id, true, "Spoof") == QLINQ_SEND_SENT);
  for (int i = 0; i < 15; i++) {
    pump(&test);
  }
  CHECK(!player->have_welcome && player->welcome.member_id == player_member);
  vt_net_host_info info;
  vt_net_host_get_info(test.host, &info);
  CHECK(info.online_count == 2 && info.roster.count == 2);
  uint64_t rev_before_release = player->state.revision;
  CHECK(vt_net_host_release_seat(test.host, 1));
  wait_seats(&test, 8, rev_before_release, 0);
  CHECK(test.host_disconnects == 1);
  wait_media(&test, 0, 0);
  puts("Roster nicknames synced and host released seat without disconnecting "
       "player.");

  /* observer flag blocks seat claims until peer leaves observer mode */
  claim.grant.seat = 2;
  CHECK(!request(&test, spectator, claim).accepted);
  CHECK(vt_net_send_hello(spectator->request, ++spectator->send_sequence,
                          spectator->id, false, "Player2") == QLINQ_SEND_SENT);
  deadline = vt_ipc_now() + UINT64_C(3000000000);
  for (;;) {
    CHECK(vt_ipc_now() < deadline);
    pump(&test);
    bool cleared = false;
    for (size_t i = 0; i < spectator->roster.count; i++) {
      const vt_net_participant *p = &spectator->roster.entries[i];
      if (!strcmp(p->nickname, "Player2") && !p->observer) {
        cleared = true;
      }
    }
    if (cleared) {
      break;
    }
  }

  check_player_outage(&test);

  vt_net_host_close(test.host);
  qlinq_context_destroy(test.context);
  vt_session_destroy(test.session);
  CHECK(close(test.relay_in) == 0 && close(test.relay_out) == 0);
  puts("Authenticated QLINQ loopback kept both participants connected through "
       "switches and helper failure.");
  check_host_cc(base);
  return 0;
}
