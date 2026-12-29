#ifndef VULTITAP_LAUNCHER_HOSTS_H
#define VULTITAP_LAUNCHER_HOSTS_H

#include "fabric/invite_token.h"
#include "host/provision.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  VT_LAUNCHER_MAX_HOSTS = 32,
  VT_HOST_SLUG_MAX = 64,
  VT_HOST_NAME_MAX = 64,
};

typedef struct {
  char slug[VT_HOST_SLUG_MAX];
  char name[VT_HOST_NAME_MAX];
  char device_id[VT_DEVICE_ID_SIZE];
  char address[VT_INVITE_ADDRESS_SIZE];
  char tls_name[VT_INVITE_NAME_SIZE];
  uint16_t port;
  /* management credential kept separate from future guest return / contacts */
  bool has_profile;
  char role[16]; /* "owner" or "operator" */
  char profile_file[128];
} vt_known_host;

typedef struct {
  char store_dir[512];
  vt_known_host entries[VT_LAUNCHER_MAX_HOSTS];
  size_t count;
} vt_host_store;

/* resolve default or overridden launcher config directory */
bool vt_hosts_resolve_dir(const char *override_dir, char *out, size_t cap);

/* load known hosts from <store_dir>/hosts.ini (empty store if missing) */
bool vt_hosts_load(const char *store_dir, vt_host_store *store, char *err,
                   size_t err_cap);

/* atomically save known hosts to <store_dir>/hosts.ini (mode 0600) */
bool vt_hosts_save(const vt_host_store *store, char *err, size_t err_cap);

/* find a host by slug, friendly name, or verified device_id */
vt_known_host *vt_hosts_find(vt_host_store *store, const char *query);
const vt_known_host *vt_hosts_find_const(const vt_host_store *store,
                                         const char *query);

/* build full filesystem path to a host's private admin profile */
bool vt_hosts_profile_path(const vt_host_store *store,
                           const vt_known_host *host, char *out, size_t cap);

/* load a host's saved vt_admin_profile */
bool vt_hosts_load_profile(const vt_host_store *store,
                           const vt_known_host *host, vt_admin_profile *profile,
                           char *err, size_t err_cap);

/* redeem a VTA1 token or .vtp file, save private profile, and record the
 * verified host in hosts.ini */
bool vt_hosts_pair(vt_host_store *store, const char *token_or_path,
                   const char *friendly_name, uint64_t timeout_ms,
                   vt_known_host *host_out, char *status_reply,
                   size_t status_cap, char *recovery_out, size_t recovery_cap,
                   char *err, size_t err_cap);

/* remove a host's management profile without affecting other record types */
bool vt_hosts_forget_profile(vt_host_store *store, const char *query, char *err,
                             size_t err_cap);

#endif
