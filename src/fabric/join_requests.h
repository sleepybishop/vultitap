#ifndef VULTITAP_FABRIC_JOIN_REQUESTS_H
#define VULTITAP_FABRIC_JOIN_REQUESTS_H

#include "fabric/invite.h"
#include "qlinq.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  VT_JOIN_REQ_CAPACITY = 8,
  VT_JOIN_MAX_REQUEST_MS = 300000,
  VT_JOIN_IDLE_MS = VT_JOIN_MAX_REQUEST_MS + 60000,
  VT_JOIN_NONCE_SIZE = 16,
  VT_JOIN_CODE_SIZE = 8, /* "NNN-NNN\0" */
  VT_JOIN_AUTH_SIZE = 4, /* "VTJR" */
  VT_JOIN_PROTO_VERSION = 1,
  VT_JOIN_OP_SUBMIT = 1,
  VT_JOIN_OP_CANCEL = 2,
};

typedef enum {
  VT_JOIN_STATUS_NONE = 0,
  VT_JOIN_STATUS_PENDING = 1,
  VT_JOIN_STATUS_APPROVED = 2,
  VT_JOIN_STATUS_DECLINED = 3,
  VT_JOIN_STATUS_CANCELLED = 4,
  VT_JOIN_STATUS_EXPIRED = 5,
  VT_JOIN_STATUS_RATE_LIMITED = 6,
  VT_JOIN_STATUS_DISABLED = 7,
} vt_join_status;

/* public host contact (VTC1-): endpoint, join port, TLS name, and public trust
 * PEM; carries zero admission or management credentials */
typedef struct {
  char address[VT_INVITE_ADDRESS_SIZE];
  char tls_name[VT_INVITE_NAME_SIZE];
  uint16_t port;
  uint16_t join_port;
  uint8_t trust[VT_INVITE_TRUST_SIZE];
  size_t trust_size;
} vt_host_contact;

typedef struct {
  uint32_t id;
  uint32_t peer_id;
  uint8_t nonce[VT_JOIN_NONCE_SIZE];
  char code[VT_JOIN_CODE_SIZE];
  char name[VT_INVITE_NICK_SIZE];
  bool want_player;
  bool granted_player;
  vt_join_status state;
  uint64_t generation;
  uint64_t created_ns;
  uint64_t expires_ns;
  uint32_t invite_id;
  char approval_token[VT_INVITE_TEXT_SIZE];
  bool notify_pending;
} vt_join_request_entry;

typedef struct {
  uint8_t nonce[VT_JOIN_NONCE_SIZE];
  uint64_t last_submit_ns;
} vt_join_rate_slot;

typedef struct {
  bool enabled;
  uint64_t generation;
  uint64_t request_ttl_ns;
  uint64_t approval_ttl_ns;
  uint64_t rate_window_ns;
  uint32_t next_id;
  vt_join_request_entry entries[VT_JOIN_REQ_CAPACITY];
  vt_join_rate_slot rate_slots[VT_JOIN_REQ_CAPACITY * 2];
  size_t rate_cursor;
} vt_join_queue;

extern const qlinq_stream_config_t vt_net_join_request_stream,
    vt_net_join_response_stream;

/* public host contact encoding/decoding (VTC1-) */
bool vt_contact_encode(const vt_host_contact *contact,
                       char text[VT_INVITE_TEXT_SIZE]);
bool vt_contact_decode(const char *text, vt_host_contact *contact);
bool vt_contact_read(const char *path, vt_host_contact *contact);
bool vt_contact_write_file(const char *path, const char *text);

/* wire framing for isolated join/request and join/response streams */
size_t vt_join_encode_submit(uint8_t *buf, size_t cap,
                             const uint8_t nonce[VT_JOIN_NONCE_SIZE],
                             bool want_player, const char *name);
size_t vt_join_encode_cancel(uint8_t *buf, size_t cap,
                             const uint8_t nonce[VT_JOIN_NONCE_SIZE]);
bool vt_join_decode_request(const uint8_t *buf, size_t len, uint8_t *op,
                            uint8_t nonce[VT_JOIN_NONCE_SIZE],
                            bool *want_player, char name[VT_INVITE_NICK_SIZE]);

size_t vt_join_encode_response(uint8_t *buf, size_t cap, vt_join_status status,
                               bool granted_player, uint32_t req_id,
                               const uint8_t nonce[VT_JOIN_NONCE_SIZE],
                               const char *code, const char *token);
bool vt_join_decode_response(const uint8_t *buf, size_t len,
                             vt_join_status *status, bool *granted_player,
                             uint32_t *req_id,
                             uint8_t nonce[VT_JOIN_NONCE_SIZE],
                             char code[VT_JOIN_CODE_SIZE],
                             char token[VT_INVITE_TEXT_SIZE]);

/* pre-admission join-request queue (isolated from session state) */
void vt_join_queue_init(vt_join_queue *q);
void vt_join_queue_clear(vt_join_queue *q, vt_invites *invites,
                         uint64_t now_ns);
void vt_join_queue_set_generation(vt_join_queue *q, uint64_t generation,
                                  vt_invites *invites, uint64_t now_ns);
void vt_join_queue_expire(vt_join_queue *q, vt_invites *invites,
                          uint64_t now_ns);
void vt_join_queue_peer_left(vt_join_queue *q, uint32_t peer_id);

/* submit or deduplicate a pending request; returns status and populates
 * *out_entry when a live entry exists */
vt_join_status vt_join_queue_submit(vt_join_queue *q, uint32_t peer_id,
                                    const uint8_t nonce[VT_JOIN_NONCE_SIZE],
                                    bool want_player, const char *name,
                                    uint64_t now_ns,
                                    vt_join_request_entry **out_entry);

/* cancel an active request owned by nonce */
bool vt_join_queue_cancel(vt_join_queue *q,
                          const uint8_t nonce[VT_JOIN_NONCE_SIZE],
                          vt_invites *invites, uint64_t now_ns);

/* atomic operator decision: first valid decision wins; approval issues a
 * short-lived single-use VT1 bound to current generation and role */
bool vt_join_queue_approve(vt_join_queue *q, uint32_t req_id, bool grant_player,
                           const char *app_id, vt_invites *invites,
                           uint64_t now_ns, char *err, size_t err_cap);
bool vt_join_queue_decline(vt_join_queue *q, uint32_t req_id, char *err,
                           size_t err_cap);

#endif
