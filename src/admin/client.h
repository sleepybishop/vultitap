#ifndef VULTITAP_ADMIN_CLIENT_H
#define VULTITAP_ADMIN_CLIENT_H

#include "host/provision.h"
#include "qlinq.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  VT_ADMIN_DEFAULT_TIMEOUT_MS = 8000,
  VT_ADMIN_REPLY_MAX = 16386,
};

/* build QLINQ endpoint config for an operator profile and auth payload */
qlinq_endpoint_config_t
vt_admin_endpoint_config(const vt_admin_profile *profile, const uint8_t *auth,
                         size_t auth_size, unsigned idle_ms);

/* build the standard VTAD auth payload for a saved operator profile */
void vt_admin_profile_auth(const vt_admin_profile *profile,
                           uint8_t auth[VT_OPERATOR_AUTH_KEY_SIZE]);

/* check whether a host JSON reply indicates success */
bool vt_admin_reply_ok(const char *reply);

/* quote and join argv[start..argc-1] into one admin command line */
bool vt_admin_join_args(int argc, char *const argv[], int start, char *out,
                        size_t cap);

/* compute lowercase hex SHA-256 and byte count of a regular local file */
bool vt_admin_hash_file(const char *path, char sha_hex[65],
                        uint64_t *bytes_out);

/* execute one command on a local AF_UNIX owner socket (retrying checking);
 * returns true when a host reply was received in reply (even if ok:false) */
bool vt_admin_exec_local(const char *socket_path, const char *command,
                         uint64_t timeout_ms, char *reply, size_t reply_cap,
                         char *err, size_t err_cap);

/* execute one command over QLINQ with explicit auth bytes (VTAD or VTOP);
 * returns true when a host reply was received in reply (even if ok:false) */
bool vt_admin_exec_qlinq_auth(const vt_admin_profile *profile,
                              const uint8_t *auth, size_t auth_size,
                              const char *command, uint64_t timeout_ms,
                              char *reply, size_t reply_cap,
                              bool *connected_out, char *err, size_t err_cap);

/* execute one command over QLINQ using a saved operator profile */
bool vt_admin_exec_profile(const vt_admin_profile *profile, const char *command,
                           uint64_t timeout_ms, char *reply, size_t reply_cap,
                           char *err, size_t err_cap);

/* redeem a VTA1 token or .vtp file and atomically save profile_path;
 * if finalization fails after connecting, writes the recovery path to
 * recovery_out */
bool vt_admin_pair(const char *token_or_path, const char *profile_path,
                   uint64_t timeout_ms, char *reply, size_t reply_cap,
                   char *recovery_out, size_t recovery_cap, char *err,
                   size_t err_cap);

#endif
