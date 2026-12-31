#include "client/av_sync.h"
#include "client/sdl_common.h"
#include "media/codecs.h"
#include "test_app.h"
#include <assert.h>

static vt_opus *enc, *dec;
static vt_sdl_audio audio;
static vt_av_sync *av;
static uint64_t now_ns, last_v;

static void on_video(void *ctx, uint64_t gen, const vt_video *frame) {
  (void)ctx;
  assert(vt_av_sync_push(av, gen, frame, NULL, now_ns));
  last_v = frame->pts_ns;
}

static bool on_packet(void *ctx, uint64_t first, uint64_t pts_ns,
                      const uint8_t *bytes, size_t len) {
  (void)ctx;
  int16_t pcm[480 * 2];
  vt_audio a = {.frame_count = vt_opus_decode(&dec, bytes, len, pcm, 480),
                .samples = pcm,
                .first_sample = first,
                .pts_ns = pts_ns};
  assert(a.frame_count == 480);
  return vt_sdl_audio_push(&audio, &a, 48000, true, false, false, 0, 100, false,
                           NULL, 1);
}
static void on_audio(void *ctx, uint64_t gen, const vt_audio *block) {
  (void)ctx;
  (void)gen;
  assert(block->pts_ns == last_v);
  assert(vt_opus_encode(&enc, 48000, block, on_packet, NULL));
}

static uint64_t packet_pts;
static unsigned packet_count;
static bool timeline_packet(void *ctx, uint64_t first, uint64_t pts,
                            const uint8_t *bytes, size_t length) {
  (void)ctx;
  (void)first;
  assert(bytes && length);
  packet_pts = pts;
  packet_count++;
  return true;
}
static bool jitter_packet(void *ctx, uint64_t first, uint64_t pts,
                          const uint8_t *bytes, size_t length) {
  (void)ctx;
  assert(bytes && length);
  assert(pts == UINT64_C(1000000000) + first * UINT64_C(1000000000) / 48000);
  return true;
}
static void check_jitter(void) {
  vt_opus *encoder = NULL;
  int16_t samples[240 * 2] = {0};
  for (unsigned i = 0; i < 100; i++) {
    vt_audio block = {.samples = samples,
                      .frame_count = 240,
                      .first_sample = i * 240,
                      .pts_ns = UINT64_C(1000000000) + i * UINT64_C(5000000) +
                                (i % 4 == 1 ? UINT64_C(50000000) : 0)};
    assert(vt_opus_encode(&encoder, 48000, &block, jitter_packet, NULL));
  }
  vt_opus_close(&encoder);
}

static void check_partial_packets(void) {
  const unsigned rates[] = {48000, 44100, 32000};
  int16_t samples[480 * 2] = {0};
  const uint64_t stalls[] = {UINT64_C(90000000), UINT64_C(500000000)};
  for (unsigned st = 0; st < 2; st++) {
    for (unsigned r = 0; r < 3; r++) {
      unsigned rate = rates[r];
      vt_opus *encoder = NULL;
      uint64_t first = 0;
      for (unsigned i = 0; i < 101; i++) {
        vt_audio block = {.samples = samples,
                          .frame_count = rate / 200,
                          .first_sample = first,
                          .pts_ns = UINT64_C(1000000000) +
                                    first * UINT64_C(1000000000) / rate +
                                    (i >= 5 ? stalls[st] : 0)};
        unsigned before = packet_count;
        assert(vt_opus_encode(&encoder, rate, &block, timeline_packet, NULL));
        if (packet_count != before && i >= 7) {
          assert(packet_pts >= UINT64_C(1020000000) + stalls[st]);
          assert(block.pts_ns >= packet_pts);
          assert(block.pts_ns - packet_pts < UINT64_C(25000000));
        }
        first += block.frame_count;
      }
      vt_opus_close(&encoder);
    }
  }
}

static void open_playout(void) {
  SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, 48000};
  audio.stream = SDL_CreateAudioStream(&spec, &spec);
  assert(audio.stream);
  audio.started = true;
  av = vt_av_sync_create(40);
  assert(av);
}

static void close_playout(void) {
  assert(vt_av_sync_get_stats(av).dropped_overflow == 0);
  vt_sdl_audio_reset(&audio);
  vt_av_sync_destroy(av);
  vt_opus_close(&enc);
  vt_opus_close(&dec);
}

/* 400 input samples per picture cross the 480-sample Opus packet boundary;
 * keep sample numbers contiguous while the capture clock jumps by 90 ms */
static void check_120hz_stall(void) {
  uint16_t pixels[64 * 56] = {0};
  int16_t samples[400 * 2] = {0}, drain[16 * 2];
  unsigned displayed = 0;
  open_playout();
  for (unsigned i = 0; i < 372; i++) {
    now_ns = UINT64_C(100000000000) + i * UINT64_C(1000000000) / 120 +
             (i >= 12 ? UINT64_C(90000000) : 0);
    if (i == 12)
      assert(SDL_ClearAudioStream(audio.stream));
    vt_video frame = {.index = i,
                      .pts_ns = now_ns,
                      .width = 64,
                      .height = 56,
                      .pitch_bytes = 128,
                      .format = VT_PIXFMT_RGB565,
                      .pixels = pixels};
    vt_audio block = {.samples = samples,
                      .first_sample = i * 400,
                      .pts_ns = now_ns,
                      .frame_count = 400};
    on_video(NULL, 1, &frame);
    on_audio(NULL, 1, &block);
    for (unsigned j = 0; j < 400; j += 16) {
      uint64_t clk = 0, when = now_ns + j * UINT64_C(1000000000) / 48000;
      bool valid = vt_sdl_audio_clock_ns(&audio, &clk);
      if (vt_av_sync_pop_due(av, when, valid, clk, NULL) && i >= 12)
        displayed++;
      assert(SDL_GetAudioStreamData(audio.stream, drain, sizeof(drain)) >= 0);
    }
  }
  assert(displayed >= 355);
  close_playout();
}

int main(void) {
  if (!vt_opus_available()) {
    puts("Opus disabled");
    return 0;
  }
  check_partial_packets();
  check_jitter();
  check_120hz_stall();
  vt_outputs out = {.video = on_video, .audio = on_audio, .generation = 1};
  vt_app *app;
  assert(vt_test_app_ops.open(&(vt_config){.width = 64, .height = 56}, &out,
                              &app) == 0);
  open_playout();
  uint64_t next = 100000000000ULL;
  int count = 0;
  for (unsigned i = 0; i < 132; i++) {
    now_ns = next + (i == 12 ? 500000000ULL : 0);
    if (i == 12)
      assert(SDL_ClearAudioStream(audio.stream));
    assert(vt_test_app_ops.step(app, now_ns, &next) == 0);
    int16_t drain[2 * 48];
    for (; now_ns < next; now_ns += 1000000) {
      uint64_t clk = 0;
      bool valid = vt_sdl_audio_clock_ns(&audio, &clk);

      if (valid && vt_av_sync_next_wake_ns(av, now_ns, true, clk) >
                       now_ns + VT_AV_SYNC_MAX_PLAYOUT_MS * UINT64_C(1000000))
        valid = false;
      const vt_video *v = vt_av_sync_pop_due(av, now_ns, valid, clk, NULL);
      count += !!v && i >= 12;
      int nread = SDL_GetAudioStreamData(audio.stream, drain, sizeof(drain));
      assert(nread >= 0);
    }
  }
  assert(count >= 115);
  close_playout();
  vt_test_app_ops.close(app);
}
