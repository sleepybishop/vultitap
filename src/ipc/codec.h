#ifndef VULTITAP_IPC_CODEC_H
#define VULTITAP_IPC_CODEC_H

#include "ipc/wire.h"

void vt_ipc_encode_input(uint8_t bytes[32], const vt_input *);
bool vt_ipc_decode_input(const uint8_t bytes[32], vt_input *);
size_t vt_ipc_encode_manifest(uint8_t *, const vt_manifest *);
bool vt_ipc_decode_manifest(const uint8_t *, size_t length, vt_manifest *);

bool vt_ipc_encode_video(vt_ipc_tx *, uint64_t generation, uint64_t lease,
                         const vt_video *);
bool vt_ipc_encode_audio(vt_ipc_tx *, uint64_t generation, uint64_t lease,
                         const vt_audio *);
bool vt_ipc_decode_video(const vt_ipc_rx *, const vt_manifest *, uint16_t *,
                         vt_video *);
bool vt_ipc_decode_audio(const vt_ipc_rx *, int16_t *, vt_audio *);

#endif
