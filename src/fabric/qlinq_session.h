#ifndef VULTITAP_QLINQ_SESSION_H
#define VULTITAP_QLINQ_SESSION_H

#include "fabric/join_requests.h"
#include "fabric/outputs.h"
#include "fabric/qlinq_protocol.h"
#include "host/provision.h"
#include "host/session.h"

#include <stdio.h>

typedef struct {
  char codec[16];
  unsigned video_fps_cap;
  unsigned h264_bitrate_kbps;
  double video_fps, bitrate_mbps;
  bool adapt_enabled;
  unsigned adapt_level;
  uint64_t adapt_step_downs;
  uint64_t adapt_recoveries;
  size_t online_count;
  vt_net_roster roster;
  vt_net_delivery_stats delivery;
} vt_net_host_info;

typedef struct vt_net_host vt_net_host;

/* QLINQ context and app session are borrowed and must outlive the host */
vt_net_host *vt_net_host_open(qlinq_context_t *,
                              const qlinq_endpoint_config_t *, vt_session *);
/* invite membership storage is borrowed for the lifetime of the listener */
vt_net_host *vt_net_host_open_invites(qlinq_context_t *,
                                      const qlinq_endpoint_config_t *,
                                      vt_session *, vt_invites *);
#define VT_NET_ADMIN_DEFERRED ((size_t)-1)

typedef size_t (*vt_net_admin_handler)(void *context, uint32_t operator_id,
                                       const char *operator_name,
                                       const char *command, uint8_t *reply,
                                       size_t reply_cap);
void vt_net_host_set_operators(vt_net_host *, vt_operators *,
                               vt_net_admin_handler, void *context);
bool vt_net_host_current_admin_request(const vt_net_host *, uint32_t *peer_id,
                                       uint64_t *req_id);
void vt_net_host_send_admin_reply(vt_net_host *, uint32_t peer_id,
                                  uint64_t req_id, const uint8_t *reply,
                                  size_t reply_len);
void vt_net_host_revoke_local_observer(vt_net_host *);
bool vt_net_host_revoke_operator(vt_net_host *, uint32_t operator_id);
bool vt_net_host_remove_member(vt_net_host *, uint32_t member_id);
bool vt_net_host_release_seat(vt_net_host *, uint32_t seat);
bool vt_net_host_release_member_seat(vt_net_host *, uint32_t member_id);
bool vt_net_host_revoke_input(vt_net_host *, uint64_t binding);
bool vt_net_host_set_nickname(vt_net_host *, uint32_t member_id,
                              const char *nickname);
void vt_net_host_get_info(const vt_net_host *, vt_net_host_info *);
uint16_t vt_net_host_local_port(const vt_net_host *);
bool vt_net_host_get_delivery_stats(const vt_net_host *,
                                    vt_net_delivery_stats *);
/* start from the accepted shutdown callback; poll between QLINQ service
 * calls for up to one second while the requester's reply drains */
void vt_net_host_begin_shutdown(vt_net_host *);
bool vt_net_host_shutdown_pending(vt_net_host *);
void vt_net_host_close(vt_net_host *);
void vt_net_host_event(vt_net_host *, const qlinq_event_t *);
/* apply due seat deadlines and return the next monotonic wake time */
uint64_t vt_net_host_expire_inputs(vt_net_host *, uint64_t now_ns);
/* Earliest blocked subscriber retry, monotonic ns or UINT64_MAX. */
uint64_t vt_net_host_retry_at(const vt_net_host *);
vt_outputs_net *vt_net_host_outputs(vt_net_host *);
int vt_net_host_publish(vt_net_host *);
/* the caller owns the optional JSONL trace file */
void vt_net_host_set_trace(vt_net_host *, FILE *);
void vt_net_host_set_video_fps(vt_net_host *, unsigned fps);
void vt_net_host_set_adapt(vt_net_host *, bool enabled);
void vt_net_host_checkpoint_loaded(vt_net_host *, uint64_t floor_ns);
bool vt_net_host_video_pending(vt_net_host *);

/* isolated pre-admission join-request endpoint (off by default) */
bool vt_net_host_set_join_requests(vt_net_host *, bool enabled, uint16_t port);
bool vt_net_host_join_requests_enabled(const vt_net_host *,
                                       uint16_t *join_port_out);
size_t vt_net_host_list_join_requests(vt_net_host *, vt_join_request_entry *out,
                                      size_t cap);
bool vt_net_host_approve_join_request(vt_net_host *, uint32_t req_id,
                                      bool grant_player, char *err,
                                      size_t err_cap);
bool vt_net_host_decline_join_request(vt_net_host *, uint32_t req_id, char *err,
                                      size_t err_cap);

#endif
