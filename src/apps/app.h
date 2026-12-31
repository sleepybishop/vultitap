#ifndef VULTITAP_APP_H
#define VULTITAP_APP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct vt_app vt_app;

enum {
  VT_APP_VERSION = 1,
  VT_MAX_ENDPOINTS = 4,
  /* fits raw RGB565 plus maximum video framing inside 1 MiB FEC objects */
  VT_VIDEO_PIXELS = 524238,
  /* max encoded Annex B access unit fitting inside 1 MiB FEC objects */
  VT_VIDEO_ENCODED_MAX = 1048000,
  /* decoded picture ceiling for predictive / local paths (up to 4K UHD) */
  VT_VIDEO_MAX_WIDTH = 4096,
  VT_VIDEO_MAX_HEIGHT = 2160,
  VT_VIDEO_MAX_PIXELS = 3840 * 2160,
  VT_AUDIO_FRAMES = 2048,
  VT_PROFILE_MAX = 64,
  VT_NOTICE_MAX = 256,
};

typedef enum {
  VT_NOTICE_INFO = 0,
  VT_NOTICE_WARN = 1,
  VT_NOTICE_ERROR = 2,
} vt_notice_level;

enum {
  VT_APP_MSG_MAX = 8192,
  VT_INPUT_DATA_MAX = 4096,
};

typedef struct {
  uint32_t width;
  uint32_t height;
  const char *helper_path; /* executable path for external helper apps */
  const char *app_id;      /* optional catalog ID passed to external helpers */
  const char *save_dir;    /* optional app-specific storage root */
  const char *config_text; /* optional newline-delimited key=value settings */
  const char *profile;     /* optional presentation profile hint (e.g. av-v1) */
  bool manual_clock;       /* deterministic replay instead of live UTC */
  void *options;           /* optional app-specific native configuration */
  struct vt_stream_source *streams; /* optional typed outputs */
} vt_config;

typedef enum {
  VT_DEVICE_GAMEPAD = 1,
  VT_DEVICE_KEYBOARD,
  VT_DEVICE_POINTER,
  VT_DEVICE_TOUCH,
  VT_DEVICE_PEN,
} vt_device_type;

typedef struct {
  uint32_t seat;
  uint32_t endpoint;
  vt_device_type device;
} vt_endpoint;

typedef enum {
  VT_MEDIA_CAMERA = 1,
  VT_MEDIA_MICROPHONE = 2,
} vt_media_endpoint;

/* initial profile has one tightly defined video and audio stream */
typedef struct {
  uint32_t width;
  uint32_t height;
  uint32_t ticks_per_second;
  uint32_t audio_rate;
  size_t endpoint_count;
  vt_endpoint endpoints[VT_MAX_ENDPOINTS];
  bool camera;      /* packed RGB565 at the declared width and height */
  bool microphone;  /* stereo PCM16 at the declared audio rate */
  bool multi_media; /* true when app accepts per-seat camera/mic streams */
  /* optional camera uplink bitrate hint in kbps; 0 uses client default */
  uint32_t camera_bitrate_kbps;
  /* scheduling hint for named displays, carried by IPC v2 */
  uint32_t native_video_fps;
  bool checkpoints;       /* true when app supports snapshot/restore */
  bool reconfigure;       /* true when app supports live reconfigure */
  bool app_messages;      /* true when app supports request/reply messages */
  bool encoded_video;     /* true when app emits encoded H.264/HEVC */
  uint8_t encoded_format; /* VT_PIXFMT_H264 (default 0) or HEVC */
  char profile[VT_PROFILE_MAX]; /* optional presentation profile (e.g. av-v1) */
} vt_manifest;

typedef struct {
  int16_t left_x;
  int16_t left_y;
  int16_t right_x;
  int16_t right_y;
  uint16_t left_trigger;
  uint16_t right_trigger;
} vt_pad_axes;

enum {
  VT_PEN_DOWN = 1u << 0,
  VT_PEN_BUTTON_1 = 1u << 1,
  VT_PEN_BUTTON_2 = 1u << 2,
  VT_PEN_BUTTON_3 = 1u << 3,
  VT_PEN_BUTTON_4 = 1u << 4,
  VT_PEN_BUTTON_5 = 1u << 5,
  VT_PEN_ERASER = 1u << 6,
  VT_PEN_IN_PROXIMITY = 1u << 7,
  VT_PEN_FLAGS_MASK = 0xffu,
  VT_PEN_TILT_MAX = 9000,      /* centidegrees (-90.00..+90.00 deg) */
  VT_PEN_ROTATION_MAX = 18000, /* centidegrees (-180.00..+180.00 deg) */
};

typedef struct {
  uint16_t x;                   /* normalized 0..65535 across content width */
  uint16_t y;                   /* normalized 0..65535 across content height */
  uint16_t pressure;            /* normalized 0..65535 */
  int16_t tilt_x;               /* centidegrees -9000..9000 (left-to-right) */
  int16_t tilt_y;               /* centidegrees -9000..9000 (top-to-down) */
  uint16_t flags;               /* VT_PEN_* bitmask */
  uint16_t distance;            /* normalized hover distance 0..65535 */
  int16_t rotation;             /* centidegrees -18000..18000 */
  uint16_t slider;              /* normalized finger wheel or slider 0..65535 */
  uint16_t tangential_pressure; /* normalized barrel squeeze 0..65535 */
} vt_pen_state;

typedef struct {
  uint32_t seat;
  uint32_t endpoint;
  vt_device_type device;
  uint64_t sequence; /* nonzero; router validates ordering and authorization */
  union {
    struct {
      uint16_t pad_buttons;
      vt_pad_axes pad_axes;
    };
    struct {
      uint8_t code;
      bool pressed;
    } key;
    struct {
      int32_t dx;
      int32_t dy;
      uint16_t buttons;
      int16_t wheel_x; /* 120 units per standard detent */
      int16_t wheel_y; /* 120 units per standard detent */
      uint16_t x;      /* normalized 0..65535 when absolute is true */
      uint16_t y;      /* normalized 0..65535 when absolute is true */
      bool absolute;
    } pointer;
    struct {
      int16_t x;
      int16_t y;
      bool pressed;
    } touch;
    vt_pen_state pen;
  } state;
} vt_input;

/* most recent applied input for an endpoint; zero means none since reset */
typedef struct {
  uint32_t endpoint;
  uint64_t sequence;
} vt_input_echo;

typedef enum {
  VT_PIXFMT_RGB565 = 0,
  VT_PIXFMT_YUV420P = 1,
  VT_PIXFMT_H264 = 2,
  VT_PIXFMT_HEVC = 3,
} vt_video_format;

typedef struct {
  const uint16_t *pixels; /* tightly packed native-endian RGB565 */
  uint32_t width;
  uint32_t height;
  size_t pitch_bytes;
  uint64_t index;
  uint64_t pts_ns;
  uint64_t captured_ns; /* host handoff timestamp, never serialized */
  size_t echo_count;
  vt_input_echo echoes[VT_MAX_ENDPOINTS];
  vt_video_format format;
  const uint8_t *planes[3]; /* Y, U, V when format == VT_PIXFMT_YUV420P */
  size_t plane_pitch[3];
  const uint8_t *encoded; /* Annex B H.264/HEVC AU or slice */
  size_t encoded_size;
  bool keyframe;
  bool slice_more; /* true if more slices follow for same index/pts_ns */
} vt_video;

typedef struct {
  const int16_t *samples; /* native-endian signed PCM, interleaved stereo */
  size_t frame_count;
  uint64_t first_sample;
  uint64_t pts_ns;
} vt_audio;

typedef struct {
  vt_media_endpoint endpoint;
  uint32_t seat; /* nonzero for multi_media per-seat media delivery */
  union {
    vt_video video;
    vt_audio audio;
  } data;
} vt_media_input;

/* pass sink generation back unchanged; sinks copy any retained buffers */
typedef struct {
  void *context;
  void (*video)(void *context, uint64_t generation, const vt_video *frame);
  void (*audio)(void *context, uint64_t generation, const vt_audio *block);
  uint64_t generation;
  void (*notice)(void *context, uint64_t generation, vt_notice_level level,
                 const char *message);
} vt_outputs;

/* calls run on the app thread using a monotonic clock in nanoseconds;
 * open, describe, reset_seat and step return zero on success; a failed open
 * releases acquired resources; the host authorizes input before calling input
 */
typedef struct {
  uint32_t version;
  int (*open)(const vt_config *, const vt_outputs *, vt_app **);
  int (*describe)(vt_app *, vt_manifest *);
  bool (*input)(vt_app *, const vt_input *);
  int (*reset_seat)(vt_app *, uint32_t seat);
  /* lease zero revokes the endpoint and clears retained input */
  int (*bind_media)(vt_app *, vt_media_endpoint, uint64_t lease);
  bool (*media)(vt_app *, uint64_t lease, const vt_media_input *);
  int (*step)(vt_app *, uint64_t now_ns, uint64_t *next_wake_ns);
  void (*close)(vt_app *);
  /* optional checkpoint operations; snapshot returns an owned buffer */
  void *(*snapshot)(vt_app *, size_t *length);
  bool (*restore)(vt_app *, const void *, size_t length);
  /* optional live reconfiguration (key=value or app-specific directive) */
  bool (*reconfigure)(vt_app *, const char *config_text);
  /* optional readable fd that wakes the host runner before next_wake_ns */
  int (*wait_fd)(vt_app *);
  /* optional opaque request/reply message; runs on the app thread */
  bool (*message)(vt_app *, const uint8_t *request, size_t request_len,
                  uint8_t *reply, size_t *reply_len);
  /* optional declared-input delivery and reset; runs on the app thread */
  bool (*input_data)(vt_app *, const char *name, uint64_t binding,
                     uint64_t sequence, const uint8_t *data, size_t size);
  void (*input_reset)(vt_app *, const char *name, uint64_t binding);
} vt_app_ops_v1;

#endif
