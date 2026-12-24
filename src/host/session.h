#ifndef VULTITAP_SESSION_H
#define VULTITAP_SESSION_H

#include "fabric/router.h"

typedef struct vt_session vt_session;

typedef struct {
    const char *id;
    const vt_app_ops_v1 *ops;
    vt_config config;
} vt_catalog_entry;

typedef enum {
    VT_SELECT_OK,
    VT_SELECT_UNKNOWN,
    VT_SELECT_INVALID,
    VT_SELECT_FAILED,
} vt_select_result;

typedef struct {
    uint64_t generation, revision;
    uint64_t leases[VT_MAX_ENDPOINTS]; /* zero for endpoints on a free seat */
    const char *app_id;
    const vt_manifest *manifest;
} vt_session_view;

/* catalog outlives session; calls and output sinks run on one thread */
vt_session *vt_session_create(const vt_catalog_entry *catalog, size_t count);
void vt_session_destroy(vt_session *);
vt_session_view vt_session_status(const vt_session *);
const vt_catalog_entry *vt_session_catalog(const vt_session *, size_t *count);
vt_select_result vt_session_select(vt_session *, const char *id);
int vt_session_step(vt_session *, uint64_t now_ns, uint64_t *next_wake_ns);

bool vt_session_claim(vt_session *, uint64_t owner, uint32_t seat, vt_grant *);
bool vt_session_neutralize(vt_session *, uint64_t owner, const vt_grant *);
bool vt_session_release(vt_session *, uint64_t owner, const vt_grant *);
bool vt_session_input(vt_session *, uint64_t owner, const vt_grant *, const vt_input *);

/* claim is the participant opt-in; media data is borrowed for the call */
bool vt_session_claim_media(vt_session *, uint64_t owner, vt_media_endpoint, vt_media_grant *);
bool vt_session_release_media(vt_session *, uint64_t owner, const vt_media_grant *);
bool vt_session_media(vt_session *, uint64_t owner, const vt_media_grant *, const vt_media_input *);
void vt_session_disconnect(vt_session *, uint64_t owner);

/* take latest queued item; views are borrowed until the next session mutation */
const vt_video *vt_session_take_video(vt_session *, uint64_t *generation);
const vt_audio *vt_session_take_audio(vt_session *, uint64_t *generation);

extern const vt_catalog_entry vt_builtin_catalog[];
extern const size_t vt_builtin_catalog_count;

#endif
