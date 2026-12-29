#define _GNU_SOURCE

#include "client/runtime.h"
#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "host/session.h"
#include "ipc/codec.h"
#include "media/compact.h"
#include "pattern.h"
#include "test_catalog.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum {
  RELAY_CHANNELS = 3,
  DELAY_QUEUE_CAP = 512,
  MAX_UDP_PACKET = 2048,
  MAX_TAP_SAMPLES = 128,
  TAP_BITS = 4,
};

typedef struct {
  unsigned loss_pct;
  unsigned burst_every_ms;
  unsigned burst_len_ms;
  unsigned delay_ms;
  unsigned jitter_ms;
  unsigned rate_kbps;
} impair_dir;

typedef struct {
  impair_dir up;
  impair_dir down;
} impair_link;

typedef struct {
  const char *name;
  impair_link player_link;
  impair_link spec_link;
  const char *cc_env;
  const char *video_parity_env;
  bool full_size_raw;
  bool assert_clean_p1;
  bool assert_p1_seat_alive;
  bool assert_p1_majority_taps;
  unsigned min_p2_frames;
  double max_p95_ms;
  uint32_t max_freeze_ms;
} scenario_spec;

typedef struct {
  bool in_use;
  int dest_fd;
  bool to_client;
  struct sockaddr_in client_addr;
  uint64_t release_ns;
  size_t length;
  uint8_t data[MAX_UDP_PACKET];
} delayed_packet;

typedef struct {
  int front_fd;
  int back_fd;
  uint16_t front_port;
  bool have_client;
  struct sockaddr_in client_addr;
  impair_link link;
  uint64_t rng_state;
  double up_tokens;
  double down_tokens;
  uint64_t last_refill_ns;
} relay_channel;

typedef struct {
  relay_channel channels[RELAY_CHANNELS];
  delayed_packet queue[DELAY_QUEUE_CAP];
  pthread_t thread;
  atomic_bool running;
  atomic_bool active;
  atomic_uint_fast64_t active_since_ns;
} udp_impair_relay;

static uint64_t xorshift64star(uint64_t *state) {
  uint64_t x = *state;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  *state = x;
  return x * UINT64_C(2685821657736338717);
}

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

static void set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  assert(flags >= 0);
  assert(fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
}

static bool should_drop(relay_channel *ch, const impair_dir *dir,
                        double *tokens, size_t pkt_len, uint64_t now_ns,
                        uint64_t active_since_ns) {
  if (dir->burst_every_ms && dir->burst_len_ms && now_ns > active_since_ns) {
    uint64_t elapsed_ms = (now_ns - active_since_ns) / UINT64_C(1000000);
    if (elapsed_ms >= 200) {
      uint64_t phase = (elapsed_ms - 200) % dir->burst_every_ms;
      if (phase < dir->burst_len_ms) {
        return true;
      }
    }
  }
  if (dir->loss_pct > 0) {
    uint64_t r = xorshift64star(&ch->rng_state) % 100;
    if (r < dir->loss_pct) {
      return true;
    }
  }
  if (dir->rate_kbps > 0) {
    if (ch->last_refill_ns && now_ns > ch->last_refill_ns) {
      double dt = (double)(now_ns - ch->last_refill_ns) / 1e9;
      double cap = 24576.0;
      *tokens += dt * (double)dir->rate_kbps * 125.0;
      if (*tokens > cap) {
        *tokens = cap;
      }
    }
    if (*tokens < (double)pkt_len) {
      return true;
    }
    *tokens -= (double)pkt_len;
  }
  return false;
}

static void enqueue_or_send(udp_impair_relay *relay, relay_channel *ch,
                            const impair_dir *dir, int dest_fd, bool to_client,
                            const uint8_t *data, size_t len, uint64_t now_ns,
                            bool active) {
  uint64_t delay_ms = 0;
  if (active && (dir->delay_ms || dir->jitter_ms)) {
    delay_ms = dir->delay_ms;
    if (dir->jitter_ms) {
      delay_ms += xorshift64star(&ch->rng_state) % (dir->jitter_ms + 1);
    }
  }
  if (!delay_ms || len > MAX_UDP_PACKET) {
    if (to_client) {
      (void)sendto(dest_fd, data, len, 0,
                   (const struct sockaddr *)&ch->client_addr,
                   sizeof(ch->client_addr));
    } else {
      (void)send(dest_fd, data, len, 0);
    }
    return;
  }
  for (size_t i = 0; i < DELAY_QUEUE_CAP; i++) {
    if (!relay->queue[i].in_use) {
      delayed_packet *slot = &relay->queue[i];
      slot->in_use = true;
      slot->dest_fd = dest_fd;
      slot->to_client = to_client;
      slot->client_addr = ch->client_addr;
      slot->release_ns = now_ns + delay_ms * UINT64_C(1000000);
      slot->length = len;
      memcpy(slot->data, data, len);
      return;
    }
  }
  /* queue full: drop packet to model router queue overflow */
}

static void *relay_thread_main(void *opaque) {
  udp_impair_relay *relay = opaque;
  uint8_t buf[MAX_UDP_PACKET];
  struct pollfd pfds[RELAY_CHANNELS * 2];

  while (atomic_load(&relay->running)) {
    for (size_t i = 0; i < RELAY_CHANNELS; i++) {
      pfds[i * 2].fd = relay->channels[i].front_fd;
      pfds[i * 2].events = POLLIN;
      pfds[i * 2 + 1].fd = relay->channels[i].back_fd;
      pfds[i * 2 + 1].events = POLLIN;
    }
    (void)poll(pfds, RELAY_CHANNELS * 2, 1);
    uint64_t now_ns = vt_ipc_now();
    bool active = atomic_load(&relay->active);
    uint64_t active_since = atomic_load(&relay->active_since_ns);

    for (size_t i = 0; i < RELAY_CHANNELS; i++) {
      relay_channel *ch = &relay->channels[i];
      if (pfds[i * 2].revents & POLLIN) {
        for (;;) {
          struct sockaddr_in from;
          socklen_t from_len = sizeof(from);
          ssize_t n = recvfrom(ch->front_fd, buf, sizeof(buf), 0,
                               (struct sockaddr *)&from, &from_len);
          if (n <= 0) {
            break;
          }
          ch->client_addr = from;
          ch->have_client = true;
          if (!active || !should_drop(ch, &ch->link.up, &ch->up_tokens,
                                      (size_t)n, now_ns, active_since)) {
            enqueue_or_send(relay, ch, &ch->link.up, ch->back_fd, false, buf,
                            (size_t)n, now_ns, active);
          }
        }
      }
      if (pfds[i * 2 + 1].revents & POLLIN) {
        for (;;) {
          ssize_t n = recv(ch->back_fd, buf, sizeof(buf), 0);
          if (n <= 0) {
            break;
          }
          if (!ch->have_client) {
            continue;
          }
          if (!active || !should_drop(ch, &ch->link.down, &ch->down_tokens,
                                      (size_t)n, now_ns, active_since)) {
            enqueue_or_send(relay, ch, &ch->link.down, ch->front_fd, true, buf,
                            (size_t)n, now_ns, active);
          }
        }
      }
      ch->last_refill_ns = now_ns;
    }

    for (size_t i = 0; i < DELAY_QUEUE_CAP; i++) {
      delayed_packet *slot = &relay->queue[i];
      if (!slot->in_use || now_ns < slot->release_ns) {
        continue;
      }
      if (slot->to_client) {
        (void)sendto(slot->dest_fd, slot->data, slot->length, 0,
                     (const struct sockaddr *)&slot->client_addr,
                     sizeof(slot->client_addr));
      } else {
        (void)send(slot->dest_fd, slot->data, slot->length, 0);
      }
      slot->in_use = false;
    }
  }
  return NULL;
}

static void relay_open(udp_impair_relay *relay, uint16_t host_port,
                       const impair_link links[RELAY_CHANNELS], uint64_t seed) {
  memset(relay, 0, sizeof(*relay));
  struct sockaddr_in host_addr = {
      .sin_family = AF_INET,
      .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
      .sin_port = htons(host_port),
  };
  for (size_t i = 0; i < RELAY_CHANNELS; i++) {
    relay_channel *ch = &relay->channels[i];
    ch->front_fd = socket(AF_INET, SOCK_DGRAM, 0);
    ch->back_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(ch->front_fd >= 0 && ch->back_fd >= 0);
    struct sockaddr_in bind_addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    assert(bind(ch->front_fd, (struct sockaddr *)&bind_addr,
                sizeof(bind_addr)) == 0);
    socklen_t len = sizeof(bind_addr);
    assert(getsockname(ch->front_fd, (struct sockaddr *)&bind_addr, &len) == 0);
    ch->front_port = ntohs(bind_addr.sin_port);
    assert(connect(ch->back_fd, (const struct sockaddr *)&host_addr,
                   sizeof(host_addr)) == 0);
    set_nonblock(ch->front_fd);
    set_nonblock(ch->back_fd);
    ch->link = links[i];
    ch->rng_state = seed ^ ((uint64_t)(i + 1) * UINT64_C(0x9e3779b97f4a7c15));
    if (!ch->rng_state) {
      ch->rng_state = 1;
    }
    ch->up_tokens = 24576.0;
    ch->down_tokens = 24576.0;
  }
  atomic_init(&relay->running, true);
  atomic_init(&relay->active, false);
  atomic_init(&relay->active_since_ns, 0);
  assert(pthread_create(&relay->thread, NULL, relay_thread_main, relay) == 0);
}

static void relay_close(udp_impair_relay *relay) {
  atomic_store(&relay->running, false);
  pthread_join(relay->thread, NULL);
  for (size_t i = 0; i < RELAY_CHANNELS; i++) {
    close(relay->channels[i].front_fd);
    close(relay->channels[i].back_fd);
  }
}

typedef struct {
  vt_client_runtime *rt;
  bool measuring;
  bool is_p1;
  uint64_t window_frames;
  uint64_t window_audio_gaps;
  uint64_t last_present_ns;
  uint32_t window_max_freeze_ms;
  uint64_t h264_frames;
  bool received_opus;

  /* a tap can take longer than the 110 ms interval to reach the screen;
   * keep it live until that button is reused, so p95 can exceed 110 ms */
  uint64_t tap_pressed_ns[TAP_BITS];
  double tap_latencies_ms[MAX_TAP_SAMPLES];
  size_t tap_confirmed;
  size_t tap_total;
} bench_client;

static void note_freeze(bench_client *bc, uint64_t now) {
  if (bc->last_present_ns && now > bc->last_present_ns) {
    uint64_t gap_ms = (now - bc->last_present_ns) / UINT64_C(1000000);
    if (gap_ms > bc->window_max_freeze_ms) {
      bc->window_max_freeze_ms =
          gap_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)gap_ms;
    }
  }
}

static bool bench_video_cb(void *opaque, const vt_video *frame,
                           const vt_client_video_timing *timing) {
  bench_client *bc = opaque;
  uint64_t now = vt_ipc_now();
  if (bc->measuring) {
    note_freeze(bc, now);
    bc->last_present_ns = now;
    bc->window_frames++;
    bc->h264_frames += timing->codec_mode == VT_VIDEO_H264;
  }

  if (bc->is_p1 && frame->pixels && frame->width >= 32 && frame->height >= 8) {
    /* dual-pad paints pad 1 button bits across row y=4 as green (0x07e0) */
    uint32_t cell = frame->width / 32;
    for (unsigned bit = 0; bit < TAP_BITS; bit++) {
      uint32_t x = bit * cell + cell / 2;
      uint16_t px = frame->pixels[4 * frame->width + x];
      if (bc->tap_pressed_ns[bit] && (px & 0x07e0u) >= 0x0400u) {
        double ms = (double)(now - bc->tap_pressed_ns[bit]) / 1e6;
        assert(bc->tap_confirmed < MAX_TAP_SAMPLES);
        bc->tap_latencies_ms[bc->tap_confirmed++] = ms;
        bc->tap_pressed_ns[bit] = 0;
      }
    }
  }
  return true;
}

static bool bench_audio_cb(void *opaque, const vt_audio *block,
                           uint32_t sample_rate, bool opus,
                           bool protected_audio, bool concealed,
                           uint64_t missing_samples, size_t wire_bytes) {
  (void)block;
  (void)sample_rate;
  (void)protected_audio;
  (void)wire_bytes;
  bench_client *bc = opaque;
  if (bc->measuring && !concealed) {
    bc->received_opus |= opus;
    bc->window_audio_gaps += missing_samples > 0;
  }
  return true;
}

static bool bench_disconnected_cb(void *opaque, const char *friendly,
                                  const char *detail) {
  (void)opaque;
  fprintf(stderr, "bench client disconnected: %s (%s)\n", friendly,
          detail ? detail : "");
  return false;
}

static int cmp_double(const void *a, const void *b) {
  double da = *(const double *)a;
  double db = *(const double *)b;
  return da < db ? -1 : da > db ? 1 : 0;
}

static double percentile(double *values, size_t count, double pct) {
  if (!count) {
    return -1.0;
  }
  qsort(values, count, sizeof(*values), cmp_double);
  size_t idx = (size_t)((pct / 100.0) * (double)(count - 1) + 0.5);
  if (idx >= count) {
    idx = count - 1;
  }
  return values[idx];
}

static void pump_host(qlinq_context_t *ctx, vt_net_host *host,
                      vt_session *session) {
  uint64_t now = vt_ipc_now();
  uint64_t next_wake = 0;
  vt_net_host_expire_inputs(host, now);
  vt_session_step(session, now, &next_wake);
  assert(qlinq_service(ctx, 1) >= QLINQ_STATUS_OK);
  qlinq_event_t ev;
  while (qlinq_next_event(ctx, &ev)) {
    vt_net_host_event(host, &ev);
    qlinq_event_release(&ev);
  }
  assert(vt_net_host_publish(host) == 0);
}

static void init_bench_client(bench_client *bc, const char *nick, bool is_p1,
                              bool is_spec, const vt_invite *orig_invite,
                              uint16_t relay_port) {
  *bc = (bench_client){.is_p1 = is_p1};
  vt_invite inv = *orig_invite;
  inv.port = relay_port;
  vt_client_config cfg = {
      .observe = false,
      .follow = true,
      .mute = is_spec,
      .callbacks =
          {
              .opaque = bc,
              .on_video_frame = bench_video_cb,
              .on_audio_block = bench_audio_cb,
              .on_disconnected = bench_disconnected_cb,
          },
  };
  snprintf(cfg.nickname, sizeof(cfg.nickname), "%s", nick);
  snprintf(cfg.bind_address, sizeof(cfg.bind_address), "127.0.0.1");
  bc->rt = vt_client_create(&cfg);
  assert(bc->rt);
  vt_client_set_focused(bc->rt, true);
  vt_client_set_report_interval(bc->rt, UINT64_C(500000000));
  char err[160] = {0};
  assert(vt_client_connect_invite(bc->rt, &inv, err, sizeof(err)));
}

static bool run_scenario(const char *cert, const char *key,
                         const scenario_spec *spec, uint64_t seed) {
  if (spec->cc_env) {
    assert(setenv("VULTITAP_CC", spec->cc_env, 1) == 0);
  } else {
    unsetenv("VULTITAP_CC");
  }
  if (spec->video_parity_env) {
    assert(setenv("VULTITAP_VIDEO_PARITY", spec->video_parity_env, 1) == 0);
  } else {
    unsetenv("VULTITAP_VIDEO_PARITY");
  }
  const char *codecs = getenv("VULTITAP_CODECS");
  bool h264 = codecs && !strcmp(codecs, "1");
  /* exercise full-sized raw frames on clean links; under impairment keep the
   * raw payload close to the compressed test card's wire size */
  static const vt_catalog_entry small_card = {
      "dual-pad",
      &vt_pattern_ops,
      {.width = 64, .height = 56, .layout = VT_LAYOUT_DUAL_PAD}};
  bool small = !h264 && !vt_compact_available() && !spec->full_size_raw;
  vt_session *session =
      small ? vt_session_create(&small_card, 1)
            : vt_session_create(vt_test_catalog, vt_test_catalog_count);
  assert(session);
  assert(vt_session_select(session, "dual-pad") == VT_SELECT_OK);

  uint16_t host_port = pick_udp_port();
  vt_invites invites;
  assert(vt_invites_init(&invites, "127.0.0.1", host_port, "127.0.0.1", cert));

  qlinq_context_t *hctx = qlinq_context_create(NULL);
  assert(hctx);
  qlinq_endpoint_config_t hcfg = {
      .bind_addresses = {"127.0.0.1"},
      .bind_address_count = 1,
      .port = host_port,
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

  impair_link links[RELAY_CHANNELS] = {
      spec->player_link,
      spec->player_link,
      spec->spec_link,
  };
  udp_impair_relay relay;
  relay_open(&relay, host_port, links, seed);

  uint64_t now = vt_ipc_now();
  char tok[3][VT_INVITE_TEXT_SIZE];
  vt_invite inv[3];
  assert(vt_invites_create(&invites, "dual-pad", true, 1, "",
                           UINT64_C(600000000000), now, tok[0], NULL));
  assert(vt_invites_create(&invites, "dual-pad", true, 2, "",
                           UINT64_C(600000000000), now, tok[1], NULL));
  assert(vt_invites_create(&invites, "dual-pad", false, 0, "",
                           UINT64_C(600000000000), now, tok[2], NULL));
  for (int i = 0; i < 3; i++) {
    assert(vt_invite_decode(tok[i], &inv[i]));
  }

  bench_client clients[3];
  init_bench_client(&clients[0], "Player1", true, false, &inv[0],
                    relay.channels[0].front_port);
  init_bench_client(&clients[1], "Player2", false, false, &inv[1],
                    relay.channels[1].front_port);
  init_bench_client(&clients[2], "Spectator", false, true, &inv[2],
                    relay.channels[2].front_port);

  /* warm up: wait for all 3 clients to connect, claim seats and receive frames
   */
  uint64_t warmup_deadline = vt_ipc_now() + UINT64_C(5000000000);
  while (vt_ipc_now() < warmup_deadline) {
    pump_host(hctx, host, session);
    for (int i = 0; i < 3; i++) {
      assert(vt_client_step(clients[i].rt, 1));
    }
    if (clients[0].rt->grant.seat == 1 && clients[1].rt->grant.seat == 2 &&
        clients[2].rt->ready && clients[0].rt->frames >= 5 &&
        clients[1].rt->frames >= 5 && clients[2].rt->frames >= 5) {
      break;
    }
  }
  assert(clients[0].rt->grant.seat == 1 && clients[1].rt->grant.seat == 2);
  assert(clients[2].rt->ready);

  /* activate impairment and measure 1.4 seconds of interactive gameplay */
  uint64_t start_ns = vt_ipc_now();
  uint64_t end_ns = start_ns + UINT64_C(1400000000);
  for (int i = 0; i < 3; i++) {
    clients[i].measuring = true;
    clients[i].last_present_ns = start_ns;
  }
  atomic_store(&relay.active_since_ns, start_ns);
  atomic_store(&relay.active, true);

  uint64_t next_p1_tap = start_ns + UINT64_C(80000000);
  uint64_t p1_release_at = 0;
  unsigned p1_tap_idx = 0;
  uint64_t next_p2_tap = start_ns + UINT64_C(100000000);
  uint64_t p2_release_at = 0;
  unsigned p2_tap_idx = 0;

  while (vt_ipc_now() < end_ns) {
    uint64_t t = vt_ipc_now();
    if (p1_release_at && t >= p1_release_at) {
      vt_client_set_pad_held(clients[0].rt, 0);
      p1_release_at = 0;
    }
    if (t >= next_p1_tap && t + UINT64_C(130000000) < end_ns) {
      unsigned bit = p1_tap_idx % TAP_BITS;
      uint16_t mask = (uint16_t)(1u << bit);
      vt_client_latch_pad_bits(clients[0].rt, mask);
      vt_client_set_pad_held(clients[0].rt, mask);
      clients[0].tap_pressed_ns[bit] = t;
      clients[0].tap_total++;
      p1_release_at = t + UINT64_C(45000000);
      next_p1_tap = t + UINT64_C(110000000);
      p1_tap_idx++;
    }
    if (p2_release_at && t >= p2_release_at) {
      vt_client_set_pad_held(clients[1].rt, 0);
      p2_release_at = 0;
    }
    if (t >= next_p2_tap) {
      uint16_t mask = (uint16_t)(1u << (p2_tap_idx % 4));
      vt_client_latch_pad_bits(clients[1].rt, mask);
      vt_client_set_pad_held(clients[1].rt, mask);
      p2_release_at = t + UINT64_C(40000000);
      next_p2_tap = t + UINT64_C(120000000);
      p2_tap_idx++;
    }

    pump_host(hctx, host, session);
    for (int i = 0; i < 3; i++) {
      assert(vt_client_step(clients[i].rt, 1));
    }
  }
  for (int i = 0; i < 3; i++) {
    note_freeze(&clients[i], end_ns);
    clients[i].measuring = false;
  }
  vt_client_set_pad_held(clients[0].rt, 0);
  vt_client_set_pad_held(clients[1].rt, 0);
  unsigned last_bit = p1_tap_idx ? (p1_tap_idx - 1) % TAP_BITS : 0;
  if (clients[0].tap_pressed_ns[last_bit]) {
    /* allow 100ms tail for final in-flight tap to land */
    uint64_t tail = vt_ipc_now() + UINT64_C(100000000);
    while (vt_ipc_now() < tail && clients[0].tap_pressed_ns[last_bit]) {
      pump_host(hctx, host, session);
      for (int i = 0; i < 3; i++) {
        assert(vt_client_step(clients[i].rt, 1));
      }
    }
  }

  vt_net_host_info info;
  vt_net_host_get_info(host, &info);
  const char *p1_quality = "-";
  bool p1_has_report = false;
  int32_t p1_rtt = -1;
  for (size_t i = 0; i < info.roster.count; i++) {
    const vt_net_participant *e = &info.roster.entries[i];
    if (!strcmp(e->nickname, "Player1")) {
      p1_has_report = e->has_quality;
      p1_rtt = e->rtt_ms;
      p1_quality = vt_net_quality_label(e);
      break;
    }
  }

  double p50 =
      percentile(clients[0].tap_latencies_ms, clients[0].tap_confirmed, 50.0);
  double p95 =
      percentile(clients[0].tap_latencies_ms, clients[0].tap_confirmed, 95.0);
  char p50_str[16], p95_str[16], miss_str[20];
  if (p50 >= 0.0) {
    snprintf(p50_str, sizeof(p50_str), "%.0fms", p50);
    snprintf(p95_str, sizeof(p95_str), "%.0fms", p95);
  } else {
    strcpy(p50_str, "-");
    strcpy(p95_str, "-");
  }
  size_t missed = clients[0].tap_total - clients[0].tap_confirmed;
  snprintf(miss_str, sizeof(miss_str), "%zu/%zu", missed, clients[0].tap_total);
  const vt_manifest *manifest = vt_session_status(session).manifest;
  assert(manifest);
  printf("%-20s %-6s %3ux%-3u %8s %8s %11s %8" PRIu32 "ms %10" PRIu64
         " %9" PRIu64 "  %-9s\n",
         spec->name,
         h264                     ? "H.264"
         : vt_compact_available() ? "Zstd"
                                  : "RGB565",
         manifest->width, manifest->height, p50_str, p95_str, miss_str,
         clients[0].window_max_freeze_ms, clients[0].window_audio_gaps,
         clients[1].window_frames, p1_quality);
  fflush(stdout);

  /* regression assertions */
  bool ok = true;
  if (h264 && (!clients[0].received_opus || !clients[0].h264_frames ||
               clients[0].h264_frames != clients[0].window_frames)) {
    fprintf(stderr, "FAIL [%s]: expected H.264 video and Opus audio\n",
            spec->name);
    ok = false;
  }
  if (info.online_count != 3 || !p1_has_report || p1_rtt < 0) {
    fprintf(stderr, "FAIL [%s]: online=%zu has_report=%d rtt=%" PRId32 "\n",
            spec->name, info.online_count, p1_has_report, p1_rtt);
    ok = false;
  }
  if (spec->assert_clean_p1 && (clients[0].tap_total < 8 || missed != 0 ||
                                clients[0].window_audio_gaps != 0)) {
    fprintf(stderr,
            "FAIL [%s]: expected clean p1 (missed=%zu/%zu audio_gaps=%" PRIu64
            ")\n",
            spec->name, missed, clients[0].tap_total,
            clients[0].window_audio_gaps);
    ok = false;
  }
  if (spec->assert_p1_seat_alive &&
      (!clients[0].rt->grant.lease || clients[0].rt->grant.seat != 1)) {
    fprintf(stderr, "FAIL [%s]: p1 lost seat\n", spec->name);
    ok = false;
  }
  if (spec->assert_p1_majority_taps &&
      (clients[0].tap_total < 8 ||
       clients[0].tap_confirmed * 2 < clients[0].tap_total)) {
    fprintf(stderr, "FAIL [%s]: p1 confirmed only %zu/%zu taps\n", spec->name,
            clients[0].tap_confirmed, clients[0].tap_total);
    ok = false;
  }
  if (spec->min_p2_frames && clients[1].window_frames < spec->min_p2_frames) {
    fprintf(stderr, "FAIL [%s]: p2 frames %" PRIu64 " < %u\n", spec->name,
            clients[1].window_frames, spec->min_p2_frames);
    ok = false;
  }
  if (spec->max_p95_ms > 0.0 && (p95 < 0.0 || p95 > spec->max_p95_ms)) {
    fprintf(stderr, "FAIL [%s]: p1 p95 %.1fms > %.1fms\n", spec->name, p95,
            spec->max_p95_ms);
    ok = false;
  }
  if (spec->max_freeze_ms &&
      clients[0].window_max_freeze_ms > spec->max_freeze_ms) {
    fprintf(stderr, "FAIL [%s]: p1 max freeze %" PRIu32 "ms > %" PRIu32 "ms\n",
            spec->name, clients[0].window_max_freeze_ms, spec->max_freeze_ms);
    ok = false;
  }

  for (int i = 0; i < 3; i++) {
    vt_client_destroy(clients[i].rt);
  }
  relay_close(&relay);
  vt_net_host_close(host);
  qlinq_context_destroy(hctx);
  vt_invites_clear(&invites);
  vt_session_destroy(session);
  unsetenv("VULTITAP_CC");
  unsetenv("VULTITAP_VIDEO_PARITY");
  return ok;
}

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s <cert> <key>\n", argv[0]);
    return EXIT_FAILURE;
  }

  static const scenario_spec scenarios[] = {
      {
          .name = "Clean",
          .full_size_raw = true,
          .assert_clean_p1 = true,
          .assert_p1_seat_alive = true,
          .assert_p1_majority_taps = true,
          .min_p2_frames = 35,
          .max_p95_ms = 60.0,
          .max_freeze_ms = 60,
      },
      {
          .name = "1% random loss",
          .player_link = {.up = {.loss_pct = 1, .delay_ms = 5},
                          .down = {.loss_pct = 1, .delay_ms = 5}},
          .spec_link = {.up = {.loss_pct = 1, .delay_ms = 5},
                        .down = {.loss_pct = 1, .delay_ms = 5}},
          .assert_p1_seat_alive = true,
          .assert_p1_majority_taps = true,
          .min_p2_frames = 30,
          .max_p95_ms = 120.0,
          .max_freeze_ms = 120,
      },
      {
          .name = "3% random loss",
          .player_link = {.up = {.loss_pct = 3, .delay_ms = 8, .jitter_ms = 4},
                          .down = {.loss_pct = 3,
                                   .delay_ms = 8,
                                   .jitter_ms = 4}},
          .spec_link = {.up = {.loss_pct = 3, .delay_ms = 8},
                        .down = {.loss_pct = 3, .delay_ms = 8}},
          .assert_p1_seat_alive = true,
          .min_p2_frames = 20,
      },
      {
          .name = "3% loss (+FEC)",
          .player_link = {.up = {.loss_pct = 3, .delay_ms = 8, .jitter_ms = 4},
                          .down = {.loss_pct = 3,
                                   .delay_ms = 8,
                                   .jitter_ms = 4}},
          .spec_link = {.up = {.loss_pct = 3, .delay_ms = 8},
                        .down = {.loss_pct = 3, .delay_ms = 8}},
          .cc_env = "bbr",
          .video_parity_env = "25",
          .assert_p1_seat_alive = true,
          .assert_p1_majority_taps = true,
          .min_p2_frames = 25,
          .max_p95_ms = 140.0,
          .max_freeze_ms = 150,
      },
      {
          .name = "5% random loss",
          .player_link = {.up = {.loss_pct = 5, .delay_ms = 10, .jitter_ms = 5},
                          .down = {.loss_pct = 5,
                                   .delay_ms = 10,
                                   .jitter_ms = 5}},
          .spec_link = {.up = {.loss_pct = 5, .delay_ms = 10},
                        .down = {.loss_pct = 5, .delay_ms = 10}},
          .cc_env = "bbr",
          .video_parity_env = "30",
          .assert_p1_seat_alive = true,
          .min_p2_frames = 20,
      },
      {
          .name = "10% random loss",
          .player_link =
              {.up = {.loss_pct = 10, .delay_ms = 10, .jitter_ms = 6},
               .down = {.loss_pct = 10, .delay_ms = 10, .jitter_ms = 6}},
          .spec_link = {.up = {.loss_pct = 10, .delay_ms = 10},
                        .down = {.loss_pct = 10, .delay_ms = 10}},
          .cc_env = "bbr",
          .video_parity_env = "40",
          .assert_p1_seat_alive = true,
          .min_p2_frames = 10,
      },
      {
          .name = "50ms burst",
          .player_link = {.up = {.burst_every_ms = 500, .burst_len_ms = 50},
                          .down = {.burst_every_ms = 500, .burst_len_ms = 50}},
          .spec_link = {.up = {.burst_every_ms = 500, .burst_len_ms = 50},
                        .down = {.burst_every_ms = 500, .burst_len_ms = 50}},
          .assert_p1_seat_alive = true,
          .assert_p1_majority_taps = true,
          .min_p2_frames = 25,
          .max_freeze_ms = 200,
      },
      {
          .name = "150ms burst",
          .player_link = {.up = {.burst_every_ms = 700, .burst_len_ms = 150},
                          .down = {.burst_every_ms = 700, .burst_len_ms = 150}},
          .spec_link = {.up = {.burst_every_ms = 700, .burst_len_ms = 150},
                        .down = {.burst_every_ms = 700, .burst_len_ms = 150}},
          .assert_p1_seat_alive = true,
          .min_p2_frames = 20,
      },
      {
          .name = "Upstream-only 5%",
          .player_link = {.up = {.loss_pct = 5, .delay_ms = 8},
                          .down = {.delay_ms = 8}},
          .spec_link = {.up = {.delay_ms = 8}, .down = {.delay_ms = 8}},
          .assert_p1_seat_alive = true,
          .assert_p1_majority_taps = true,
          .min_p2_frames = 35,
      },
      {
          .name = "Downstream-only 5%",
          .player_link = {.up = {.delay_ms = 8},
                          .down = {.loss_pct = 5, .delay_ms = 8}},
          .spec_link = {.up = {.delay_ms = 8}, .down = {.delay_ms = 8}},
          .cc_env = "bbr",
          .video_parity_env = "30",
          .assert_p1_seat_alive = true,
          .assert_p1_majority_taps = true,
          .min_p2_frames = 20,
      },
      {
          .name = "Lossy spectator 10%",
          .full_size_raw = true,
          .player_link = {.up = {0}, .down = {0}},
          .spec_link = {.up = {.loss_pct = 10, .delay_ms = 15},
                        .down = {.loss_pct = 10, .delay_ms = 15}},
          .assert_clean_p1 = true,
          .assert_p1_seat_alive = true,
          .assert_p1_majority_taps = true,
          .min_p2_frames = 35,
          .max_p95_ms = 60.0,
          .max_freeze_ms = 60,
      },
  };

  printf("%-20s %-6s %-7s %8s %8s %11s %10s %10s %9s  %-9s\n", "Scenario",
         "Codec", "Size", "In p50", "In p95", "Missed taps", "Freeze max",
         "Audio gaps", "P2 frames", "Quality");
  puts("-----------------------------------------------------------------------"
       "--------------------------------------");
  bool all_ok = true;
  for (size_t i = 0; i < sizeof(scenarios) / sizeof(*scenarios); i++) {
    if (!run_scenario(argv[1], argv[2], &scenarios[i],
                      UINT64_C(0x517cc1b727220a95) + i * UINT64_C(0x1000003))) {
      all_ok = false;
    }
  }
  if (!all_ok) {
    return EXIT_FAILURE;
  }
  puts("Network impairment regression suite passed.");
  return EXIT_SUCCESS;
}
