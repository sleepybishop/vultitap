#ifndef VULTITAP_QLINQ_SESSION_H
#define VULTITAP_QLINQ_SESSION_H

#include "host/session.h"
#include "qlinq.h"

#define VT_NET_APP_ID_MAX 63

enum { VT_NET_REQUEST_SIZE = 72, VT_NET_DECISION_SIZE = 44 };

typedef enum { VT_NET_CLAIM = 1, VT_NET_INPUT, VT_NET_RELEASE } vt_net_operation;

typedef struct {
    vt_net_operation operation;
    uint64_t participant, id;
    vt_grant grant;
    vt_input input;
} vt_net_request;

typedef struct {
    uint64_t participant, id;
    vt_grant grant;
    bool accepted;
} vt_net_decision;

typedef struct {
    uint64_t generation;
    char app_id[VT_NET_APP_ID_MAX + 1];
    vt_manifest manifest;
} vt_net_state;

typedef struct vt_net_host vt_net_host;

extern const qlinq_stream_config_t vt_net_state_stream, vt_net_request_stream;
extern const qlinq_stream_config_t vt_net_video_stream, vt_net_audio_stream;

/* QLINQ context and app session are borrowed and must outlive the host */
vt_net_host *vt_net_host_open(qlinq_context_t *, const qlinq_endpoint_config_t *, vt_session *);
/* invite listener grants playback only to every admitted peer */
vt_net_host *vt_net_host_open_invites(qlinq_context_t *, const qlinq_endpoint_config_t *,
                                     vt_session *, qlinq_admission_callback_t, void *user_data);
void vt_net_host_close(vt_net_host *);
void vt_net_host_event(vt_net_host *, const qlinq_event_t *);
int vt_net_host_publish(vt_net_host *);

void vt_net_encode_request(uint8_t [VT_NET_REQUEST_SIZE], const vt_net_request *);
bool vt_net_decode_decision(const qlinq_record_t *, vt_net_decision *);
bool vt_net_decode_state(const qlinq_record_t *, vt_net_state *);
/* participant displays media only after it has the matching app snapshot */
bool vt_net_media_current(const vt_net_state *, const qlinq_event_t *);

#endif
