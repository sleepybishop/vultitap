#define _GNU_SOURCE

#include "apps/pattern/pattern.h"
#include "client/runtime.h"
#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "host/session.h"
#include "ipc/codec.h"

#include <arpa/inet.h>
#include <assert.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static uint16_t pick_udp_port(void) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  assert(fd >= 0);
  struct sockaddr_in addr = {
      .sin_family = AF_INET,
      .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
  };
  assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
  socklen_t len = sizeof(addr);
  assert(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
  uint16_t port = ntohs(addr.sin_port);
  close(fd);
  return port;
}

typedef struct {
  vt_client_runtime *rt;
  uint64_t video_frames;
  uint64_t audio_blocks;
  uint64_t latency_samples;
  bool saw_app_switch;
  bool disconnected;
  bool reconnecting;
  char disconnect_friendly[160];
} test_client;

static bool cb_video(void *opaque, const vt_video *frame,
                     const vt_client_video_timing *timing) {
  (void)frame;
  (void)timing;
  test_client *c = opaque;
  c->video_frames++;
  return true;
}

static bool cb_audio(void *opaque, const vt_audio *block, uint32_t sample_rate,
                     bool opus, bool protected_audio, bool concealed,
                     uint64_t missing_samples, size_t wire_bytes) {
  (void)block;
  (void)sample_rate;
  (void)opus;
  (void)protected_audio;
  (void)concealed;
  (void)missing_samples;
  (void)wire_bytes;
  test_client *c = opaque;
  c->audio_blocks++;
  return true;
}

static void cb_state(void *opaque, const vt_net_state *state,
                     bool app_changed) {
  (void)state;
  test_client *c = opaque;
  if (app_changed) {
    c->saw_app_switch = true;
  }
}

static void cb_latency(void *opaque, uint64_t seq, uint64_t frame_index,
                       bool changed, double latency_ms) {
  (void)seq;
  (void)frame_index;
  (void)latency_ms;
  test_client *c = opaque;
  if (changed) {
    c->latency_samples++;
  }
}

static void cb_reconnecting(void *opaque) {
  test_client *c = opaque;
  c->reconnecting = true;
}

static bool cb_disconnected(void *opaque, const char *friendly,
                            const char *detail) {
  (void)detail;
  test_client *c = opaque;
  snprintf(c->disconnect_friendly, sizeof(c->disconnect_friendly), "%s",
           friendly ? friendly : "");
  c->disconnected = true;
  return true;
}

static void pump_host(qlinq_context_t *ctx, vt_net_host *host,
                      vt_session *session, int timeout_ms) {
  uint64_t now = vt_ipc_now();
  uint64_t next_wake = 0;
  vt_net_host_expire_inputs(host, now);
  vt_session_step(session, now, &next_wake);
  assert(qlinq_service(ctx, timeout_ms) >= QLINQ_STATUS_OK);
  qlinq_event_t ev;
  while (qlinq_next_event(ctx, &ev)) {
    vt_net_host_event(host, &ev);
    qlinq_event_release(&ev);
  }
  assert(vt_net_host_publish(host) == 0);
}

static void pump_all(qlinq_context_t *hctx, vt_net_host *host,
                     vt_session *session, test_client **clients, size_t count) {
  pump_host(hctx, host, session, 2);
  for (size_t i = 0; i < count; i++) {
    if (clients[i] && clients[i]->rt) {
      assert(vt_client_step(clients[i]->rt, 1));
    }
  }
}

static bool init_client(test_client *tc, const char *nick, bool observe,
                        bool follow, const vt_invite *invite) {
  *tc = (test_client){0};
  vt_client_config cfg = {
      .observe = observe,
      .follow = follow,
      .mute = observe,
      .callbacks =
          {
              .opaque = tc,
              .on_state = cb_state,
              .on_video_frame = cb_video,
              .on_audio_block = cb_audio,
              .on_input_latency = cb_latency,
              .on_reconnecting = cb_reconnecting,
              .on_disconnected = cb_disconnected,
          },
  };
  snprintf(cfg.nickname, sizeof(cfg.nickname), "%s", nick);
  snprintf(cfg.bind_address, sizeof(cfg.bind_address), "127.0.0.1");
  tc->rt = vt_client_create(&cfg);
  if (!tc->rt) {
    return false;
  }
  vt_client_set_focused(tc->rt, true);
  vt_client_set_report_interval(tc->rt, UINT64_C(300000000));
  char err[160] = {0};
  if (!vt_client_connect_invite(tc->rt, invite, err, sizeof(err))) {
    fprintf(stderr, "connect failed: %s\n", err);
    return false;
  }
  return true;
}

static void test_runtime_and_reports(const char *cert, const char *key) {
  /* exercise a configured rate below the usual adaptation floor */
  bool h264 = vt_predictive_available(VT_VIDEO_H264);
  if (h264) {
    assert(setenv("VULTITAP_CODECS", "1", 1) == 0);
    assert(setenv("VULTITAP_H264_BITRATE_KBPS", "250", 1) == 0);
  }
  vt_session *session =
      vt_session_create(vt_builtin_catalog, vt_builtin_catalog_count);
  assert(session);
  assert(vt_session_select(session, "dual-pad") == VT_SELECT_OK);

  uint16_t port = pick_udp_port();
  vt_invites invites;
  assert(vt_invites_init(&invites, "127.0.0.1", port, "127.0.0.1", cert));

  qlinq_context_t *hctx = qlinq_context_create(NULL);
  assert(hctx);
  qlinq_endpoint_config_t hcfg = {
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
  vt_net_host *host = vt_net_host_open_invites(hctx, &hcfg, session, &invites);
  assert(host);
  unsetenv("VULTITAP_CODECS");
  unsetenv("VULTITAP_H264_BITRATE_KBPS");
  assert(vt_net_host_local_port(host) == port);

  uint64_t now = vt_ipc_now();
  char tok1[VT_INVITE_TEXT_SIZE], tok2[VT_INVITE_TEXT_SIZE],
      tok3[VT_INVITE_TEXT_SIZE];
  vt_invite inv1, inv2, inv3;
  assert(vt_invites_create(&invites, "dual-pad", true, 0, "",
                           UINT64_C(600000000000), now, tok1, NULL));
  assert(vt_invites_create(&invites, "dual-pad", true, 2, "",
                           UINT64_C(600000000000), now, tok2, NULL));
  assert(vt_invites_create(&invites, "dual-pad", false, 0, "",
                           UINT64_C(600000000000), now, tok3, NULL));
  assert(vt_invite_decode(tok1, &inv1));
  assert(vt_invite_decode(tok2, &inv2));
  assert(vt_invite_decode(tok3, &inv3));

  test_client p1, p2, obs;
  assert(init_client(&p1, "Alice", false, true, &inv1));
  assert(init_client(&p2, "Bob", false, true, &inv2));
  assert(init_client(&obs, "Recorder", true, true, &inv3));
  test_client *all[3] = {&p1, &p2, &obs};

  uint64_t deadline = vt_ipc_now() + UINT64_C(6000000000);
  bool tapped = false;
  while (vt_ipc_now() < deadline) {
    pump_all(hctx, host, session, all, 3);
    if (p1.rt->grant.lease && p2.rt->grant.lease && !tapped) {
      vt_client_latch_pad_bits(p1.rt, 1u);
      vt_client_set_pad_held(p1.rt, 1u);
      vt_client_latch_pad_bits(p2.rt, 2u);
      vt_client_set_pad_held(p2.rt, 2u);
      tapped = true;
    }
    vt_net_host_info info;
    vt_net_host_get_info(host, &info);
    size_t with_quality = 0;
    for (size_t i = 0; i < info.roster.count; i++) {
      if (info.roster.entries[i].has_quality) {
        with_quality++;
      }
    }
    if (p1.rt->grant.seat == 1 && p2.rt->grant.seat == 2 &&
        p1.video_frames >= 20 && p1.audio_blocks >= 10 &&
        p2.video_frames >= 20 && obs.video_frames >= 20 &&
        p1.latency_samples >= 1 && with_quality == 3) {
      break;
    }
  }

  assert(p1.rt->grant.lease != 0 && p1.rt->grant.seat == 1);
  assert(p2.rt->grant.lease != 0 && p2.rt->grant.seat == 2);
  assert(!obs.rt->can_play && obs.rt->grant.lease == 0);
  assert(p1.video_frames >= 20 && p1.audio_blocks >= 10);
  assert(p2.video_frames >= 20 && obs.video_frames >= 20);
  assert(p1.latency_samples >= 1);
  assert(p1.rt->reports_sent >= 1 && p2.rt->reports_sent >= 1 &&
         obs.rt->reports_sent >= 1);

  /* verify zero-copy record_callback receive path across all clients */
  for (size_t i = 0; i < 3; i++) {
    qlinq_endpoint_stats_t estats = {0};
    assert(qlinq_endpoint_get_stats(all[i]->rt->endpoint, &estats));
    assert(estats.record_callbacks_accepted > 0);
    assert(estats.record_callbacks_rejected == 0);
    assert(estats.record_events_queued == 0);
    assert(estats.record_payload_bytes_copied == 0);
  }

  vt_net_host_info info;
  vt_net_host_get_info(host, &info);
  assert(info.online_count == 3 && info.roster.count == 3);
  bool saw_alice = false, saw_bob = false, saw_rec = false;
  for (size_t i = 0; i < info.roster.count; i++) {
    const vt_net_participant *e = &info.roster.entries[i];
    assert(e->online && e->has_quality);
    assert(e->fps_tenths > 100);
    assert(e->rtt_ms >= 0);
    assert(strcmp(vt_net_quality_label(e), "-") != 0);
    if (!strcmp(e->nickname, "Alice")) {
      assert(e->seat == 1 && e->player && !e->observer);
      saw_alice = true;
    } else if (!strcmp(e->nickname, "Bob")) {
      assert(e->seat == 2 && e->player && !e->observer);
      saw_bob = true;
    } else if (!strcmp(e->nickname, "Recorder")) {
      assert(e->seat == 0 && !e->player && e->observer);
      saw_rec = true;
    }
  }
  assert(saw_alice && saw_bob && saw_rec);

  /* release seat without disconnecting, then reclaim seat 1 */
  vt_client_release_seat(p1.rt);
  deadline = vt_ipc_now() + UINT64_C(3000000000);
  uint64_t frames_before = p1.video_frames;
  while (vt_ipc_now() < deadline &&
         (p1.rt->grant.lease != 0 || p1.video_frames < frames_before + 5)) {
    pump_all(hctx, host, session, all, 3);
  }
  assert(p1.rt->grant.lease == 0 && p1.video_frames >= frames_before + 5);

  vt_client_request_seat(p1.rt, 1);
  deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (vt_ipc_now() < deadline && p1.rt->grant.lease == 0) {
    pump_all(hctx, host, session, all, 3);
  }
  assert(p1.rt->grant.lease != 0 && p1.rt->grant.seat == 1);

  /* app switch while connected */
  assert(vt_session_select(session, "keyboard-pointer") == VT_SELECT_OK);
  deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (vt_ipc_now() < deadline &&
         (!p1.saw_app_switch ||
          strcmp(p1.rt->state.app_id, "keyboard-pointer") != 0)) {
    pump_all(hctx, host, session, all, 3);
  }
  assert(p1.saw_app_switch &&
         strcmp(p1.rt->state.app_id, "keyboard-pointer") == 0);

  /* test report-driven adaptation hysteresis (3 bad -> step down, 5 good ->
   * recover) */
  vt_net_host_set_adapt(host, true);
  /* switch back to dual-pad and pause automatic client reports so we control
   * cadence */
  assert(vt_session_select(session, "dual-pad") == VT_SELECT_OK);
  vt_client_set_report_interval(p1.rt, UINT64_C(60000000000));
  vt_client_set_report_interval(p2.rt, UINT64_C(60000000000));
  vt_client_set_report_interval(obs.rt, UINT64_C(60000000000));
  deadline = vt_ipc_now() + UINT64_C(2000000000);
  while (vt_ipc_now() < deadline &&
         strcmp(p1.rt->state.app_id, "dual-pad") != 0) {
    pump_all(hctx, host, session, all, 3);
  }
  assert(strcmp(p1.rt->state.app_id, "dual-pad") == 0);

  uint64_t seq = 90000;
  /* observer degraded reports must NOT trigger adaptation */
  for (int i = 0; i < 4; i++) {
    vt_net_quality_report bad_obs = {
        .participant = obs.rt->id,
        .fps_tenths = 150,
        .max_freeze_ms = 250,
        .freeze_count = (uint16_t)(i + 1),
        .audio_gaps = 4,
        .input_latency_ms = UINT16_MAX,
        .rtt_ms = 200,
        .video_dropped = 8,
    };
    assert(vt_net_send_report(obs.rt->requests, ++seq, &bad_obs) !=
           QLINQ_SEND_FAILED);
    uint64_t wait_until = vt_ipc_now() + UINT64_C(320000000);
    while (vt_ipc_now() < wait_until) {
      pump_all(hctx, host, session, all, 3);
    }
  }
  vt_net_host_get_info(host, &info);
  assert(info.adapt_enabled && info.adapt_level == 0 &&
         info.adapt_step_downs == 0);
  assert(!h264 || info.h264_bitrate_kbps == 250);

  /* 3 degraded player reports spaced >= 950ms apart trigger step-down to level
   * 1 (30 fps) */
  for (int i = 0; i < 3; i++) {
    vt_net_quality_report bad = {
        .participant = p1.rt->id,
        .fps_tenths = 250,
        .max_freeze_ms = 180,
        .freeze_count = (uint16_t)(i + 1),
        .audio_gaps = 3,
        .input_latency_ms = 90,
        .rtt_ms = 110,
        .video_dropped = 5,
    };
    vt_net_quality_report ok_p2 = {
        .participant = p2.rt->id,
        .fps_tenths = 600,
        .max_freeze_ms = 18,
        .rtt_ms = 10,
    };
    assert(vt_net_send_report(p1.rt->requests, ++seq, &bad) !=
           QLINQ_SEND_FAILED);
    assert(vt_net_send_report(p2.rt->requests, ++seq, &ok_p2) !=
           QLINQ_SEND_FAILED);
    uint64_t wait_until = vt_ipc_now() + UINT64_C(980000000);
    while (vt_ipc_now() < wait_until) {
      pump_all(hctx, host, session, all, 3);
    }
  }
  vt_net_host_get_info(host, &info);
  assert(info.adapt_level >= 1 && info.adapt_step_downs >= 1);
  assert(info.video_fps_cap == 30);
  assert(!h264 || info.h264_bitrate_kbps <= 250);

  /* 5 healthy player reports (even at 30 fps) recover back to level 0 */
  for (int i = 0; i < 6; i++) {
    vt_net_quality_report good_p1 = {
        .participant = p1.rt->id,
        .fps_tenths = 300,
        .max_freeze_ms = 35,
        .rtt_ms = 12,
    };
    vt_net_quality_report good_p2 = {
        .participant = p2.rt->id,
        .fps_tenths = 300,
        .max_freeze_ms = 35,
        .rtt_ms = 12,
    };
    assert(vt_net_send_report(p1.rt->requests, ++seq, &good_p1) !=
           QLINQ_SEND_FAILED);
    assert(vt_net_send_report(p2.rt->requests, ++seq, &good_p2) !=
           QLINQ_SEND_FAILED);
    uint64_t wait_until = vt_ipc_now() + UINT64_C(980000000);
    while (vt_ipc_now() < wait_until) {
      pump_all(hctx, host, session, all, 3);
    }
    vt_net_host_get_info(host, &info);
    if (info.adapt_level == 0) {
      break;
    }
  }
  vt_net_host_get_info(host, &info);
  assert(info.adapt_level == 0 && info.adapt_recoveries >= 1 &&
         info.video_fps_cap == 0);
  assert(!h264 || info.h264_bitrate_kbps == 250);

  /* host member removal sends typed close error and suppresses reconnect */
  uint32_t obs_member = obs.rt->member_id;
  assert(obs_member != 0);
  qlinq_path_info_t obs_path = {0};
  assert(qlinq_endpoint_get_path(obs.rt->endpoint, 0, &obs_path) &&
         obs_path.local_port > 0);
  assert(vt_net_host_remove_member(host, obs_member));
  deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (vt_ipc_now() < deadline && !obs.disconnected) {
    pump_all(hctx, host, session, all, 3);
  }
  assert(obs.disconnected && !obs.reconnecting);
  assert(strstr(obs.disconnect_friendly, "Removed from the session") != NULL);

  vt_client_destroy(p1.rt);
  vt_client_destroy(p2.rt);
  vt_client_destroy(obs.rt);
  vt_net_host_close(host);
  qlinq_context_destroy(hctx);
  vt_invites_clear(&invites);
  vt_session_destroy(session);
  puts("Client runtime, multi-peer quality reports and adaptation hysteresis "
       "passed.");
}

static void test_decoupled_env_knobs(const char *cert, const char *key) {
  assert(setenv("VULTITAP_CC", "bbr", 1) == 0);
  assert(setenv("VULTITAP_VIDEO_PARITY", "20", 1) == 0);
  assert(setenv("VULTITAP_ADAPT", "1", 1) == 0);
  assert(setenv("VULTITAP_AUDIO_FEC", "0", 1) == 0);

  vt_session *session =
      vt_session_create(vt_builtin_catalog, vt_builtin_catalog_count);
  assert(session);
  assert(vt_session_select(session, "dual-pad") == VT_SELECT_OK);

  uint16_t port = pick_udp_port();
  qlinq_context_t *hctx = qlinq_context_create(NULL);
  assert(hctx);
  qlinq_endpoint_config_t hcfg = {
      .bind_addresses = {"127.0.0.1"},
      .bind_address_count = 1,
      .port = port,
      .security =
          {
              .certificate_file = cert,
              .private_key_file = key,
              .allow_insecure_peer = true,
          },
  };
  vt_net_host *host = vt_net_host_open(hctx, &hcfg, session);
  assert(host);
  vt_net_host_info info;
  vt_net_host_get_info(host, &info);
  assert(info.adapt_enabled);

  vt_net_host_close(host);
  qlinq_context_destroy(hctx);
  vt_session_destroy(session);

  unsetenv("VULTITAP_CC");
  unsetenv("VULTITAP_VIDEO_PARITY");
  unsetenv("VULTITAP_ADAPT");
  unsetenv("VULTITAP_AUDIO_FEC");
  puts("Decoupled loss-tolerant environment knobs passed.");
}

static void test_four_players(const char *cert, const char *key) {
  vt_session *session =
      vt_session_create(vt_builtin_catalog, vt_builtin_catalog_count);
  assert(session);
  assert(vt_session_select(session, "quad-pad") == VT_SELECT_OK);

  uint16_t port = pick_udp_port();
  vt_invites invites;
  assert(vt_invites_init(&invites, "127.0.0.1", port, "127.0.0.1", cert));

  qlinq_context_t *hctx = qlinq_context_create(NULL);
  assert(hctx);
  qlinq_endpoint_config_t hcfg = {
      .bind_addresses = {"127.0.0.1"},
      .bind_address_count = 1,
      .port = port,
      .security =
          {
              .certificate_file = cert,
              .private_key_file = key,
              .allow_insecure_peer = true,
          },
  };
  vt_net_host *host = vt_net_host_open_invites(hctx, &hcfg, session, &invites);
  assert(host);

  uint64_t now = vt_ipc_now();
  const char *names[4] = {"P1", "P2", "P3", "P4"};
  const uint8_t hints[4] = {1, 2, 3, 4};
  test_client players[4];
  test_client *ptrs[4];
  for (size_t i = 0; i < 4; i++) {
    char tok[VT_INVITE_TEXT_SIZE];
    vt_invite inv;
    assert(vt_invites_create(&invites, "quad-pad", true, hints[i], names[i],
                             UINT64_C(600000000000), now, tok, NULL));
    assert(vt_invite_decode(tok, &inv) && inv.seat_hint == hints[i]);
    assert(init_client(&players[i], names[i], false, true, &inv));
    ptrs[i] = &players[i];
  }

  uint64_t deadline = vt_ipc_now() + UINT64_C(6000000000);
  bool tapped = false;
  while (vt_ipc_now() < deadline) {
    pump_all(hctx, host, session, ptrs, 4);
    bool all_seated = true;
    bool all_ready = true;
    for (size_t i = 0; i < 4; i++) {
      if (!players[i].rt->grant.lease ||
          players[i].rt->grant.seat != (uint32_t)(i + 1)) {
        all_seated = false;
      }
      if (players[i].video_frames < 10 || players[i].latency_samples < 1) {
        all_ready = false;
      }
    }
    if (all_seated && !tapped) {
      for (size_t i = 0; i < 4; i++) {
        uint16_t mask = (uint16_t)(1u << i);
        vt_client_latch_pad_bits(players[i].rt, mask);
        vt_client_set_pad_held(players[i].rt, mask);
      }
      tapped = true;
    }
    if (all_seated && all_ready) {
      break;
    }
  }

  for (size_t i = 0; i < 4; i++) {
    assert(players[i].rt->grant.lease != 0 &&
           players[i].rt->grant.seat == (uint32_t)(i + 1));
    assert(players[i].video_frames >= 10);
    assert(players[i].latency_samples >= 1);
  }
  vt_net_host_info info;
  vt_net_host_get_info(host, &info);
  assert(info.online_count == 4 && info.roster.count == 4);
  bool seen_seat[4] = {false};
  for (size_t i = 0; i < info.roster.count; i++) {
    uint8_t seat = info.roster.entries[i].seat;
    assert(seat >= 1 && seat <= 4);
    seen_seat[seat - 1] = true;
  }
  for (size_t i = 0; i < 4; i++) {
    assert(seen_seat[i]);
    vt_client_destroy(players[i].rt);
  }
  vt_net_host_close(host);
  qlinq_context_destroy(hctx);
  vt_invites_clear(&invites);
  vt_session_destroy(session);
  puts("Four-player quad-pad runtime test passed.");
}

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s <cert> <key>\n", argv[0]);
    return EXIT_FAILURE;
  }
  assert(vt_net_is_loopback_address("127.0.0.2"));
  assert(vt_net_is_loopback_address("0:0:0:0:0:0:0:1"));
  assert(vt_net_is_loopback_address("::ffff:127.0.0.1"));
  assert(!vt_net_is_loopback_address("0.0.0.0"));
  assert(!vt_net_is_loopback_address("::"));
  assert(!vt_net_is_loopback_address("192.0.2.1"));
  test_runtime_and_reports(argv[1], argv[2]);
  test_decoupled_env_knobs(argv[1], argv[2]);
  test_four_players(argv[1], argv[2]);
  return EXIT_SUCCESS;
}
