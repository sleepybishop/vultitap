#ifndef VULTITAP_IPC_CODEC_H
#define VULTITAP_IPC_CODEC_H

#include "fabric/discovery.h"
#include "ipc/record.h"

enum {
  VT_IPC_INPUT_SIZE = 32,
  VT_IPC_INPUT_MAX = 40,
};
void vt_ipc_encode_input(uint8_t bytes[32], const vt_input *);
bool vt_ipc_decode_input(const uint8_t bytes[32], vt_input *);
size_t vt_ipc_encode_input_ex(uint8_t bytes[VT_IPC_INPUT_MAX],
                              const vt_input *);
bool vt_ipc_decode_input_ex(const uint8_t *bytes, size_t len, vt_input *);
/* network session advertises common fields; local helper manifest always
 * includes additional app capabilities */
enum {
  VT_SESSION_MANIFEST_MAX = 24 + 12 * VT_MAX_ENDPOINTS,
  VT_IPC_MANIFEST_MAX = VT_SESSION_MANIFEST_MAX + 10 + VT_PROFILE_MAX - 1,
  VT_IPC_SHM_SLOTS = 3,
  VT_IPC_SHM_HEADER_BYTES = 64,
};
size_t vt_encode_session_manifest(uint8_t *, const vt_manifest *);
bool vt_decode_session_manifest(const uint8_t *, size_t length, vt_manifest *);
size_t vt_ipc_encode_manifest(uint8_t *, size_t capacity, const vt_manifest *);
size_t vt_ipc_encode_manifest_ex(uint8_t *, size_t capacity,
                                 const vt_manifest *, bool video_shm);
bool vt_ipc_decode_manifest(const uint8_t *, size_t length, vt_manifest *);
bool vt_ipc_decode_manifest_ex(const uint8_t *, size_t length, vt_manifest *,
                               bool *video_shm);

size_t vt_ipc_encode_open(uint8_t *, size_t capacity, const vt_config *);
typedef struct {
  uint32_t width, height;
  bool manual_clock;
  char app_id[64];
  char save_dir[512];
  char *config_text; /* owned by caller; NULL if empty */
} vt_ipc_open;
bool vt_ipc_decode_open(const uint8_t *, size_t length, vt_ipc_open *);

bool vt_ipc_encode_video(vt_ipc_tx *, uint64_t generation, uint64_t lease,
                         const vt_video *);
bool vt_ipc_encode_video_shm(vt_ipc_tx *, uint64_t generation, uint32_t slot,
                             const vt_video *);
bool vt_ipc_encode_audio(vt_ipc_tx *, uint64_t generation, uint64_t lease,
                         const vt_audio *);
bool vt_ipc_decode_video(const vt_ipc_rx *, const vt_manifest *, uint16_t *,
                         vt_video *);
bool vt_ipc_decode_video_ex(const vt_ipc_rx *, const vt_manifest *, uint16_t *,
                            size_t pixels_cap, vt_video *);
bool vt_ipc_decode_video_yuv(const vt_ipc_rx *, const vt_manifest *, uint8_t *,
                             size_t yuv_cap, vt_video *);
bool vt_ipc_decode_video_shm(const vt_ipc_rx *, const vt_manifest *,
                             uint32_t slot_count, uint32_t *slot, vt_video *);
bool vt_ipc_decode_video_h264(const vt_ipc_rx *, const vt_manifest *,
                              vt_video *);
bool vt_ipc_decode_audio(const vt_ipc_rx *, int16_t *, vt_audio *);

bool vt_ipc_encode_streams_declare(vt_ipc_tx *, uint64_t generation,
                                   const vt_stream_offer *, size_t count);
bool vt_ipc_encode_catalog_declare(vt_ipc_tx *, uint64_t generation,
                                   const vt_stream_catalog *);
bool vt_ipc_encode_stream_sample(vt_ipc_tx *, uint64_t generation,
                                 uint32_t slot, uint64_t sequence,
                                 uint64_t pts_ns, bool keyframe,
                                 const void *data, size_t size);
bool vt_ipc_decode_stream_sample(const vt_ipc_rx *, uint32_t *slot,
                                 uint64_t *sequence, uint64_t *pts_ns,
                                 bool *keyframe, const uint8_t **data,
                                 size_t *size);
bool vt_ipc_encode_notice(vt_ipc_tx *, uint64_t generation,
                          vt_notice_level level, const char *message);
bool vt_ipc_decode_notice(const vt_ipc_rx *, vt_notice_level *level,
                          char *message, size_t capacity);

#endif
