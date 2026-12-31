#ifndef VULTITAP_APP_RUNNER_H
#define VULTITAP_APP_RUNNER_H

#include "host/session.h"

typedef struct vt_app_runner vt_app_runner;
typedef bool (*vt_manifest_validator)(const vt_catalog_entry *,
                                      const vt_manifest *);

/* the session still owns routing; all adapter calls stay on the runner thread
 */
vt_app_runner *vt_app_runner_open(const vt_catalog_entry *, uint64_t generation,
                                  int wake_fd, vt_manifest_validator,
                                  vt_manifest *);
vt_app_runner *vt_app_runner_open_ex(const vt_catalog_entry *,
                                     uint64_t generation, int wake_fd,
                                     vt_manifest_validator, vt_manifest *,
                                     char *err, size_t err_cap);
void vt_app_runner_close(vt_app_runner *);
void vt_app_runner_close_notices(vt_app_runner *,
                                 void (*receive)(void *, vt_notice_level,
                                                 const char *),
                                 void *context);
bool vt_app_runner_failed(vt_app_runner *);
bool vt_app_runner_inputs(vt_app_runner *, const vt_input *, size_t count);
bool vt_app_runner_reset(vt_app_runner *, uint32_t seat);
void vt_app_runner_set_seat_lease(vt_app_runner *, uint32_t seat,
                                  uint64_t lease);
bool vt_app_runner_bind_media(vt_app_runner *, vt_media_endpoint,
                              uint64_t lease);
bool vt_app_runner_media(vt_app_runner *, uint64_t lease,
                         const vt_media_input *);
bool vt_app_runner_checkpoint(vt_app_runner *, void **data, size_t *length,
                              bool load, uint64_t *restored_ns);
typedef bool (*vt_reconfig_resolve)(void *context, uint64_t generation,
                                    uint64_t binding, char *buf, size_t cap);
bool vt_app_runner_reconfigure(vt_app_runner *, const char *config_text);
bool vt_app_runner_reconfigure_start(vt_app_runner *, const char *config_text);
bool vt_app_runner_reconfigure_take(vt_app_runner *, bool *ok);
bool vt_app_runner_reconfigure_defer(vt_app_runner *, const char *config_text);
bool vt_app_runner_reconfigure_defer_resolved(vt_app_runner *, uint64_t binding,
                                              vt_reconfig_resolve,
                                              void *context);
bool vt_app_runner_message(vt_app_runner *, const uint8_t *request,
                           size_t request_len, uint8_t *reply,
                           size_t *reply_len);
bool vt_app_runner_message_start(vt_app_runner *, const uint8_t *, size_t);
bool vt_app_runner_message_take(vt_app_runner *, uint8_t *, size_t *, bool *);
bool vt_app_runner_input_data(vt_app_runner *, uint64_t owner,
                              const vt_binding_grant *, const char *name,
                              uint64_t sequence, const uint8_t *data,
                              size_t size, uint64_t now_ns);
bool vt_app_runner_take_input_ack(vt_app_runner *, uint64_t *generation,
                                  uint64_t *owner, vt_binding_grant *grant,
                                  uint64_t *updated_ns);
bool vt_app_runner_input_reset(vt_app_runner *, const char *name,
                               uint64_t binding);
bool vt_app_runner_take_notice(vt_app_runner *, vt_notice_level *level,
                               char *message, size_t capacity);
const vt_video *vt_app_runner_take_video(vt_app_runner *);
bool vt_app_runner_take_encoded_overflow(vt_app_runner *);
const vt_audio *vt_app_runner_take_audio(vt_app_runner *);
bool vt_app_runner_audio_pending(vt_app_runner *);
vt_app_thread_stats vt_app_runner_get_stats(vt_app_runner *);

#endif
