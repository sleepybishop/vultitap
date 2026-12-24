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
    VT_INVITE_TRUST_SIZE = 4096,
    VT_INVITE_CAPACITY = 16,
    VT_INVITE_TEXT_SIZE = 4 + 4 * ((39 + VT_INVITE_ADDRESS_SIZE + VT_INVITE_NAME_SIZE +
                                    VT_INVITE_APP_SIZE + VT_INVITE_TRUST_SIZE + 2) / 3) + 1,
};

typedef struct {
    char address[VT_INVITE_ADDRESS_SIZE];
    char tls_name[VT_INVITE_NAME_SIZE];
    char app_id[VT_INVITE_APP_SIZE];
    uint16_t port;
    uint8_t credential[VT_INVITE_KEY_SIZE];
    uint8_t trust[VT_INVITE_TRUST_SIZE];
    size_t trust_size;
} vt_invite;

typedef struct {
    uint64_t expires_ns;
    uint8_t credential[VT_INVITE_KEY_SIZE];
} vt_invite_entry;

typedef struct {
    vt_invite profile;
    vt_invite_entry entries[VT_INVITE_CAPACITY];
} vt_invites;

bool vt_invite_decode(const char *text, vt_invite *);
bool vt_invite_read(const char *path, vt_invite *);
bool vt_invites_init(vt_invites *, const char *address, uint16_t port, const char *tls_name,
                     const char *trust_file);
bool vt_invites_issue(vt_invites *, const char *app_id, const char *path, uint64_t now_ns);
bool vt_invites_redeem(vt_invites *, const uint8_t *, size_t, uint64_t now_ns);
bool vt_invites_revoke(vt_invites *, const char *path, uint64_t now_ns);
void vt_invites_clear(vt_invites *);

#endif
