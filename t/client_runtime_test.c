#define _GNU_SOURCE

#include "client/runtime.h"
#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "host/session.h"
#include "ipc/adapter.h"
#include "ipc/codec.h"
#include "ipc/helper.h"
#include "media/compact.h"
#include "platform/platform.h"
#include "test_app.h"
#include "test_catalog.h"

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
      vt_session_create(vt_test_catalog, vt_test_catalog_count);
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
      vt_client_set_pad_held(p1.rt, 1u);
      vt_client_set_pad_held(p2.rt, 2u);
      tapped = true;
    }
    vt_net_host_info info;
    vt_net_host_get_info(host, &info);
    size_t with_quality = 0;
    for (size_t i = 0; i < info.roster.count; i++) {
      /* a first report may cover the join, before the first decoded frame;
       * wait for the same steady-state quality check we assert below */
      if (info.roster.entries[i].has_quality &&
          info.roster.entries[i].fps_tenths > 100) {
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

  /* repair is directional: the subscription must opt in as well as the
   * publisher, including when six-symbol IDRs have no initial parity */
  if (h264) {
    for (size_t i = 0; i < 3; i++) {
      qlinq_repair_policy_t configured;
      qlinq_effective_repair_policy_t effective;
      assert(qlinq_stream_get_repair_policy(all[i]->rt->video_stream,
                                            &configured, &effective));
      assert(configured.present & QLINQ_REPAIR_REACTIVE);
      assert(configured.reactive_repair);
      assert(effective.reactive_repair);
    }
  }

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
  assert(vt_session_select(session, "quad-pad") == VT_SELECT_OK);
  deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (vt_ipc_now() < deadline &&
         (!p1.saw_app_switch || strcmp(p1.rt->state.app_id, "quad-pad") != 0)) {
    pump_all(hctx, host, session, all, 3);
  }
  assert(p1.saw_app_switch && strcmp(p1.rt->state.app_id, "quad-pad") == 0);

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
      vt_session_create(vt_test_catalog, vt_test_catalog_count);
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
      vt_session_create(vt_test_catalog, vt_test_catalog_count);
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

typedef struct {
  test_client client;
  vt_discovery_status status;
  size_t selected;
  unsigned front, aft, samples, snapshots;
  uint64_t binding, generation, revision;
  uint64_t overrun;
  char aft_name[64];
  bool grid, logger;
} discovery_probe;

static void local_gap(void *ctx, const vt_stream_offer *o,
                      vt_stream_gap_reason reason, uint64_t expected,
                      uint64_t received) {
  discovery_probe *p = ctx;
  assert(reason == VT_STREAM_GAP_OVERRUN && !received && !p->overrun);
  assert(o->queue_mode == VT_STREAM_QUEUE_ORDERED);
  p->overrun = expected;
}

static void selected(void *ctx, vt_discovery_status status,
                     const vt_stream_catalog *catalog,
                     const vt_stream_selection *sel, size_t count) {
  discovery_probe *p = ctx;
  p->status = status;
  p->selected = 0;
  if (status != VT_DISCOVERY_READY) {
    assert(!catalog);
    return;
  }
  assert(catalog && catalog->generation == p->client.rt->state.generation);
  p->snapshots++;
  p->generation = catalog->generation;
  p->revision = catalog->revision;
  if (count) {
    p->status = sel[0].status;
    p->selected = sel[0].count;
    for (size_t i = 1; i < count; i++) {
      assert(sel[i].status == p->status && sel[i].count == p->selected);
      assert(
          !memcmp(sel[i].tracks, sel[0].tracks, p->selected * sizeof(size_t)));
    }
  }
}

static bool camera_frame(void *ctx, const vt_stream_offer *o,
                         const vt_video *frame, uint64_t seq) {
  discovery_probe *p = ctx;
  assert(!p->logger && seq && frame->index == seq && frame->pts_ns);
  assert(p->status == VT_DISCOVERY_READY && p->selected);
  assert(!strcmp(o->purpose, "camera") &&
         frame->width == VT_TEST_STREAMS_WIDTH &&
         frame->height == VT_TEST_STREAMS_HEIGHT);
  if (!strcmp(o->facing, "aft")) {
    assert(frame->pixels[0] == 0xf800);
    p->aft++;
    p->binding = o->binding;
    strcpy(p->aft_name, o->name);
  } else {
    assert(p->grid && !strcmp(o->facing, "front") &&
           frame->pixels[0] == 0x001f);
    p->front++;
  }
  return true;
}

static void telemetry(void *ctx, const vt_stream_offer *o, uint64_t seq,
                      uint64_t pts, const uint8_t *data, size_t length) {
  discovery_probe *p = ctx;
  assert(p->logger && !strcmp(o->aggregation, "combined") && seq && pts);
  char json[128];
  if (o->queue_mode == VT_STREAM_QUEUE_ORDERED && length >= sizeof(json)) {
    /* the byte-limit test pads the JSON record with whitespace */
    assert(length == 512 * 1024 - VT_SAMPLE_HEADER && data[length - 1] == ' ');
    length = sizeof(json) - 1;
  }
  assert(length < sizeof(json));
  memcpy(json, data, length);
  json[length] = 0;
  assert(strstr(json, "speed_mm_s") && strstr(json, "battery_mv"));
  p->samples++;
}

static size_t compact_tracks(vt_net_host *host) {
  const vt_stream_catalog *catalog =
      vt_outputs_net_catalog(vt_net_host_outputs(host));
  size_t count = 0;
  for (size_t i = 0; i < catalog->count; i++)
    if (!strcmp(catalog->tracks[i].codec, "zstd"))
      ++count;
  return count;
}

static void test_stream_discovery(const char *cert, const char *key) {
  vt_stream_source *source = vt_stream_source_create();
  assert(source);
  vt_catalog_entry apps[] = {
      {.id = "sensors",
       .ops = &vt_test_app_ops,
       .config = {.streams = source, .config_text = "kind=streams\n"}},
      vt_test_catalog[0]};
  vt_session *session = vt_session_create(apps, 2);
  assert(session && vt_session_select(session, "sensors") == VT_SELECT_OK);
  uint16_t port = pick_udp_port();
  vt_invites invites;
  assert(vt_invites_init(&invites, "127.0.0.1", port, "127.0.0.1", cert));
  qlinq_context_t *hctx = qlinq_context_create(NULL);
  qlinq_endpoint_config_t host_cfg = {
      .bind_addresses = {"127.0.0.1"},
      .bind_address_count = 1,
      .port = port,
      .security = {.certificate_file = cert,
                   .private_key_file = key,
                   .allow_insecure_peer = true}};
  vt_net_host *host =
      vt_net_host_open_invites(hctx, &host_cfg, session, &invites);
  assert(host);

  vt_stream_intent aft = {.type = QLINQ_CONTENT_VIDEO,
                          .purpose = "camera",
                          .facing = "aft",
                          .schema = "video-v1",
                          .codecs = {"zstd", "rgb565"}};
  vt_stream_intent grid = {
      .type = QLINQ_CONTENT_VIDEO, .purpose = "camera", .all = true};
  vt_stream_intent data = {.type = QLINQ_CONTENT_DATA,
                           .purpose = "telemetry",
                           .aggregation = "combined",
                           .all = true};
  vt_stream_intent wants[] = {aft, grid, data};
  vt_data_schema sample_schema = {.schema = "samples-v1"};
  discovery_probe probe[3] = {0};
  test_client *clients[3];
  for (size_t i = 0; i < 3; i++) {
    clients[i] = &probe[i].client;
    probe[i].logger = i == 2;
    probe[i].grid = i == 1;
    char token[VT_INVITE_TEXT_SIZE], error[160];
    vt_invite invite;
    assert(vt_invites_create(&invites, "sensors", false, 0, NULL,
                             UINT64_C(60000000000), vt_ipc_now(), token, NULL));
    assert(vt_invite_decode(token, &invite));
    vt_client_config client_cfg = {
        .observe = i != 0,
        .discover = true,
        .queued_records = i == 1,
        .intent_count = 1,
        .intents = &wants[i],
        .data_schemas = i == 2 ? &sample_schema : NULL,
        .data_schema_count = i == 2 ? 1 : 0,
        .callbacks = {.opaque = &probe[i],
                      .on_discovery = selected,
                      .on_stream_video = camera_frame,
                      .on_stream_record = telemetry}};
    clients[i]->rt = vt_client_create(&client_cfg);
    assert(clients[i]->rt && vt_client_connect_invite(clients[i]->rt, &invite,
                                                      error, sizeof(error)));
  }
  discovery_probe *panel = &probe[0], *cameras = &probe[1], *logger = &probe[2];
  vt_client_runtime *rt = panel->client.rt;
#define WAIT_UNTIL(test)                                                       \
  do {                                                                         \
    uint64_t end = vt_ipc_now() + UINT64_C(4000000000);                        \
    while (!(test)) {                                                          \
      assert(vt_ipc_now() < end);                                              \
      pump_all(hctx, host, session, clients, 3);                               \
    }                                                                          \
  } while (0)
  WAIT_UNTIL(panel->aft >= 2 && cameras->aft >= 2 && cameras->front >= 2 &&
             logger->samples >= 2);
  const char *preferred = vt_compact_available() ? "cam/2/zstd" : "cam/2/raw";
  assert(compact_tracks(host) == (vt_compact_available() ? 1U : 0U));
  assert(!strcmp(panel->aft_name, preferred) && panel->selected == 1 &&
         cameras->selected == 2);
  assert(!rt->seat && !rt->grant.lease && !rt->pad_stream &&
         !rt->events_stream);
  assert(!logger->client.rt->frames && !logger->client.rt->blocks &&
         !logger->client.rt->video_stream);

  /* Two consumers share one handle. Removing one leaves playback live. */
  vt_stream_intent duplicates[] = {aft, aft};
  assert(vt_client_set_intents(rt, duplicates, 2));
  assert(panel->status == VT_DISCOVERY_READY && panel->selected == 1);
  assert(vt_client_set_intents(rt, &aft, 1));
  /* without compact video both modes use the same raw track; wait for the
   * new catalog and a frame even when the selected name does not change */
  uint64_t revision = panel->revision;
  unsigned old = panel->aft;
  assert(vt_session_reconfigure(session, "mode=raw"));
  WAIT_UNTIL(panel->revision > revision && panel->aft > old &&
             !strcmp(panel->aft_name, "cam/2/raw"));
  assert(!compact_tracks(host));
  uint64_t raw_binding = panel->binding;
  assert(vt_session_reconfigure(session, "mode=front"));
  WAIT_UNTIL(panel->status == VT_DISCOVERY_UNAVAILABLE &&
             cameras->selected == 1);
  old = panel->aft;
  unsigned front = cameras->front;
  WAIT_UNTIL(cameras->front >= front + 2);
  assert(!rt->have_video && panel->aft == old && !panel->front);
  assert(vt_session_reconfigure(session, "mode=renamed"));
  WAIT_UNTIL(!strcmp(panel->aft_name, "camera/rear/raw") &&
             cameras->selected == 2);
  assert(panel->binding != raw_binding && panel->generation == 1);
  assert(vt_session_reconfigure(session, "mode=empty"));
  WAIT_UNTIL(!panel->selected && !cameras->selected && !logger->selected);
  assert(panel->status == VT_DISCOVERY_UNAVAILABLE && !rt->have_video);
  assert(vt_session_reconfigure(session, "mode=raw"));
  WAIT_UNTIL(!strcmp(panel->aft_name, "cam/2/raw") && logger->selected == 1);
  assert(panel->binding != raw_binding && panel->revision > 2);
  grid.all = false;
  assert(vt_client_set_intents(rt, &grid, 1));
  assert(panel->status == VT_DISCOVERY_AMBIGUOUS && !panel->selected);
  assert(vt_client_set_intents(rt, NULL, 0));
  assert(panel->status == VT_DISCOVERY_READY && !panel->selected);
  assert(vt_client_set_intents(rt, &aft, 1));
  old = panel->aft;
  WAIT_UNTIL(panel->aft > old);
  revision = panel->revision;
  old = panel->aft;
  assert(vt_session_reconfigure(session, "mode=both"));
  WAIT_UNTIL(panel->revision > revision && panel->aft > old &&
             !strcmp(panel->aft_name, preferred));
  assert(compact_tracks(host) == (vt_compact_available() ? 1U : 0U));
  assert(vt_session_select(session, "dual-pad") == VT_SELECT_OK);
  WAIT_UNTIL(panel->generation == 2 && logger->generation == 2 &&
             cameras->generation == 2);
  assert(!panel->selected && !cameras->selected && !logger->selected);
  /* An app with standard A/V can exhaust the combined catalog budget.
   * Keep the base tracks usable and accept a smaller replacement. */
  vt_outputs_net *outputs = vt_net_host_outputs(host);
  size_t base_count = vt_outputs_net_catalog(outputs)->count;
  vt_stream_offer extras[VT_CATALOG_TRACKS];
  for (size_t i = 0; i < VT_CATALOG_TRACKS; i++) {
    extras[i] = (vt_stream_offer){.type = QLINQ_CONTENT_DATA,
                                  .delivery = QLINQ_DELIVERY_FIXEDRATE,
                                  .label = "Sensor",
                                  .purpose = "telemetry",
                                  .schema = "samples-v1"};
    snprintf(extras[i].name, sizeof(extras[i].name), "data/%zu", i);
    strcpy(extras[i].stream, extras[i].name);
  }
  assert(vt_stream_source_declare(source, 2, extras, 1));
  assert(vt_outputs_net_update(outputs, source, 2));
  WAIT_UNTIL(panel->revision == vt_outputs_net_catalog(outputs)->revision);
  uint64_t withdrawn =
      vt_outputs_net_catalog(outputs)->tracks[base_count].binding;
  assert(vt_stream_source_declare(source, 2, extras, VT_CATALOG_TRACKS));
  assert(vt_outputs_net_update(outputs, source, 2));
  assert(vt_outputs_net_catalog(outputs)->count == base_count);
  WAIT_UNTIL(panel->revision == vt_outputs_net_catalog(outputs)->revision);
  assert(vt_stream_source_declare(source, 2, extras, 1));
  uint8_t large[QLINQ_MAX_FEC_RECORD_BYTES] = {0};
  assert(
      !vt_stream_source_post(source, 2, 0, 1, 1, false, large, sizeof(large)));
  assert(vt_outputs_net_update(outputs, source, 2));
  assert(vt_outputs_net_catalog(outputs)->count == base_count + 1);
  assert(vt_outputs_net_catalog(outputs)->tracks[base_count].binding >
         withdrawn);
  WAIT_UNTIL(panel->revision == vt_outputs_net_catalog(outputs)->revision);
  assert(vt_session_select(session, "sensors") == VT_SELECT_OK);
  old = panel->aft;
  unsigned samples = logger->samples;
  WAIT_UNTIL(panel->generation == 3 && panel->aft > old &&
             logger->samples > samples);
  assert(!logger->client.rt->frames && !panel->front);
  assert(!vt_stream_source_post(source, 1, 0, 1, 1, false, "stale", 5));
  for (size_t i = 0; i < 3; i++)
    vt_client_destroy(clients[i]->rt);
  vt_net_host_close(host);
  qlinq_context_destroy(hctx);
  vt_invites_clear(&invites);
  vt_session_destroy(session);
  vt_stream_source_destroy(source);
  puts("Aft panel, camera grid and telemetry logger followed withdrawals, "
       "rebinding and app switches.");
#undef WAIT_UNTIL
}

/* Use a small publisher so we can send records deliberately out of order
 * and exercise cases that a conforming host never produces. */
static bool incompatible_limit(void *opaque, const char *reason,
                               const char *detail) {
  (void)detail;
  bool *called = opaque;
  assert(strstr(reason, "reliable-record limit") && strstr(reason, "8192"));
  *called = true;
  return false;
}

static void test_small_record_limit(const char *cert, const char *key) {
  qlinq_context_t *ctx = qlinq_context_create(NULL);
  qlinq_endpoint_config_t cfg = {.bind_addresses = {"127.0.0.1"},
                                 .bind_address_count = 1,
                                 .port = pick_udp_port(),
                                 .security = {.certificate_file = cert,
                                              .private_key_file = key,
                                              .trust_store_file = cert,
                                              .verify_peer = true,
                                              .shared_secret = "test",
                                              .shared_secret_size = 4},
                                 .limits = {.max_reliable_record_bytes = 8192}};
  assert(qlinq_listen(ctx, &cfg));
  bool called = false;
  vt_client_config config = {
      .observe = true,
      .callbacks = {.opaque = &called, .on_disconnected = incompatible_limit}};
  vt_client_runtime *rt = vt_client_create(&config);
  cfg.remote_addresses[0] = "127.0.0.1";
  cfg.remote_address_count = 1;
  assert(rt &&
         vt_client_connect_config(rt, &cfg, NULL, false, 0, false, NULL, 0));
  uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (!called) {
    assert(vt_ipc_now() < deadline);
    assert(qlinq_service(ctx, 1) >= 0);
    qlinq_event_t event;
    while (qlinq_next_event(ctx, &event))
      qlinq_event_release(&event);
    bool ok = vt_client_step(rt, 1);
    assert(ok || called);
  }
  assert(!rt->ready && !rt->joined);
  vt_client_destroy(rt);
  qlinq_context_destroy(ctx);
  puts("Incompatible 8 KiB playback record limit reported.");
}

static bool incompatible_sub_limit(void *opaque, const char *reason,
                                   const char *detail) {
  (void)detail;
  bool *called = opaque;
  assert(strstr(reason, "subscription limit") && strstr(reason, "2"));
  *called = true;
  return false;
}

static void test_small_subscription_limit(const char *cert, const char *key) {
  qlinq_context_t *ctx = qlinq_context_create(NULL);
  qlinq_endpoint_config_t cfg = {.bind_addresses = {"127.0.0.1"},
                                 .bind_address_count = 1,
                                 .port = pick_udp_port(),
                                 .security = {.certificate_file = cert,
                                              .private_key_file = key,
                                              .trust_store_file = cert,
                                              .verify_peer = true,
                                              .shared_secret = "test",
                                              .shared_secret_size = 4},
                                 .limits = {.max_subscriptions_per_peer = 2}};
  assert(qlinq_listen(ctx, &cfg));
  bool called = false;
  vt_client_config config = {
      .observe = true,
      .callbacks = {.opaque = &called,
                    .on_disconnected = incompatible_sub_limit}};
  vt_client_runtime *rt = vt_client_create(&config);
  cfg.remote_addresses[0] = "127.0.0.1";
  cfg.remote_address_count = 1;
  assert(rt &&
         vt_client_connect_config(rt, &cfg, NULL, false, 0, false, NULL, 0));
  uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (!called) {
    assert(vt_ipc_now() < deadline);
    assert(qlinq_service(ctx, 1) >= 0);
    qlinq_event_t event;
    while (qlinq_next_event(ctx, &event))
      qlinq_event_release(&event);
    bool ok = vt_client_step(rt, 1);
    assert(ok || called);
  }
  assert(!rt->ready && !rt->joined);
  vt_client_destroy(rt);
  qlinq_context_destroy(ctx);
  puts("Incompatible 2-slot playback subscription limit reported.");
}

static void test_catalog_recovery(const char *cert, const char *key) {
  qlinq_context_t *ctx = qlinq_context_create(NULL);
  qlinq_endpoint_config_t cfg = {.bind_addresses = {"127.0.0.1"},
                                 .bind_address_count = 1,
                                 .port = pick_udp_port(),
                                 .security = {.certificate_file = cert,
                                              .private_key_file = key,
                                              .trust_store_file = cert,
                                              .verify_peer = true,
                                              .shared_secret = "test",
                                              .shared_secret_size = 4},
                                 .limits = {.max_subscriptions_per_peer = 3}};
  qlinq_endpoint_t *listener = qlinq_listen(ctx, &cfg);
  assert(listener);
  qlinq_stream_t *state = qlinq_publish(listener, &vt_net_state_stream);
  qlinq_stream_t *catalog = qlinq_publish(listener, &vt_net_catalog_stream);
  qlinq_stream_t *sensor = qlinq_publish(
      listener, &(qlinq_stream_config_t){.name = "sample",
                                         .content_type = QLINQ_CONTENT_DATA,
                                         .delivery = QLINQ_DELIVERY_RELIABLE});
  assert(state && catalog && sensor);
  vt_stream_intent intent = {
      .type = QLINQ_CONTENT_DATA, .purpose = "telemetry", .all = true};
  vt_data_schema sample_schema = {.schema = "samples-v1"};
  discovery_probe p = {.logger = true};
  vt_client_config c = {.observe = true,
                        .intent_count = 1,
                        .intents = &intent,
                        .data_schemas = &sample_schema,
                        .data_schema_count = 1,
                        .callbacks = {.opaque = &p,
                                      .on_discovery = selected,
                                      .on_stream_gap = local_gap,
                                      .on_stream_record = telemetry}};
  vt_client_runtime *rt = p.client.rt = vt_client_create(&c);
  cfg.remote_addresses[0] = "127.0.0.1";
  cfg.remote_address_count = 1;
  assert(rt &&
         vt_client_connect_config(rt, &cfg, NULL, false, 0, false, NULL, 0));
  unsigned state_joins = 0, catalog_joins = 0, sensor_joins = 0;
  uint64_t sequence = 0;
#define DRIVE_UNTIL(test)                                                      \
  do {                                                                         \
    uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);                   \
    while (!(test)) {                                                          \
      assert(vt_ipc_now() < deadline);                                         \
      assert(qlinq_service(ctx, 1) >= 0);                                      \
      qlinq_event_t e;                                                         \
      while (qlinq_next_event(ctx, &e)) {                                      \
        if (e.type == QLINQ_EVENT_SUBSCRIBER_JOINED) {                         \
          state_joins += e.stream == state;                                    \
          catalog_joins += e.stream == catalog;                                \
          sensor_joins += e.stream == sensor;                                  \
        }                                                                      \
        qlinq_event_release(&e);                                               \
      }                                                                        \
      assert(vt_client_step(rt, 1));                                           \
    }                                                                          \
  } while (0)
#define SEND(stream, ptr, n)                                                   \
  assert(qlinq_stream_send(stream, &(qlinq_record_t){.sequence = ++sequence,   \
                                                     .data = (ptr),            \
                                                     .size = (n)}) ==          \
         QLINQ_SEND_SENT)
  DRIVE_UNTIL(state_joins && catalog_joins);
  vt_stream_catalog list = {.generation = 1,
                            .revision = 1,
                            .count = 1,
                            .tracks = {{.name = "sample",
                                        .stream = "sensor",
                                        .label = "Sensor",
                                        .binding = 1,
                                        .type = QLINQ_CONTENT_DATA,
                                        .delivery = QLINQ_DELIVERY_RELIABLE,
                                        .purpose = "telemetry",
                                        .aggregation = "combined",
                                        .schema = "samples-v1"}}};
  uint8_t bytes[VT_CATALOG_BYTES];
#define CATALOG()                                                              \
  do {                                                                         \
    size_t n = vt_catalog_encode(&list, bytes, sizeof(bytes));                 \
    assert(n);                                                                 \
    SEND(catalog, bytes, n);                                                   \
  } while (0)
  /* Catalog before session. The first ready callback must see matching state.
   */
  CATALOG();
  uint8_t control[160] = {0};
  vt_put16(control, 1);
  vt_put16(control + 2, 1);
  vt_put64(control + 4, 1);
  vt_put64(control + 12, 1);
  control[20] = 1;
  size_t len = 21 + 8 * VT_MAX_ENDPOINTS;
  control[len++] = 'x';
  len += vt_encode_session_manifest(control + len,
                                    &(vt_manifest){.ticks_per_second = 10});
  SEND(state, control, len);
  DRIVE_UNTIL(p.selected == 1);
  strcpy(list.tracks[0].label, "Changed");
  CATALOG();
  DRIVE_UNTIL(p.status == VT_DISCOVERY_ERROR);
  strcpy(list.tracks[0].label, "Sensor");
  CATALOG();
  DRIVE_UNTIL(p.selected == 1);
  SEND(catalog, "{", 1);
  DRIVE_UNTIL(p.status == VT_DISCOVERY_ERROR);
  list.count = 0;
  list.revision = 2;
  CATALOG();
  DRIVE_UNTIL(p.revision == 2);
  assert(p.status == VT_DISCOVERY_UNAVAILABLE);
  list.count = 1;
  list.revision = 3;
  CATALOG();
  DRIVE_UNTIL(p.status == VT_DISCOVERY_ERROR); /* retired binding */
  list.tracks[0].binding = 2;
  list.tracks[1] = list.tracks[0];
  list.tracks[1].binding = 3;
  strcpy(list.tracks[1].stream, "second");
  strcpy(list.tracks[1].name, "sample-2");
  list.count = 2;
  CATALOG();
  DRIVE_UNTIL(p.revision == 3);
  assert(p.status == VT_DISCOVERY_UNAVAILABLE &&
         !p.selected); /* only one free slot */
  list.revision = 4;
  list.count = 1;
  CATALOG();
  DRIVE_UNTIL(p.selected == 1);
  DRIVE_UNTIL(sensor_joins == 3);
  /* Delayed generation and binding records must not consume the valid
   * sequence number or reach the telemetry decoder. */
  uint8_t sample[VT_SAMPLE_HEADER + 64] = "VTS1";
  vt_put64(sample + 8, 1);
  vt_put64(sample + 16, 1);
  vt_put64(sample + 24, 1);
  vt_put64(sample + 32, 20);
  SEND(sensor, sample, sizeof(sample));
  vt_put64(sample + 16, 2);
  vt_put64(sample + 8, 99);
  SEND(sensor, sample, sizeof(sample));
  vt_put64(sample + 8, 1);
  const char body[] = "{\"speed_mm_s\":100,\"battery_mv\":9900}";
  memcpy(sample + VT_SAMPLE_HEADER, body, sizeof(body) - 1);
  SEND(sensor, sample, VT_SAMPLE_HEADER + sizeof(body) - 1);
  DRIVE_UNTIL(p.samples == 1);
  /* Metadata changes do not tear down an unchanged subscription. */
  list.revision++;
  strcpy(list.tracks[0].label, "New label");
  CATALOG();
  DRIVE_UNTIL(p.revision == 5);
  assert(sensor_joins == 3);
  /* State before catalog. A new app can restart revision and binding IDs. */
  vt_put64(control + 4, 2);
  vt_put64(control + 12, 2);
  SEND(state, control, len);
  DRIVE_UNTIL(p.status == VT_DISCOVERY_PENDING);
  list.generation = 2;
  list.revision = 1;
  list.tracks[0].binding = 1;
  list.tracks[0].queue_mode = VT_STREAM_QUEUE_ORDERED;
  CATALOG();
  DRIVE_UNTIL(p.generation == 2 && p.selected == 1 && sensor_joins == 4);

  /* accumulate callbacks without draining the client FIFO; accepted samples
   * precede the first missing sequence, and the connection remains usable */
  vt_put64(sample + 8, 2);
  vt_put64(sample + 16, 1);
  const size_t sizes[] = {VT_SAMPLE_HEADER + sizeof(body) - 1, 512 * 1024};
  for (size_t k = 0; k < 2; k++) {
    size_t capacity = k ? 2 * VT_STREAM_ORDERED_MAX_BYTES / sizes[k]
                        : 2 * VT_STREAM_ORDERED_QUEUE;
    uint8_t *record = malloc(sizes[k]);
    assert(record);
    memset(record, ' ', sizes[k]);
    memcpy(record, sample, sizes[0]);
    unsigned previous_samples = p.samples;
    p.overrun = 0;
    qlinq_endpoint_stats_t stats;
    assert(qlinq_endpoint_get_stats(rt->endpoint, &stats));
    uint64_t target = stats.record_callbacks_accepted;
    uint64_t end = vt_ipc_now() + UINT64_C(6000000000);
    for (size_t i = 1; i <= capacity + 2; i++) {
      vt_put64(record + 24, i);
      SEND(sensor, record, sizes[k]);
      target++;
      /* service the transport only, so the test controls when dispatch runs
       * independently of packet sizes and congestion windows. */
      while (stats.record_callbacks_accepted < target) {
        assert(vt_ipc_now() < end && !stats.record_callbacks_rejected);
        assert(qlinq_service(ctx, 1) >= 0);
        assert(qlinq_service(rt->context, 1) >= 0);
        assert(qlinq_endpoint_get_stats(rt->endpoint, &stats));
      }
    }
    free(record);
    assert(!p.overrun && p.samples == previous_samples);
    assert(vt_client_step(rt, 0));
    assert(p.overrun == capacity + 1 &&
           p.samples == previous_samples + capacity);
    assert(p.status == VT_DISCOVERY_UNAVAILABLE && !p.selected);
    list.revision++;
    strcpy(list.tracks[0].label, k ? "Byte limit" : "Record limit");
    CATALOG();
    DRIVE_UNTIL(p.revision == list.revision);
    assert(p.status == VT_DISCOVERY_UNAVAILABLE && !p.selected);
    assert(vt_client_set_intents(rt, &intent, 1));
    DRIVE_UNTIL(p.selected == 1 && sensor_joins == 5 + k);
  }
#undef CATALOG
#undef SEND
#undef DRIVE_UNTIL
  vt_client_destroy(rt);
  qlinq_context_destroy(ctx);
  puts("Catalog replay, binding isolation, subscription limits and revision "
       "reset passed.");
}

typedef struct {
  test_client client;
  unsigned top_frames;
  unsigned bot_frames;
  unsigned app_changes;
  char last_switched_app[64];
  char top_name[64];
  char bot_name[64];
  uint16_t top_px[3];
  uint16_t bot_px[3];
} dual_probe;

static void dual_state_cb(void *opaque, const vt_net_state *state,
                          bool app_changed) {
  dual_probe *p = opaque;
  if (app_changed) {
    p->app_changes++;
    snprintf(p->last_switched_app, sizeof(p->last_switched_app), "%s",
             state->app_id);
  }
}

static bool dual_screen_frame(void *opaque, const vt_stream_offer *offer,
                              const vt_video *frame, uint64_t sequence) {
  dual_probe *p = opaque;
  assert(frame->width == 256 && frame->height == 192);
  vt_client_display_health health[VT_CATALOG_TRACKS];
  size_t count =
      vt_client_get_display_health(p->client.rt, health, VT_CATALOG_TRACKS);
  bool found = false;
  for (size_t i = 0; i < count; i++) {
    if (health[i].binding == offer->binding) {
      assert(health[i].sequence == sequence);
      assert(!strcmp(health[i].stream, offer->stream));
      assert(health[i].age_ms < 100);
      found = true;
    }
  }
  assert(found);
  if (!strcmp(offer->stream, "screen/top")) {
    p->top_frames++;
    snprintf(p->top_name, sizeof(p->top_name), "%s", offer->name);
    p->top_px[0] = frame->pixels[0];
    p->top_px[1] = frame->pixels[1];
    p->top_px[2] = frame->pixels[2];
  } else if (!strcmp(offer->stream, "screen/bottom")) {
    p->bot_frames++;
    snprintf(p->bot_name, sizeof(p->bot_name), "%s", offer->name);
    p->bot_px[0] = frame->pixels[0];
    p->bot_px[1] = frame->pixels[1];
    p->bot_px[2] = frame->pixels[2];
  }
  return true;
}

static bool dual_audio_cb(void *opaque, const vt_audio *block,
                          uint32_t sample_rate, bool opus, bool protected_audio,
                          bool concealed, uint64_t missing_samples,
                          size_t wire_bytes) {
  dual_probe *p = opaque;
  assert(vt_client_can_present(p->client.rt));
  return cb_audio(&p->client, block, sample_rate, opus, protected_audio,
                  concealed, missing_samples, wire_bytes);
}

static bool host_saw_quality(const vt_net_host *host, const char *nick,
                             vt_net_host_info *info) {
  vt_net_host_get_info(host, info);
  for (size_t i = 0; i < info->roster.count; i++) {
    if (!strcmp(info->roster.entries[i].nickname, nick) &&
        info->roster.entries[i].has_quality &&
        info->roster.entries[i].fps_tenths > 0) {
      return true;
    }
  }
  return false;
}

/* deliberately hold the core inside open until every peer has received
 * the idle state for this generation */
static atomic_bool wait_for_peers;
static int slow_dual_open(const vt_config *config, const vt_outputs *outputs,
                          vt_app **app) {
  uint64_t deadline = vt_ipc_now() + UINT64_C(4000000000);
  while (atomic_load(&wait_for_peers)) {
    assert(vt_ipc_now() < deadline);
    usleep(1000);
  }
  return vt_test_app_ops.open(config, outputs, app);
}

static bool stalled_display(vt_net_host *host, vt_client_runtime *rt) {
  vt_client_display_health health[2];
  if (vt_client_get_display_health(rt, health, 2) != 2)
    return false;
  size_t top = !strcmp(health[0].stream, "screen/top") ? 0 : 1;
  if (health[top].age_ms > 100 || health[1 - top].age_ms < 200)
    return false;
  vt_net_host_info info;
  vt_net_host_get_info(host, &info);
  for (size_t i = 0; i < info.roster.count; i++) {
    const vt_net_participant *e = &info.roster.entries[i];
    if (!strcmp(e->nickname, "DualPlayer") && e->max_freeze_ms >= 200 &&
        !strcmp(vt_net_quality_label(e), "Poor"))
      return true;
  }
  return false;
}

static void test_dual_screen_touch_mic(const char *cert, const char *key) {
  assert(setenv("VULTITAP_VIDEO_PARITY", "25", 1) == 0);
  vt_stream_source *source = vt_stream_source_create();
  assert(source);
  vt_test_dual_config fixture = {0};
  vt_app_ops_v1 ops = vt_test_app_ops;
  ops.open = slow_dual_open;
  vt_catalog_entry apps[] = {{.id = "dual-display",
                              .ops = &ops,
                              .config = {.streams = source,
                                         .options = &fixture,
                                         .config_text = "kind=dual-screen\n"}},
                             vt_test_catalog[0]};
  vt_session *session = vt_session_create(apps, 2);
  vt_wake wake;
  assert(session && vt_wake_open(&wake));
  vt_session_use_app_thread(session, wake.write_fd);
  assert(vt_session_select(session, "dual-display") == VT_SELECT_OK);
  uint16_t port = pick_udp_port();
  vt_invites invites;
  assert(vt_invites_init(&invites, "127.0.0.1", port, "127.0.0.1", cert));
  qlinq_context_t *hctx = qlinq_context_create(NULL);
  /* seed BBR with loopback RTT so the late raw subscriber can drain its
   * first subblock alongside the established player before the next send */
  qlinq_endpoint_config_t host_cfg = {
      .bind_addresses = {"127.0.0.1"},
      .bind_address_count = 1,
      .port = port,
      .initial_rtt_ms = 1,
      .security = {.certificate_file = cert,
                   .private_key_file = key,
                   .allow_insecure_peer = true}};
  vt_net_host *host =
      vt_net_host_open_invites(hctx, &host_cfg, session, &invites);
  assert(host);

  char token[VT_INVITE_TEXT_SIZE], gen_token[VT_INVITE_TEXT_SIZE], error[160];
  vt_invite invite, gen_invite;
  assert(vt_invites_create(&invites, "dual-display", true, 1, "DualPlayer",
                           UINT64_C(60000000000), vt_ipc_now(), token, NULL));
  assert(vt_invite_decode(token, &invite));
  assert(vt_invites_create(&invites, "dual-display", true, 1, "GeneralClient",
                           UINT64_C(60000000000), vt_ipc_now(), gen_token,
                           NULL));
  assert(vt_invite_decode(gen_token, &gen_invite));

  vt_stream_intent intents[2] = {
      {.type = QLINQ_CONTENT_VIDEO,
       .stream = "screen/top",
       .purpose = "display",
       .schema = "video-v1",
       .codecs = {"zstd", "rgb565"}},
      {.type = QLINQ_CONTENT_VIDEO,
       .stream = "screen/bottom",
       .purpose = "display",
       .schema = "video-v1",
       .codecs = {"zstd", "rgb565"}},
  };
  dual_probe probe = {0}, raw = {0};
  test_client general = {0};
  vt_client_config client_cfg = {
      .discover = true,
      .allow_play = true,
      .follow = true,
      .intent_count = 2,
      .intents = intents,
      .seat = 1,
      .callbacks = {.opaque = &probe,
                    .on_state = dual_state_cb,
                    .on_stream_video = dual_screen_frame,
                    .on_audio_block = dual_audio_cb},
  };
  vt_client_config gen_cfg = {
      .follow = true,
      .seat = 1,
      .callbacks = {.opaque = &general,
                    .on_video_frame = cb_video,
                    .on_audio_block = cb_audio},
  };
  probe.client.rt = vt_client_create(&client_cfg);
  general.rt = vt_client_create(&gen_cfg);
  assert(probe.client.rt && vt_client_connect_invite(probe.client.rt, &invite,
                                                     error, sizeof(error)));
  assert(general.rt && vt_client_connect_invite(general.rt, &gen_invite, error,
                                                sizeof(error)));
  vt_client_set_report_interval(probe.client.rt, UINT64_C(250000000));
  vt_client_set_report_interval(general.rt, UINT64_C(250000000));
  vt_client_set_focused(probe.client.rt, true);
  vt_client_set_focused(general.rt, true);
  test_client *clients[] = {&probe.client, &general, &raw.client};

#define WAIT_DUAL(cond)                                                        \
  do {                                                                         \
    uint64_t end = vt_ipc_now() + UINT64_C(4000000000);                        \
    while (!(cond)) {                                                          \
      assert(vt_ipc_now() < end);                                              \
      pump_all(hctx, host, session, clients, 3);                               \
    }                                                                          \
  } while (0)

  /* both screens, audio, and seat 1 claim should come online together while
   * the general client refuses seat 1 on the non-main-video DS app */
  WAIT_DUAL(probe.top_frames >= 2 && probe.bot_frames >= 2 &&
            probe.client.audio_blocks >= 2 &&
            probe.client.rt->grant.seat == 1 &&
            probe.client.rt->grant.lease != 0 && general.rt->have_welcome &&
            general.rt->have_state);
  bool compact = vt_compact_available();
  assert(compact_tracks(host) == (compact ? 2U : 0U));
  assert(
      !strcmp(probe.top_name, compact ? "screen/top/zstd" : "screen/top/raw"));
  assert(!strcmp(probe.bot_name,
                 compact ? "screen/bottom/zstd" : "screen/bottom/raw"));
  assert(general.rt->grant.lease == 0);

  /* host receives non-zero DS FPS quality reports (~30 FPS) and zero bogus
   * 0-FPS reports from the incompatible general client; legacy adaptation
   * stays idle for native-stream DS apps */
  vt_net_host_set_adapt(host, true);
  vt_net_host_info info = {0};
  WAIT_DUAL(host_saw_quality(host, "DualPlayer", &info));
  for (size_t i = 0; i < info.roster.count; i++) {
    const vt_net_participant *e = &info.roster.entries[i];
    if (!strcmp(e->nickname, "DualPlayer")) {
      assert(e->seat == 1 && e->fps_tenths >= 120 && e->fps_tenths <= 420);
      assert(e->target_fps == 30);
      vt_net_participant healthy = {.online = true,
                                    .has_quality = true,
                                    .target_fps = e->target_fps,
                                    .fps_tenths = 300,
                                    .max_freeze_ms = 40};
      assert(!strcmp(vt_net_quality_label(&healthy), "Excellent"));
      healthy.max_freeze_ms = 70;
      assert(!strcmp(vt_net_quality_label(&healthy), "Good"));
      healthy.max_freeze_ms = 40;
      healthy.fps_tenths = 120;
      assert(!strcmp(vt_net_quality_label(&healthy), "Poor"));
    } else if (!strcmp(e->nickname, "GeneralClient")) {
      assert(e->seat == 0 && !e->has_quality);
    }
  }
  assert(general.rt->grant.lease == 0 && general.rt->reports_sent == 0);
  assert(info.adapt_level == 0 && info.adapt_step_downs == 0);
  /* verify VULTITAP_VIDEO_PARITY wired proactive FEC onto DS video tracks */
  assert(info.delivery.proactive_parity_bytes_sent > 0);

  /* gamepad + stylus touch input round-trip */
  vt_client_set_pad_held(probe.client.rt, 0x05a5);
  vt_client_set_touch(probe.client.rt, 0, 16383, true);
  WAIT_DUAL(probe.top_px[0] == 0x05a5 && probe.bot_px[0] == 0xffff &&
            probe.bot_px[1] >= 126 && probe.bot_px[1] <= 129 &&
            probe.bot_px[2] >= 142 && probe.bot_px[2] <= 145);

  /* dropped touch-release datagram heals via periodic release refreshes while
   * gamepad heartbeats keep seat 1 alive */
  vt_client_set_touch(probe.client.rt, 0, 0, false);
  bool dropped_release = false;
  uint64_t heal_end = vt_ipc_now() + UINT64_C(4000000000);
  while (probe.bot_px[0] != 0) {
    assert(vt_ipc_now() < heal_end);
    uint64_t now = vt_ipc_now();
    uint64_t next_wake = 0;
    vt_net_host_expire_inputs(host, now);
    vt_session_step(session, now, &next_wake);
    assert(qlinq_service(hctx, 1) >= QLINQ_STATUS_OK);
    qlinq_event_t ev;
    while (qlinq_next_event(hctx, &ev)) {
      bool drop = false;
      if (!dropped_release && ev.type == QLINQ_EVENT_RECORD && ev.record.data &&
          ev.record.size == VT_NET_INPUT_SIZE) {
        vt_input dec;
        if (vt_ipc_decode_input((const uint8_t *)ev.record.data + 24,
                                ev.record.size - 24, &dec) &&
            dec.device == VT_DEVICE_TOUCH && !dec.state.touch.pressed) {
          dropped_release = true;
          drop = true;
        }
      }
      if (!drop) {
        vt_net_host_event(host, &ev);
      }
      qlinq_event_release(&ev);
    }
    assert(vt_net_host_publish(host) == 0);
    assert(vt_client_step(probe.client.rt, 1));
    assert(vt_client_step(general.rt, 1));
  }
  assert(dropped_release && probe.top_px[0] == 0x05a5);

  /* short stylus tap within one step delivers both press and release edges
   * reliably in order without client-side tap-latching */
  vt_client_set_touch(probe.client.rt, 16383, -16383, true);
  vt_client_set_touch(probe.client.rt, 16383, -16383, false);
  bool saw_tap_press = false, saw_tap_release = false;
  uint64_t tap_end = vt_ipc_now() + UINT64_C(4000000000);
  while (!saw_tap_release) {
    assert(vt_ipc_now() < tap_end);
    uint64_t now = vt_ipc_now();
    uint64_t next_wake = 0;
    vt_net_host_expire_inputs(host, now);
    vt_session_step(session, now, &next_wake);
    assert(qlinq_service(hctx, 1) >= QLINQ_STATUS_OK);
    qlinq_event_t ev;
    while (qlinq_next_event(hctx, &ev)) {
      if (ev.type == QLINQ_EVENT_RECORD && ev.record.data &&
          ev.record.size == VT_NET_INPUT_SIZE) {
        vt_input dec;
        if (vt_ipc_decode_input((const uint8_t *)ev.record.data + 24,
                                ev.record.size - 24, &dec) &&
            dec.device == VT_DEVICE_TOUCH) {
          if (!saw_tap_press) {
            if (dec.state.touch.pressed && dec.state.touch.x == 16383 &&
                dec.state.touch.y == -16383) {
              saw_tap_press = true;
            }
          } else if (!dec.state.touch.pressed) {
            saw_tap_release = true;
          }
        }
      }
      vt_net_host_event(host, &ev);
      qlinq_event_release(&ev);
    }
    assert(vt_net_host_publish(host) == 0);
    assert(vt_client_step(probe.client.rt, 1));
    assert(vt_client_step(general.rt, 1));
  }
  assert(saw_tap_press && saw_tap_release);
  WAIT_DUAL(probe.bot_px[0] == 0);

  /* upstream microphone audio round-trip */
  int16_t mic_pcm[512];
  for (size_t i = 0; i < 512; i++) {
    mic_pcm[i] = (i & 1) ? 12000 : -12000;
  }
  assert(vt_client_send_microphone(probe.client.rt, mic_pcm, 512, 32000));
  WAIT_DUAL(probe.top_px[2] >= 1 && probe.top_px[1] >= 4000);

  /* neutralizing inputs clears pad and stylus on the host */
  vt_client_neutralize_input(probe.client.rt);
  WAIT_DUAL(probe.top_px[0] == 0 && probe.bot_px[0] == 0);

  /* losing focus suspends seat cleanly and regaining focus reclaims it */
  vt_client_set_focused(probe.client.rt, false);
  vt_client_suspend_seat(probe.client.rt);
  WAIT_DUAL(probe.client.rt->grant.lease == 0);
  vt_client_set_focused(probe.client.rt, true);
  WAIT_DUAL(probe.client.rt->grant.seat == 1 &&
            probe.client.rt->grant.lease != 0);
  vt_client_set_touch(probe.client.rt, -16383, 0, true);
  WAIT_DUAL(probe.bot_px[0] == 0xffff && probe.bot_px[1] >= 62 &&
            probe.bot_px[1] <= 65 && probe.bot_px[2] >= 94 &&
            probe.bot_px[2] <= 97);

  /* each raw display frame exceeds a single datagram queue; both streams
   * must make progress alongside the existing player */
  vt_stream_intent raw_intents[] = {
      {.type = QLINQ_CONTENT_VIDEO,
       .stream = "screen/top",
       .codecs = {"rgb565"}},
      {.type = QLINQ_CONTENT_VIDEO,
       .stream = "screen/bottom",
       .codecs = {"rgb565"}},
  };
  vt_client_config raw_cfg = {
      .observe = true,
      .discover = true,
      .follow = true,
      .mute = true,
      .intents = raw_intents,
      .intent_count = 2,
      .callbacks = {.opaque = &raw, .on_stream_video = dual_screen_frame}};
  assert(vt_invites_create(&invites, "dual-display", false, 0, "RawObserver",
                           UINT64_C(60000000000), vt_ipc_now(), token, NULL));
  assert(vt_invite_decode(token, &invite));
  raw.client.rt = vt_client_create(&raw_cfg);
  assert(raw.client.rt && vt_client_connect_invite(raw.client.rt, &invite,
                                                   error, sizeof(error)));
  unsigned prev_top = probe.top_frames, prev_bot = probe.bot_frames;
  WAIT_DUAL(raw.top_frames >= 2 && raw.bot_frames >= 2 &&
            probe.top_frames > prev_top && probe.bot_frames > prev_bot);
  assert(!strcmp(raw.top_name, "screen/top/raw"));
  assert(!strcmp(raw.bot_name, "screen/bottom/raw"));
  assert(!general.rt->audio_stream && !general.audio_blocks);

  WAIT_DUAL(host_saw_quality(host, "DualPlayer", &info) && info.video_fps > 0);
  assert(info.video_fps < 42 && info.bitrate_mbps > 0);
  atomic_store(&fixture.pause_bottom, true);
  prev_top = probe.top_frames;
  WAIT_DUAL(stalled_display(host, probe.client.rt) &&
            probe.top_frames > prev_top + 2);
  prev_bot = probe.bot_frames;
  atomic_store(&fixture.pause_bottom, false);
  WAIT_DUAL(probe.bot_frames > prev_bot);

  /* switching to dual-pad hands seat 1 to the general client while dual client
   * stays off controls; switching back hands seat 1 back */
  assert(vt_session_select(session, "dual-pad") == VT_SELECT_OK);
  WAIT_DUAL(!strcmp(probe.client.rt->state.app_id, "dual-pad") &&
            probe.client.rt->state.generation == 2 &&
            general.rt->grant.seat == 1 && general.rt->grant.lease != 0 &&
            general.audio_blocks && general.video_frames);
  uint64_t dual_audio = probe.client.audio_blocks;
  uint64_t settle = vt_ipc_now() + UINT64_C(250000000);
  while (vt_ipc_now() < settle) {
    pump_all(hctx, host, session, clients, 3);
    assert(probe.client.rt->grant.lease == 0);
    assert(!probe.client.rt->audio_stream &&
           probe.client.audio_blocks == dual_audio);
  }
  atomic_store(&wait_for_peers, true);
  assert(vt_session_select_begin(session, "dual-display") == VT_SELECT_PENDING);
  assert(vt_session_select_begin(session, "dual-pad") == VT_SELECT_BUSY);
  assert(vt_session_status(session).switching);
  assert(vt_session_checkpoint(session, "unused", false) ==
         VT_CHECKPOINT_UNAVAILABLE);
  WAIT_DUAL(probe.client.rt->state.generation == 3 &&
            general.rt->state.generation == 3 &&
            raw.client.rt->state.generation == 3);
  assert(!probe.client.rt->state.app_id[0] && !general.rt->audio_stream &&
         !general.rt->grant.lease && !vt_client_can_present(raw.client.rt));
  const char *selected;
  vt_select_result selection;
  assert(!vt_session_select_take(session, &selected, &selection));
  atomic_store(&wait_for_peers, false);
  WAIT_DUAL(vt_session_select_take(session, &selected, &selection));
  assert(selection == VT_SELECT_OK && !strcmp(selected, "dual-display") &&
         !vt_session_status(session).switching);
  prev_top = probe.top_frames;
  prev_bot = probe.bot_frames;
  unsigned prev_raw = raw.bot_frames;
  WAIT_DUAL(probe.client.rt->state.generation == 3 &&
            probe.client.rt->grant.seat == 1 &&
            probe.client.rt->grant.lease != 0 && probe.top_frames > prev_top &&
            probe.bot_frames > prev_bot &&
            probe.client.audio_blocks > dual_audio &&
            raw.bot_frames > prev_raw && general.rt->state.generation == 3);
  assert(general.rt->grant.lease == 0 && !general.rt->audio_stream);
  assert(probe.app_changes == 2 &&
         !strcmp(probe.last_switched_app, "dual-display"));
  vt_client_display_health skew_health[2];
  assert(vt_client_get_display_health(probe.client.rt, skew_health, 2) == 2 &&
         skew_health[0].have_skew && skew_health[1].have_skew);

#undef WAIT_DUAL
  vt_client_destroy(raw.client.rt);
  vt_client_destroy(general.rt);
  vt_client_destroy(probe.client.rt);
  vt_net_host_close(host);
  qlinq_context_destroy(hctx);
  vt_invites_clear(&invites);
  vt_session_destroy(session);
  vt_wake_close(&wake);
  vt_stream_source_destroy(source);
  unsetenv("VULTITAP_VIDEO_PARITY");
  printf("Dual-screen raw%s, display stalls, audio, touch, mic and "
         "app-switch gating passed.\n",
         compact ? " and zstd" : "");
}

typedef struct {
  vt_stream_source *streams;
  uint64_t generation;
  uint64_t summary_seq;
  uint64_t event_seq;
  uint64_t next_ns;
  uint16_t pad_buttons;
  uint64_t heartbeat_seq;
  size_t burst_sent;
  uint8_t event_buf[49152];
} contracts_app;

static int contracts_open(const vt_config *config, const vt_outputs *outputs,
                          vt_app **result) {
  *result = NULL;
  if (!config || !config->streams || !outputs) {
    return -1;
  }
  contracts_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  app->streams = config->streams;
  app->generation = outputs->generation;
  vt_stream_offer offers[] = {
      {
          .name = "sensors/summary",
          .stream = "telemetry/samples",
          .label = "Telemetry",
          .purpose = "telemetry",
          .schema = "samples-v1",
          .type = QLINQ_CONTENT_DATA,
          .delivery = QLINQ_DELIVERY_DATAGRAM,
      },
      {
          .name = "events/log",
          .stream = "events/main",
          .label = "Ordered events",
          .purpose = "events",
          .schema = "events-v1",
          .type = QLINQ_CONTENT_DATA,
          .delivery = QLINQ_DELIVERY_RELIABLE,
          .queue_mode = VT_STREAM_QUEUE_ORDERED,
      },
      {
          .name = "events/cbor",
          .stream = "events/alt",
          .label = "CBOR events",
          .purpose = "events",
          .schema = "events-v1",
          .codec = "cbor",
          .type = QLINQ_CONTENT_DATA,
          .delivery = QLINQ_DELIVERY_DATAGRAM,
      },
      {
          .name = "events/heartbeat",
          .stream = "events/heartbeat",
          .label = "Heartbeat",
          .purpose = "events",
          .schema = "events-v1",
          .type = QLINQ_CONTENT_DATA,
          .delivery = QLINQ_DELIVERY_RELIABLE,
          .queue_mode = VT_STREAM_QUEUE_ORDERED,
      },
  };
  if (!vt_stream_source_declare(app->streams, app->generation, offers,
                                sizeof(offers) / sizeof(offers[0]))) {
    free(app);
    return -1;
  }
  *result = (vt_app *)app;
  return 0;
}

static int contracts_describe(vt_app *opaque, vt_manifest *manifest) {
  (void)opaque;
  *manifest = (vt_manifest){
      .ticks_per_second = 100,
      .endpoint_count = 1,
      .endpoints = {{.seat = 1, .endpoint = 1, .device = VT_DEVICE_GAMEPAD}},
  };
  return 0;
}

static bool contracts_input(vt_app *opaque, const vt_input *input) {
  contracts_app *app = (contracts_app *)opaque;
  if (!app || !input || input->seat != 1 ||
      input->device != VT_DEVICE_GAMEPAD) {
    return false;
  }
  app->pad_buttons = input->state.pad_buttons;
  return true;
}

static int contracts_reset_seat(vt_app *opaque, uint32_t seat) {
  contracts_app *app = (contracts_app *)opaque;
  if (app && seat == 1) {
    app->pad_buttons = 0;
  }
  return 0;
}

static int contracts_step(vt_app *opaque, uint64_t now_ns,
                          uint64_t *next_wake_ns) {
  contracts_app *app = (contracts_app *)opaque;
  if (now_ns >= app->next_ns) {
    app->summary_seq++;
    char json[64];
    int n = snprintf(json, sizeof(json), "{\"pad\":%u,\"seq\":%" PRIu64 "}",
                     (unsigned)app->pad_buttons, app->summary_seq);
    assert(n > 0 && (size_t)n < sizeof(json));
    (void)vt_stream_source_post(app->streams, app->generation, 0,
                                app->summary_seq, now_ns, false, json,
                                (size_t)n);
    const uint8_t cbor[] = {0xa1, 0x61, 0x76, 0x01};
    (void)vt_stream_source_post(app->streams, app->generation, 2,
                                app->summary_seq, now_ns, false, cbor,
                                sizeof(cbor));
    /* a full batch of tiny events exercises the record limit; normally send
     * four 48 KiB records per step to exercise the history byte limit. */
    bool burst = app->pad_buttons == 2;
    size_t limit = burst ? VT_STREAM_ORDERED_QUEUE - app->burst_sent : 4;
    for (size_t i = 0; i < limit; i++) {
      uint64_t next_seq = app->event_seq + 1;
      memcpy(app->event_buf, "EV01", 4);
      vt_put64(app->event_buf + 4, next_seq);
      vt_stream_post_result r = vt_stream_source_post_ex(
          app->streams, app->generation, 1, next_seq, now_ns, false,
          app->event_buf, burst ? 12 : sizeof(app->event_buf));
      if (r == VT_STREAM_POST_FULL) {
        break;
      }
      assert(r == VT_STREAM_POST_OK);
      app->event_seq = next_seq;
      app->burst_sent += burst;
    }
    /* keep a second ordered subscription live alongside telemetry */
    uint64_t next = app->heartbeat_seq + 1;
    uint8_t heartbeat[8];
    vt_put64(heartbeat, next);
    if (vt_stream_source_post(app->streams, app->generation, 3, next, now_ns,
                              false, heartbeat, sizeof(heartbeat)))
      app->heartbeat_seq = next;
    app->next_ns = now_ns + UINT64_C(5000000);
  }
  *next_wake_ns = app->next_ns;
  return 0;
}

static void contracts_close(vt_app *opaque) { free(opaque); }

static const vt_app_ops_v1 contracts_ops = {
    .version = VT_APP_VERSION,
    .open = contracts_open,
    .describe = contracts_describe,
    .input = contracts_input,
    .reset_seat = contracts_reset_seat,
    .step = contracts_step,
    .close = contracts_close,
};

typedef struct {
  test_client client;
  vt_discovery_status status;
  vt_discovery_status sel_status[4];
  size_t sel_count[4];
  uint64_t summary_count;
  unsigned last_pad;
  uint64_t cbor_count;
  uint64_t heartbeat_seq;
  size_t burst_count;
  uint64_t event_count;
  uint64_t first_event_seq;
  uint64_t last_event_seq;
  bool event_order_error;
  uint64_t gap_count;
  vt_stream_gap_reason last_gap_reason;
  uint64_t last_gap_expected;
  uint64_t last_event_gen;
} contracts_probe;

static void on_contracts_discovery(void *opaque, vt_discovery_status status,
                                   const vt_stream_catalog *catalog,
                                   const vt_stream_selection *selections,
                                   size_t count) {
  (void)catalog;
  contracts_probe *p = opaque;
  p->status = status;
  for (size_t i = 0; i < count && i < 4; i++) {
    p->sel_status[i] = selections[i].status;
    p->sel_count[i] = selections[i].count;
  }
}

static void on_contracts_record(void *opaque, const vt_stream_offer *offer,
                                uint64_t sequence, uint64_t pts_ns,
                                const uint8_t *data, size_t size) {
  (void)pts_ns;
  contracts_probe *p = opaque;
  if (!strcmp(offer->schema, "samples-v1")) {
    p->summary_count++;
    unsigned pad = 0;
    char tmp[64];
    size_t copy = size < sizeof(tmp) - 1 ? size : sizeof(tmp) - 1;
    memcpy(tmp, data, copy);
    tmp[copy] = '\0';
    if (sscanf(tmp, "{\"pad\":%u", &pad) == 1) {
      p->last_pad = pad;
    }
  } else if (!strcmp(offer->schema, "events-v1") &&
             !strcmp(offer->codec, "cbor")) {
    if (size == 4 && data[0] == 0xa1) {
      p->cbor_count++;
    }
  } else if (!strcmp(offer->stream, "events/heartbeat")) {
    if (size != 8 || vt_get64(data) != sequence ||
        (p->heartbeat_seq && p->heartbeat_seq + 1 != sequence))
      p->event_order_error = true;
    p->heartbeat_seq = sequence;
  } else if (!strcmp(offer->schema, "events-v1") && !offer->codec[0]) {
    if ((size != 49152 && size != 12) || memcmp(data, "EV01", 4) != 0 ||
        vt_get64(data + 4) != sequence) {
      p->event_order_error = true;
      return;
    }
    if (!p->first_event_seq) {
      p->first_event_seq = sequence;
    } else if (sequence != p->last_event_seq + 1) {
      p->event_order_error = true;
    }
    p->last_event_seq = sequence;
    p->event_count++;
    p->burst_count += size == 12;
    p->last_event_gen = p->client.rt->state.generation;
  }
}

static void on_contracts_gap(void *opaque, const vt_stream_offer *offer,
                             vt_stream_gap_reason reason,
                             uint64_t expected_sequence,
                             uint64_t received_sequence) {
  (void)offer;
  (void)received_sequence;
  contracts_probe *p = opaque;
  p->gap_count++;
  p->last_gap_reason = reason;
  p->last_gap_expected = expected_sequence;
}

static void run_data_contracts_case(const char *cert, const char *key,
                                    bool use_uds, const char *self_exe) {
  vt_stream_source *source = vt_stream_source_create();
  assert(source);
  vt_catalog_entry apps[2] = {
      {
          .id = "contracts",
          .ops = use_uds ? &vt_uds_ops : &contracts_ops,
          .config = {.streams = source,
                     .helper_path = use_uds ? self_exe : NULL},
      },
      vt_test_catalog[0],
  };
  vt_session *session = vt_session_create(apps, 2);
  assert(session && vt_session_select(session, "contracts") == VT_SELECT_OK);

  uint16_t port = pick_udp_port();
  vt_invites invites;
  assert(vt_invites_init(&invites, "127.0.0.1", port, "127.0.0.1", cert));
  qlinq_context_t *hctx = qlinq_context_create(NULL);
  assert(hctx);
  qlinq_endpoint_config_t host_cfg = {
      .bind_addresses = {"127.0.0.1"},
      .bind_address_count = 1,
      .port = port,
      .initial_rtt_ms = 1,
      .security = {.certificate_file = cert,
                   .private_key_file = key,
                   .allow_insecure_peer = true}};
  vt_net_host *host =
      vt_net_host_open_invites(hctx, &host_cfg, session, &invites);
  assert(host);

  /* 1. unrelated client with no custom DATA schema opt-in */
  contracts_probe plain = {0};
  vt_stream_intent plain_want_custom[] = {
      {.type = QLINQ_CONTENT_DATA, .schema = "events-v1"},
  };
  vt_client_config plain_cfg = {
      .observe = true,
      .discover = true,
      .follow = true,
      .mute = true,
      .intents = plain_want_custom,
      .intent_count = 1,
      .callbacks = {.opaque = &plain,
                    .on_discovery = on_contracts_discovery,
                    .on_stream_record = on_contracts_record},
  };
  char token[VT_INVITE_TEXT_SIZE], err[160];
  vt_invite invite = {0};
  assert(vt_invites_create(&invites, "contracts", false, 0, "Plain",
                           UINT64_C(60000000000), vt_ipc_now(), token, NULL));
  assert(vt_invite_decode(token, &invite));
  plain.client.rt = vt_client_create(&plain_cfg);
  assert(plain.client.rt &&
         vt_client_connect_invite(plain.client.rt, &invite, err, sizeof(err)));

  /* 2. healthy paired opt-in recorder + seat 1 controller */
  contracts_probe healthy = {0};
  vt_data_schema optin_all[] = {
      {.schema = "events-v1"},
      {.schema = "events-v1", .codec = "cbor"},
      {.schema = "samples-v1"},
  };
  vt_stream_intent healthy_intents[] = {
      {.type = QLINQ_CONTENT_DATA, .stream = "events/main"},
      {.type = QLINQ_CONTENT_DATA, .stream = "events/alt"},
      {.type = QLINQ_CONTENT_DATA, .stream = "telemetry/samples"},
      {.type = QLINQ_CONTENT_DATA, .stream = "events/heartbeat"},
  };
  vt_client_config healthy_cfg = {
      .discover = true,
      .allow_play = true,
      .follow = true,
      .mute = true,
      .seat = 1,
      .intents = healthy_intents,
      .intent_count = 4,
      .data_schemas = optin_all,
      .data_schema_count = 3,
      .callbacks = {.opaque = &healthy,
                    .on_discovery = on_contracts_discovery,
                    .on_stream_record = on_contracts_record,
                    .on_stream_gap = on_contracts_gap},
  };
  assert(vt_invites_create(&invites, "contracts", true, 1, "Healthy",
                           UINT64_C(60000000000), vt_ipc_now(), token, NULL));
  assert(vt_invite_decode(token, &invite));
  healthy.client.rt = vt_client_create(&healthy_cfg);
  assert(
      healthy.client.rt &&
      vt_client_connect_invite(healthy.client.rt, &invite, err, sizeof(err)));
  vt_client_set_focused(healthy.client.rt, true);

  /* 3. stalled opt-in recorder on events/main */
  contracts_probe stalled = {0};
  vt_data_schema optin_events[] = {{.schema = "events-v1"}};
  vt_stream_intent stalled_intents[] = {
      {.type = QLINQ_CONTENT_DATA, .stream = "events/main"},
  };
  vt_client_config stalled_cfg = {
      .observe = true,
      .discover = true,
      .follow = true,
      .mute = true,
      .intents = stalled_intents,
      .intent_count = 1,
      .data_schemas = optin_events,
      .data_schema_count = 1,
      .callbacks = {.opaque = &stalled,
                    .on_discovery = on_contracts_discovery,
                    .on_stream_record = on_contracts_record,
                    .on_stream_gap = on_contracts_gap},
  };
  assert(vt_invites_create(&invites, "contracts", false, 0, "Stalled",
                           UINT64_C(60000000000), vt_ipc_now(), token, NULL));
  assert(vt_invite_decode(token, &invite));
  stalled.client.rt = vt_client_create(&stalled_cfg);
  assert(
      stalled.client.rt &&
      vt_client_connect_invite(stalled.client.rt, &invite, err, sizeof(err)));

  test_client *all_clients[3] = {&plain.client, &healthy.client,
                                 &stalled.client};
  test_client *active_clients[2] = {&plain.client, &healthy.client};

#define WAIT_CONTRACT(cond, list, nlist)                                       \
  do {                                                                         \
    uint64_t end = vt_ipc_now() + UINT64_C(8000000000);                        \
    while (!(cond)) {                                                          \
      if (vt_ipc_now() >= end)                                                 \
        fprintf(stderr,                                                        \
                "DATA burst=%zu/%zu gap=%" PRIu64 "/%" PRIu64 " pad=%u\n",     \
                healthy.burst_count, stalled.burst_count, healthy.gap_count,   \
                stalled.gap_count, healthy.last_pad);                          \
      assert(vt_ipc_now() < end);                                              \
      pump_all(hctx, host, session, list, nlist);                              \
    }                                                                          \
  } while (0)

  /* plain client rejects custom events-v1 without opt-in */
  WAIT_CONTRACT(plain.status == VT_DISCOVERY_READY &&
                    plain.sel_status[0] == VT_DISCOVERY_UNAVAILABLE &&
                    healthy.event_count >= 4 && healthy.cbor_count >= 2 &&
                    healthy.summary_count >= 2 && healthy.heartbeat_seq &&
                    healthy.client.rt->grant.seat == 1 &&
                    stalled.event_count >= 2,
                all_clients, 3);
  assert(!healthy.event_order_error && healthy.gap_count == 0);
  assert(!stalled.event_order_error && stalled.gap_count == 0);
  assert(plain.event_count == 0 && plain.cbor_count == 0);

  /* switching plain client to data/all without any data_schemas opt-in finds
   * no eligible DATA tracks (zero implicit schemas) */
  vt_stream_intent plain_all[] = {
      {.type = QLINQ_CONTENT_DATA, .all = true},
  };
  assert(vt_client_set_intents(plain.client.rt, plain_all, 1));
  WAIT_CONTRACT(plain.sel_status[0] == VT_DISCOVERY_UNAVAILABLE &&
                    plain.sel_count[0] == 0,
                all_clients, 3);
  assert(plain.event_count == 0 && plain.cbor_count == 0 &&
         plain.summary_count == 0);

  /* opt plain client into samples-v1 so it can observe healthy's pad reset */
  vt_client_destroy(plain.client.rt);
  plain = (contracts_probe){0};
  vt_data_schema optin_samples[] = {{.schema = "samples-v1"}};
  plain_cfg.intents = plain_all;
  plain_cfg.intent_count = 1;
  plain_cfg.data_schemas = optin_samples;
  plain_cfg.data_schema_count = 1;
  assert(vt_invites_create(&invites, "contracts", false, 0, "Plain",
                           UINT64_C(60000000000), vt_ipc_now(), token, NULL));
  assert(vt_invite_decode(token, &invite));
  plain.client.rt = vt_client_create(&plain_cfg);
  assert(plain.client.rt &&
         vt_client_connect_invite(plain.client.rt, &invite, err, sizeof(err)));
  WAIT_CONTRACT(plain.sel_status[0] == VT_DISCOVERY_READY &&
                    plain.sel_count[0] == 1 && plain.summary_count >= 2,
                all_clients, 3);
  assert(plain.event_count == 0 && plain.cbor_count == 0);

  /* clearing intents must immediately neutralize held input and block new
   * controller changes before the async seat release completes */
  vt_client_set_pad_held(healthy.client.rt, 0x0001);
  WAIT_CONTRACT(healthy.last_pad == 0x0001 && plain.last_pad == 0x0001,
                all_clients, 3);
  assert(vt_client_set_intents(healthy.client.rt, NULL, 0));
  assert(!vt_client_can_present(healthy.client.rt));
  vt_client_set_pad_held(healthy.client.rt, 0x000f);
  vt_client_set_pad_held(healthy.client.rt, 0x00f0);
  {
    uint64_t end = vt_ipc_now() + UINT64_C(8000000000);
    while (healthy.client.rt->grant.lease != 0 || plain.last_pad != 0) {
      assert(vt_ipc_now() < end);
      pump_all(hctx, host, session, all_clients, 3);
      assert(plain.last_pad == 0x0001 || plain.last_pad == 0);
    }
  }
  /* restore intents so subsequent checks observe healthy player again */
  vt_client_set_pad_held(healthy.client.rt, 0);
  healthy.first_event_seq = healthy.last_event_seq = 0;
  healthy.heartbeat_seq = 0;
  assert(vt_client_set_intents(healthy.client.rt, healthy_intents, 4));
  WAIT_CONTRACT(healthy.client.rt->grant.seat == 1 &&
                    healthy.client.rt->grant.lease != 0 &&
                    healthy.sel_status[0] == VT_DISCOVERY_READY &&
                    healthy.heartbeat_seq != 0,
                all_clients, 3);

  uint64_t previous_heartbeat = healthy.heartbeat_seq;
  vt_client_set_pad_held(healthy.client.rt, 2);
  WAIT_CONTRACT(healthy.last_pad == 2 &&
                    healthy.heartbeat_seq > previous_heartbeat &&
                    healthy.burst_count == VT_STREAM_ORDERED_QUEUE &&
                    stalled.burst_count == VT_STREAM_ORDERED_QUEUE,
                all_clients, 3);
  assert(!healthy.event_order_error && !healthy.gap_count);
  assert(!stalled.event_order_error && !stalled.gap_count);

  /* freeze stalled recorder while healthy recorder + controls keep running */
  uint64_t healthy_before = healthy.event_count;
  vt_client_set_pad_held(healthy.client.rt, 0x0005);
  WAIT_CONTRACT(healthy.event_count >= healthy_before + 160 &&
                    healthy.last_pad == 0x0005,
                active_clients, 2);
  assert(!healthy.event_order_error && healthy.gap_count == 0);

  /* resume stalled recorder and verify explicit overrun failure */
  WAIT_CONTRACT(stalled.gap_count >= 1, all_clients, 3);
  assert(stalled.last_gap_reason == VT_STREAM_GAP_OVERRUN);
  assert(!stalled.event_order_error);
  assert(stalled.last_gap_expected > stalled.last_event_seq);
  assert(!vt_client_can_present(stalled.client.rt));
  assert(stalled.sel_status[0] == VT_DISCOVERY_UNAVAILABLE &&
         !stalled.sel_count[0]);
  assert(!healthy.event_order_error && healthy.gap_count == 0);

  /* explicitly reapplying the intent starts a fresh subscription */
  uint64_t stalled_before = stalled.event_count;
  stalled.first_event_seq = stalled.last_event_seq = 0;
  assert(vt_client_set_intents(stalled.client.rt, stalled_intents, 1));
  WAIT_CONTRACT(stalled.event_count > stalled_before, all_clients, 3);
  assert(stalled.sel_status[0] == VT_DISCOVERY_READY &&
         stalled.sel_count[0] == 1);
  assert(!stalled.event_order_error && stalled.gap_count == 1);

  /* a player's failed intent closes the play gate and releases its seat;
   * unrelated subscriptions must keep receiving records */
  test_client *observers[] = {&plain.client, &stalled.client};
  stalled_before = stalled.event_count;
  WAIT_CONTRACT(stalled.event_count >= stalled_before + 160, observers, 2);
  WAIT_CONTRACT(healthy.gap_count && !healthy.client.rt->grant.lease,
                all_clients, 3);
  assert(!vt_client_can_present(healthy.client.rt));
  assert(healthy.last_gap_reason == VT_STREAM_GAP_OVERRUN);
  assert(healthy.sel_status[0] == VT_DISCOVERY_UNAVAILABLE &&
         !healthy.sel_count[0]);
  for (size_t i = 1; i < 4; i++)
    assert(healthy.sel_status[i] == VT_DISCOVERY_READY &&
           healthy.sel_count[i] == 1);
  previous_heartbeat = healthy.heartbeat_seq;
  uint64_t previous_summary = healthy.summary_count;
  WAIT_CONTRACT(healthy.heartbeat_seq > previous_heartbeat &&
                    healthy.summary_count > previous_summary,
                all_clients, 3);
  assert(!healthy.event_order_error && healthy.gap_count == 1);

  /* app switch cuts off ordered stream; zero old records cross the switch */
  assert(vt_session_select(session, "dual-pad") == VT_SELECT_OK);
  WAIT_CONTRACT(!strcmp(healthy.client.rt->state.app_id, "dual-pad") &&
                    healthy.client.rt->state.generation == 2,
                all_clients, 3);
  uint64_t events_after_switch = healthy.event_count;
  uint64_t settle = vt_ipc_now() + UINT64_C(150000000);
  while (vt_ipc_now() < settle) {
    pump_all(hctx, host, session, all_clients, 3);
  }
  assert(healthy.event_count == events_after_switch);
  assert(healthy.last_event_gen == 1);

#undef WAIT_CONTRACT
  vt_client_destroy(stalled.client.rt);
  vt_client_destroy(healthy.client.rt);
  vt_client_destroy(plain.client.rt);
  vt_net_host_close(host);
  qlinq_context_destroy(hctx);
  vt_invites_clear(&invites);
  vt_session_destroy(session);
  vt_stream_source_destroy(source);
}

typedef struct {
  test_client client;
  unsigned video_frames;
  unsigned audio_records;
  uint32_t audio_rate;
} shared_audio_probe;

static bool on_shared_video(void *opaque, const vt_stream_offer *offer,
                            const vt_video *frame, uint64_t sequence) {
  (void)offer;
  (void)frame;
  (void)sequence;
  shared_audio_probe *p = opaque;
  p->video_frames++;
  return true;
}

static void on_shared_record(void *opaque, const vt_stream_offer *offer,
                             uint64_t sequence, uint64_t pts_ns,
                             const uint8_t *data, size_t size) {
  (void)sequence;
  (void)pts_ns;
  (void)data;
  (void)size;
  shared_audio_probe *p = opaque;
  if (offer->type == QLINQ_CONTENT_AUDIO) {
    p->audio_records++;
  }
}

static bool on_shared_audio_block(void *opaque, const vt_audio *block,
                                  uint32_t sample_rate, bool opus,
                                  bool protected_audio, bool concealed,
                                  uint64_t missing_samples, size_t wire_bytes) {
  (void)block;
  (void)sample_rate;
  (void)opus;
  (void)protected_audio;
  (void)concealed;
  (void)missing_samples;
  (void)wire_bytes;
  shared_audio_probe *p = opaque;
  p->audio_rate = sample_rate;
  p->client.audio_blocks++;
  return true;
}

/* explicit observation preserves contracts stereo playback cannot use */
static void test_audio_contract_observation(const char *cert, const char *key) {
  static const struct {
    const char *codec;
    unsigned channels;
    uint32_t offer_rate, manifest_rate, playback_rate;
  } audio_cases[] = {
      {"pcm16", 1, 48000, 0, 0},   /* mono remains raw-only */
      {"opus", 2, 32000, 0, 0},    /* decoder clock differs */
      {"pcm16", 2, 0, 0, 0},       /* missing fallback clock */
      {"pcm16", 2, 0, 200000, 0},  /* unsupported fallback clock */
      {"pcm16", 2, 0, 4000, 4000}, /* valid legacy fallback */
  };
  for (size_t case_index = 0;
       case_index < sizeof(audio_cases) / sizeof(audio_cases[0]);
       case_index++) {
    qlinq_context_t *ctx = qlinq_context_create(NULL);
    qlinq_endpoint_config_t cfg = {.bind_addresses = {"127.0.0.1"},
                                   .bind_address_count = 1,
                                   .port = pick_udp_port(),
                                   .security = {.certificate_file = cert,
                                                .private_key_file = key,
                                                .trust_store_file = cert,
                                                .verify_peer = true,
                                                .shared_secret = "test",
                                                .shared_secret_size = 4}};
    qlinq_endpoint_t *listener = qlinq_listen(ctx, &cfg);
    assert(listener);
    qlinq_stream_t *state = qlinq_publish(listener, &vt_net_state_stream);
    qlinq_stream_t *catalog = qlinq_publish(listener, &vt_net_catalog_stream);
    qlinq_stream_t *audio = qlinq_publish(
        listener,
        &(qlinq_stream_config_t){.name = "contract-audio",
                                 .content_type = QLINQ_CONTENT_AUDIO,
                                 .delivery = QLINQ_DELIVERY_RELIABLE});
    assert(state && catalog && audio);
    vt_stream_intent intent = {.type = QLINQ_CONTENT_AUDIO, .purpose = "sound"};
    shared_audio_probe probe = {0};
    vt_client_config client_config = {
        .discover = true,
        .allow_play = true,
        .follow = true,
        .mute = false,
        .intents = &intent,
        .intent_count = 1,
        .callbacks = {.opaque = &probe,
                      .on_stream_record = on_shared_record,
                      .on_audio_block = on_shared_audio_block}};
    vt_client_runtime *rt = probe.client.rt = vt_client_create(&client_config);
    cfg.remote_addresses[0] = "127.0.0.1";
    cfg.remote_address_count = 1;
    assert(rt &&
           vt_client_connect_config(rt, &cfg, NULL, false, 0, false, NULL, 0));
    bool state_joined = false, catalog_joined = false, audio_joined = false;
    uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
#define AUDIO_DRIVE_UNTIL(condition)                                           \
  do {                                                                         \
    while (!(condition)) {                                                     \
      assert(vt_ipc_now() < deadline);                                         \
      assert(qlinq_service(ctx, 1) >= 0);                                      \
      qlinq_event_t event;                                                     \
      while (qlinq_next_event(ctx, &event)) {                                  \
        if (event.type == QLINQ_EVENT_SUBSCRIBER_JOINED) {                     \
          state_joined |= event.stream == state;                               \
          catalog_joined |= event.stream == catalog;                           \
          audio_joined |= event.stream == audio;                               \
        }                                                                      \
        qlinq_event_release(&event);                                           \
      }                                                                        \
      assert(vt_client_step(rt, 1));                                           \
    }                                                                          \
  } while (0)
    AUDIO_DRIVE_UNTIL(state_joined && catalog_joined);
    uint8_t wire[VT_CATALOG_BYTES];
    vt_stream_catalog list = {
        .generation = 1,
        .revision = 1,
        .count = 1,
        .tracks = {{.name = "contract-audio",
                    .stream = "audio/main",
                    .label = "Contract audio",
                    .purpose = "sound",
                    .schema = "audio-v1",
                    .codec = "pcm16",
                    .type = QLINQ_CONTENT_AUDIO,
                    .delivery = QLINQ_DELIVERY_RELIABLE,
                    .binding = 1,
                    .channels = audio_cases[case_index].channels,
                    .sample_rate = audio_cases[case_index].offer_rate}}};
    strcpy(list.tracks[0].codec, audio_cases[case_index].codec);
    size_t n = vt_catalog_encode(&list, wire, sizeof(wire));
    assert(n && qlinq_stream_send(catalog, &(qlinq_record_t){.sequence = 1,
                                                             .data = wire,
                                                             .size = n}) ==
                    QLINQ_SEND_SENT);
    memset(wire, 0, sizeof(wire));
    vt_put16(wire, 1);
    vt_put16(wire + 2, 1);
    vt_put64(wire + 4, 1);
    vt_put64(wire + 12, 1);
    wire[20] = 1;
    n = 21 + 8 * VT_MAX_ENDPOINTS;
    wire[n++] = 'x';
    n += vt_encode_session_manifest(
        wire + n,
        &(vt_manifest){.ticks_per_second = 10,
                       .audio_rate = audio_cases[case_index].manifest_rate});
    assert(
        qlinq_stream_send(
            state, &(qlinq_record_t){.sequence = 1, .data = wire, .size = n}) ==
        QLINQ_SEND_SENT);
    AUDIO_DRIVE_UNTIL(audio_joined);
    assert((rt->audio_stream != NULL) ==
           (audio_cases[case_index].playback_rate != 0));
    int16_t pcm[2] = {0};
    vt_audio block = {.samples = pcm, .frame_count = 1};
    n = vt_audio_v1_encode_pcm(wire, sizeof(wire), 1, 1, 1, &block);
    if (audio_cases[case_index].channels == 1)
      n -= 2; /* one mono PCM16 frame */
    if (!strcmp(audio_cases[case_index].codec, "opus")) {
      const uint8_t packet[] = {0xf8, 0xff, 0xfe};
      n = vt_audio_v1_encode_opus(wire, sizeof(wire), 1, 1, 1, 0, 0, packet,
                                  sizeof(packet));
    }
    assert(n && qlinq_stream_send(audio, &(qlinq_record_t){.sequence = 1,
                                                           .data = wire,
                                                           .size = n}) ==
                    QLINQ_SEND_SENT);
    AUDIO_DRIVE_UNTIL(probe.audio_records == 1);
    if (!audio_cases[case_index].playback_rate) {
      assert(!probe.client.audio_blocks && !rt->audio_stream);
    } else {
      assert(probe.client.audio_blocks == 1 &&
             probe.audio_rate == audio_cases[case_index].playback_rate);
    }
    vt_client_destroy(rt);
    qlinq_context_destroy(ctx);
#undef AUDIO_DRIVE_UNTIL
  }
  puts("Unsupported audio contracts remain observable and bypass playback.");
}

static void test_shared_audio_discovery(const char *cert, const char *key) {
  vt_session *session = vt_session_create(vt_test_catalog, 1);
  assert(session && vt_session_select(session, "dual-pad") == VT_SELECT_OK);
  uint16_t port = pick_udp_port();
  vt_invites invites;
  assert(vt_invites_init(&invites, "127.0.0.1", port, "127.0.0.1", cert));
  qlinq_context_t *hctx = qlinq_context_create(NULL);
  assert(hctx);
  qlinq_endpoint_config_t host_cfg = {
      .bind_addresses = {"127.0.0.1"},
      .bind_address_count = 1,
      .port = port,
      .initial_rtt_ms = 1,
      .security = {.certificate_file = cert,
                   .private_key_file = key,
                   .allow_insecure_peer = true}};
  vt_net_host *host =
      vt_net_host_open_invites(hctx, &host_cfg, session, &invites);
  assert(host);

  char token[VT_INVITE_TEXT_SIZE], err[160];
  vt_invite invite = {0};
  assert(vt_invites_create(&invites, "dual-pad", true, 1, "AudioPlayer",
                           UINT64_C(60000000000), vt_ipc_now(), token, NULL));
  assert(vt_invite_decode(token, &invite));

  /* explicit display + sound intents with allow_play=true and mute=false must
   * share the audio subscription instead of failing on duplicate subscribe */
  vt_stream_intent intents[2] = {
      {.type = QLINQ_CONTENT_VIDEO, .purpose = "display"},
      {.type = QLINQ_CONTENT_AUDIO, .purpose = "sound"},
  };
  shared_audio_probe probe = {0};
  vt_client_config cfg = {
      .discover = true,
      .allow_play = true,
      .follow = true,
      .mute = false,
      .seat = 1,
      .intents = intents,
      .intent_count = 2,
      .callbacks = {.opaque = &probe,
                    .on_stream_video = on_shared_video,
                    .on_stream_record = on_shared_record,
                    .on_audio_block = on_shared_audio_block},
  };
  probe.client.rt = vt_client_create(&cfg);
  assert(probe.client.rt &&
         vt_client_connect_invite(probe.client.rt, &invite, err, sizeof(err)));
  vt_client_set_focused(probe.client.rt, true);
  test_client *clients[1] = {&probe.client};

  uint64_t end = vt_ipc_now() + UINT64_C(5000000000);
  while (!(probe.video_frames >= 2 && probe.client.audio_blocks >= 2 &&
           probe.audio_records >= 2 && probe.client.rt->grant.seat == 1)) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 1);
  }

  /* clearing intents drops playback audio cleanly without double-close */
  assert(vt_client_set_intents(probe.client.rt, NULL, 0));
  assert(!probe.client.rt->audio_stream);
  end = vt_ipc_now() + UINT64_C(4000000000);
  while (probe.client.rt->grant.lease != 0) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 1);
  }

  vt_client_destroy(probe.client.rt);
  vt_net_host_close(host);
  qlinq_context_destroy(hctx);
  vt_invites_clear(&invites);
  vt_session_destroy(session);
  puts("Shared audio discovery and automatic playback passed.");
}

typedef struct {
  test_client client;
  unsigned count;
  uint64_t last_id;
  bool last_ok;
  char last_reply[128];
} app_msg_probe;

static void on_app_msg_reply(void *opaque, uint64_t req_id, bool ok,
                             const uint8_t *reply, size_t len) {
  app_msg_probe *p = opaque;
  p->count++;
  p->last_id = req_id;
  p->last_ok = ok;
  size_t n = len >= sizeof(p->last_reply) ? sizeof(p->last_reply) - 1 : len;
  if (n) {
    memcpy(p->last_reply, reply, n);
  }
  p->last_reply[n] = '\0';
}

static void test_app_messages_over_qlinq(const char *cert, const char *key) {
  vt_session *session = vt_session_create(vt_test_catalog, 1);
  vt_wake app_wake;
  assert(vt_wake_open(&app_wake));
  vt_session_use_app_thread(session, app_wake.write_fd);
  assert(session &&
         vt_session_select(session, vt_test_catalog[0].id) == VT_SELECT_OK);
  uint16_t port = pick_udp_port();
  vt_invites invites;
  assert(vt_invites_init(&invites, "127.0.0.1", port, "127.0.0.1", cert));
  qlinq_context_t *hctx = qlinq_context_create(NULL);
  qlinq_endpoint_config_t hcfg = {.bind_addresses = {"127.0.0.1"},
                                  .bind_address_count = 1,
                                  .port = port,
                                  .security = {.certificate_file = cert,
                                               .private_key_file = key,
                                               .allow_insecure_peer = true}};
  vt_net_host *host = vt_net_host_open_invites(hctx, &hcfg, session, &invites);
  assert(host);

  char ptok[VT_INVITE_TEXT_SIZE], wtok[VT_INVITE_TEXT_SIZE], err[160];
  vt_invite pinv, winv;
  assert(vt_invites_create(&invites, vt_test_catalog[0].id, true, 1, "Player",
                           UINT64_C(60000000000), vt_ipc_now(), ptok, NULL));
  assert(vt_invites_create(&invites, vt_test_catalog[0].id, false, 0, "Watcher",
                           UINT64_C(60000000000), vt_ipc_now(), wtok, NULL));
  assert(vt_invite_decode(ptok, &pinv) && vt_invite_decode(wtok, &winv));

  app_msg_probe player = {0}, watcher = {0};
  vt_client_config pcfg = {
      .follow = true,
      .mute = true,
      .seat = 1,
      .callbacks = {.opaque = &player,
                    .on_app_message_reply = on_app_msg_reply},
  };
  vt_client_config wcfg = {
      .follow = true,
      .mute = true,
      .observe = true,
      .callbacks = {.opaque = &watcher,
                    .on_app_message_reply = on_app_msg_reply},
  };
  player.client.rt = vt_client_create(&pcfg);
  watcher.client.rt = vt_client_create(&wcfg);
  assert(player.client.rt && watcher.client.rt);
  assert(vt_client_connect_invite(player.client.rt, &pinv, err, sizeof(err)));
  assert(vt_client_connect_invite(watcher.client.rt, &winv, err, sizeof(err)));
  vt_client_set_focused(player.client.rt, true);
  test_client *clients[2] = {&player.client, &watcher.client};

  uint64_t end = vt_ipc_now() + UINT64_C(5000000000);
  while (!(player.client.rt->have_state &&
           player.client.rt->state.manifest.app_messages &&
           watcher.client.rt->have_state &&
           watcher.client.rt->state.manifest.app_messages &&
           player.client.rt->grant.seat == 1)) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 2);
  }

  /* player receives private reply; watcher must not see player's reply */
  uint64_t rid1 = vt_client_send_app_message(
      player.client.rt, (const uint8_t *)"echo secret-42", 14);
  assert(rid1 != 0);
  end = vt_ipc_now() + UINT64_C(4000000000);
  while (player.count < 1) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 2);
  }
  assert(player.last_id == rid1 && player.last_ok &&
         !strcmp(player.last_reply, "secret-42"));
  assert(watcher.count == 0);

  /* app rejection returns error reply without disconnecting */
  uint64_t rid2 =
      vt_client_send_app_message(player.client.rt, (const uint8_t *)"nope", 4);
  assert(rid2 != 0);
  end = vt_ipc_now() + UINT64_C(4000000000);
  while (player.count < 2) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 2);
  }
  assert(player.last_id == rid2 && !player.last_ok &&
         !strcmp(player.last_reply, "unknown command"));

  /* read-only watcher is rejected by host authorization */
  uint64_t wrid =
      vt_client_send_app_message(watcher.client.rt, (const uint8_t *)"ping", 4);
  assert(wrid != 0);
  end = vt_ipc_now() + UINT64_C(4000000000);
  while (watcher.count < 1) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 2);
  }
  assert(watcher.last_id == wrid && !watcher.last_ok &&
         !strcmp(watcher.last_reply, "player authorization required"));

  /* burst of 32 large app messages under forced backpressure (host services
   * requests while client is paused) must deliver every reply without drops */
  uint8_t burst_req[4096];
  memcpy(burst_req, "echo ", 5);
  memset(burst_req + 5, 'Z', sizeof(burst_req) - 5);
  unsigned before_burst = player.count;
  uint64_t last_burst_id = 0;
  for (unsigned i = 0; i < 32; i++) {
    burst_req[5] = (uint8_t)('!' + i);
    uint64_t bid = 0;
    end = vt_ipc_now() + UINT64_C(4000000000);
    while (!(bid = vt_client_send_app_message(player.client.rt, burst_req,
                                              sizeof(burst_req)))) {
      assert(vt_ipc_now() < end);
      assert(qlinq_service(player.client.rt->context, 1) >= 0);
      assert(qlinq_service(hctx, 1) >= 0);
      qlinq_event_t ev;
      while (qlinq_next_event(hctx, &ev)) {
        vt_net_host_event(host, &ev);
        qlinq_event_release(&ev);
      }
    }
    last_burst_id = bid;
  }
  /* pump host without draining client state so private_q hits backpressure */
  for (int i = 0; i < 16; i++) {
    assert(qlinq_service(hctx, 2) >= 0);
    qlinq_event_t ev;
    while (qlinq_next_event(hctx, &ev)) {
      vt_net_host_event(host, &ev);
      qlinq_event_release(&ev);
    }
  }
  end = vt_ipc_now() + UINT64_C(8000000000);
  while (player.count < before_burst + 32) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 2);
  }
  assert(player.last_id == last_burst_id && player.last_ok &&
         player.last_reply[0] == (char)('!' + 31));
  assert(watcher.count == 1);

  /* Accept a request into the transport queue without dispatching it, then
   * replace the app. The original caller must receive a terminal reply. */
  unsigned before_cancel = player.count;
  uint64_t cancelled_id = vt_client_send_app_message(
      player.client.rt, (const uint8_t *)"echo cancelled", 14);
  assert(cancelled_id);
  for (unsigned i = 0; i < 32; i++) {
    assert(qlinq_service(player.client.rt->context, 1) >= 0);
    assert(qlinq_service(hctx, 1) >= 0);
    qlinq_event_t ev;
    while (qlinq_next_event(hctx, &ev)) {
      vt_net_host_event(host, &ev);
      qlinq_event_release(&ev);
    }
  }
  assert(vt_session_select(session, vt_test_catalog[0].id) == VT_SELECT_OK);
  end = vt_ipc_now() + UINT64_C(4000000000);
  while (player.count == before_cancel) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 2);
  }
  assert(player.last_id == cancelled_id && !player.last_ok);
  assert(strstr(player.last_reply, "cancelled before dispatch"));

  vt_client_destroy(player.client.rt);
  vt_client_destroy(watcher.client.rt);
  vt_net_host_close(host);
  qlinq_context_destroy(hctx);
  vt_invites_clear(&invites);
  vt_session_destroy(session);
  vt_wake_close(&app_wake);
  puts("QLINQ in-session app messages and private replies passed.");
}

typedef struct {
  test_client client;
  vt_discovery_status disc_status;
  size_t input_count;
  size_t command_count;
  uint64_t hold_binding;
  char command_name[64];
  unsigned grant_events;
  uint64_t last_req_id;
  vt_input_grant_status last_status;
  vt_binding_grant last_grant;
  unsigned revoked_events;
} sym_probe;

static void on_sym_discovery(void *opaque, vt_discovery_status status,
                             const vt_stream_catalog *catalog,
                             const vt_stream_selection *selections,
                             size_t count) {
  (void)selections;
  (void)count;
  sym_probe *p = opaque;
  p->disc_status = status;
  if (catalog) {
    p->input_count = catalog->input_count;
    p->command_count = catalog->command_count;
    for (size_t i = 0; i < catalog->input_count; i++) {
      if (!strcmp(catalog->inputs[i].name, "assist/hold")) {
        p->hold_binding = catalog->inputs[i].binding;
      }
    }
    if (catalog->command_count > 0) {
      snprintf(p->command_name, sizeof(p->command_name), "%s",
               catalog->commands[0].name);
    }
  }
}

static void on_sym_input_grant(void *opaque, uint64_t request_id,
                               vt_input_grant_status status,
                               const vt_binding_grant *grant) {
  sym_probe *p = opaque;
  p->grant_events++;
  p->last_req_id = request_id;
  p->last_status = status;
  p->last_grant = *grant;
  if (status == VT_INPUT_GRANT_REVOKED) {
    p->revoked_events++;
  }
}

static void test_symmetric_inputs_over_qlinq(const char *cert,
                                             const char *key) {
  vt_stream_source *source = vt_stream_source_create();
  assert(source);
  vt_catalog_entry app = {
      .id = "sym-pattern",
      .ops = &vt_test_app_ops,
      .config = {.width = 256,
                 .height = 224,
                 .config_text = "inputs=1\n",
                 .streams = source},
  };
  vt_session *session = vt_session_create(&app, 1);
  assert(session && vt_session_select(session, "sym-pattern") == VT_SELECT_OK);

  uint16_t port = pick_udp_port();
  vt_invites invites;
  assert(vt_invites_init(&invites, "127.0.0.1", port, "127.0.0.1", cert));
  qlinq_context_t *hctx = qlinq_context_create(NULL);
  qlinq_endpoint_config_t hcfg = {.bind_addresses = {"127.0.0.1"},
                                  .bind_address_count = 1,
                                  .port = port,
                                  .initial_rtt_ms = 1,
                                  .security = {.certificate_file = cert,
                                               .private_key_file = key,
                                               .allow_insecure_peer = true}};
  vt_net_host *host = vt_net_host_open_invites(hctx, &hcfg, session, &invites);
  assert(host);

  char tok_a[VT_INVITE_TEXT_SIZE], tok_b[VT_INVITE_TEXT_SIZE],
      tok_obs[VT_INVITE_TEXT_SIZE], err[160];
  vt_invite inv_a, inv_b, inv_obs;
  assert(vt_invites_create(&invites, "sym-pattern", true, 0, "ContribA",
                           UINT64_C(60000000000), vt_ipc_now(), tok_a, NULL));
  assert(vt_invites_create(&invites, "sym-pattern", true, 1, "DriverB",
                           UINT64_C(60000000000), vt_ipc_now(), tok_b, NULL));
  assert(vt_invites_create(&invites, "sym-pattern", false, 0, "Watcher",
                           UINT64_C(60000000000), vt_ipc_now(), tok_obs, NULL));
  assert(vt_invite_decode(tok_a, &inv_a) && vt_invite_decode(tok_b, &inv_b) &&
         vt_invite_decode(tok_obs, &inv_obs));

  sym_probe contrib_a = {0}, driver_b = {0}, obs = {0};
  vt_client_config cfg_a = {
      .discover = true,
      .allow_play = true,
      .follow = true,
      .mute = true,
      .seat = 0,
      .callbacks = {.opaque = &contrib_a,
                    .on_discovery = on_sym_discovery,
                    .on_input_grant = on_sym_input_grant},
  };
  vt_stream_intent video_intent = {
      .type = QLINQ_CONTENT_VIDEO,
      .stream = "video/main",
  };
  vt_client_config cfg_b = {
      .discover = true,
      .allow_play = true,
      .follow = true,
      .mute = true,
      .seat = 1,
      .intents = &video_intent,
      .intent_count = 1,
      .callbacks = {.opaque = &driver_b,
                    .on_discovery = on_sym_discovery,
                    .on_input_grant = on_sym_input_grant},
  };
  vt_client_config cfg_obs = {
      .discover = true,
      .observe = true,
      .follow = true,
      .mute = true,
      .callbacks = {.opaque = &obs,
                    .on_discovery = on_sym_discovery,
                    .on_input_grant = on_sym_input_grant},
  };
  contrib_a.client.rt = vt_client_create(&cfg_a);
  driver_b.client.rt = vt_client_create(&cfg_b);
  obs.client.rt = vt_client_create(&cfg_obs);
  assert(contrib_a.client.rt && driver_b.client.rt && obs.client.rt);
  assert(
      vt_client_connect_invite(contrib_a.client.rt, &inv_a, err, sizeof(err)));
  assert(
      vt_client_connect_invite(driver_b.client.rt, &inv_b, err, sizeof(err)));
  assert(vt_client_connect_invite(obs.client.rt, &inv_obs, err, sizeof(err)));
  vt_client_set_focused(driver_b.client.rt, true);

  test_client *clients[3] = {&contrib_a.client, &driver_b.client, &obs.client};
  uint64_t end = vt_ipc_now() + UINT64_C(6000000000);
  while (!(contrib_a.hold_binding && driver_b.hold_binding &&
           obs.hold_binding && contrib_a.command_count == 1 &&
           !strcmp(contrib_a.command_name, "ping") &&
           driver_b.client.rt->grant.seat == 1 &&
           contrib_a.client.rt->grant.seat == 0 &&
           contrib_a.client.rt->have_welcome && obs.client.rt->have_welcome)) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 3);
  }
  uint64_t binding = contrib_a.hold_binding;

  /* 1. ContribA claims assist/hold without holding any seat */
  uint64_t rid_a = vt_client_claim_input(contrib_a.client.rt, binding);
  assert(rid_a != 0);
  end = vt_ipc_now() + UINT64_C(4000000000);
  while (contrib_a.grant_events < 1) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 3);
  }
  assert(contrib_a.last_req_id == rid_a &&
         contrib_a.last_status == VT_INPUT_GRANT_GRANTED &&
         contrib_a.last_grant.binding == binding &&
         contrib_a.last_grant.lease > 0);
  assert(driver_b.grant_events == 0 && obs.grant_events == 0);
  vt_binding_grant grant_a = contrib_a.last_grant;

  /* 2. DriverB (single-writer conflict) and Observer are rejected */
  uint64_t rid_b = vt_client_claim_input(driver_b.client.rt, binding);
  uint64_t rid_o = vt_client_claim_input(obs.client.rt, binding);
  assert(rid_b != 0 && rid_o != 0);
  end = vt_ipc_now() + UINT64_C(4000000000);
  while (driver_b.grant_events < 1 || obs.grant_events < 1) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 3);
  }
  assert(driver_b.last_req_id == rid_b &&
         driver_b.last_status == VT_INPUT_GRANT_REJECTED);
  assert(obs.last_req_id == rid_o &&
         obs.last_status == VT_INPUT_GRANT_REJECTED);
  assert(driver_b.client.rt->grant.seat == 1);

  /* 3. ContribA sends opaque input data; verify app receives it */
  assert(vt_client_send_input_data(contrib_a.client.rt, &grant_a,
                                   (const uint8_t *)"HOLD-A", 6) > 0);
  uint8_t reply[128];
  size_t rlen = 0;
  end = vt_ipc_now() + UINT64_C(4000000000);
  for (;;) {
    pump_all(hctx, host, session, clients, 3);
    rlen = sizeof(reply) - 1;
    if (vt_session_message(session, (const uint8_t *)"input_state", 11, reply,
                           &rlen)) {
      reply[rlen] = '\0';
      if (strncmp((const char *)reply, "HOLD-A|", 7) == 0) {
        break;
      }
    }
    assert(vt_ipc_now() < end);
  }

  /* 4. Stop sending -> held expiry (120 ms) resets app and revokes grant_a */
  end = vt_ipc_now() + UINT64_C(4000000000);
  while (contrib_a.revoked_events < 1) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 3);
    vt_net_host_expire_inputs(host, vt_ipc_now());
  }
  assert(contrib_a.last_status == VT_INPUT_GRANT_REVOKED &&
         contrib_a.last_grant.lease == grant_a.lease);
  rlen = sizeof(reply) - 1;
  assert(vt_session_message(session, (const uint8_t *)"input_state", 11, reply,
                            &rlen));
  reply[rlen] = '\0';
  assert(reply[0] == '|'); /* cleared on expiry */

  /* stale lease write after expiry must be dropped */
  assert(vt_client_send_input_data(contrib_a.client.rt, &grant_a,
                                   (const uint8_t *)"ZOMBIE", 6) > 0);
  for (int i = 0; i < 20; i++) {
    pump_all(hctx, host, session, clients, 3);
  }
  rlen = sizeof(reply) - 1;
  assert(vt_session_message(session, (const uint8_t *)"input_state", 11, reply,
                            &rlen));
  reply[rlen] = '\0';
  assert(reply[0] == '|');

  /* 5. Re-claim succeeds with fresh lease; explicit release under message
   * burst backpressure must still reset the app and deliver RELEASED */
  rid_a = vt_client_claim_input(contrib_a.client.rt, binding);
  assert(rid_a != 0);
  end = vt_ipc_now() + UINT64_C(4000000000);
  while (contrib_a.last_req_id != rid_a) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 3);
  }
  assert(contrib_a.last_status == VT_INPUT_GRANT_GRANTED &&
         contrib_a.last_grant.lease != grant_a.lease);
  vt_binding_grant grant_a2 = contrib_a.last_grant;
  assert(vt_client_send_input_data(contrib_a.client.rt, &grant_a2,
                                   (const uint8_t *)"HOLD-B", 6) > 0);
  end = vt_ipc_now() + UINT64_C(4000000000);
  for (;;) {
    pump_all(hctx, host, session, clients, 3);
    rlen = sizeof(reply) - 1;
    if (vt_session_message(session, (const uint8_t *)"input_state", 11, reply,
                           &rlen)) {
      reply[rlen] = '\0';
      if (strncmp((const char *)reply, "HOLD-B|", 7) == 0) {
        break;
      }
    }
    assert(vt_ipc_now() < end);
  }
  for (unsigned i = 0; i < 24; i++) {
    (void)vt_client_send_app_message(contrib_a.client.rt,
                                     (const uint8_t *)"input_state", 11);
  }
  uint64_t rel_id = vt_client_release_input(contrib_a.client.rt, &grant_a2);
  assert(rel_id != 0);
  end = vt_ipc_now() + UINT64_C(6000000000);
  while (contrib_a.last_req_id != rel_id) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 3);
  }
  assert(contrib_a.last_status == VT_INPUT_GRANT_RELEASED &&
         contrib_a.last_grant.lease == grant_a2.lease);
  rlen = sizeof(reply) - 1;
  assert(vt_session_message(session, (const uint8_t *)"input_state", 11, reply,
                            &rlen));
  reply[rlen] = '\0';
  assert(reply[0] == '|');

  /* 6. Re-claim again; explicit host revoke resets app */
  rid_a = vt_client_claim_input(contrib_a.client.rt, binding);
  assert(rid_a != 0);
  end = vt_ipc_now() + UINT64_C(4000000000);
  while (contrib_a.last_req_id != rid_a) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 3);
  }
  assert(contrib_a.last_status == VT_INPUT_GRANT_GRANTED &&
         contrib_a.last_grant.lease != grant_a2.lease);
  assert(vt_net_host_revoke_input(host, binding));
  end = vt_ipc_now() + UINT64_C(4000000000);
  while (contrib_a.revoked_events < 2) {
    assert(vt_ipc_now() < end);
    pump_all(hctx, host, session, clients, 3);
  }

  vt_client_destroy(contrib_a.client.rt);
  vt_client_destroy(driver_b.client.rt);
  vt_client_destroy(obs.client.rt);
  vt_net_host_close(host);
  qlinq_context_destroy(hctx);
  vt_invites_clear(&invites);
  vt_session_destroy(session);
  vt_stream_source_destroy(source);
  puts("Symmetric catalog and per-binding input grants over QLINQ passed.");
}

static bool raw_kf_cb(void *opaque, const vt_video *frame,
                      const vt_client_video_timing *timing) {
  (void)frame;
  (void)timing;
  unsigned *count = opaque;
  (*count)++;
  return true;
}

static void test_per_binding_keyframe_request(const char *cert,
                                              const char *key) {
  qlinq_context_t *ctx = qlinq_context_create(NULL);
  assert(ctx);
  qlinq_endpoint_config_t cfg = {
      .bind_addresses = {"127.0.0.1"},
      .bind_address_count = 1,
      .port = pick_udp_port(),
      .security = {.certificate_file = cert,
                   .private_key_file = key,
                   .trust_store_file = cert,
                   .verify_peer = true,
                   .shared_secret = "test",
                   .shared_secret_size = 4},
  };
  qlinq_endpoint_t *listener = qlinq_listen(ctx, &cfg);
  assert(listener);
  qlinq_stream_t *state = qlinq_publish(listener, &vt_net_state_stream);
  qlinq_stream_t *catalog = qlinq_publish(listener, &vt_net_catalog_stream);
  qlinq_stream_t *req_sub = qlinq_subscribe(listener, &vt_net_request_stream);
  qlinq_stream_t *cam = qlinq_publish(
      listener, &(qlinq_stream_config_t){.name = "video/h264",
                                         .content_type = QLINQ_CONTENT_VIDEO,
                                         .delivery = QLINQ_DELIVERY_FIXEDRATE});
  assert(state && catalog && req_sub && cam);
  bool use_discover = vt_predictive_can_decode(VT_VIDEO_H264);
  vt_stream_intent intent = {.type = QLINQ_CONTENT_VIDEO,
                             .purpose = "display",
                             .schema = "video-v1",
                             .codecs = {"h264"}};
  discovery_probe p = {0};
  unsigned raw_frames = 0;
  vt_client_config c =
      use_discover
          ? (vt_client_config){.observe = true,
                               .discover = true,
                               .intent_count = 1,
                               .intents = &intent,
                               .callbacks = {.opaque = &p,
                                             .on_discovery = selected}}
          : (vt_client_config){.observe = true,
                               .raw_encoded_video = true,
                               .callbacks = {.opaque = &raw_frames,
                                             .on_encoded_video = raw_kf_cb}};
  vt_client_runtime *rt = p.client.rt = vt_client_create(&c);
  cfg.remote_addresses[0] = "127.0.0.1";
  cfg.remote_address_count = 1;
  assert(rt &&
         vt_client_connect_config(rt, &cfg, NULL, false, 0, false, NULL, 0));
  unsigned state_joins = 0, catalog_joins = 0, cam_joins = 0;
  uint64_t kf_gen = 0, kf_binding = 0;
  uint64_t seq = 0;
  uint64_t deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (!(state_joins && catalog_joins)) {
    assert(vt_ipc_now() < deadline);
    assert(qlinq_service(ctx, 1) >= 0);
    qlinq_event_t e;
    while (qlinq_next_event(ctx, &e)) {
      if (e.type == QLINQ_EVENT_SUBSCRIBER_JOINED) {
        state_joins += e.stream == state;
        catalog_joins += e.stream == catalog;
      }
      qlinq_event_release(&e);
    }
    assert(vt_client_step(rt, 1));
  }
  vt_stream_catalog list = {
      .generation = 1,
      .revision = 1,
      .count = 1,
      .tracks = {{.name = "video/h264",
                  .stream = "video/main",
                  .label = "Main",
                  .binding = 42,
                  .type = QLINQ_CONTENT_VIDEO,
                  .delivery = QLINQ_DELIVERY_FIXEDRATE,
                  .purpose = "display",
                  .schema = "video-v1",
                  .codec = "h264",
                  .width = 640,
                  .height = 360}},
  };
  uint8_t cbytes[VT_CATALOG_BYTES];
  size_t cn = vt_catalog_encode(&list, cbytes, sizeof(cbytes));
  assert(cn && qlinq_stream_send(catalog, &(qlinq_record_t){.sequence = ++seq,
                                                            .data = cbytes,
                                                            .size = cn}) ==
                   QLINQ_SEND_SENT);
  uint8_t control[160] = {0};
  vt_put16(control, 1);
  vt_put16(control + 2, 1);
  vt_put64(control + 4, 1);
  vt_put64(control + 12, 1);
  control[20] = 1;
  size_t clen = 21 + 8 * VT_MAX_ENDPOINTS;
  control[clen++] = 'x';
  clen += vt_encode_session_manifest(
      control + clen,
      &(vt_manifest){.width = 640, .height = 360, .ticks_per_second = 30});
  assert(qlinq_stream_send(state, &(qlinq_record_t){.sequence = ++seq,
                                                    .data = control,
                                                    .size = clen}) ==
         QLINQ_SEND_SENT);
  deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (!((!use_discover || p.selected == 1) && cam_joins)) {
    assert(vt_ipc_now() < deadline);
    assert(qlinq_service(ctx, 1) >= 0);
    qlinq_event_t e;
    while (qlinq_next_event(ctx, &e)) {
      if (e.type == QLINQ_EVENT_SUBSCRIBER_JOINED) {
        cam_joins += e.stream == cam;
      }
      qlinq_event_release(&e);
    }
    assert(vt_client_step(rt, 1));
  }
  /* send a keyframe at seq 1, then a gap to delta seq 3 so assembly reports
   * discontinuity and requests a keyframe specifically for binding 42 */
  uint8_t sample_wire[64];
  vt_stream_sample_meta km = {
      .keyframe = true, .has_frame_index = true, .frame_index = 1};
  size_t hdr = vt_stream_sample_write_header(sample_wire, sizeof(sample_wire),
                                             1, 42, 1, 0, &km);
  sample_wire[hdr] = 0x00;
  sample_wire[hdr + 1] = 0x00;
  sample_wire[hdr + 2] = 0x00;
  sample_wire[hdr + 3] = 0x01;
  sample_wire[hdr + 4] = 0x65;
  assert(qlinq_stream_send(
             cam, &(qlinq_record_t){.sequence = 1,
                                    .group_id = VT_NET_VIDEO_FRAMED | 1,
                                    .priority = VT_NET_VIDEO_FIRST,
                                    .data = sample_wire,
                                    .size = hdr + 5}) == QLINQ_SEND_SENT);
  vt_stream_sample_meta dm = {.has_frame_index = true, .frame_index = 3};
  hdr = vt_stream_sample_write_header(sample_wire, sizeof(sample_wire), 1, 42,
                                      3, 0, &dm);
  sample_wire[hdr + 4] = 0x41;
  assert(qlinq_stream_send(
             cam, &(qlinq_record_t){.sequence = 3,
                                    .group_id = VT_NET_VIDEO_FRAMED | 1,
                                    .priority = VT_NET_VIDEO_FIRST,
                                    .data = sample_wire,
                                    .size = hdr + 5}) == QLINQ_SEND_SENT);
  deadline = vt_ipc_now() + UINT64_C(3000000000);
  while (!kf_binding) {
    assert(vt_ipc_now() < deadline);
    assert(qlinq_service(ctx, 1) >= 0);
    qlinq_event_t e;
    while (qlinq_next_event(ctx, &e)) {
      if (e.type == QLINQ_EVENT_RECORD && e.stream == req_sub) {
        uint64_t g = 0, b = 0;
        if (vt_net_decode_keyframe_request(&e.record, &g, &b)) {
          kf_gen = g;
          kf_binding = b;
        }
      }
      qlinq_event_release(&e);
    }
    assert(vt_client_step(rt, 1));
  }
  assert(kf_gen == 1 && kf_binding == 42);
  vt_client_destroy(rt);
  qlinq_context_destroy(ctx);
  puts("Per-binding keyframe request passed.");
}

static void test_data_contracts(const char *cert, const char *key,
                                const char *self_exe) {
  test_per_binding_keyframe_request(cert, key);
  test_app_messages_over_qlinq(cert, key);
  test_symmetric_inputs_over_qlinq(cert, key);
  test_audio_contract_observation(cert, key);
  test_shared_audio_discovery(cert, key);
  run_data_contracts_case(cert, key, false, self_exe);
  run_data_contracts_case(cert, key, true, self_exe);
  puts("DATA contracts (schema opt-in, ordered delivery, overrun isolation "
       "and UDS parity) passed.");
}

int main(int argc, char **argv) {
  if (argc == 1) {
    return vt_helper_run(&contracts_ops, 2);
  }
  if (argc != 3) {
    fprintf(stderr, "usage: %s <cert> <key>\n", argv[0]);
    return EXIT_FAILURE;
  }
  char self_exe[1024];
  assert(vt_executable_path(self_exe, sizeof(self_exe)));
  assert(vt_net_is_loopback_address("127.0.0.2"));
  assert(vt_net_is_loopback_address("0:0:0:0:0:0:0:1"));
  assert(vt_net_is_loopback_address("::ffff:127.0.0.1"));
  assert(!vt_net_is_loopback_address("0.0.0.0"));
  assert(!vt_net_is_loopback_address("::"));
  assert(!vt_net_is_loopback_address("192.0.2.1"));
  assert(vt_predictive_dimensions_supported(VT_VIDEO_H264, 1280, 720));
  assert(vt_predictive_dimensions_supported(VT_VIDEO_H264, 1920, 1080));
  assert(vt_predictive_dimensions_supported(VT_VIDEO_H264, 2560, 1440));
  assert(vt_predictive_dimensions_supported(VT_VIDEO_H264, 3840, 2160));
  assert(!vt_predictive_dimensions_supported(VT_VIDEO_H264, 4096, 2160));
  assert(!vt_predictive_dimensions_supported(VT_VIDEO_RAW, 1280, 720));
  test_data_contracts(argv[1], argv[2], self_exe);
  test_small_record_limit(argv[1], argv[2]);
  test_small_subscription_limit(argv[1], argv[2]);
  test_catalog_recovery(argv[1], argv[2]);
  test_stream_discovery(argv[1], argv[2]);
  test_dual_screen_touch_mic(argv[1], argv[2]);
  test_runtime_and_reports(argv[1], argv[2]);
  test_decoupled_env_knobs(argv[1], argv[2]);
  test_four_players(argv[1], argv[2]);
  return EXIT_SUCCESS;
}
