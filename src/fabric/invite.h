#ifndef VULTITAP_INVITE_H
#define VULTITAP_INVITE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  VT_INVITE_KEY_SIZE = 32,
  VT_INVITE_ADDRESS_SIZE = 16,
  VT_INVITE_NAME_SIZE = 254,
  VT_INVITE_APP_SIZE = 64,
  VT_INVITE_PROFILE_SIZE = 64,
  VT_INVITE_NICK_SIZE = 32,
  VT_INVITE_TRUST_SIZE = 4096,
  VT_INVITE_CAPACITY = 16,
  VT_MEMBERSHIP_CAPACITY = 32,
  VT_INVITE_AUTH_SIZE = VT_INVITE_KEY_SIZE * 2,
  VT_INVITE_META_SIZE = 40 + VT_INVITE_ADDRESS_SIZE + VT_INVITE_NAME_SIZE,
  VT_INVITE_BODY_SIZE =
      VT_INVITE_APP_SIZE + VT_INVITE_TRUST_SIZE + VT_INVITE_PROFILE_SIZE,
  VT_INVITE_RAW_SIZE = VT_INVITE_META_SIZE + VT_INVITE_BODY_SIZE,
  VT_INVITE_TEXT_SIZE = 4 + 4 * ((VT_INVITE_RAW_SIZE + 2) / 3) + 1,
};

typedef struct {
  char address[VT_INVITE_ADDRESS_SIZE];
  char tls_name[VT_INVITE_NAME_SIZE];
  char app_id[VT_INVITE_APP_SIZE];
  char app_profile[VT_INVITE_PROFILE_SIZE];
  uint16_t port;
  uint8_t seat_hint;
  uint8_t credential[VT_INVITE_KEY_SIZE];
  uint8_t trust[VT_INVITE_TRUST_SIZE];
  size_t trust_size;
} vt_invite;

typedef struct {
  uint32_t id;
  uint64_t expires_ns;
  bool player;
  uint8_t seat_hint;
  char app_id[VT_INVITE_APP_SIZE];
  char nickname[VT_INVITE_NICK_SIZE];
  uint8_t credential[VT_INVITE_KEY_SIZE];
} vt_invite_entry;

typedef struct {
  uint32_t id, peer_id, displaced_peer;
  uint64_t participant;
  bool player, can_reconnect;
  char nickname[VT_INVITE_NICK_SIZE];
  uint8_t credential[VT_INVITE_KEY_SIZE];
} vt_membership;

typedef struct {
  bool active;
  uint64_t generation;
  uint32_t peer_id;
  uint8_t credential[VT_INVITE_KEY_SIZE];
} vt_local_observer_auth;

typedef struct {
  vt_invite profile;
  const char *(*app_profile)(void *context, const char *app_id);
  void *profile_context;
  vt_invite_entry entries[VT_INVITE_CAPACITY];
  vt_membership members[VT_MEMBERSHIP_CAPACITY];
  vt_local_observer_auth local_observer;
  uint32_t next_member;
  uint32_t next_invite;
} vt_invites;

bool vt_invite_encode(const vt_invite *, char text[VT_INVITE_TEXT_SIZE]);
bool vt_invite_decode(const char *text, vt_invite *);
bool vt_invite_read(const char *path, vt_invite *);
bool vt_invite_write_file(const char *path, const char *text);
bool vt_invite_valid_endpoint(const char *host, const char *tls_name);
bool vt_invites_init(vt_invites *, const char *address, uint16_t port,
                     const char *tls_name, const char *trust_file);
bool vt_invites_create(vt_invites *, const char *app_id, bool player,
                       uint8_t seat_hint, const char *nickname,
                       uint64_t lifetime_ns, uint64_t now_ns,
                       char text[VT_INVITE_TEXT_SIZE], uint32_t *invite_id);
bool vt_invites_issue(vt_invites *, const char *app_id, bool player,
                      uint8_t seat_hint, const char *path, uint64_t now_ns);
bool vt_invites_admit(vt_invites *, uint32_t peer_id, const uint8_t *, size_t,
                      uint64_t now_ns);
const vt_membership *vt_invites_member(const vt_invites *, uint32_t peer_id);
bool vt_invites_set_nickname(vt_invites *, uint32_t member_id,
                             const char *nickname);
bool vt_invites_bind_participant(vt_invites *, uint32_t peer_id,
                                 uint64_t participant);
void vt_invites_detach(vt_invites *, uint32_t peer_id);
bool vt_invites_remove(vt_invites *, uint32_t member_id, uint32_t *peer_id);
bool vt_invites_revoke(vt_invites *, const char *path, uint64_t now_ns);
bool vt_invites_revoke_id(vt_invites *, uint32_t invite_id, uint64_t now_ns);
bool vt_invites_create_local_observer(vt_invites *, uint64_t generation,
                                      const char *app_id,
                                      char text[VT_INVITE_TEXT_SIZE]);
uint32_t vt_invites_revoke_local_observer(vt_invites *);
bool vt_invites_is_local_observer(const vt_invites *, uint32_t peer_id);
void vt_invites_clear(vt_invites *);

#endif
