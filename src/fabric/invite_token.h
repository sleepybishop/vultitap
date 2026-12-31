#ifndef VULTITAP_INVITE_TOKEN_H
#define VULTITAP_INVITE_TOKEN_H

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
  VT_MEMBERSHIP_CAPACITY = 32,
  VT_INVITE_AUTH_SIZE = VT_INVITE_KEY_SIZE * 2,
  VT_INVITE_META_SIZE = 40 + VT_INVITE_ADDRESS_SIZE + VT_INVITE_NAME_SIZE,
  VT_INVITE_APP_META_SIZE = VT_INVITE_APP_SIZE + VT_INVITE_PROFILE_SIZE,
  VT_INVITE_BODY_SIZE = VT_INVITE_APP_META_SIZE + VT_INVITE_TRUST_SIZE,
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

bool vt_invite_encode(const vt_invite *, char text[VT_INVITE_TEXT_SIZE]);
bool vt_invite_decode(const char *text, vt_invite *);
bool vt_invite_read(const char *path, vt_invite *);
bool vt_invite_read_fd(int fd, vt_invite *);
bool vt_invite_valid_endpoint(const char *host, const char *tls_name);

#endif
