#define _POSIX_C_SOURCE 200809L

#include "apps/nds/nds.h"
#include "apps/checkpoint.h"
#include "fabric/outputs.h"
#include "ipc/wire.h"

#include <dlfcn.h>
#include <errno.h>
#include <libretro.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <zstd.h>

enum {
  NDS_W = 256,
  NDS_H = 192,
  NDS_PIXEL_BYTES = NDS_W * NDS_H * 2,
  NDS_MIC_RING = 32768,
  NDS_VIDEO_INTERVAL = 2,
  SLOT_TOP_ZSTD = 0,
  SLOT_TOP_RAW,
  SLOT_BOT_ZSTD,
  SLOT_BOT_RAW,
  SLOT_COUNT,
};

struct retro_microphone {
  unsigned rate;
  bool active;
  double phase;
};

struct vt_app {
  vt_nds_status *status;
  void *library;
  void (*deinit)(void);
  void (*unload_game)(void);
  void (*run)(void);
  size_t (*serialize_size)(void);
  bool (*serialize)(void *, size_t);
  bool (*unserialize)(const void *, size_t);
  void *(*get_memory_data)(unsigned);
  size_t (*get_memory_size)(unsigned);

  bool initialized, loaded, have_video, failed, sram_writable;
  void *rom;
  char system_dir[512];
  char save_dir[512];
  char srm_path[640];

  vt_outputs outputs;
  vt_stream_source *streams;
  vt_manifest manifest;
  enum retro_pixel_format pixel_format;
  double frame_ns, next_ns;
  uint64_t origin_ns, frame, video_seq, first_sample;
  size_t samples;

  uint16_t buttons;
  int16_t touch_x, touch_y;
  bool touch_pressed;
  bool horizontal_layout;

  uint64_t mic_lease;
  pthread_mutex_t mic_lock;
  int16_t mic_ring[NDS_MIC_RING];
  size_t mic_head, mic_count;
  struct retro_microphone mic_handle;

  uint8_t top[NDS_PIXEL_BYTES];
  uint8_t bottom[NDS_PIXEL_BYTES];
  uint8_t compressed[ZSTD_COMPRESSBOUND(NDS_PIXEL_BYTES)];
  int16_t pcm[VT_AUDIO_FRAMES * 2];
};

static vt_app *active;

static void notify_save(vt_app *app, unsigned notice) {
  if (app->status)
    atomic_fetch_or(&app->status->notices, notice);
}

static bool resolve_dir(const char *override, const char *rom, char *out,
                        size_t cap) {
  const char *dir = override;
  size_t length;
  if (dir && *dir) {
    length = strlen(dir);
  } else {
    const char *slash = strrchr(rom, '/');
    dir = slash ? rom : ".";
    length = slash && slash != rom ? (size_t)(slash - rom) : 1;
  }
  if (length >= cap)
    return false;
  memcpy(out, dir, length);
  out[length] = '\0';
  return true;
}

static bool build_srm_path(const char *save_dir, const char *rom_path,
                           char *out, size_t cap) {
  const char *base = strrchr(rom_path, '/');
  base = base ? base + 1 : rom_path;
  const char *dot = strrchr(base, '.');
  size_t stem = dot ? (size_t)(dot - base) : strlen(base);
  if (stem >= cap)
    return false;
  int n = snprintf(out, cap, "%s/%.*s.srm", save_dir, (int)stem, base);
  return n >= 0 && (size_t)n < cap;
}

#ifdef RETRO_ENVIRONMENT_GET_MICROPHONE_INTERFACE
static retro_microphone_t *mic_open(const retro_microphone_params_t *params) {
  if (!active) {
    return NULL;
  }
  pthread_mutex_lock(&active->mic_lock);
  active->mic_handle.rate =
      params && params->rate ? params->rate : active->manifest.audio_rate;
  active->mic_handle.active = false;
  active->mic_handle.phase = 0.0;
  pthread_mutex_unlock(&active->mic_lock);
  return &active->mic_handle;
}

static void mic_close(retro_microphone_t *mic) {
  if (!active || mic != &active->mic_handle) {
    return;
  }
  pthread_mutex_lock(&active->mic_lock);
  mic->active = false;
  active->mic_head = active->mic_count = 0;
  pthread_mutex_unlock(&active->mic_lock);
}

static bool mic_get_params(const retro_microphone_t *mic,
                           retro_microphone_params_t *params) {
  if (!mic || !params) {
    return false;
  }
  params->rate = mic->rate;
  return true;
}

static bool mic_set_state(retro_microphone_t *mic, bool state) {
  if (!active || mic != &active->mic_handle) {
    return false;
  }
  pthread_mutex_lock(&active->mic_lock);
  mic->active = state;
  if (!state) {
    active->mic_head = active->mic_count = 0;
  }
  pthread_mutex_unlock(&active->mic_lock);
  return true;
}

static bool mic_get_state(const retro_microphone_t *mic) {
  return mic && mic->active;
}

static int mic_read(retro_microphone_t *mic, int16_t *samples,
                    size_t num_samples) {
  if (!active || mic != &active->mic_handle || !samples) {
    return -1;
  }
  memset(samples, 0, num_samples * sizeof(*samples));
  pthread_mutex_lock(&active->mic_lock);
  if (!mic->active || !active->mic_count) {
    pthread_mutex_unlock(&active->mic_lock);
    return (int)num_samples;
  }
  unsigned in_rate =
      active->manifest.audio_rate ? active->manifest.audio_rate : 32728;
  unsigned out_rate = mic->rate ? mic->rate : in_rate;
  double step = (double)in_rate / (double)out_rate;
  for (size_t i = 0; i < num_samples && active->mic_count > 0; i++) {
    samples[i] = active->mic_ring[active->mic_head];
    mic->phase += step;
    while (mic->phase >= 1.0 && active->mic_count > 0) {
      active->mic_head = (active->mic_head + 1) % NDS_MIC_RING;
      active->mic_count--;
      mic->phase -= 1.0;
    }
  }
  pthread_mutex_unlock(&active->mic_lock);
  return (int)num_samples;
}
#endif

static const char *core_variable(const char *key) {
  static const struct {
    const char *key;
    const char *val;
  } overrides[] = {
      {"melonds_render_mode", "software"},
      {"melonds_screen_layout", "top/bottom"},
      {"melonds_screen_layout1", "top/bottom"},
      {"melonds_number_of_screen_layouts", "1"},
      {"melonds_screen_gap", "0"},
      {"melonds_touch_mode", "touch"},
      {"melonds_mic_input", "microphone"},
      {"melonds_mic_input_active", "always"},
      {"melonds_boot_mode", "direct"},
      {"desmume_screens_layout", "top/bottom"},
      {"desmume_screens_gap", "0"},
      {"desmume_pointer_type", "touch"},
      {"desmume_mic_mode", "internal"},
  };
  for (size_t i = 0; i < sizeof(overrides) / sizeof(overrides[0]); i++) {
    if (!strcmp(key, overrides[i].key)) {
      return overrides[i].val;
    }
  }
  return NULL;
}

static bool environment(unsigned command, void *data) {
  if (!active) {
    return false;
  }
  switch (command) {
  case RETRO_ENVIRONMENT_GET_CAN_DUPE:
    if (!data) {
      return false;
    }
    *(bool *)data = true;
    return true;
  case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
    if (!data) {
      return false;
    }
    enum retro_pixel_format format = *(enum retro_pixel_format *)data;
    if (format != RETRO_PIXEL_FORMAT_RGB565 &&
        format != RETRO_PIXEL_FORMAT_0RGB1555 &&
        format != RETRO_PIXEL_FORMAT_XRGB8888) {
      return false;
    }
    active->pixel_format = format;
    return true;
  }
  case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
  case RETRO_ENVIRONMENT_GET_CORE_ASSETS_DIRECTORY:
    if (!data) {
      return false;
    }
    *(const char **)data = active->system_dir;
    return true;
  case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
    if (!data) {
      return false;
    }
    *(const char **)data = active->save_dir;
    return true;
  case RETRO_ENVIRONMENT_GET_VARIABLE: {
    struct retro_variable *var = data;
    if (!var || !var->key) {
      return false;
    }
    const char *val = core_variable(var->key);
    var->value = val;
    return val != NULL;
  }
  case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
    if (!data) {
      return false;
    }
    *(bool *)data = false;
    return true;
  case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
    if (!data) {
      return false;
    }
    *(unsigned *)data = 0;
    return true;
  case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
    return true;
  case RETRO_ENVIRONMENT_SET_GEOMETRY: {
    const struct retro_game_geometry *geo = data;
    if (geo) {
      active->horizontal_layout = geo->base_width > geo->base_height;
    }
    return true;
  }
  case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO: {
    const struct retro_system_av_info *av = data;
    if (av && av->timing.fps > 1.0) {
      active->frame_ns = 1e9 / av->timing.fps;
    }
    if (av && av->timing.sample_rate > 1000.0) {
      active->manifest.audio_rate = (uint32_t)(av->timing.sample_rate + 0.5);
    }
    return true;
  }
#ifdef RETRO_ENVIRONMENT_GET_MICROPHONE_INTERFACE
  case RETRO_ENVIRONMENT_GET_MICROPHONE_INTERFACE: {
    struct retro_microphone_interface *iface = data;
    if (!iface || iface->interface_version != 1) {
      return false;
    }
    iface->open_mic = mic_open;
    iface->close_mic = mic_close;
    iface->get_params = mic_get_params;
    iface->set_mic_state = mic_set_state;
    iface->get_mic_state = mic_get_state;
    iface->read_mic = mic_read;
    return true;
  }
#endif
  default:
    return false;
  }
}

static uint16_t convert_pixel(const void *row, unsigned x,
                              enum retro_pixel_format format) {
  if (format == RETRO_PIXEL_FORMAT_RGB565) {
    return ((const uint16_t *)row)[x];
  }
  if (format == RETRO_PIXEL_FORMAT_0RGB1555) {
    uint16_t p = ((const uint16_t *)row)[x];
    return (uint16_t)(((p & 0x7c00u) << 1) | ((p & 0x03e0u) << 1) |
                      ((p & 0x0200u) >> 4) | (p & 0x001fu));
  }
  uint32_t p = ((const uint32_t *)row)[x];
  return (uint16_t)(((p >> 8) & 0xf800u) | ((p >> 5) & 0x07e0u) |
                    ((p >> 3) & 0x001fu));
}

static void copy_region(uint8_t *dst, const uint8_t *src, size_t pitch,
                        unsigned x0, unsigned y0, unsigned w, unsigned h,
                        enum retro_pixel_format format) {
  for (unsigned y = 0; y < NDS_H; y++) {
    unsigned sy = y0 + (y * h) / NDS_H;
    const uint8_t *row = src + (size_t)sy * pitch;
    for (unsigned x = 0; x < NDS_W; x++) {
      unsigned sx = x0 + (x * w) / NDS_W;
      vt_put16(dst + 2 * (y * NDS_W + x), convert_pixel(row, sx, format));
    }
  }
}

static void video_refresh(const void *data, unsigned width, unsigned height,
                          size_t pitch) {
  if (!active || !data || !width || !height) {
    return;
  }
  const uint8_t *src = data;
  if (width >= height * 2) {
    active->horizontal_layout = true;
    unsigned half_w = width / 2;
    copy_region(active->top, src, pitch, 0, 0, half_w, height,
                active->pixel_format);
    copy_region(active->bottom, src, pitch, half_w, 0, width - half_w, height,
                active->pixel_format);
  } else {
    active->horizontal_layout = false;
    unsigned half_h = height / 2;
    copy_region(active->top, src, pitch, 0, 0, width, half_h,
                active->pixel_format);
    copy_region(active->bottom, src, pitch, 0, half_h, width, height - half_h,
                active->pixel_format);
  }
  active->have_video = true;
}

static void flush_audio(uint64_t pts_ns) {
  if (!active->samples || !active->outputs.audio) {
    active->samples = 0;
    return;
  }
  vt_audio block = {
      .samples = active->pcm,
      .frame_count = active->samples,
      .first_sample = active->first_sample,
      .pts_ns = pts_ns,
  };
  active->outputs.audio(active->outputs.context, active->outputs.generation,
                        &block);
  active->first_sample += active->samples;
  active->samples = 0;
}

static size_t audio_sample_batch(const int16_t *data, size_t frames) {
  if (!active || !data) {
    return 0;
  }
  size_t done = 0;
  while (done < frames) {
    size_t space = VT_AUDIO_FRAMES - active->samples;
    size_t chunk = frames - done < space ? frames - done : space;
    memcpy(active->pcm + active->samples * 2, data + done * 2,
           chunk * 2 * sizeof(*data));
    active->samples += chunk;
    done += chunk;
    if (active->samples == VT_AUDIO_FRAMES) {
      flush_audio(active->origin_ns + (uint64_t)(active->next_ns + 0.5));
    }
  }
  return frames;
}

static void audio_sample(int16_t left, int16_t right) {
  int16_t pair[2] = {left, right};
  audio_sample_batch(pair, 1);
}

static void input_poll(void) {}

static int16_t input_state(unsigned port, unsigned device, unsigned index,
                           unsigned id) {
  static const unsigned pad_ids[] = {
      RETRO_DEVICE_ID_JOYPAD_B,     RETRO_DEVICE_ID_JOYPAD_A,
      RETRO_DEVICE_ID_JOYPAD_R,     RETRO_DEVICE_ID_JOYPAD_Y,
      RETRO_DEVICE_ID_JOYPAD_X,     RETRO_DEVICE_ID_JOYPAD_L,
      RETRO_DEVICE_ID_JOYPAD_UP,    RETRO_DEVICE_ID_JOYPAD_DOWN,
      RETRO_DEVICE_ID_JOYPAD_LEFT,  RETRO_DEVICE_ID_JOYPAD_RIGHT,
      RETRO_DEVICE_ID_JOYPAD_START, RETRO_DEVICE_ID_JOYPAD_SELECT,
  };
  if (!active || port != 0 || index != 0) {
    return 0;
  }
  unsigned base = device & RETRO_DEVICE_MASK;
  if (base == RETRO_DEVICE_JOYPAD) {
    if (id == RETRO_DEVICE_ID_JOYPAD_MASK) {
      uint16_t mask = 0;
      for (size_t i = 0; i < sizeof(pad_ids) / sizeof(*pad_ids); i++) {
        if ((active->buttons >> i) & 1u) {
          mask |= (uint16_t)(1u << pad_ids[i]);
        }
      }
      return (int16_t)mask;
    }
    for (size_t i = 0; i < sizeof(pad_ids) / sizeof(*pad_ids); i++) {
      if (id == pad_ids[i]) {
        return (int16_t)((active->buttons >> i) & 1u);
      }
    }
    return 0;
  }
  if (base == RETRO_DEVICE_POINTER) {
    if (!active->touch_pressed) {
      return 0;
    }
    if (id == RETRO_DEVICE_ID_POINTER_PRESSED) {
      return 1;
    }
    if (id == RETRO_DEVICE_ID_POINTER_X) {
      return active->horizontal_layout
                 ? (int16_t)(((int32_t)active->touch_x + 32767) / 2)
                 : active->touch_x;
    }
    if (id == RETRO_DEVICE_ID_POINTER_Y) {
      return active->horizontal_layout
                 ? active->touch_y
                 : (int16_t)(((int32_t)active->touch_y + 32767) / 2);
    }
  }
  return 0;
}

static bool declare_screens(vt_app *app) {
  vt_stream_offer tracks[SLOT_COUNT] = {
      [SLOT_TOP_ZSTD] = {.name = "screen/top/zstd",
                         .stream = "screen/top",
                         .type = QLINQ_CONTENT_VIDEO,
                         .delivery = QLINQ_DELIVERY_FIXEDRATE,
                         .label = "Top screen",
                         .purpose = "display",
                         .facing = "top",
                         .schema = "video-v1",
                         .codec = "zstd",
                         .width = NDS_W,
                         .height = NDS_H},
      [SLOT_TOP_RAW] = {.name = "screen/top/raw",
                        .stream = "screen/top",
                        .type = QLINQ_CONTENT_VIDEO,
                        .delivery = QLINQ_DELIVERY_FIXEDRATE,
                        .label = "Top screen",
                        .purpose = "display",
                        .facing = "top",
                        .schema = "video-v1",
                        .codec = "rgb565",
                        .width = NDS_W,
                        .height = NDS_H},
      [SLOT_BOT_ZSTD] = {.name = "screen/bottom/zstd",
                         .stream = "screen/bottom",
                         .type = QLINQ_CONTENT_VIDEO,
                         .delivery = QLINQ_DELIVERY_FIXEDRATE,
                         .label = "Bottom screen",
                         .purpose = "display",
                         .facing = "bottom",
                         .schema = "video-v1",
                         .codec = "zstd",
                         .width = NDS_W,
                         .height = NDS_H},
      [SLOT_BOT_RAW] = {.name = "screen/bottom/raw",
                        .stream = "screen/bottom",
                        .type = QLINQ_CONTENT_VIDEO,
                        .delivery = QLINQ_DELIVERY_FIXEDRATE,
                        .label = "Bottom screen",
                        .purpose = "display",
                        .facing = "bottom",
                        .schema = "video-v1",
                        .codec = "rgb565",
                        .width = NDS_W,
                        .height = NDS_H},
  };
  return vt_stream_source_declare(app->streams, app->outputs.generation, tracks,
                                  SLOT_COUNT);
}

static void save_sram(vt_app *app) {
  if (!app || !app->loaded || !app->sram_writable || app->failed ||
      !app->frame || !app->get_memory_data || !app->get_memory_size ||
      !app->srm_path[0]) {
    return;
  }
  size_t len = app->get_memory_size(RETRO_MEMORY_SAVE_RAM);
  void *ptr = len ? app->get_memory_data(RETRO_MEMORY_SAVE_RAM) : NULL;
  if (!ptr || !len) {
    fprintf(stderr, "NDS SRAM unavailable on close: %s\n", app->srm_path);
    notify_save(app, VT_NDS_SAVE_FAILED);
    return;
  }
  char *recovery;
  if (!vt_state_write_recoverable(app->srm_path, ptr, len, &recovery)) {
    fprintf(stderr, "NDS SRAM save failed: %s (%s)\n", app->srm_path,
            strerror(errno));
    if (recovery)
      fprintf(stderr, "NDS SRAM recovery saved: %s\n", recovery);
    notify_save(app, recovery ? VT_NDS_SAVE_RECOVERED : VT_NDS_SAVE_FAILED);
    free(recovery);
  }
}

static void nds_close(vt_app *app) {
  if (!app) {
    return;
  }
  save_sram(app);
  if (app->loaded && app->unload_game) {
    app->unload_game();
  }
  if (app->initialized && app->deinit) {
    app->deinit();
  }
  if (app->library) {
    dlclose(app->library);
  }
  if (active == app) {
    active = NULL;
  }
  pthread_mutex_destroy(&app->mic_lock);
  free(app->rom);
  free(app);
}

static int nds_open(const vt_config *config, const vt_outputs *outputs,
                    vt_app **result) {
  *result = NULL;
  if (active || !config || !config->core_path || !config->rom_path ||
      !config->streams || !outputs) {
    return -1;
  }
  vt_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  if (pthread_mutex_init(&app->mic_lock, NULL) != 0) {
    free(app);
    return -1;
  }
  app->outputs = *outputs;
  app->streams = config->streams;
  app->pixel_format = RETRO_PIXEL_FORMAT_0RGB1555;
  const char *sys = getenv("VULTITAP_NDS_SYSTEM_DIR");
  const char *sav = getenv("VULTITAP_NDS_SAVE_DIR");
  app->status = config->options;
  if (!resolve_dir(sys, config->rom_path, app->system_dir,
                   sizeof(app->system_dir)) ||
      !resolve_dir(sav, config->rom_path, app->save_dir,
                   sizeof(app->save_dir)) ||
      !build_srm_path(app->save_dir, config->rom_path, app->srm_path,
                      sizeof(app->srm_path))) {
    fputs("NDS system or save path is too long.\n", stderr);
    notify_save(app, VT_NDS_SAVE_UNAVAILABLE);
    nds_close(app);
    return -1;
  }
  struct stat save_stat;
  if (stat(app->save_dir, &save_stat) || !S_ISDIR(save_stat.st_mode)) {
    notify_save(app, VT_NDS_SAVE_UNAVAILABLE);
    fprintf(stderr, "NDS save directory is unavailable: %s\n", app->save_dir);
    nds_close(app);
    return -1;
  }
  app->library = dlopen(config->core_path, RTLD_NOW | RTLD_LOCAL);
  if (!app->library) {
    fprintf(stderr, "NDS core load failed: %s\n", dlerror());
    nds_close(app);
    return -1;
  }

  unsigned (*api_version)(void);
  void (*set_env)(retro_environment_t);
  void (*set_video)(retro_video_refresh_t);
  void (*set_audio)(retro_audio_sample_t);
  void (*set_batch)(retro_audio_sample_batch_t);
  void (*set_poll)(retro_input_poll_t);
  void (*set_state)(retro_input_state_t);
  void (*init)(void);
  void (*get_system_info)(struct retro_system_info *);
  bool (*load_game)(const struct retro_game_info *);
  void (*get_av_info)(struct retro_system_av_info *);
#define FIND(symbol, function)                                                 \
  do {                                                                         \
    void *entry = dlsym(app->library, "retro_" #symbol);                       \
    _Static_assert(sizeof(function) == sizeof(entry), "dlsym size");           \
    memcpy(&function, &entry, sizeof(function));                               \
  } while (0)
#define LOAD(symbol, function)                                                 \
  do {                                                                         \
    FIND(symbol, function);                                                    \
    if (!(function)) {                                                         \
      fprintf(stderr, "NDS core lacks retro_%s\n", #symbol);                   \
      nds_close(app);                                                          \
      return -1;                                                               \
    }                                                                          \
  } while (0)
  LOAD(api_version, api_version);
  LOAD(set_environment, set_env);
  LOAD(set_video_refresh, set_video);
  LOAD(set_audio_sample, set_audio);
  LOAD(set_audio_sample_batch, set_batch);
  LOAD(set_input_poll, set_poll);
  LOAD(set_input_state, set_state);
  LOAD(init, init);
  LOAD(get_system_info, get_system_info);
  LOAD(load_game, load_game);
  LOAD(get_system_av_info, get_av_info);
  LOAD(deinit, app->deinit);
  LOAD(unload_game, app->unload_game);
  LOAD(run, app->run);
  FIND(serialize_size, app->serialize_size);
  FIND(serialize, app->serialize);
  FIND(unserialize, app->unserialize);
  FIND(get_memory_data, app->get_memory_data);
  FIND(get_memory_size, app->get_memory_size);
#undef LOAD
#undef FIND

  if (api_version() != RETRO_API_VERSION) {
    nds_close(app);
    return -1;
  }

  active = app;
  set_env(environment);
  set_video(video_refresh);
  set_audio(audio_sample);
  set_batch(audio_sample_batch);
  set_poll(input_poll);
  set_state(input_state);
  init();
  app->initialized = true;

  struct retro_system_info sys_info = {0};
  get_system_info(&sys_info);
  struct retro_game_info game = {.path = config->rom_path};
  if (!sys_info.need_fullpath) {
    size_t rom_len = 0;
    app->rom = vt_state_read(config->rom_path, 512u * 1024u * 1024u, &rom_len);
    if (!app->rom || !rom_len) {
      nds_close(app);
      return -1;
    }
    game.data = app->rom;
    game.size = rom_len;
  }
  if (!load_game(&game)) {
    nds_close(app);
    return -1;
  }
  app->loaded = true;

  /* restore SRAM if a previous .srm file exists; never overwrite mismatched
   * or unreadable saves */
  if (app->get_memory_data && app->get_memory_size) {
    size_t sram_len = app->get_memory_size(RETRO_MEMORY_SAVE_RAM);
    void *sram_ptr =
        sram_len ? app->get_memory_data(RETRO_MEMORY_SAVE_RAM) : NULL;
    if (sram_ptr && app->srm_path[0]) {
      struct stat st;
      if (stat(app->srm_path, &st) == 0) {
        size_t loaded_len = 0;
        void *loaded =
            vt_state_read(app->srm_path, VT_STATE_MAX_BYTES, &loaded_len);
        if (loaded && loaded_len == sram_len) {
          memcpy(sram_ptr, loaded, sram_len);
          app->sram_writable = true;
        } else {
          fprintf(stderr,
                  "NDS SRAM mismatch on %s (found %zu bytes, expected %zu); "
                  "preserving existing file\n",
                  app->srm_path, loaded ? loaded_len : (size_t)st.st_size,
                  sram_len);
        }
        free(loaded);
      } else if (errno == ENOENT) {
        app->sram_writable = true;
      } else {
        fprintf(stderr,
                "NDS could not inspect %s (%s); preserving existing file\n",
                app->srm_path, strerror(errno));
      }
    }
    if (sram_len && !sram_ptr)
      fputs("NDS save memory unavailable. Saves disabled.\n", stderr);
    if (sram_len && !app->sram_writable)
      notify_save(app, VT_NDS_SAVE_UNAVAILABLE);
  }

  struct retro_system_av_info av = {0};
  get_av_info(&av);
  if (av.timing.fps <= 1.0 || av.timing.sample_rate <= 1000.0) {
    nds_close(app);
    return -1;
  }
  app->frame_ns = 1e9 / av.timing.fps;
  app->manifest = (vt_manifest){
      .ticks_per_second = (uint32_t)(av.timing.fps + 0.5),
      .native_video_fps = (uint32_t)(av.timing.fps / NDS_VIDEO_INTERVAL + 0.5),
      .audio_rate = (uint32_t)(av.timing.sample_rate + 0.5),
      .endpoint_count = 2,
      .endpoints =
          {
              {.seat = 1, .endpoint = 1, .device = VT_DEVICE_GAMEPAD},
              {.seat = 1, .endpoint = 2, .device = VT_DEVICE_TOUCH},
          },
      .microphone = true,
  };
  if (config->state_path && *config->state_path) {
    size_t state_len = 0;
    void *state =
        vt_state_read(config->state_path, VT_STATE_MAX_BYTES, &state_len);
    bool restored =
        state && app->unserialize && app->unserialize(state, state_len);
    free(state);
    if (!restored) {
      fprintf(stderr, "NDS save state could not be restored: %s\n",
              config->state_path);
      nds_close(app);
      return -1;
    }
    puts("Restored NDS save state");
  }
  if (!declare_screens(app)) {
    nds_close(app);
    return -1;
  }
  *result = app;
  return 0;
}

static int nds_describe(vt_app *app, vt_manifest *manifest) {
  *manifest = app->manifest;
  return 0;
}

static bool nds_input(vt_app *app, const vt_input *input) {
  if (!app || !input || input->seat != 1) {
    return false;
  }
  if (input->device == VT_DEVICE_GAMEPAD && input->endpoint == 1) {
    app->buttons = input->state.pad_buttons;
    return true;
  }
  if (input->device == VT_DEVICE_TOUCH && input->endpoint == 2) {
    app->touch_x = input->state.touch.x;
    app->touch_y = input->state.touch.y;
    app->touch_pressed = input->state.touch.pressed;
    return true;
  }
  return false;
}

static int nds_reset_seat(vt_app *app, uint32_t seat) {
  if (app && seat == 1) {
    app->buttons = 0;
    app->touch_x = app->touch_y = 0;
    app->touch_pressed = false;
  }
  return 0;
}

static int nds_bind_media(vt_app *app, vt_media_endpoint endpoint,
                          uint64_t lease) {
  if (!app || endpoint != VT_MEDIA_MICROPHONE) {
    return -1;
  }
  pthread_mutex_lock(&app->mic_lock);
  app->mic_lease = lease;
  if (!lease) {
    app->mic_head = app->mic_count = 0;
  }
  pthread_mutex_unlock(&app->mic_lock);
  return 0;
}

static bool nds_media(vt_app *app, uint64_t lease,
                      const vt_media_input *media) {
  if (!app || !lease || !media || media->endpoint != VT_MEDIA_MICROPHONE) {
    return false;
  }
  const vt_audio *audio = &media->data.audio;
  pthread_mutex_lock(&app->mic_lock);
  if (lease != app->mic_lease) {
    pthread_mutex_unlock(&app->mic_lock);
    return false;
  }
  for (size_t i = 0; i < audio->frame_count; i++) {
    int32_t mono =
        ((int32_t)audio->samples[i * 2] + (int32_t)audio->samples[i * 2 + 1]) /
        2;
    if (app->mic_count == NDS_MIC_RING) {
      app->mic_head = (app->mic_head + 1) % NDS_MIC_RING;
      app->mic_count--;
    }
    size_t tail = (app->mic_head + app->mic_count++) % NDS_MIC_RING;
    app->mic_ring[tail] = (int16_t)mono;
  }
  pthread_mutex_unlock(&app->mic_lock);
  return true;
}

static bool post_screen(vt_app *app, size_t zstd_slot, size_t raw_slot,
                        const uint8_t *pixels, uint64_t pts_ns) {
  size_t csize = ZSTD_compress(app->compressed, sizeof(app->compressed), pixels,
                               NDS_PIXEL_BYTES, 1);
  if (ZSTD_isError(csize)) {
    return false;
  }
  return vt_stream_source_post(app->streams, app->outputs.generation, zstd_slot,
                               app->video_seq, pts_ns, true, app->compressed,
                               csize) &&
         vt_stream_source_post(app->streams, app->outputs.generation, raw_slot,
                               app->video_seq, pts_ns, true, pixels,
                               NDS_PIXEL_BYTES);
}

static int nds_step(vt_app *app, uint64_t now_ns, uint64_t *next_wake_ns) {
  if (app->failed)
    return -1;
  if (!app->origin_ns) {
    app->origin_ns = now_ns;
    app->next_ns = 0.0;
  }
  uint64_t due_ns = app->origin_ns + (uint64_t)(app->next_ns + 0.5);
  if (now_ns >= due_ns) {
    if (now_ns > due_ns + (uint64_t)(app->frame_ns * 2.0)) {
      app->origin_ns = now_ns;
      app->next_ns = 0.0;
      due_ns = now_ns;
    }
    app->run();
    flush_audio(due_ns);
    /* retain the latest valid framebuffer across duplicate-frame ticks */
    if (app->have_video && (app->frame % NDS_VIDEO_INTERVAL == 0)) {
      app->video_seq++;
      if (!post_screen(app, SLOT_TOP_ZSTD, SLOT_TOP_RAW, app->top, due_ns) ||
          !post_screen(app, SLOT_BOT_ZSTD, SLOT_BOT_RAW, app->bottom, due_ns)) {
        return -1;
      }
    }
    app->frame++;
    app->next_ns += app->frame_ns;
  }
  *next_wake_ns = app->origin_ns + (uint64_t)(app->next_ns + 0.5);
  return app->failed ? -1 : 0;
}

static void *nds_snapshot(vt_app *app, size_t *length) {
  if (app->failed || !app->serialize_size || !app->serialize) {
    return NULL;
  }
  size_t size = app->serialize_size();
  if (!size || size > VT_STATE_MAX_BYTES) {
    return NULL;
  }
  void *data = malloc(size);
  if (!data || !app->serialize(data, size)) {
    free(data);
    return NULL;
  }
  *length = size;
  return data;
}

static bool nds_restore(vt_app *app, const void *data, size_t length) {
  if (!data || !length || length > VT_STATE_MAX_BYTES || !app->unserialize) {
    return false;
  }
  size_t prior_size = 0;
  void *prior = nds_snapshot(app, &prior_size);
  if (!prior) {
    return false;
  }
  bool loaded = app->unserialize(data, length);
  if (loaded) {
    app->have_video = false;
    app->samples = 0;
  } else if (!app->unserialize(prior, prior_size)) {
    app->failed = true;
    app->sram_writable = false;
  }
  free(prior);
  return loaded;
}

const vt_app_ops_v1 vt_nds_ops = {
    .version = VT_APP_VERSION,
    .open = nds_open,
    .describe = nds_describe,
    .input = nds_input,
    .reset_seat = nds_reset_seat,
    .bind_media = nds_bind_media,
    .media = nds_media,
    .step = nds_step,
    .close = nds_close,
    .snapshot = nds_snapshot,
    .restore = nds_restore,
};
