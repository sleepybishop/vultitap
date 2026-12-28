#ifndef VULTITAP_CLIENT_STREAMS_H
#define VULTITAP_CLIENT_STREAMS_H
#include "client/runtime.h"

/* internal, driven exclusively outside QLINQ callbacks */
typedef struct vt_client_streams vt_client_streams;
vt_client_streams *vt_streams_create(const vt_client_config *);
void vt_streams_destroy(vt_client_streams *);
void vt_streams_reset(vt_client_streams *);
void vt_streams_ready(vt_client_streams *, vt_client_runtime *,
                      uint32_t peer_id, bool reserve_audio);
void vt_streams_sync(vt_client_streams *, vt_client_runtime *, bool announced);
bool vt_streams_set(vt_client_streams *, vt_client_runtime *,
                    const vt_stream_intent *, size_t count);
size_t vt_streams_health(vt_client_streams *, vt_client_display_health *,
                         size_t, uint64_t now);
void vt_streams_health_reset_window(vt_client_streams *);
bool vt_streams_playable(const vt_client_streams *);
/* a transport callback may record pressure, but cannot close a stream */
typedef enum {
  VT_DEFER_NORMAL,
  VT_DEFER_ORDERED,
  VT_DEFER_OVERRUN
} vt_defer_result;
vt_defer_result vt_streams_defer_data(vt_client_streams *,
                                      const qlinq_event_t *, bool full);
void vt_streams_flush_overruns(vt_client_streams *, vt_client_runtime *);
bool vt_streams_receive(vt_client_streams *, vt_client_runtime *,
                        const qlinq_event_t *, uint8_t *scratch);
void vt_client_note_stream_video(vt_client_runtime *, uint64_t sequence,
                                 size_t payload_bytes);
#endif
