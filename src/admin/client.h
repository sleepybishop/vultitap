#ifndef VULTITAP_ADMIN_CLIENT_H
#define VULTITAP_ADMIN_CLIENT_H

#include "host/provision.h"
#include "qlinq.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum {
  VT_ADMIN_DEFAULT_TIMEOUT_MS = 8000,
  VT_ADMIN_REPLY_MAX = 16384,
};

typedef struct {
  uint8_t bytes[VT_ADMIN_REPLY_MAX];
  size_t len;
} vt_admin_reply;

/* build QLINQ endpoint config for an operator profile and auth payload */
qlinq_endpoint_config_t
vt_admin_endpoint_config(const vt_admin_profile *profile, const uint8_t *auth,
                         size_t auth_size, unsigned idle_ms);

/* build the standard VTAD auth payload for a saved operator profile */
void vt_admin_profile_auth(const vt_admin_profile *profile,
                           uint8_t auth[VT_OPERATOR_AUTH_KEY_SIZE]);

/* inspect or render a host MsgPack reply */
bool vt_admin_reply_ok(const vt_admin_reply *reply);
bool vt_admin_reply_print_json(const vt_admin_reply *reply, FILE *out);
bool vt_admin_reply_get_str(const vt_admin_reply *reply, const char *key,
                            char *out, size_t cap);
bool vt_admin_reply_get_bool(const vt_admin_reply *reply, const char *key,
                             bool *out);
bool vt_admin_reply_get_u64(const vt_admin_reply *reply, const char *key,
                            uint64_t *out);

/* quote and join argv[start..argc-1] into one admin command line */
bool vt_admin_join_args(int argc, char *const argv[], int start, char *out,
                        size_t cap);

/* execute one command on a local AF_UNIX owner socket (retrying checking);
 * returns true when a host reply was received in reply (even if ok:false) */
bool vt_admin_exec_local(const char *socket_path, const char *command,
                         uint64_t timeout_ms, vt_admin_reply *reply, char *err,
                         size_t err_cap);

/* execute one command over QLINQ with explicit auth bytes (VTAD or VTOP);
 * returns true when a host reply was received in reply (even if ok:false) */
bool vt_admin_exec_qlinq_auth(const vt_admin_profile *profile,
                              const uint8_t *auth, size_t auth_size,
                              const char *command, uint64_t timeout_ms,
                              vt_admin_reply *reply, bool *connected_out,
                              char *err, size_t err_cap);

/* execute one command over QLINQ using a saved operator profile */
bool vt_admin_exec_profile(const vt_admin_profile *profile, const char *command,
                           uint64_t timeout_ms, vt_admin_reply *reply,
                           char *err, size_t err_cap);

/* redeem a VTA1 token or .vtp file and atomically save profile_path;
 * if finalization fails after connecting, writes the recovery path to
 * recovery_out */
bool vt_admin_pair(const char *token_or_path, const char *profile_path,
                   uint64_t timeout_ms, vt_admin_reply *reply,
                   char *recovery_out, size_t recovery_cap, char *err,
                   size_t err_cap);

#endif
