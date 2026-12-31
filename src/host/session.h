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
  VT_SELECT_BUSY,
  VT_SELECT_PENDING,
  VT_SELECT_VERIFYING,
} vt_select_result;

typedef struct {
  char app_id[64];
  uint64_t generation;
  const char *result;
  char error[160];
} vt_selection_status;

typedef enum {
  VT_CHECKPOINT_OK,
  VT_CHECKPOINT_PENDING,
  VT_CHECKPOINT_UNAVAILABLE,
  VT_CHECKPOINT_FAILED,
} vt_checkpoint_result;

typedef struct {
  uint64_t generation, revision;
  uint64_t leases[VT_MAX_ENDPOINTS]; /* zero for endpoints on a free seat */
  const char *app_id;
  const struct vt_app_def *definition;
  const vt_manifest *manifest;
  struct vt_stream_source *streams;
  bool switching;
} vt_session_view;

typedef struct {
  uint64_t steps, step_ns, late_ns_max, video_replaced, audio_dropped,
      input_dropped;
} vt_app_thread_stats;

/* catalog outlives the session unless ref-counted via vt_session_set_catalog */
vt_session *vt_session_create(const vt_catalog_entry *catalog, size_t count);
void vt_session_destroy(vt_session *);
/* atomically replace the catalog while pinning any active app or switch job */
void vt_session_set_catalog(vt_session *, const vt_catalog_entry *catalog,
                            size_t count, void *catalog_owner,
                            void (*retain)(void *), void (*release)(void *));
/* resolve an available definition from a pinned catalog revision */
typedef vt_select_result (*vt_catalog_resolver)(void *, const char *,
                                                bool async,
                                                const struct vt_app_def **);
void vt_session_set_catalog_resolver(vt_session *, vt_catalog_resolver);
/* enable before selecting an app; the caller owns the wake write fd */
void vt_session_use_app_thread(vt_session *, int wake_fd);
vt_app_thread_stats vt_session_app_stats(const vt_session *);
bool vt_session_audio_pending(const vt_session *);
vt_session_view vt_session_status(const vt_session *);
vt_selection_status vt_session_selection_status(const vt_session *);
/* preflight errors must be path-free string literals, or NULL for default */
void vt_session_selection_rejected(vt_session *, const char *, vt_select_result,
                                   const char *error);
const vt_catalog_entry *vt_session_catalog(const vt_session *, size_t *count);
vt_select_result vt_session_select(vt_session *, const char *id);
/* interactive selection retires the old generation immediately; with a
 * worker, close and open run in order off the service thread */
vt_select_result vt_session_select_begin(vt_session *, const char *id);
bool vt_session_select_take(vt_session *, const char **id, vt_select_result *);
/* unload the active app and return to idle without closing the session */
bool vt_session_unload(vt_session *);
/* apply live configuration to the active app if supported */
bool vt_session_reconfigure(vt_session *, const char *config_text);
bool vt_session_reconfigure_available(const vt_session *);
bool vt_session_reconfigure_start(vt_session *, const char *config_text);
bool vt_session_reconfigure_take(vt_session *, bool *ok);
bool vt_session_reconfigure_defer(vt_session *, const char *config_text);
bool vt_session_reconfigure_keyframe_defer(vt_session *, uint64_t binding,
                                           size_t fallback_slot);
/* send an opaque request/reply message to the active app if supported */
bool vt_session_message(vt_session *, const uint8_t *request,
                        size_t request_len, uint8_t *reply, size_t *reply_len);
bool vt_session_message_available(const vt_session *);
bool vt_session_message_threaded(const vt_session *);
bool vt_session_message_start(vt_session *, const uint8_t *, size_t);
bool vt_session_message_take(vt_session *, uint8_t *, size_t *, bool *);
/* pop the next app-emitted diagnostic notice, if any */
bool vt_session_take_notice(vt_session *, vt_notice_level *level, char *message,
                            size_t capacity);
/* with an app worker, completion is delivered via its wake fd */
vt_checkpoint_result vt_session_checkpoint(vt_session *, const char *path,
                                           bool load);
bool vt_session_checkpoint_take(vt_session *, vt_checkpoint_result *);
uint64_t vt_session_checkpoint_floor(const vt_session *);
/* Borrow the inline app's readable fd for poll. Only step may consume it. */
int vt_session_wait_fd(const vt_session *);
int vt_session_step(vt_session *, uint64_t now_ns, uint64_t *next_wake_ns);

bool vt_session_claim(vt_session *, uint64_t owner, uint32_t seat, vt_grant *);
bool vt_session_neutralize(vt_session *, uint64_t owner, const vt_grant *);
/* send neutral control states without calling reset_seat (keeps media live) */
bool vt_session_neutralize_inputs(vt_session *, uint64_t owner,
                                  const vt_grant *, const uint8_t *held_keys,
                                  size_t held_key_bytes);
bool vt_session_release(vt_session *, uint64_t owner, const vt_grant *);
/* apply multiple changes to one endpoint at one input sequence */
bool vt_session_inputs(vt_session *, uint64_t owner, const vt_grant *,
                       const vt_input *, size_t count);
bool vt_session_input(vt_session *, uint64_t owner, const vt_grant *,
                      const vt_input *);

/* claim is the participant opt-in; media data is borrowed for the call */
bool vt_session_claim_media(vt_session *, uint64_t owner, vt_media_endpoint,
                            vt_media_grant *);
bool vt_session_release_media(vt_session *, uint64_t owner,
                              const vt_media_grant *);
bool vt_session_media(vt_session *, uint64_t owner, const vt_media_grant *,
                      const vt_media_input *);
/* per-seat media delivery for apps with manifest.multi_media */
bool vt_session_media_seat(vt_session *, const vt_grant *,
                           const vt_media_input *);

/* generalized per-binding declared input grants */
void vt_session_sync_inputs(vt_session *, const vt_input_offer *inputs,
                            size_t count, vt_input_revoked_fn on_removed,
                            void *context);
bool vt_session_claim_input(vt_session *, uint64_t owner, uint64_t binding,
                            uint64_t now_ns, vt_binding_grant *);
bool vt_session_release_input(vt_session *, uint64_t owner,
                              const vt_binding_grant *);
bool vt_session_revoke_input(vt_session *, uint64_t binding,
                             uint64_t *prev_owner,
                             vt_binding_grant *prev_grant);
bool vt_session_input_data(vt_session *, uint64_t owner,
                           const vt_binding_grant *, uint64_t sequence,
                           const uint8_t *data, size_t size, uint64_t now_ns);
bool vt_session_find_input(const vt_session *, uint64_t binding,
                           vt_input_offer *offer_out);
uint64_t vt_session_expire_input_grants(vt_session *, uint64_t now_ns,
                                        vt_input_revoked_fn on_expired,
                                        void *context);
void vt_session_disconnect(vt_session *, uint64_t owner);

/* take latest queued item; views are borrowed until the next session mutation
 */
const vt_video *vt_session_take_video(vt_session *, uint64_t *generation);
bool vt_session_take_encoded_overflow(vt_session *);
const vt_audio *vt_session_take_audio(vt_session *, uint64_t *generation);

bool vt_catalog_executable_available(const char *path);

#endif
