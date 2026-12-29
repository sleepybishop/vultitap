#ifndef VULTITAP_LAUNCHER_JOIN_CLIENT_H
#define VULTITAP_LAUNCHER_JOIN_CLIENT_H

#include "fabric/join_requests.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*vt_join_pending_cb)(void *ctx, uint32_t req_id,
                                   const char code[VT_JOIN_CODE_SIZE]);

typedef struct {
  vt_join_status status;
  uint32_t req_id;
  bool granted_player;
  char code[VT_JOIN_CODE_SIZE];
  char token[VT_INVITE_TEXT_SIZE];
} vt_join_client_result;

/* submit a pre-admission join request to the verified host's isolated join
 * listener, invoke on_pending once the host acknowledges with the matching
 * request code, and wait until approved, declined, cancelled, or timed out */
bool vt_join_client_request(const vt_host_contact *contact, const char *name,
                            bool want_player, uint64_t timeout_ms,
                            vt_join_pending_cb on_pending, void *pending_ctx,
                            vt_join_client_result *result, char *err,
                            size_t err_cap);

#endif
