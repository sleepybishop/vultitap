#ifndef VULTITAP_INVITE_H
#define VULTITAP_INVITE_H

#include "fabric/invite_token.h"

enum { VT_INVITE_CAPACITY = 16 };

/* issuance, storage and admission are implemented in invite_host.c */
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

bool vt_invite_write_file(const char *path, const char *text);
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
