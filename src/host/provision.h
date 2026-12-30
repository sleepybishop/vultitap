#ifndef VULTITAP_PROVISION_H
#define VULTITAP_PROVISION_H

#include "fabric/invite.h"
#include "platform/file.h"
#include "qlinq.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  VT_OPERATOR_CAPACITY = 16,
  VT_OPERATOR_MAX_PEERS = 8,
  VT_PAIR_CAPACITY = 8,
  VT_OPERATOR_KEY_SIZE = 32,
  VT_OPERATOR_AUTH_PAIR_SIZE = 4 + VT_OPERATOR_KEY_SIZE * 2,
  VT_OPERATOR_AUTH_KEY_SIZE = 4 + VT_OPERATOR_KEY_SIZE,
  VT_DEVICE_ID_SIZE = 33,
  VT_ADMIN_MSGPACK_PREFIX = 1, /* by itself, query remote reply format */
};

extern const qlinq_stream_config_t vt_net_admin_request_stream,
    vt_net_admin_response_stream;

typedef struct {
  char state_dir[512];
  char device_id[VT_DEVICE_ID_SIZE];
  char bind_address[64];
  char advertise_address[64];
  char tls_name[VT_INVITE_NAME_SIZE];
  uint16_t port;
  char cert_path[512];
  char key_path[512];
  char trust_path[512];
  char catalog_path[512];
  char control_socket[512];
  char storage_root[512];
  char default_app[VT_INVITE_APP_SIZE];
  bool display_enabled;
  char waiting_bin[512];
  char display_driver[64];
} vt_host_profile;

typedef struct {
  uint32_t id;
  uint32_t peers[VT_OPERATOR_MAX_PEERS];
  size_t peer_count;
  bool active;
  bool owner;
  char name[VT_INVITE_NICK_SIZE];
  uint8_t key[VT_OPERATOR_KEY_SIZE];
} vt_operator_entry;

typedef struct {
  uint32_t id;
  uint64_t expires_ns;
  bool owner;
  char name[VT_INVITE_NICK_SIZE];
  uint8_t token[VT_OPERATOR_KEY_SIZE];
} vt_pair_entry;

typedef struct {
  char store_path[512];
  bool sync_pending;
  vt_invite profile; /* host address, port, tls_name, trust cert for VTA1 */
  vt_operator_entry entries[VT_OPERATOR_CAPACITY];
  vt_pair_entry pending[VT_PAIR_CAPACITY];
  uint32_t next_operator;
  uint32_t next_pair;
  uint32_t evicted_peers[VT_OPERATOR_CAPACITY];
  size_t evicted_count;
} vt_operators;

/* acquire before reading host.conf; close after the host and its workers exit
 */
int vt_provision_lock_dir(const char *state_dir, char *err, size_t err_cap);

/* initialize/load persisted state directory, device identity and TLS cert */
bool vt_provision_init_dir(const char *state_dir, vt_host_profile *profile,
                           char *err, size_t err_cap);
bool vt_provision_load_profile(const char *path, vt_host_profile *profile,
                               char *err, size_t err_cap);
vt_write_result vt_provision_save_profile(const char *path,
                                          const vt_host_profile *profile,
                                          char *err, size_t err_cap);

/* operator pairing and persistent trust store */
bool vt_operators_init(vt_operators *, const char *store_path,
                       const char *address, uint16_t port, const char *tls_name,
                       const char *trust_file);
bool vt_operators_create_pair_role(vt_operators *, const char *name, bool owner,
                                   uint64_t lifetime_ns, uint64_t now_ns,
                                   char text[VT_INVITE_TEXT_SIZE],
                                   uint32_t *pair_id);
bool vt_operators_is_owner(const vt_operators *, uint32_t operator_id);
bool vt_operators_decode_pair(const char *text, vt_invite *out);
bool vt_operators_read_pair(const char *path, vt_invite *out);
bool vt_operators_is_auth(const uint8_t *credential, size_t size);
bool vt_operators_admit(vt_operators *, uint32_t peer_id,
                        const uint8_t *credential, size_t size,
                        uint64_t now_ns);
const vt_operator_entry *vt_operators_find_peer(const vt_operators *,
                                                uint32_t peer_id);
void vt_operators_detach(vt_operators *, uint32_t peer_id);
bool vt_operators_revoke(vt_operators *, uint32_t operator_id,
                         uint32_t live_peers[VT_OPERATOR_MAX_PEERS],
                         size_t *live_count);
uint32_t vt_operators_take_evicted(vt_operators *);
void vt_operators_clear(vt_operators *);

/* client-side persisted operator profile */
typedef struct {
  char address[VT_INVITE_ADDRESS_SIZE];
  char tls_name[VT_INVITE_NAME_SIZE];
  uint16_t port;
  uint8_t key[VT_OPERATOR_KEY_SIZE];
  uint8_t trust[VT_INVITE_TRUST_SIZE];
  size_t trust_size;
  /* Optional connection pin; profile serialization stays compatible. */
  uint8_t peer_spki_sha256[32];
  bool has_peer_pin;
} vt_admin_profile;

bool vt_admin_profile_save(const char *path, const vt_admin_profile *);
bool vt_admin_profile_load(const char *path, vt_admin_profile *);

#endif
