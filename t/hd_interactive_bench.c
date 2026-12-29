#define _GNU_SOURCE

#include "client/runtime.h"
#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "host/session.h"
#include "ipc/adapter.h"
#include "ipc/record.h"
#include "media/codecs.h"
#include "platform/platform.h"

#include <arpa/inet.h>
#include <assert.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum {
  TAP_BITS = 4,
  MAX_TAPS = 64,
};

static int cmp_double(const void *a, const void *b) {
  double da = *(const double *)a;
  double db = *(const double *)b;
  return da < db ? -1 : da > db ? 1 : 0;
}

static double percentile(double *vals, size_t n, double pct) {
  if (!n) {
    return -1.0;
  }
  qsort(vals, n, sizeof(*vals), cmp_double);
  size_t idx = (size_t)((pct / 100.0) * (double)(n - 1) + 0.5);
  if (idx >= n) {
    idx = n - 1;
  }
  return vals[idx];
}

static bool marker_lit(const vt_video *frame, unsigned bit) {
  if (!frame || frame->width < 32 || frame->height < 16 || bit >= 16) {
    return false;
  }
  uint32_t cell = frame->width / 32;
  uint32_t x = bit * cell + cell / 2;
  uint32_t y = 6;
  if (frame->format == VT_PIXFMT_YUV420P) {
    if (!frame->planes[0] || !frame->planes[1] || !frame->planes[2]) {
      return false;
    }
    uint8_t yv = frame->planes[0][(size_t)y * frame->plane_pitch[0] + x];
    uint8_t uv =
        frame->planes[1][(size_t)(y / 2) * frame->plane_pitch[1] + (x / 2)];
    uint8_t vv =
        frame->planes[2][(size_t)(y / 2) * frame->plane_pitch[2] + (x / 2)];
    return yv >= 120 && uv <= 105 && vv <= 95;
  }
  if (!frame->pixels) {
    return false;
  }
  uint16_t px = frame->pixels[(size_t)y * (frame->pitch_bytes / 2) + x];
  return (px & 0x07e0u) >= 0x0400u;
}

static void run_ipc_bench(const char *scene_helper, uint32_t width,
                          uint32_t height, const char *format,
                          uint32_t duration_ms) {
  char cfg[128];
  snprintf(cfg, sizeof(cfg),
           "width=%u\nheight=%u\nfps=60\nformat=%s\ndetail=1\n", width, height,
           format);
  vt_catalog_entry entry = {
      .id = "scene",
      .ops = &vt_uds_ops,
      .config =
          {
              .width = width,
              .height = height,
              .layout = VT_LAYOUT_DUAL_PAD,
              .helper_path = scene_helper,
              .config_text = cfg,
          },
  };
  vt_wake wake = {-1, -1};
  assert(vt_wake_open(&wake));
  vt_session *session = vt_session_create(&entry, 1);
  assert(session);
  vt_session_use_app_thread(session, wake.write_fd);
  assert(vt_session_select(session, "scene") == VT_SELECT_OK);

  vt_grant grant = {0};
  assert(vt_session_claim(session, 1, 1, &grant));

  /* warm up until first frame arrives */
  uint64_t warmup_end = vt_ipc_now() + UINT64_C(3000000000);
  bool got_first = false;
  while (vt_ipc_now() < warmup_end && !got_first) {
    struct pollfd pfd = {wake.read_fd, POLLIN, 0};
    (void)poll(&pfd, 1, 5);
    vt_wake_drain(wake.read_fd);
    uint64_t next = 0, gen = 0;
    assert(vt_session_step(session, vt_ipc_now(), &next) == 0);
    const vt_video *f = vt_session_take_video(session, &gen);
    if (f) {
      assert(f->width == width && f->height == height);
      got_first = true;
    }
    while (vt_session_take_audio(session, &gen)) {
    }
  }
  assert(got_first);

  /* measure IPC throughput and input-to-host-frame latency */
  uint64_t start_ns = vt_ipc_now();
  uint64_t end_ns = start_ns + (uint64_t)duration_ms * UINT64_C(1000000);
  uint64_t frames = 0;
  uint64_t seq = 1;
  uint64_t tap_sent_ns[TAP_BITS] = {0};
  double tap_ms[MAX_TAPS];
  size_t tap_confirmed = 0;
  size_t tap_total = 0;
  uint64_t next_tap = start_ns + UINT64_C(60000000);
  uint64_t release_at = 0;
  unsigned tap_idx = 0;

  while (vt_ipc_now() < end_ns) {
    uint64_t now = vt_ipc_now();
    if (release_at && now >= release_at) {
      vt_input rel = {
          .seat = 1,
          .endpoint = 1,
          .device = VT_DEVICE_GAMEPAD,
          .sequence = seq++,
          .state.pad_buttons = 0,
      };
      assert(vt_session_input(session, 1, &grant, &rel));
      release_at = 0;
    }
    if (now >= next_tap && now + UINT64_C(80000000) < end_ns &&
        tap_total < MAX_TAPS) {
      unsigned bit = tap_idx % TAP_BITS;
      vt_input press = {
          .seat = 1,
          .endpoint = 1,
          .device = VT_DEVICE_GAMEPAD,
          .sequence = seq++,
          .state.pad_buttons = (uint16_t)(1u << bit),
      };
      assert(vt_session_input(session, 1, &grant, &press));
      tap_sent_ns[bit] = now;
      tap_total++;
      tap_idx++;
      release_at = now + UINT64_C(35000000);
      next_tap = now + UINT64_C(90000000);
    }

    struct pollfd pfd = {wake.read_fd, POLLIN, 0};
    (void)poll(&pfd, 1, 2);
    vt_wake_drain(wake.read_fd);
    uint64_t next = 0, gen = 0;
    assert(vt_session_step(session, vt_ipc_now(), &next) == 0);
    const vt_video *f = vt_session_take_video(session, &gen);
    if (f) {
      uint64_t rx_ns = vt_ipc_now();
      frames++;
      for (unsigned bit = 0; bit < TAP_BITS; bit++) {
        if (tap_sent_ns[bit] && marker_lit(f, bit)) {
          tap_ms[tap_confirmed++] = (double)(rx_ns - tap_sent_ns[bit]) / 1e6;
          tap_sent_ns[bit] = 0;
        }
      }
    }
    while (vt_session_take_audio(session, &gen)) {
    }
  }

  /* verify live reconfigure over UDS */
  assert(vt_session_reconfigure(session, "detail=2\nscroll=0\n"));
  assert(vt_session_reconfigure(session, "detail=1\nscroll=1\nreset\n"));

  double secs = (double)(vt_ipc_now() - start_ns) / 1e9;
  double fps = (double)frames / secs;
  double p50 = percentile(tap_ms, tap_confirmed, 50.0);
  double p95 = percentile(tap_ms, tap_confirmed, 95.0);
  vt_app_thread_stats st = vt_session_app_stats(session);
  double step_ms = st.steps ? (double)st.step_ns / (double)st.steps / 1e6 : 0.0;

  printf("IPC+SHM  %4ux%-4u %-7s  %5.1f fps  step=%4.2fms  tap_p50=%4.1fms  "
         "tap_p95=%4.1fms  taps=%zu/%zu  replaced=%" PRIu64 "\n",
         width, height, format, fps, step_ms, p50, p95, tap_confirmed,
         tap_total, st.video_replaced);
  fflush(stdout);

  assert(frames >= 30);
  assert(tap_total >= 4 && tap_confirmed == tap_total);

  vt_session_destroy(session);
  vt_wake_close(&wake);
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

typedef struct {
  vt_client_runtime *rt;
  bool measuring;
  uint64_t frames;
  uint64_t h264_frames;
  uint64_t wire_bytes;
  size_t max_frame_bytes;
  double decode_ms_sum;
  uint64_t last_present_ns;
  uint32_t max_freeze_ms;
  uint64_t audio_blocks;
  uint64_t audio_gaps;
  uint64_t tap_pressed_ns[TAP_BITS];
  double tap_ms[MAX_TAPS];
  size_t tap_confirmed;
  size_t tap_total;
} e2e_client;

static bool e2e_video_cb(void *opaque, const vt_video *frame,
                         const vt_client_video_timing *timing) {
  e2e_client *c = opaque;
  uint64_t now = vt_ipc_now();
  if (c->measuring) {
    if (c->last_present_ns && now > c->last_present_ns) {
      uint64_t gap = (now - c->last_present_ns) / UINT64_C(1000000);
      if (gap > c->max_freeze_ms) {
        c->max_freeze_ms = gap > UINT32_MAX ? UINT32_MAX : (uint32_t)gap;
      }
    }
    c->last_present_ns = now;
    c->frames++;
    if (timing->codec_mode == VT_VIDEO_H264) {
      c->h264_frames++;
    }
    c->wire_bytes += timing->payload_bytes;
    if (timing->payload_bytes > c->max_frame_bytes) {
      c->max_frame_bytes = timing->payload_bytes;
    }
    if (timing->decode_end_ns >= timing->decode_start_ns) {
      c->decode_ms_sum +=
          (double)(timing->decode_end_ns - timing->decode_start_ns) / 1e6;
    }
  }
  for (unsigned bit = 0; bit < TAP_BITS; bit++) {
    if (c->tap_pressed_ns[bit] && marker_lit(frame, bit)) {
      if (c->tap_confirmed < MAX_TAPS) {
        c->tap_ms[c->tap_confirmed++] =
            (double)(now - c->tap_pressed_ns[bit]) / 1e6;
      }
      c->tap_pressed_ns[bit] = 0;
    }
  }
  return true;
}

static bool e2e_audio_cb(void *opaque, const vt_audio *block,
                         uint32_t sample_rate, bool opus, bool protected_audio,
                         bool concealed, uint64_t missing_samples,
                         size_t wire_bytes) {
  (void)block;
  (void)sample_rate;
  (void)protected_audio;
  (void)wire_bytes;
  e2e_client *c = opaque;
  if (c->measuring && !concealed && opus) {
    c->audio_blocks++;
    if (missing_samples > 0) {
      c->audio_gaps++;
    }
  }
  return true;
}

static bool e2e_disc_cb(void *opaque, const char *friendly,
                        const char *detail) {
  (void)opaque;
  fprintf(stderr, "e2e client disconnected: %s (%s)\n", friendly,
          detail ? detail : "");
  return false;
}

static void run_e2e_bench(const char *scene_helper, const char *cert,
                          const char *key, uint32_t width, uint32_t height,
                          const char *format, uint32_t duration_ms) {
  assert(setenv("VULTITAP_CODECS", "1", 1) == 0);
  char cfg[128];
  snprintf(cfg, sizeof(cfg),
           "width=%u\nheight=%u\nfps=60\nformat=%s\ndetail=1\n", width, height,
           format);
  vt_catalog_entry entry = {
      .id = "scene",
      .ops = &vt_uds_ops,
      .config =
          {
              .width = width,
              .height = height,
              .layout = VT_LAYOUT_DUAL_PAD,
              .helper_path = scene_helper,
              .config_text = cfg,
          },
  };
  vt_wake wake = {-1, -1};
  assert(vt_wake_open(&wake));
  vt_session *session = vt_session_create(&entry, 1);
  assert(session);
  vt_session_use_app_thread(session, wake.write_fd);
  assert(vt_session_select(session, "scene") == VT_SELECT_OK);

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

  char token[VT_INVITE_TEXT_SIZE];
  vt_invite inv;
  assert(vt_invites_create(&invites, "scene", true, 1, "",
                           UINT64_C(600000000000), vt_ipc_now(), token, NULL));
  assert(vt_invite_decode(token, &inv));

  e2e_client client = {0};
  vt_client_config ccfg = {
      .observe = false,
      .follow = true,
      .mute = false,
      .prefer_yuv420p = true,
      .callbacks =
          {
              .opaque = &client,
              .on_video_frame = e2e_video_cb,
              .on_audio_block = e2e_audio_cb,
              .on_disconnected = e2e_disc_cb,
          },
  };
  snprintf(ccfg.nickname, sizeof(ccfg.nickname), "BenchPlayer");
  snprintf(ccfg.bind_address, sizeof(ccfg.bind_address), "127.0.0.1");
  client.rt = vt_client_create(&ccfg);
  assert(client.rt);
  vt_client_set_focused(client.rt, true);
  char err[160] = {0};
  assert(vt_client_connect_invite(client.rt, &inv, err, sizeof(err)));

  /* warm up until seat 1 is active and 5 frames have decoded */
  uint64_t warmup_end = vt_ipc_now() + UINT64_C(8000000000);
  while (vt_ipc_now() < warmup_end) {
    uint64_t now = vt_ipc_now(), next = 0;
    vt_wake_drain(wake.read_fd);
    vt_net_host_expire_inputs(host, now);
    assert(vt_session_step(session, now, &next) == 0);
    assert(qlinq_service(hctx, 1) >= QLINQ_STATUS_OK);
    qlinq_event_t ev;
    while (qlinq_next_event(hctx, &ev)) {
      vt_net_host_event(host, &ev);
      qlinq_event_release(&ev);
    }
    assert(vt_net_host_publish(host) == 0);
    assert(vt_client_step(client.rt, 1));
    if (client.rt->grant.seat == 1 && client.rt->frames >= 5) {
      break;
    }
  }
  assert(client.rt->grant.seat == 1 && client.rt->frames >= 5);

  uint64_t start_ns = vt_ipc_now();
  uint64_t end_ns = start_ns + (uint64_t)duration_ms * UINT64_C(1000000);
  client.measuring = true;
  client.last_present_ns = start_ns;

  uint64_t next_tap = start_ns + UINT64_C(120000000);
  uint64_t release_at = 0;
  unsigned tap_idx = 0;

  while (vt_ipc_now() < end_ns) {
    uint64_t now = vt_ipc_now();
    if (release_at && now >= release_at) {
      vt_client_set_pad_held(client.rt, 0);
      release_at = 0;
    }
    if (now >= next_tap && now + UINT64_C(200000000) < end_ns &&
        client.tap_total < MAX_TAPS) {
      unsigned bit = tap_idx % TAP_BITS;
      uint16_t mask = (uint16_t)(1u << bit);
      vt_client_latch_pad_bits(client.rt, mask);
      vt_client_set_pad_held(client.rt, mask);
      client.tap_pressed_ns[bit] = now;
      client.tap_total++;
      tap_idx++;
      release_at = now + UINT64_C(60000000);
      next_tap = now + UINT64_C(180000000);
    }
    uint64_t next = 0;
    vt_wake_drain(wake.read_fd);
    vt_net_host_expire_inputs(host, now);
    assert(vt_session_step(session, now, &next) == 0);
    assert(qlinq_service(hctx, 1) >= QLINQ_STATUS_OK);
    qlinq_event_t ev;
    while (qlinq_next_event(hctx, &ev)) {
      vt_net_host_event(host, &ev);
      qlinq_event_release(&ev);
    }
    assert(vt_net_host_publish(host) == 0);
    assert(vt_client_step(client.rt, 1));
  }
  vt_client_set_pad_held(client.rt, 0);
  client.measuring = false;

  double secs = (double)(vt_ipc_now() - start_ns) / 1e9;
  double fps = (double)client.frames / secs;
  double mbps = ((double)client.wire_bytes * 8.0) / (secs * 1e6);
  double avg_kb =
      client.frames ? (double)client.wire_bytes / (double)client.frames / 1024.0
                    : 0.0;
  double max_kb = (double)client.max_frame_bytes / 1024.0;
  double dec_ms =
      client.frames ? client.decode_ms_sum / (double)client.frames : 0.0;
  double p50 = percentile(client.tap_ms, client.tap_confirmed, 50.0);
  double p95 = percentile(client.tap_ms, client.tap_confirmed, 95.0);

  printf("E2E+H264 %4ux%-4u %-7s  %5.1f fps  %.2f Mbps  avg=%5.1fKB  "
         "max=%5.1fKB  dec=%4.1fms  tap_p50=%5.1fms  tap_p95=%5.1fms  "
         "taps=%zu/%zu  freeze=%" PRIu32 "ms  opus=%" PRIu64 " (gaps=%" PRIu64
         ")\n",
         width, height, format, fps, mbps, avg_kb, max_kb, dec_ms, p50, p95,
         client.tap_confirmed, client.tap_total, client.max_freeze_ms,
         client.audio_blocks, client.audio_gaps);
  fflush(stdout);

  assert(client.frames >= 10);
  assert(client.h264_frames == client.frames);
  assert(client.max_frame_bytes < VT_NET_VIDEO_PAYLOAD_MAX + VT_IPC_HEADER);
  assert(client.audio_blocks > 0);
  assert(client.tap_total >= 3 && client.tap_confirmed >= client.tap_total / 2);

  vt_client_destroy(client.rt);
  vt_net_host_close(host);
  qlinq_context_destroy(hctx);
  vt_invites_clear(&invites);
  vt_session_destroy(session);
  vt_wake_close(&wake);
  unsetenv("VULTITAP_CODECS");
}

int main(int argc, char **argv) {
  if (argc < 2 || argc == 3 || argc > 4) {
    fprintf(stderr, "usage: %s <vultitap-scene> [<cert> <key>]\n", argv[0]);
    return EXIT_FAILURE;
  }
  const char *scene_helper = argv[1];
  const char *cert = argc == 4 ? argv[2] : NULL;
  const char *key = argc == 4 ? argv[3] : NULL;

  puts("--- Stage 4/5: High-Resolution Interactive Benchmark ---");
  run_ipc_bench(scene_helper, 1280, 720, "yuv420p", 1000);
  run_ipc_bench(scene_helper, 1920, 1080, "yuv420p", 1000);
  run_ipc_bench(scene_helper, 1920, 1080, "rgb565", 1000);
  run_ipc_bench(scene_helper, 2560, 1440, "yuv420p", 1000);
  run_ipc_bench(scene_helper, 3840, 2160, "yuv420p", 1000);

  if (cert && key && vt_predictive_available(VT_VIDEO_H264)) {
    run_e2e_bench(scene_helper, cert, key, 1280, 720, "yuv420p", 1800);
    run_e2e_bench(scene_helper, cert, key, 1280, 720, "rgb565", 1800);
    run_e2e_bench(scene_helper, cert, key, 1920, 1080, "yuv420p", 1800);
  } else {
    puts(
        "(H.264 codecs or cert/key not provided; skipped E2E codec benchmark)");
  }
  return EXIT_SUCCESS;
}
