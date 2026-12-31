#ifndef VULTITAP_LAUNCHER_HOSTS_H
#define VULTITAP_LAUNCHER_HOSTS_H

#include "admin/client.h"
#include "client/return_store.h"
#include "fabric/invite_token.h"
#include "fabric/join_requests.h"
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
  /* management credential kept separate from guest return / contacts */
  bool has_profile;
  char role[16]; /* "owner" or "operator" */
  char profile_file[128];
  /* opt-in guest return record for one live host session */
  bool has_return;
  char return_file[128];
  char last_app[VT_INVITE_APP_SIZE];
  char last_profile[VT_INVITE_PROFILE_SIZE];
  /* public verified host contact (VTC1-; zero credentials) */
  bool has_contact;
  char contact_file[128];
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
                   vt_known_host *host_out, vt_admin_reply *status_reply,
                   char *recovery_out, size_t recovery_cap, char *err,
                   size_t err_cap);

/* build full filesystem path to a host's saved guest return record */
bool vt_hosts_return_path(const vt_host_store *store, const vt_known_host *host,
                          char *out, size_t cap);

/* prepare a safe private return file path for a host label (creating
 * <store_dir>/returns with 0700). if a fresh placeholder file is reserved,
 * sets *placeholder_created and writes its ownership token to placeholder_out
 */
bool vt_hosts_prepare_return_path(
    vt_host_store *store, const char *label, char slug_out[VT_HOST_SLUG_MAX],
    char path_out[640], uint8_t placeholder_out[VT_RETURN_PLACEHOLDER_SIZE],
    bool *placeholder_created, char *err, size_t err_cap);

/* index the child's saved guest return and preserve its friendly name */
bool vt_hosts_record_return(vt_host_store *store, const char *slug,
                            const char *label, char *err, size_t err_cap);

/* remove a host's management profile without affecting guest return records */
bool vt_hosts_forget_profile(vt_host_store *store, const char *query, char *err,
                             size_t err_cap);

/* remove a host's guest return record without affecting management profiles */
bool vt_hosts_forget_return(vt_host_store *store, const char *query, char *err,
                            size_t err_cap);
/* remove only if the saved return record still matches expected membership */
bool vt_hosts_forget_return_if_match(vt_host_store *store, const char *query,
                                     const vt_return_record *expected,
                                     bool *removed_out, char *err,
                                     size_t err_cap);

/* public verified host contact (VTC1-) storage */
bool vt_hosts_contact_path(const vt_host_store *store,
                           const vt_known_host *host, char *out, size_t cap);
bool vt_hosts_save_contact(vt_host_store *store, const char *token_or_path,
                           const char *friendly_name, vt_known_host *host_out,
                           char *err, size_t err_cap);
bool vt_hosts_load_contact(const vt_host_store *store,
                           const vt_known_host *host, vt_host_contact *contact,
                           char *err, size_t err_cap);
bool vt_hosts_forget_contact(vt_host_store *store, const char *query, char *err,
                             size_t err_cap);

#endif
