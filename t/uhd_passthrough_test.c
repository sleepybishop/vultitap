#define _GNU_SOURCE

#include "client/runtime.h"
#include "client/video_assembly.h"
#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
#include "host/session.h"
#include "ipc/record.h"
#include "media/codecs.h"
#include "platform/platform.h"

#include <arpa/inet.h>
#include <assert.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
  uint32_t width;
  uint32_t height;
  uint32_t resize_width;
  uint32_t resize_height;
  bool with_pointer;
  vt_video_format format;
  unsigned idr_slices;
  size_t idr_slice_bytes;
  atomic_uint keyframe_requests;
  atomic_uint bitrate_updates;
  atomic_bool got_abs_pointer;
  atomic_bool got_wheel;
} mock_encoded_opts;

struct vt_app {
  vt_manifest manifest;
  vt_outputs outputs;
  mock_encoded_opts *opts;
  uint32_t cur_width;
  uint32_t cur_height;
  uint64_t last_echo_seq;
  uint64_t frame_index;
  uint64_t next_wake_ns;
  bool started;
  bool force_idr;
  uint8_t *slice_buf;
};

static uint8_t pattern_byte(uint64_t frame_index, size_t offset) {
  return (uint8_t)(((frame_index * 31u) + offset * 7u + (offset >> 8)) & 0xffu);
}

static int mock_open(const vt_config *cfg, const vt_outputs *out,
                     vt_app **res) {
  mock_encoded_opts *opts = cfg->options;
  assert(opts != NULL);
  vt_app *app = calloc(1, sizeof(*app));
  assert(app != NULL);
  app->opts = opts;
  app->outputs = *out;
  app->slice_buf = malloc(opts->idr_slice_bytes);
  assert(app->slice_buf != NULL);
  app->manifest = (vt_manifest){
      .width = opts->width,
      .height = opts->height,
      .ticks_per_second = 60,
      .audio_rate = 48000,
      .endpoint_count = opts->with_pointer ? 1 : 0,
      .native_video_fps = 60,
      .reconfigure = true,
      .encoded_video = true,
      .encoded_format = (uint8_t)opts->format,
  };
  if (opts->with_pointer) {
    app->manifest.endpoints[0] = (vt_endpoint){1, 1, VT_DEVICE_POINTER};
  }
  app->cur_width = opts->width;
  app->cur_height = opts->height;
  snprintf(app->manifest.profile, sizeof(app->manifest.profile), "av-v1");
  app->force_idr = true;
  *res = app;
  return 0;
}

static int mock_describe(vt_app *app, vt_manifest *m) {
  *m = app->manifest;
  return 0;
}

static bool mock_input(vt_app *app, const vt_input *in) {
  if (!app->opts->with_pointer || !in || in->device != VT_DEVICE_POINTER) {
    return false;
  }
  app->last_echo_seq = in->sequence;
  if (in->state.pointer.absolute && in->state.pointer.x == 32768 &&
      in->state.pointer.y == 49152 && in->state.pointer.buttons == 1) {
    atomic_store(&app->opts->got_abs_pointer, true);
  }
  if (in->state.pointer.wheel_x == -120 && in->state.pointer.wheel_y == 240) {
    atomic_store(&app->opts->got_wheel, true);
  }
  if (app->opts->resize_width && app->opts->resize_height &&
      atomic_load(&app->opts->got_abs_pointer) &&
      atomic_load(&app->opts->got_wheel) &&
      (app->cur_width != app->opts->resize_width ||
       app->cur_height != app->opts->resize_height)) {
    app->cur_width = app->opts->resize_width;
    app->cur_height = app->opts->resize_height;
    app->force_idr = true;
  }
  return true;
}

static int mock_reset(vt_app *app, uint32_t seat) {
  (void)app;
  (void)seat;
  return 0;
}

static bool mock_reconfigure(vt_app *app, const char *text) {
  if (!text) {
    return false;
  }
  if (strstr(text, "keyframe=1")) {
    atomic_fetch_add(&app->opts->keyframe_requests, 1u);
    app->force_idr = true;
    return true;
  }
  if (strstr(text, "bitrate_kbps=")) {
    atomic_fetch_add(&app->opts->bitrate_updates, 1u);
    return true;
  }
  return false;
}

static int mock_step(vt_app *app, uint64_t now_ns, uint64_t *next_wake_ns) {
  if (!app->started) {
    app->started = true;
    app->next_wake_ns = now_ns;
  }
  if (now_ns >= app->next_wake_ns) {
    uint64_t idx = app->frame_index++;
    bool key = app->force_idr || (idx % 60 == 0);
    app->force_idr = false;
    if (key) {
      size_t offset = 0;
      for (unsigned s = 0; s < app->opts->idr_slices; s++) {
        size_t len = app->opts->idr_slice_bytes;
        for (size_t i = 0; i < len; i++) {
          app->slice_buf[i] = pattern_byte(idx, offset + i);
        }
        /* Annex B start code at slice start */
        app->slice_buf[0] = 0x00;
        app->slice_buf[1] = 0x00;
        app->slice_buf[2] = 0x00;
        app->slice_buf[3] = 0x01;
        app->slice_buf[4] = app->opts->format == VT_PIXFMT_HEVC ? 0x26 : 0x65;
        vt_video f = {
            .width = app->cur_width,
            .height = app->cur_height,
            .index = idx,
            .pts_ns = now_ns,
            .echo_count = app->manifest.endpoint_count,
            .echoes = {{1, app->last_echo_seq}},
            .format = app->opts->format,
            .encoded = app->slice_buf,
            .encoded_size = len,
            .keyframe = true,
            .slice_more = (s + 1 < app->opts->idr_slices),
        };
        app->outputs.video(app->outputs.context, app->outputs.generation, &f);
        offset += len;
      }
    } else {
      size_t len = 16384;
      for (size_t i = 0; i < len; i++) {
        app->slice_buf[i] = pattern_byte(idx, i);
      }
      app->slice_buf[0] = 0x00;
      app->slice_buf[1] = 0x00;
      app->slice_buf[2] = 0x00;
      app->slice_buf[3] = 0x01;
      app->slice_buf[4] = app->opts->format == VT_PIXFMT_HEVC ? 0x02 : 0x41;
      vt_video f = {
          .width = app->cur_width,
          .height = app->cur_height,
          .index = idx,
          .pts_ns = now_ns,
          .echo_count = app->manifest.endpoint_count,
          .echoes = {{1, app->last_echo_seq}},
          .format = app->opts->format,
          .encoded = app->slice_buf,
          .encoded_size = len,
          .keyframe = false,
          .slice_more = false,
      };
      app->outputs.video(app->outputs.context, app->outputs.generation, &f);
    }
    int16_t samples[480 * 2] = {0};
    vt_audio audio = {.samples = samples,
                      .frame_count = 480,
                      .first_sample = idx * 480,
                      .pts_ns = now_ns};
    app->outputs.audio(app->outputs.context, app->outputs.generation, &audio);
    app->next_wake_ns = now_ns + UINT64_C(30000000);
  }
  *next_wake_ns = app->next_wake_ns;
  return 0;
}

static void mock_close(vt_app *app) {
  if (!app) {
    return;
  }
  free(app->slice_buf);
  free(app);
}

static const vt_app_ops_v1 mock_ops = {
    .version = VT_APP_VERSION,
    .open = mock_open,
    .describe = mock_describe,
    .input = mock_input,
    .reset_seat = mock_reset,
    .step = mock_step,
    .close = mock_close,
    .reconfigure = mock_reconfigure,
};

typedef struct {
  vt_video_format expected_format;
  uint32_t expected_w;
  uint32_t expected_h;
  uint32_t resized_w;
  uint32_t resized_h;
  unsigned expected_idr_slices;
  size_t expected_slice_bytes;
  uint64_t frames;
  uint64_t keyframes;
  uint64_t pframes;
  uint64_t resized_frames, audio_blocks;
  size_t max_au_bytes;
} rx_state;

static bool on_encoded_cb(void *opaque, const vt_video *frame,
                          const vt_client_video_timing *timing) {
  rx_state *rx = opaque;
  assert(frame->format == rx->expected_format);
  bool initial_dims =
      frame->width == rx->expected_w && frame->height == rx->expected_h;
  bool resized_dims = rx->resized_w && rx->resized_h &&
                      frame->width == rx->resized_w &&
                      frame->height == rx->resized_h;
  assert(initial_dims || resized_dims);
  if (resized_dims) {
    rx->resized_frames++;
  }
  assert(frame->encoded != NULL && frame->encoded_size > 0);
  assert(!frame->slice_more);
  assert(timing->payload_bytes == frame->encoded_size);

  if (frame->encoded_size > rx->max_au_bytes) {
    rx->max_au_bytes = frame->encoded_size;
  }
  if (frame->keyframe) {
    size_t expected_total =
        (size_t)rx->expected_idr_slices * rx->expected_slice_bytes;
    assert(frame->encoded_size == expected_total);
    /* verify byte-for-byte reassembly of every slice */
    for (unsigned s = 0; s < rx->expected_idr_slices; s++) {
      size_t off = (size_t)s * rx->expected_slice_bytes;
      assert(frame->encoded[off] == 0x00 && frame->encoded[off + 1] == 0x00 &&
             frame->encoded[off + 2] == 0x00 &&
             frame->encoded[off + 3] == 0x01);
      assert(frame->encoded[off + 4] ==
             (rx->expected_format == VT_PIXFMT_HEVC ? 0x26 : 0x65));
      for (size_t i = 5; i < rx->expected_slice_bytes; i += 257) {
        assert(frame->encoded[off + i] == pattern_byte(frame->index, off + i));
      }
    }
    rx->keyframes++;
  } else {
    assert(frame->encoded_size == 16384);
    assert(frame->encoded[0] == 0x00 && frame->encoded[3] == 0x01);
    rx->pframes++;
  }
  rx->frames++;
  return true;
}

static bool on_audio_cb(void *opaque, const vt_audio *audio, uint32_t rate,
                        bool opus, bool protected_audio, bool concealed,
                        uint64_t missing, size_t wire_bytes) {
  (void)protected_audio;
  (void)concealed;
  (void)missing;
  (void)wire_bytes;
  assert(rate == 48000 && audio->frame_count && audio->samples);
  if (!vt_opus_available()) {
    assert(!opus);
  }
  ((rx_state *)opaque)->audio_blocks++;
  return true;
}

static bool on_disc_cb(void *opaque, const char *friendly, const char *detail) {
  (void)opaque;
  fprintf(stderr, "uhd client disconnected: %s (%s)\n", friendly,
          detail ? detail : "");
  return false;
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

static void run_case(const char *cert, const char *key, const char *label,
                     uint32_t width, uint32_t height, vt_video_format format,
                     unsigned slices, size_t slice_bytes) {
  assert(setenv("VULTITAP_CODECS", "0", 1) == 0);
  mock_encoded_opts opts = {
      .width = width,
      .height = height,
      .format = format,
      .idr_slices = slices,
      .idr_slice_bytes = slice_bytes,
  };
  atomic_init(&opts.keyframe_requests, 0);
  atomic_init(&opts.bitrate_updates, 0);

  vt_catalog_entry entry = {
      .id = "uhd-app",
      .ops = &mock_ops,
      .config =
          {
              .width = width,
              .height = height,
              .options = &opts,
          },
  };
  vt_wake wake = {-1, -1};
  assert(vt_wake_open(&wake));
  vt_session *session = vt_session_create(&entry, 1);
  assert(session);
  vt_session_use_app_thread(session, wake.write_fd);
  assert(vt_session_select(session, "uhd-app") == VT_SELECT_OK);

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
  assert(vt_invites_create(&invites, "uhd-app", false, 0, "",
                           UINT64_C(600000000000), vt_ipc_now(), token, NULL));
  assert(vt_invite_decode(token, &inv));

  rx_state rx = {
      .expected_format = format,
      .expected_w = width,
      .expected_h = height,
      .expected_idr_slices = slices,
      .expected_slice_bytes = slice_bytes,
  };
  vt_client_config ccfg = {
      .observe = true,
      .follow = true,
      .mute = true,
      .raw_encoded_video = true,
      .callbacks =
          {
              .opaque = &rx,
              .on_encoded_video = on_encoded_cb,
              .on_audio_block = on_audio_cb,
              .on_disconnected = on_disc_cb,
          },
  };
  snprintf(ccfg.nickname, sizeof(ccfg.nickname), "UHDViewer");
  snprintf(ccfg.bind_address, sizeof(ccfg.bind_address), "127.0.0.1");
  vt_client_runtime *rt = vt_client_create(&ccfg);
  assert(rt);
  char err[160] = {0};
  assert(vt_client_connect_invite(rt, &inv, err, sizeof(err)));

  uint64_t deadline = vt_ipc_now() + UINT64_C(6000000000);
  bool sent_explicit_key_req = false;
  uint64_t req_seq = 100;
  uint64_t explicit_req_at = 0;

  while (vt_ipc_now() < deadline) {
    uint64_t now = vt_ipc_now(), next = 0;
    vt_wake_drain(wake.read_fd);
    assert(vt_session_step(session, now, &next) == 0);
    assert(qlinq_service(hctx, 1) >= QLINQ_STATUS_OK);
    qlinq_event_t ev;
    while (qlinq_next_event(hctx, &ev)) {
      vt_net_host_event(host, &ev);
      qlinq_event_release(&ev);
    }
    assert(vt_net_host_publish(host) == 0);
    assert(vt_client_step(rt, 1));

    if (!sent_explicit_key_req && rx.keyframes >= 1 && rx.pframes >= 3 &&
        rt->requests && rt->state.generation) {
      if (!explicit_req_at) {
        explicit_req_at = now + UINT64_C(80000000);
      } else if (now >= explicit_req_at) {
        vt_stream_send_view v =
            vt_outputs_net_send_view(vt_net_host_outputs(host));
        assert(v.catalog && v.catalog->count >= 1);
        assert(vt_net_request_keyframe(
                   rt->requests, ++req_seq, rt->state.generation,
                   v.catalog->tracks[0].binding) == QLINQ_SEND_SENT);
        sent_explicit_key_req = true;
      }
    }
    if (sent_explicit_key_req && rx.keyframes >= 2 && rx.pframes >= 5 &&
        atomic_load(&opts.keyframe_requests) >= 2) {
      break;
    }
  }

  unsigned kf_reqs = atomic_load(&opts.keyframe_requests);
  printf("%-18s %4ux%-4u %-4s  stream=%-10s  max_au=%zuKB (%u slices)  "
         "keyframes=%" PRIu64 "  pframes=%" PRIu64 "  app_kf_reqs=%u\n",
         label, width, height, format == VT_PIXFMT_HEVC ? "HEVC" : "H264",
         vt_client_video_stream_name(rt), rx.max_au_bytes / 1024u, slices,
         rx.keyframes, rx.pframes, kf_reqs);
  fflush(stdout);

  assert(rx.keyframes >= 2);
  assert(rx.pframes >= 5);
  assert(rx.max_au_bytes == (size_t)slices * slice_bytes);
  assert(kf_reqs >= 2);
  assert(strcmp(vt_client_codec_label(rt),
                format == VT_PIXFMT_HEVC ? "HEVC" : "H.264") == 0);

  /* each keyframe is delivered in several records on one encoded track */
  vt_stream_send_view tx = vt_outputs_net_send_view(vt_net_host_outputs(host));
  assert(tx.catalog);
  size_t video_track = tx.catalog->count;
  for (size_t i = 0; i < tx.catalog->count; ++i) {
    if (!strcmp(tx.catalog->tracks[i].name, vt_client_video_stream_name(rt))) {
      video_track = i;
      break;
    }
  }
  assert(video_track < tx.catalog->count);
  assert(tx.tracks[video_track].sent + tx.tracks[video_track].partial >=
         rx.keyframes * slices + rx.pframes);
  assert(!tx.tracks[video_track].failed);

  vt_client_destroy(rt);
  vt_net_host_close(host);
  qlinq_context_destroy(hctx);
  vt_invites_clear(&invites);
  vt_session_destroy(session);
  vt_wake_close(&wake);
  unsetenv("VULTITAP_CODECS");
}

static void run_resize_and_pointer_case(const char *cert, const char *key) {
  assert(setenv("VULTITAP_CODECS", "0", 1) == 0);
  mock_encoded_opts opts = {
      .width = 1280,
      .height = 720,
      .resize_width = 2560,
      .resize_height = 1440,
      .with_pointer = true,
      .format = VT_PIXFMT_H264,
      .idr_slices = 1,
      .idr_slice_bytes = 64u * 1024u,
  };
  atomic_init(&opts.keyframe_requests, 0);
  atomic_init(&opts.bitrate_updates, 0);
  atomic_init(&opts.got_abs_pointer, false);
  atomic_init(&opts.got_wheel, false);

  vt_catalog_entry entry = {
      .id = "dyn-app",
      .ops = &mock_ops,
      .config = {.width = 1280, .height = 720, .options = &opts},
  };
  vt_wake wake = {-1, -1};
  assert(vt_wake_open(&wake));
  vt_session *session = vt_session_create(&entry, 1);
  assert(session);
  vt_session_use_app_thread(session, wake.write_fd);
  assert(vt_session_select(session, "dyn-app") == VT_SELECT_OK);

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
  assert(vt_invites_create(&invites, "dyn-app", true, 1, "",
                           UINT64_C(600000000000), vt_ipc_now(), token, NULL));
  assert(vt_invite_decode(token, &inv));

  rx_state rx = {
      .expected_format = VT_PIXFMT_H264,
      .expected_w = 1280,
      .expected_h = 720,
      .resized_w = 2560,
      .resized_h = 1440,
      .expected_idr_slices = 1,
      .expected_slice_bytes = 64u * 1024u,
  };
  vt_client_config ccfg = {
      .allow_play = true,
      .observe = false,
      .follow = true,
      .mute = false,
      .seat = 1,
      .raw_encoded_video = true,
      .callbacks =
          {
              .opaque = &rx,
              .on_encoded_video = on_encoded_cb,
              .on_audio_block = on_audio_cb,
              .on_disconnected = on_disc_cb,
          },
  };
  snprintf(ccfg.nickname, sizeof(ccfg.nickname), "DynPointer");
  snprintf(ccfg.bind_address, sizeof(ccfg.bind_address), "127.0.0.1");
  vt_client_runtime *rt = vt_client_create(&ccfg);
  assert(rt);
  vt_client_set_focused(rt, true);
  char err[160] = {0};
  assert(vt_client_connect_invite(rt, &inv, err, sizeof(err)));

  uint64_t deadline = vt_ipc_now() + UINT64_C(6000000000);
  bool sent_pointer = false;
  while (vt_ipc_now() < deadline) {
    uint64_t now = vt_ipc_now(), next = 0;
    vt_wake_drain(wake.read_fd);
    assert(vt_session_step(session, now, &next) == 0);
    assert(qlinq_service(hctx, 1) >= QLINQ_STATUS_OK);
    qlinq_event_t ev;
    while (qlinq_next_event(hctx, &ev)) {
      vt_net_host_event(host, &ev);
      qlinq_event_release(&ev);
    }
    assert(vt_net_host_publish(host) == 0);
    assert(vt_client_step(rt, 1));
    if (!sent_pointer && rt->grant.lease && rx.frames >= 1) {
      vt_client_queue_pointer_abs(rt, 32768, 49152, 1);
      vt_client_queue_pointer_wheel(rt, -120, 240, 1);
      sent_pointer = true;
    }
    if (sent_pointer && atomic_load(&opts.got_abs_pointer) &&
        atomic_load(&opts.got_wheel) && rx.resized_frames >= 2 &&
        rx.audio_blocks >= 2) {
      break;
    }
  }
  printf("%-18s 1280x720->2560x1440 H264  abs_ptr=%d  wheel=%d  "
         "resized_frames=%" PRIu64 "\n",
         "Dynamic Resize+Ptr", atomic_load(&opts.got_abs_pointer) ? 1 : 0,
         atomic_load(&opts.got_wheel) ? 1 : 0, rx.resized_frames);
  fflush(stdout);
  assert(atomic_load(&opts.got_abs_pointer));
  assert(atomic_load(&opts.got_wheel));
  assert(rx.resized_frames >= 2);
  assert(rx.audio_blocks >= 2);
  printf("Portable passthrough audio blocks: %" PRIu64 "\n", rx.audio_blocks);

  vt_client_destroy(rt);
  vt_net_host_close(host);
  qlinq_context_destroy(hctx);
  vt_invites_clear(&invites);
  vt_session_destroy(session);
  vt_wake_close(&wake);
  unsetenv("VULTITAP_CODECS");
}

static void test_slice_modes(void) {
  const struct {
    unsigned slices;
    size_t bytes;
  } cases[] = {{3, 16384}, {17, 16384}, {5, 900 * 1024}};
  for (size_t sc = 0; sc < sizeof(cases) / sizeof(*cases); sc++) {
    for (vt_video_format format = VT_PIXFMT_H264; format <= VT_PIXFMT_HEVC;
         format++) {
      for (int thread = 0; thread <= 1; thread++) {
        mock_encoded_opts opts = {.width = 1280,
                                  .height = 720,
                                  .format = format,
                                  .idr_slices = cases[sc].slices,
                                  .idr_slice_bytes = cases[sc].bytes};
        vt_catalog_entry entry = {
            .id = "uhd-app",
            .ops = &mock_ops,
            .config = {.width = 1280, .height = 720, .options = &opts}};
        vt_session *s = vt_session_create(&entry, 1);
        assert(s);
        vt_wake wake = {-1, -1};
        if (thread) {
          assert(vt_wake_open(&wake));
          vt_session_use_app_thread(s, wake.write_fd);
        }
        assert(vt_session_select(s, "uhd-app") == VT_SELECT_OK);
        uint64_t next = 0, gen = 0;
        assert(vt_session_step(s, vt_ipc_now(), &next) == 0);
        if (thread) {
          for (unsigned i = 0; i < 500 && !vt_session_app_stats(s).steps; i++)
            usleep(200);
        }
        for (unsigned i = 0; i < opts.idr_slices; i++) {
          const vt_video *v = vt_session_take_video(s, &gen);
          assert(v && v->keyframe && v->index == 0 && v->format == opts.format);
          assert(v->slice_more == (i + 1 < opts.idr_slices));
          assert(v->encoded_size == opts.idr_slice_bytes);
          assert(v->encoded[5] ==
                 pattern_byte(0, i * opts.idr_slice_bytes + 5));
        }
        vt_session_destroy(s);
        if (thread)
          vt_wake_close(&wake);
      }
    }
  }

  /* encoded queue overflow must latch a keyframe request once and trim on drain
   */
  for (int thread = 0; thread <= 1; thread++) {
    /* 1) burst 64 slices -> grows ring past 16, then drain to trim */
    mock_encoded_opts burst = {.width = 1280,
                               .height = 720,
                               .format = VT_PIXFMT_H264,
                               .idr_slices = 64,
                               .idr_slice_bytes = 16384};
    vt_catalog_entry entry = {
        .id = "uhd-burst",
        .ops = &mock_ops,
        .config = {.width = 1280, .height = 720, .options = &burst}};
    vt_session *s = vt_session_create(&entry, 1);
    assert(s);
    vt_wake wake = {-1, -1};
    if (thread) {
      assert(vt_wake_open(&wake));
      vt_session_use_app_thread(s, wake.write_fd);
    }
    assert(vt_session_select(s, "uhd-burst") == VT_SELECT_OK);
    uint64_t next = 0, gen = 0;
    assert(vt_session_step(s, vt_ipc_now(), &next) == 0);
    if (thread) {
      for (unsigned i = 0; i < 500 && !vt_session_app_stats(s).steps; i++)
        usleep(200);
    }
    for (unsigned i = 0; i < 64; i++) {
      assert(vt_session_take_video(s, &gen) != NULL);
    }
    assert(vt_session_take_video(s, &gen) == NULL);
    assert(!vt_session_take_encoded_overflow(s));
    vt_session_destroy(s);
    if (thread)
      vt_wake_close(&wake);

    /* 2) oversized multi-slice frame overflows 16 MiB cap -> latches once */
    mock_encoded_opts ovf = {.width = 1280,
                             .height = 720,
                             .format = VT_PIXFMT_H264,
                             .idr_slices = 17,
                             .idr_slice_bytes = 1000000};
    vt_catalog_entry ovf_entry = {
        .id = "uhd-ovf",
        .ops = &mock_ops,
        .config = {.width = 1280, .height = 720, .options = &ovf}};
    s = vt_session_create(&ovf_entry, 1);
    assert(s);
    wake = (vt_wake){-1, -1};
    if (thread) {
      assert(vt_wake_open(&wake));
      vt_session_use_app_thread(s, wake.write_fd);
    }
    assert(vt_session_select(s, "uhd-ovf") == VT_SELECT_OK);
    assert(vt_session_step(s, vt_ipc_now(), &next) == 0);
    if (thread) {
      for (unsigned i = 0; i < 500 && !vt_session_app_stats(s).steps; i++)
        usleep(200);
    }
    assert(vt_session_take_encoded_overflow(s));
    assert(!vt_session_take_encoded_overflow(s));
    assert(vt_session_take_video(s, &gen) == NULL);
    vt_session_destroy(s);
    if (thread)
      vt_wake_close(&wake);
  }

  /* late keyframe repair before a newer dropped delta must reject next delta */
  vt_video_assembly a = {0};
  const uint8_t pkt[4] = {0, 0, 1, 0x65};
  const uint8_t *out_p = pkt;
  size_t out_s = sizeof(pkt);
  bool out_k = false;
  uint64_t out_arr = 0;
  /* seq 1: initial keyframe */
  assert(vt_video_assemble_framed(&a, VT_VIDEO_BOUNDARY_FIRST, 1, 1,
                                  VT_VIDEO_H264, false, false, true, 100,
                                  &out_p, &out_s, &out_k, &out_arr));
  /* seq 3: delta after gap (seq 2 missing) -> dropped, need_key armed */
  out_p = pkt;
  out_s = sizeof(pkt);
  assert(!vt_video_assemble_framed(&a, VT_VIDEO_BOUNDARY_FIRST, 3, 3,
                                   VT_VIDEO_H264, true, false, false, 300,
                                   &out_p, &out_s, &out_k, &out_arr));
  assert(a.need_key);
  /* seq 2: late keyframe repair -> accepted, advances sequence to 2 */
  out_p = pkt;
  out_s = sizeof(pkt);
  assert(vt_video_assemble_framed(&a, VT_VIDEO_BOUNDARY_FIRST, 2, 2,
                                  VT_VIDEO_H264, false, false, true, 200,
                                  &out_p, &out_s, &out_k, &out_arr));
  /* seq 4: dependent delta after dropped seq 3 -> seq jump must reject it */
  out_p = pkt;
  out_s = sizeof(pkt);
  assert(!vt_video_assemble_framed(&a, VT_VIDEO_BOUNDARY_FIRST, 4, 4,
                                   VT_VIDEO_H264, false, false, false, 400,
                                   &out_p, &out_s, &out_k, &out_arr));
  assert(a.need_key && a.discontinuity);
  /* seq 5: fresh keyframe clears need_key */
  out_p = pkt;
  out_s = sizeof(pkt);
  assert(vt_video_assemble_framed(&a, VT_VIDEO_BOUNDARY_FIRST, 5, 5,
                                  VT_VIDEO_H264, false, false, true, 500,
                                  &out_p, &out_s, &out_k, &out_arr));
  assert(!a.need_key && a.recovered);
  free(a.bytes);
}

int main(int argc, char **argv) {
  test_slice_modes();
  if (argc != 3) {
    fprintf(stderr, "usage: %s <cert> <key>\n", argv[0]);
    return EXIT_FAILURE;
  }
  puts("--- Stage 5: 2K/4K Multi-Slice Passthrough & Feedback Test ---");
  /* 4K HEVC: 4 x 350 KiB = 1.4 MiB (> 1 MiB FEC object ceiling!) */
  run_case(argv[1], argv[2], "4K HEVC 1.4MiB", 3840, 2160, VT_PIXFMT_HEVC, 4,
           350u * 1024u);
  /* 2K H.264: 3 x 400 KiB = 1.2 MiB (> 1 MiB FEC object ceiling!) */
  run_case(argv[1], argv[2], "2K H264 1.2MiB", 2560, 1440, VT_PIXFMT_H264, 3,
           400u * 1024u);
  run_resize_and_pointer_case(argv[1], argv[2]);
  puts("2K/4K multi-slice passthrough, HEVC track, raw client callback, "
       "dynamic resize, and pointer extensions passed.");
  return EXIT_SUCCESS;
}
