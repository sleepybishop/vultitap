#include <libretro.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
  MOCK_W = 256,
  MOCK_H = 384,
  MOCK_SRAM_BYTES = 16,
  MOCK_STATE_BYTES = 8,
};

static retro_environment_t env_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t poll_cb;
static retro_input_state_t input_cb;

static uint16_t fb[MOCK_W * MOCK_H];
static uint8_t sram[MOCK_SRAM_BYTES];
static uint32_t state_tick;
static uint32_t state_magic = 0x4e445331u;
static bool dupe_even_ticks;
static bool mic_active_always_ok;

unsigned retro_api_version(void) { return RETRO_API_VERSION; }

void retro_set_environment(retro_environment_t cb) { env_cb = cb; }
void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb) { (void)cb; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) {
  audio_batch_cb = cb;
}
void retro_set_input_poll(retro_input_poll_t cb) { poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { input_cb = cb; }

void retro_init(void) {
  memset(sram, 0, sizeof(sram));
  state_tick = 0;
  state_magic = 0x4e445331u;
  const char *mode = getenv("MOCK_NDS_DUPE_EVEN");
  dupe_even_ticks = mode && !strcmp(mode, "1");
  mic_active_always_ok = false;
  if (env_cb) {
    enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_RGB565;
    env_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt);
    struct retro_variable var = {.key = "melonds_mic_input_active"};
    if (env_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value &&
        !strcmp(var.value, "always")) {
      mic_active_always_ok = true;
    }
  }
}

void retro_deinit(void) {}

void retro_get_system_info(struct retro_system_info *info) {
  *info = (struct retro_system_info){
      .library_name = "mock-nds",
      .library_version = "1.0",
      .valid_extensions = "nds",
      .need_fullpath = true,
  };
}

bool retro_load_game(const struct retro_game_info *game) {
  (void)game;
  return true;
}

void retro_unload_game(void) {}

void retro_get_system_av_info(struct retro_system_av_info *info) {
  *info = (struct retro_system_av_info){
      .geometry = {.base_width = MOCK_W,
                   .base_height = MOCK_H,
                   .max_width = MOCK_W,
                   .max_height = MOCK_H,
                   .aspect_ratio = (float)MOCK_W / (float)MOCK_H},
      .timing = {.fps = 60.0, .sample_rate = 32768.0},
  };
}

void retro_run(void) {
  if (poll_cb) {
    poll_cb();
  }
  (void)input_cb;
  state_tick++;
  /* mark SRAM byte 0 so save verification can see live mutation */
  sram[0] = (uint8_t)(sram[0] + 1);
  if (video_cb) {
    /* when dupe_even_ticks is set, emit fresh frames only on odd ticks and
     * libretro duplicate frames (NULL) on even ticks */
    if (dupe_even_ticks && (state_tick % 2 == 1)) {
      video_cb(NULL, MOCK_W, MOCK_H, MOCK_W * 2);
    } else {
      uint16_t top_px = (uint16_t)(mic_active_always_ok ? 0x07e0 : 0xf800);
      uint16_t bot_px = (uint16_t)(state_tick & 0xffffu);
      fb[0] = top_px;
      fb[MOCK_W * 192] = bot_px;
      video_cb(fb, MOCK_W, MOCK_H, MOCK_W * 2);
    }
  }
  if (audio_batch_cb) {
    int16_t silence[64] = {0};
    audio_batch_cb(silence, 32);
  }
}

size_t retro_serialize_size(void) { return MOCK_STATE_BYTES; }

bool retro_serialize(void *data, size_t size) {
  if (!data || size < MOCK_STATE_BYTES) {
    return false;
  }
  memcpy(data, &state_magic, 4);
  memcpy((uint8_t *)data + 4, &state_tick, 4);
  return true;
}

bool retro_unserialize(const void *data, size_t size) {
  if (getenv("VT_MOCK_NDS_FAIL_RESTORE")) {
    memset(sram, 0xcc, sizeof(sram));
    return false;
  }
  if (!data || size < MOCK_STATE_BYTES) {
    /* simulate a core that partially clobbers state before returning false */
    state_tick = 0xdeadbeefu;
    return false;
  }
  uint32_t magic = 0, tick = 0;
  memcpy(&magic, data, 4);
  memcpy(&tick, (const uint8_t *)data + 4, 4);
  if (magic != 0x4e445331u) {
    state_tick = 0xdeadbeefu;
    return false;
  }
  state_magic = magic;
  state_tick = tick;
  return true;
}

void *retro_get_memory_data(unsigned id) {
  return id == RETRO_MEMORY_SAVE_RAM ? sram : NULL;
}

size_t retro_get_memory_size(unsigned id) {
  return id == RETRO_MEMORY_SAVE_RAM ? MOCK_SRAM_BYTES : 0;
}
