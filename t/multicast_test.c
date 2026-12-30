#define _POSIX_C_SOURCE 200809L

#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "ipc/codec.h"
#include "ipc/wire.h"
#include "media/compact.h"
#include "test_app.h"

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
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

enum {
  PEER_COUNT = 4,
  SCRIPT_FRAMES = 18,
  LOSSY_FRAMES = 28,
};

typedef struct {
  const char *role;
  bool player;
  bool observer;
  bool multicast;
  const char *multicast_iface;
  uint8_t simulated_loss;

  qlinq_endpoint_t *endpoint;
  qlinq_stream_t *request, *pad, *catalog, *video, *audio;
  uint64_t id, next_request, send_sequence;
  uint32_t ready_peer;
  uint32_t member_id;
  vt_net_state state;
  uint64_t catalog_gen;
  vt_stream_offer video_offer;
  vt_stream_offer audio_offer;
  vt_net_decision decision;
  vt_net_welcome welcome;
  bool have_welcome;
  bool disconnected;

  uint64_t frames_received;
  uint64_t audio_blocks;
  uint64_t last_frame_index;
  uint64_t last_echo[2];
  uint64_t hashes[64];
  bool saw_frame[64];
} test_peer;

typedef struct {
  qlinq_context_t *context;
  vt_catalog_entry catalog[2];
  vt_session *session;
  vt_net_host *host;
  vt_invites invites;
  test_peer peers[PEER_COUNT];
  size_t peer_count;
  uint64_t next_tick;
  bool allow_disconnect;
  unsigned media_joins;
  unsigned host_disconnects;
  uint64_t pad_records_rx;
  uint8_t scratch[VT_NET_VIDEO_PAYLOAD_MAX];
  uint16_t pixels[VT_VIDEO_PIXELS];
  int16_t samples[VT_AUDIO_FRAMES * 2];
} harness;

static uint64_t fnv1a_pixels(const uint16_t *pixels, size_t count) {
  uint64_t hash = UINT64_C(14695981039346656037);
  const uint8_t *bytes = (const uint8_t *)pixels;
  size_t total = count * sizeof(*pixels);
  for (size_t i = 0; i < total; i++) {
    hash ^= bytes[i];
    hash *= UINT64_C(1099511628211);
  }
  return hash;
}

static uint16_t free_udp_port(void) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  CHECK(fd >= 0);
  struct sockaddr_in addr = {.sin_family = AF_INET,
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t len = sizeof(addr);
  CHECK(bind(fd, (void *)&addr, len) == 0 &&
        getsockname(fd, (void *)&addr, &len) == 0);
  CHECK(close(fd) == 0);
  return ntohs(addr.sin_port);
}

static void handle_peer_event(harness *h, test_peer *peer,
                              const qlinq_event_t *event) {
  if (event->type == QLINQ_EVENT_PEER_READY) {
    peer->ready_peer = event->peer_id;
  } else if (event->type == QLINQ_EVENT_PEER_DISCONNECTED) {
    peer->disconnected = true;
  } else if (event->type == QLINQ_EVENT_RECORD) {
    if (peer->catalog && event->stream == peer->catalog) {
      vt_stream_catalog c;
      CHECK(vt_catalog_decode(event->record.data, event->record.size, &c));
      peer->catalog_gen = c.generation;
      peer->video_offer = (vt_stream_offer){0};
      peer->audio_offer = (vt_stream_offer){0};
      const char *want_v = vt_compact_available() ? "zstd" : "rgb565";
      for (size_t i = 0; i < c.count; i++) {
        const vt_stream_offer *o = &c.tracks[i];
        if (o->type == QLINQ_CONTENT_VIDEO && !strcmp(o->codec, want_v)) {
          peer->video_offer = *o;
        } else if (o->type == QLINQ_CONTENT_AUDIO &&
                   !strcmp(o->codec, "pcm16")) {
          peer->audio_offer = *o;
        }
      }
    } else if (event->content_type == QLINQ_CONTENT_DATA) {
      vt_net_state state;
      vt_net_decision decision;
      vt_net_welcome welcome;
      vt_net_roster roster;
      if (vt_net_decode_roster(&event->record, &roster)) {
        return;
      }
      if (vt_net_decode_state(&event->record, &state)) {
        if (!peer->state.generation ||
            state.generation >= peer->state.generation) {
          peer->state = state;
        }
      } else if (vt_net_decode_welcome(&event->record, &welcome)) {
        if (welcome.participant == peer->id) {
          peer->welcome = welcome;
          peer->have_welcome = true;
          peer->member_id = welcome.member_id;
        }
      } else if (vt_net_decode_decision(&event->record, &decision)) {
        if (decision.participant == peer->id) {
          peer->decision = decision;
        }
      }
    } else if (peer->state.generation &&
               peer->catalog_gen == peer->state.generation) {
      if (event->content_type == QLINQ_CONTENT_VIDEO &&
          peer->video_offer.binding) {
        vt_stream_sample sample = {0};
        if (!vt_stream_sample_decode(&event->record, peer->state.generation,
                                     peer->video_offer.binding, &sample)) {
          return;
        }
        uint32_t w = sample.has_dims ? sample.width : peer->video_offer.width;
        uint32_t h_px =
            sample.has_dims ? sample.height : peer->video_offer.height;
        CHECK(w == h->catalog[0].config.width &&
              h_px == h->catalog[0].config.height);
        size_t raw_size = (size_t)w * h_px * 2;
        const uint8_t *src = sample.data;
        if (!strcmp(peer->video_offer.codec, "zstd") && !sample.raw_fallback) {
          CHECK(vt_compact_decode(h->scratch, raw_size, sample.data,
                                  sample.size));
          src = h->scratch;
        } else {
          CHECK(sample.size == raw_size);
        }
        for (size_t i = 0; i < (size_t)w * h_px; i++) {
          h->pixels[i] = vt_get16(src + 2 * i);
        }
        uint64_t idx =
            sample.has_frame_index ? sample.frame_index : sample.sequence;
        peer->frames_received++;
        peer->last_frame_index = idx;
        for (size_t i = 0; i < sample.echo_count && i < 2; i++) {
          if (sample.echoes[i].endpoint == 1) {
            peer->last_echo[0] = sample.echoes[i].sequence;
          } else if (sample.echoes[i].endpoint == 2) {
            peer->last_echo[1] = sample.echoes[i].sequence;
          }
        }
        if (idx < 64) {
          peer->hashes[idx] = fnv1a_pixels(h->pixels, (size_t)w * h_px);
          peer->saw_frame[idx] = true;
        }
      } else if (event->content_type == QLINQ_CONTENT_AUDIO &&
                 peer->audio_offer.binding) {
        vt_stream_sample sample = {0};
        if (!vt_stream_sample_decode(&event->record, peer->state.generation,
                                     peer->audio_offer.binding, &sample)) {
          return;
        }
        vt_audio audio = {0};
        CHECK(vt_audio_v1_decode_pcm(&sample, h->samples, VT_AUDIO_FRAMES,
                                     &audio));
        CHECK(audio.frame_count == 800);
        peer->audio_blocks++;
      }
    }
  }
}

static void pump(harness *h) {
  CHECK(qlinq_service(h->context, 5) >= QLINQ_STATUS_OK);
  qlinq_event_t event;
  while (qlinq_next_event(h->context, &event)) {
    CHECK(event.type != QLINQ_EVENT_PEER_REJECTED &&
          event.type != QLINQ_EVENT_ERROR);
    if (!h->allow_disconnect) {
      CHECK(event.type != QLINQ_EVENT_PEER_DISCONNECTED);
    }
    bool matched = false;
    for (size_t i = 0; i < h->peer_count; i++) {
      if (h->peers[i].endpoint && event.endpoint == h->peers[i].endpoint) {
        handle_peer_event(h, &h->peers[i], &event);
        matched = true;
        break;
      }
    }
    if (!matched) {
      vt_net_host_event(h->host, &event);
      if (event.type == QLINQ_EVENT_SUBSCRIBER_JOINED &&
          (event.content_type == QLINQ_CONTENT_VIDEO ||
           event.content_type == QLINQ_CONTENT_AUDIO)) {
        h->media_joins++;
      } else if (event.type == QLINQ_EVENT_RECORD &&
                 !strcmp(event.stream_name, "input/state")) {
        h->pad_records_rx++;
      } else if (event.type == QLINQ_EVENT_PEER_DISCONNECTED) {
        h->host_disconnects++;
      }
    }
    qlinq_event_release(&event);
  }
  vt_net_host_expire_inputs(h->host, vt_ipc_now());
  CHECK(vt_net_host_publish(h->host) == 0);
}

static harness *open_harness(const char *cert, const char *key,
                             const char *group_addr, uint16_t *out_port) {
  harness *h = calloc(1, sizeof(*h));
  CHECK(h != NULL);
  /* keep the four-viewer loss test within a single FEC block per frame */
  vt_config config = {
      .width = vt_compact_available() ? 256 : 64,
      .height = vt_compact_available() ? 224 : 56,
      .config_text = "layout=dual-pad\n",
      .manual_clock = true,
  };
  h->catalog[0] = (vt_catalog_entry){"dual-pad", &vt_test_app_ops, config};
  config.config_text = "layout=keyboard-pointer\n";
  h->catalog[1] =
      (vt_catalog_entry){"keyboard-pointer", &vt_test_app_ops, config};
  h->session = vt_session_create(h->catalog, 2);
  CHECK(h->session != NULL);
  CHECK(vt_session_select(h->session, "dual-pad") == VT_SELECT_OK);

  uint16_t port = free_udp_port();
  uint16_t mport = free_udp_port();
  while (mport == port) {
    mport = free_udp_port();
  }
  *out_port = port;

  CHECK(vt_invites_init(&h->invites, "127.0.0.1", port, "127.0.0.1", cert));
  h->context = qlinq_context_create(NULL);
  CHECK(h->context != NULL);

  qlinq_endpoint_config_t cfg = {
      .bind_addresses = {"127.0.0.1"},
      .bind_address_count = 1,
      .port = port,
      .idle_timeout_ms = 5000,
      .security =
          {
              .certificate_file = cert,
              .private_key_file = key,
              .allow_insecure_peer = true,
          },
  };
  if (group_addr) {
    cfg.group_delivery = (qlinq_group_delivery_config_t){
        .enabled = true,
        .group_address = group_addr,
        .port = mport,
        .interface_address = "127.0.0.1",
    };
  }
  h->host = vt_net_host_open_invites(h->context, &cfg, h->session, &h->invites);
  CHECK(h->host != NULL);
  return h;
}

static void close_harness(harness *h) {
  for (size_t i = 0; i < h->peer_count; i++) {
    if (h->peers[i].endpoint) {
      qlinq_endpoint_close(h->peers[i].endpoint);
    }
  }
  vt_net_host_close(h->host);
  qlinq_context_destroy(h->context);
  vt_invites_clear(&h->invites);
  vt_session_destroy(h->session);
  free(h);
}

static void join_peer(harness *h, size_t idx, const char *role, bool player,
                      bool observer, bool multicast,
                      const char *multicast_iface, uint8_t simulated_loss,
                      uint16_t port) {
  CHECK(idx < PEER_COUNT);
  test_peer *p = &h->peers[idx];
  memset(p, 0, sizeof(*p));
  p->role = role;
  p->player = player;
  p->observer = observer;
  p->multicast = multicast;
  p->multicast_iface = multicast_iface;
  p->simulated_loss = simulated_loss;
  p->id = UINT64_C(0x400) + (uint64_t)idx + 1;
  if (idx >= h->peer_count) {
    h->peer_count = idx + 1;
  }

  char token[VT_INVITE_TEXT_SIZE];
  uint32_t inv_id = 0;
  CHECK(vt_invites_create(&h->invites, "dual-pad", player,
                          player && idx < 2 ? (uint8_t)(idx + 1) : 0, role,
                          UINT64_C(900000000000), vt_ipc_now(), token,
                          &inv_id));
  vt_invite decoded;
  CHECK(vt_invite_decode(token, &decoded));

  uint8_t auth[VT_INVITE_AUTH_SIZE] = {0};
  memcpy(auth, decoded.credential, VT_INVITE_KEY_SIZE);
  for (size_t i = 0; i < VT_INVITE_KEY_SIZE; i++) {
    auth[VT_INVITE_KEY_SIZE + i] = (uint8_t)(0x50 + idx * 17 + i);
  }

  qlinq_endpoint_config_t cfg = {
      .bind_addresses = {"127.0.0.1"},
      .bind_address_count = 1,
      .remote_addresses = {"127.0.0.1"},
      .remote_address_count = 1,
      .port = port,
      .idle_timeout_ms = 5000,
      .simulated_loss_rate = simulated_loss,
      .security =
          {
              .trust_store_pem = {decoded.trust, decoded.trust_size},
              .tls_server_name = decoded.tls_name,
              .verify_peer = true,
              .shared_secret = auth,
              .shared_secret_size = sizeof(auth),
          },
  };
  if (multicast) {
    cfg.group_delivery.enabled = true;
    cfg.group_delivery.interface_address =
        multicast_iface ? multicast_iface : "127.0.0.1";
  }

  p->endpoint = qlinq_connect(h->context, &cfg);
  CHECK(p->endpoint != NULL);
  CHECK(qlinq_subscribe(p->endpoint, &vt_net_state_stream) != NULL);
  p->catalog = qlinq_subscribe(p->endpoint, &vt_net_catalog_stream);
  CHECK(p->catalog != NULL);
  p->request = qlinq_publish(p->endpoint, &vt_net_request_stream);
  CHECK(p->request != NULL);
  if (player) {
    p->pad = qlinq_publish(p->endpoint, &vt_net_pad_stream);
    CHECK(p->pad != NULL);
  }
  p->video = qlinq_subscribe(p->endpoint, vt_compact_available()
                                              ? &vt_net_compact_video_stream
                                              : &vt_net_video_stream);
  CHECK(p->video != NULL);
  if (!observer) {
    p->audio = qlinq_subscribe(p->endpoint, &vt_net_audio_stream);
    CHECK(p->audio != NULL);
  }
}

static void wait_peers_ready(harness *h, size_t first, size_t count,
                             unsigned expected_joins) {
  uint64_t deadline = vt_ipc_now() + UINT64_C(6000000000);
  uint64_t next_hello = 0;
  for (;;) {
    bool all = h->media_joins >= expected_joins;
    uint64_t now = vt_ipc_now();
    for (size_t i = first; i < first + count; i++) {
      test_peer *p = &h->peers[i];
      if (!p->ready_peer || !p->state.generation ||
          p->catalog_gen != p->state.generation || !p->have_welcome) {
        all = false;
      }
    }
    if (all) {
      return;
    }
    CHECK(now < deadline);
    if (now >= next_hello) {
      for (size_t i = first; i < first + count; i++) {
        test_peer *p = &h->peers[i];
        if (p->ready_peer && !p->have_welcome) {
          (void)vt_net_send_hello(p->request, ++p->send_sequence, p->id,
                                  p->observer, p->role);
        }
      }
      next_hello = now + UINT64_C(60000000);
    }
    pump(h);
  }
}

static void wait_group_members(harness *h, size_t expected_members) {
  uint64_t deadline = vt_ipc_now() + UINT64_C(6000000000);
  for (;;) {
    vt_net_delivery_stats stats;
    CHECK(vt_net_host_get_delivery_stats(h->host, &stats));
    if (stats.active_group_members == expected_members &&
        (expected_members == 0 || stats.active_group_flows >= 1)) {
      return;
    }
    CHECK(vt_ipc_now() < deadline);
    pump(h);
  }
}

static vt_net_decision claim_seat(harness *h, test_peer *p, uint32_t seat) {
  vt_net_request req = {
      .operation = VT_NET_CLAIM,
      .participant = p->id,
      .id = ++p->next_request,
      .grant = {.generation = p->state.generation, .seat = seat},
  };
  p->decision = (vt_net_decision){0};
  uint8_t bytes[VT_NET_REQUEST_SIZE];
  vt_net_encode_request(bytes, &req);
  uint64_t next_send = 0;
  uint64_t deadline = vt_ipc_now() + UINT64_C(4000000000);
  while (p->decision.id != req.id) {
    uint64_t now = vt_ipc_now();
    CHECK(now < deadline);
    if (now >= next_send) {
      qlinq_record_t record = {
          .sequence = ++p->send_sequence,
          .data = bytes,
          .size = sizeof(bytes),
      };
      qlinq_send_result_t res = qlinq_stream_send(p->request, &record);
      CHECK(res != QLINQ_SEND_INVALID && res != QLINQ_SEND_FAILED);
      next_send = now + UINT64_C(50000000);
    }
    pump(h);
  }
  return p->decision;
}

static void send_pad_buttons(harness *h, test_peer *p, vt_grant grant,
                             uint32_t endpoint, uint64_t seq,
                             uint16_t buttons) {
  vt_input input = {
      .seat = grant.seat,
      .endpoint = endpoint,
      .device = VT_DEVICE_GAMEPAD,
      .sequence = seq,
      .state.pad_buttons = buttons,
  };
  uint64_t target_rx = h->pad_records_rx + 1;
  uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
  bool sent = false;
  while (!sent || h->pad_records_rx < target_rx) {
    if (!sent) {
      qlinq_send_result_t res = vt_net_send_input(p->pad, &grant, &input);
      CHECK(res != QLINQ_SEND_INVALID && res != QLINQ_SEND_FAILED);
      if (res != QLINQ_SEND_WOULD_BLOCK && res != QLINQ_SEND_NO_SUBSCRIBERS) {
        sent = true;
      }
    }
    CHECK(vt_ipc_now() < deadline);
    pump(h);
  }
}

static void step_and_deliver(harness *h, uint64_t frame_idx, size_t active_mask,
                             uint64_t wait_echo1, uint64_t wait_echo2) {
  CHECK(frame_idx < 64);
  CHECK(vt_session_step(h->session, h->next_tick, &h->next_tick) == 0);
  uint64_t deadline = vt_ipc_now() + UINT64_C(5000000000);
  for (;;) {
    pump(h);
    bool done = true;
    for (size_t i = 0; i < h->peer_count; i++) {
      if (!(active_mask & (1u << i))) {
        continue;
      }
      const test_peer *p = &h->peers[i];
      if (!p->saw_frame[frame_idx] ||
          (wait_echo1 && p->last_echo[0] < wait_echo1) ||
          (wait_echo2 && p->last_echo[1] < wait_echo2)) {
        done = false;
      }
    }
    if (done) {
      return;
    }
    if (vt_ipc_now() >= deadline) {
      for (size_t i = 0; i < h->peer_count; i++) {
        const test_peer *p = &h->peers[i];
        fprintf(stderr,
                "frame %" PRIu64 " peer %zu (%s): frames=%" PRIu64
                " last=%" PRIu64 " echo=%" PRIu64 "/%" PRIu64 " saw=%d\n",
                frame_idx, i, p->role, p->frames_received, p->last_frame_index,
                p->last_echo[0], p->last_echo[1], (int)p->saw_frame[frame_idx]);
      }
      CHECK(vt_ipc_now() < deadline);
    }
  }
}

typedef struct {
  uint64_t hashes[SCRIPT_FRAMES];
  vt_net_delivery_stats host_stats;
  vt_net_delivery_stats peer_stats[PEER_COUNT];
} run_result;

static run_result run_four_viewer_script(const char *cert, const char *key,
                                         const char *group_addr,
                                         const bool peer_mcast[PEER_COUNT]) {
  uint16_t port = 0;
  harness *h = open_harness(cert, key, group_addr, &port);

  const char *roles[PEER_COUNT] = {"Player 1", "Player 2", "Spectator",
                                   "Observer"};
  const bool players[PEER_COUNT] = {true, true, false, false};
  const bool observers[PEER_COUNT] = {false, false, false, true};
  size_t expected_mcast = 0;
  for (size_t i = 0; i < PEER_COUNT; i++) {
    join_peer(h, i, roles[i], players[i], observers[i], peer_mcast[i],
              "127.0.0.1", 0, port);
    if (group_addr && peer_mcast[i]) {
      expected_mcast++;
    }
  }
  wait_peers_ready(h, 0, PEER_COUNT, 7);
  if (group_addr) {
    wait_group_members(h, expected_mcast);
  }

  /* verify player seat claims succeed and spectator/observer claims fail */
  vt_net_decision d1 = claim_seat(h, &h->peers[0], 1);
  vt_net_decision d2 = claim_seat(h, &h->peers[1], 2);
  vt_net_decision ds = claim_seat(h, &h->peers[2], 1);
  vt_net_decision dobs = claim_seat(h, &h->peers[3], 2);
  CHECK(d1.accepted && d1.grant.seat == 1);
  CHECK(d2.accepted && d2.grant.seat == 2);
  CHECK(!ds.accepted && !dobs.accepted);

  /* pump a deterministic 18-frame sequence with pad 1 and pad 2 inputs */
  uint64_t echo1 = 0, echo2 = 0;
  uint16_t pad1 = 0, pad2 = 0;
  for (uint64_t f = 0; f < SCRIPT_FRAMES; f++) {
    if (f == 4) {
      pad1 = 0x0001;
    } else if (f == 8) {
      pad2 = 0x0008;
    } else if (f == 12) {
      pad1 = 0x0000;
      pad2 = 0x0000;
    }
    send_pad_buttons(h, &h->peers[0], d1.grant, 1, ++echo1, pad1);
    send_pad_buttons(h, &h->peers[1], d2.grant, 2, ++echo2, pad2);
    step_and_deliver(h, f, 0x0Fu, echo1, echo2);
  }

  run_result out = {0};
  CHECK(vt_net_host_get_delivery_stats(h->host, &out.host_stats));
  for (size_t i = 0; i < PEER_COUNT; i++) {
    CHECK(vt_net_delivery_stats_snapshot(h->peers[i].endpoint,
                                         &out.peer_stats[i]));
    CHECK(h->peers[i].frames_received >= SCRIPT_FRAMES);
    if (!observers[i]) {
      CHECK(h->peers[i].audio_blocks >= SCRIPT_FRAMES);
    } else {
      CHECK(h->peers[i].audio_blocks == 0);
    }
    for (uint64_t f = 0; f < SCRIPT_FRAMES; f++) {
      CHECK(h->peers[i].saw_frame[f]);
      if (i == 0) {
        out.hashes[f] = h->peers[i].hashes[f];
      } else {
        CHECK(h->peers[i].hashes[f] == out.hashes[f]);
      }
    }
  }
  close_harness(h);
  return out;
}

static void test_identical_modes(const char *cert, const char *key) {
  const bool no_mcast[PEER_COUNT] = {false, false, false, false};
  const bool all_mcast[PEER_COUNT] = {true, true, true, true};
  const bool mixed_mcast[PEER_COUNT] = {false, true, true, true};

  run_result unicast = run_four_viewer_script(cert, key, NULL, no_mcast);
  run_result native =
      run_four_viewer_script(cert, key, "232.42.42.11", all_mcast);
  run_result mixed =
      run_four_viewer_script(cert, key, "232.42.42.12", mixed_mcast);

  for (uint64_t f = 0; f < SCRIPT_FRAMES; f++) {
    CHECK(native.hashes[f] == unicast.hashes[f]);
    CHECK(mixed.hashes[f] == unicast.hashes[f]);
  }

  CHECK(unicast.host_stats.group_native_packets_sent == 0);
  CHECK(native.host_stats.group_native_packets_sent > 0);
  CHECK(native.host_stats.group_packets_sent > 0);
  CHECK(native.host_stats.group_fallbacks == 0);
  CHECK(native.host_stats.active_group_members == 4);
  for (size_t i = 0; i < PEER_COUNT; i++) {
    CHECK(native.peer_stats[i].group_packets_received > 0);
    CHECK(native.peer_stats[i].group_fallbacks == 0);
  }
  CHECK(native.host_stats.udp_bytes_sent < unicast.host_stats.udp_bytes_sent);

  CHECK(mixed.host_stats.group_native_packets_sent > 0);
  CHECK(mixed.host_stats.active_group_members == 3);
  CHECK(mixed.host_stats.active_connections == 4);
  CHECK(mixed.peer_stats[0].group_packets_received == 0);
  for (size_t i = 1; i < PEER_COUNT; i++) {
    CHECK(mixed.peer_stats[i].group_packets_received > 0);
  }

  printf("Identical 4-viewer output across unicast (%" PRIu64
         " B), native SSM (%" PRIu64 " B, %" PRIu64
         " native pkts) and mixed (%" PRIu64 " B, %" PRIu64 " native pkts).\n",
         unicast.host_stats.udp_bytes_sent, native.host_stats.udp_bytes_sent,
         native.host_stats.group_native_packets_sent,
         mixed.host_stats.udp_bytes_sent,
         mixed.host_stats.group_native_packets_sent);
}

static void test_late_join_leave_and_rekey(const char *cert, const char *key) {
  uint16_t port = 0;
  harness *h = open_harness(cert, key, "232.42.42.13", &port);
  h->allow_disconnect = true;

  /* start with 2 native players */
  join_peer(h, 0, "Player 1", true, false, true, "127.0.0.1", 0, port);
  join_peer(h, 1, "Player 2", true, false, true, "127.0.0.1", 0, port);
  wait_peers_ready(h, 0, 2, 4);
  wait_group_members(h, 2);

  vt_net_delivery_stats s0, s2, s4, s3;
  CHECK(vt_net_host_get_delivery_stats(h->host, &s0));
  for (uint64_t f = 0; f < 10; f++) {
    step_and_deliver(h, f, 0x03u, 0, 0);
  }
  CHECK(vt_net_host_get_delivery_stats(h->host, &s2));
  uint64_t bytes_2_viewers = s2.udp_bytes_sent - s0.udp_bytes_sent;
  CHECK(s2.group_native_packets_sent > s0.group_native_packets_sent);

  /* late-join spectator and observer mid-session */
  join_peer(h, 2, "Spectator", false, false, true, "127.0.0.1", 0, port);
  join_peer(h, 3, "Observer", false, true, true, "127.0.0.1", 0, port);
  wait_peers_ready(h, 2, 2, 7);
  wait_group_members(h, 4);

  vt_net_delivery_stats before_4;
  CHECK(vt_net_host_get_delivery_stats(h->host, &before_4));
  for (uint64_t f = 10; f < 20; f++) {
    step_and_deliver(h, f, 0x0Fu, 0, 0);
  }
  CHECK(vt_net_host_get_delivery_stats(h->host, &s4));
  uint64_t bytes_4_viewers = s4.udp_bytes_sent - before_4.udp_bytes_sent;

  vt_net_delivery_stats spec_stats, obs_stats;
  CHECK(vt_net_delivery_stats_snapshot(h->peers[2].endpoint, &spec_stats));
  CHECK(vt_net_delivery_stats_snapshot(h->peers[3].endpoint, &obs_stats));
  CHECK(spec_stats.group_packets_received > 0);
  CHECK(obs_stats.group_packets_received > 0);
  /* 4 native viewers must not double source-interface bytes vs 2 viewers */
  CHECK(bytes_4_viewers < bytes_2_viewers * 2);

  /* remove spectator and verify multicast leave + rekey */
  uint64_t rekeys_before = s4.group_rekeys;
  uint64_t spec_frames_before = h->peers[2].frames_received;
  CHECK(h->peers[2].member_id != 0);
  CHECK(vt_net_host_remove_member(h->host, h->peers[2].member_id));

  uint64_t deadline = vt_ipc_now() + UINT64_C(5000000000);
  for (;;) {
    pump(h);
    CHECK(vt_net_host_get_delivery_stats(h->host, &s3));
    if (s3.active_group_members == 3 && s3.group_rekeys > rekeys_before) {
      break;
    }
    CHECK(vt_ipc_now() < deadline);
  }

  /* remaining 2 players and observer continue receiving frames */
  for (uint64_t f = 20; f < 26; f++) {
    step_and_deliver(h, f, 0x0Bu, 0, 0);
  }
  CHECK(h->peers[2].frames_received == spec_frames_before);
  CHECK(h->peers[0].saw_frame[25] && h->peers[1].saw_frame[25] &&
        h->peers[3].saw_frame[25]);

  printf("Late join, member removal and rekey passed (2-viewer=%" PRIu64
         " B, 4-viewer=%" PRIu64 " B, rekeys=%" PRIu64 "->%" PRIu64 ").\n",
         bytes_2_viewers, bytes_4_viewers, rekeys_before, s3.group_rekeys);
  close_harness(h);
}

static void test_unavailable_multicast_fallback(const char *cert,
                                                const char *key) {
  uint16_t port = 0;
  harness *h = open_harness(cert, key, "232.42.42.14", &port);

  /* players join valid loopback interface; spectator uses unusable TEST-NET-1
   */
  join_peer(h, 0, "Player 1", true, false, true, "127.0.0.1", 0, port);
  join_peer(h, 1, "Player 2", true, false, true, "127.0.0.1", 0, port);
  join_peer(h, 2, "Fallback Spectator", false, false, true, "192.0.2.99", 0,
            port);
  wait_peers_ready(h, 0, 3, 6);
  wait_group_members(h, 2);

  for (uint64_t f = 0; f < 10; f++) {
    step_and_deliver(h, f, 0x07u, 0, 0);
  }

  vt_net_delivery_stats host_stats, p1, p2, spec;
  CHECK(vt_net_host_get_delivery_stats(h->host, &host_stats));
  CHECK(vt_net_delivery_stats_snapshot(h->peers[0].endpoint, &p1));
  CHECK(vt_net_delivery_stats_snapshot(h->peers[1].endpoint, &p2));
  CHECK(vt_net_delivery_stats_snapshot(h->peers[2].endpoint, &spec));

  CHECK(host_stats.group_native_packets_sent > 0);
  CHECK(host_stats.active_group_members == 2);
  CHECK(p1.group_packets_received > 0 && p2.group_packets_received > 0);
  CHECK(spec.group_fallbacks > 0 && spec.group_packets_received == 0);
  for (uint64_t f = 0; f < 10; f++) {
    CHECK(h->peers[2].hashes[f] == h->peers[0].hashes[f]);
  }

  printf(
      "Unavailable multicast fell back cleanly to unicast (fallbacks=%" PRIu64
      ", native_pkts=%" PRIu64 ").\n",
      spec.group_fallbacks, host_stats.group_native_packets_sent);
  close_harness(h);
}

typedef struct {
  vt_net_delivery_stats host_stats;
  vt_net_delivery_stats obs_stats;
  uint64_t p1_frames, p2_frames, obs_frames;
  uint64_t p1_audio, p2_audio;
  uint64_t p1_echo, p2_echo;
} lossy_result;

static lossy_result run_lossy_observer(const char *cert, const char *key,
                                       const char *group_addr,
                                       bool observer_multicast) {
  uint16_t port = 0;
  harness *h = open_harness(cert, key, group_addr, &port);

  /* players keep clean native links; only the observer is impaired (15% loss)
   */
  join_peer(h, 0, "Player 1", true, false, true, "127.0.0.1", 0, port);
  join_peer(h, 1, "Player 2", true, false, true, "127.0.0.1", 0, port);
  join_peer(h, 2, "Lossy Observer", false, true, observer_multicast,
            "127.0.0.1", 15, port);
  wait_peers_ready(h, 0, 3, 5);
  wait_group_members(h, observer_multicast ? 3 : 2);

  vt_net_decision d1 = claim_seat(h, &h->peers[0], 1);
  vt_net_decision d2 = claim_seat(h, &h->peers[1], 2);
  CHECK(d1.accepted && d2.accepted);

  uint64_t seq1 = 0, seq2 = 0;
  uint16_t pad1 = 0, pad2 = 0;
  for (uint64_t f = 0; f < LOSSY_FRAMES; f++) {
    if (f % 6 == 2) {
      pad1 = (uint16_t)(1u << (f % 4));
      pad2 = (uint16_t)(1u << ((f + 1) % 4));
    }
    send_pad_buttons(h, &h->peers[0], d1.grant, 1, ++seq1, pad1);
    send_pad_buttons(h, &h->peers[1], d2.grant, 2, ++seq2, pad2);
    /* require clean players to receive every frame; let lossy observer lag/drop
     */
    step_and_deliver(h, f, 0x03u, seq1, seq2);
  }
  for (int k = 0; k < 40; k++) {
    pump(h);
  }

  lossy_result res = {0};
  CHECK(vt_net_host_get_delivery_stats(h->host, &res.host_stats));
  CHECK(vt_net_delivery_stats_snapshot(h->peers[2].endpoint, &res.obs_stats));
  res.p1_frames = h->peers[0].frames_received;
  res.p2_frames = h->peers[1].frames_received;
  res.obs_frames = h->peers[2].frames_received;
  res.p1_audio = h->peers[0].audio_blocks;
  res.p2_audio = h->peers[1].audio_blocks;
  res.p1_echo = h->peers[0].last_echo[0];
  res.p2_echo = h->peers[1].last_echo[1];
  CHECK(res.p1_frames >= LOSSY_FRAMES && res.p2_frames >= LOSSY_FRAMES);
  CHECK(res.p1_audio >= LOSSY_FRAMES && res.p2_audio >= LOSSY_FRAMES);
  CHECK(res.p1_echo == seq1 && res.p2_echo == seq2);
  CHECK(res.host_stats.group_native_packets_sent > 0);
  close_harness(h);
  return res;
}

static void test_lossy_observer_experiment(const char *cert, const char *key) {
  lossy_result native_obs = run_lossy_observer(cert, key, "232.42.42.15", true);
  lossy_result unicast_obs =
      run_lossy_observer(cert, key, "232.42.42.16", false);

  CHECK(native_obs.obs_frames > 0 && unicast_obs.obs_frames > 0);
  CHECK(native_obs.host_stats.publish_expired_before_wire == 0);
  CHECK(unicast_obs.host_stats.publish_expired_before_wire == 0);
  CHECK(native_obs.host_stats.proactive_parity_bytes_sent <=
        unicast_obs.host_stats.proactive_parity_bytes_sent);
  printf("Lossy observer (15%% loss) comparison:\n"
         "  observer native SSM: players=%" PRIu64 "/%" PRIu64
         " frames, obs=%" PRIu64 " frames, parity=%" PRIu64
         " B, expired=%" PRIu64 ", fec_dec=%" PRIu64 "\n"
         "  observer unicast:    players=%" PRIu64 "/%" PRIu64
         " frames, obs=%" PRIu64 " frames, parity=%" PRIu64
         " B, expired=%" PRIu64 ", fec_dec=%" PRIu64 "\n",
         native_obs.p1_frames, native_obs.p2_frames, native_obs.obs_frames,
         native_obs.host_stats.proactive_parity_bytes_sent,
         native_obs.host_stats.publish_expired_before_wire,
         native_obs.obs_stats.fec_objects_decoded, unicast_obs.p1_frames,
         unicast_obs.p2_frames, unicast_obs.obs_frames,
         unicast_obs.host_stats.proactive_parity_bytes_sent,
         unicast_obs.host_stats.publish_expired_before_wire,
         unicast_obs.obs_stats.fec_objects_decoded);
}

static void test_app_switch_and_zero_members(const char *cert,
                                             const char *key) {
  uint16_t port = 0;
  harness *h = open_harness(cert, key, "232.42.42.17", &port);
  h->allow_disconnect = true;

  join_peer(h, 0, "Player 1", true, false, true, "127.0.0.1", 0, port);
  join_peer(h, 1, "Player 2", true, false, true, "127.0.0.1", 0, port);
  wait_peers_ready(h, 0, 2, 4);
  wait_group_members(h, 2);

  vt_net_decision d1 = claim_seat(h, &h->peers[0], 1);
  CHECK(d1.accepted && d1.grant.seat == 1);
  for (uint64_t f = 0; f < 6; f++) {
    step_and_deliver(h, f, 0x03u, 0, 0);
  }

  /* switch app mid-stream while native SSM is active */
  vt_net_delivery_stats p1_before, p2_before;
  CHECK(vt_net_delivery_stats_snapshot(h->peers[0].endpoint, &p1_before));
  CHECK(vt_net_delivery_stats_snapshot(h->peers[1].endpoint, &p2_before));
  CHECK(vt_session_select(h->session, "keyboard-pointer") == VT_SELECT_OK);
  h->next_tick = 0;
  for (size_t i = 0; i < 2; i++) {
    memset(h->peers[i].saw_frame, 0, sizeof(h->peers[i].saw_frame));
  }
  uint64_t deadline = vt_ipc_now() + UINT64_C(5000000000);
  while (h->peers[0].state.generation != 2 ||
         h->peers[1].state.generation != 2) {
    CHECK(vt_ipc_now() < deadline);
    pump(h);
  }
  CHECK(!strcmp(h->peers[0].state.app_id, "keyboard-pointer") &&
        h->peers[0].state.occupied_endpoints == 0);
  for (uint64_t f = 0; f < 6; f++) {
    step_and_deliver(h, f, 0x03u, 0, 0);
  }
  vt_net_delivery_stats p1_after, p2_after;
  CHECK(vt_net_delivery_stats_snapshot(h->peers[0].endpoint, &p1_after));
  CHECK(vt_net_delivery_stats_snapshot(h->peers[1].endpoint, &p2_after));
  CHECK(p1_after.group_packets_received > p1_before.group_packets_received);
  CHECK(p2_after.group_packets_received > p2_before.group_packets_received);

  /* remove both members (2 -> 0) then add a fresh native viewer (0 -> 1) */
  CHECK(vt_net_host_remove_member(h->host, h->peers[0].member_id));
  CHECK(vt_net_host_remove_member(h->host, h->peers[1].member_id));
  wait_group_members(h, 0);

  join_peer(h, 2, "Late Player", true, false, true, "127.0.0.1", 0, port);
  wait_peers_ready(h, 2, 1, 6);
  wait_group_members(h, 1);
  for (uint64_t f = 6; f < 10; f++) {
    step_and_deliver(h, f, 0x04u, 0, 0);
  }
  vt_net_delivery_stats p3_stats;
  CHECK(vt_net_delivery_stats_snapshot(h->peers[2].endpoint, &p3_stats));
  CHECK(p3_stats.group_packets_received > 0);
  puts("App switch over native SSM and 2->0->1 member lifecycle passed.");
  close_harness(h);
}

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s <cert.pem> <key.pem>\n", argv[0]);
    return EXIT_FAILURE;
  }
  puts(vt_compact_available() ? "Multicast test card: Zstd 256x224"
                              : "Multicast test card: RGB565 64x56");
  test_identical_modes(argv[1], argv[2]);
  test_late_join_leave_and_rekey(argv[1], argv[2]);
  test_unavailable_multicast_fallback(argv[1], argv[2]);
  test_lossy_observer_experiment(argv[1], argv[2]);
  test_app_switch_and_zero_members(argv[1], argv[2]);
  puts("Milestone 4 native multicast and mixed delivery checks passed.");
  return EXIT_SUCCESS;
}
