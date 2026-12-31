#ifndef VULTITAP_CLIENT_RETURN_STORE_H
#define VULTITAP_CLIENT_RETURN_STORE_H

#include "fabric/invite_token.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { VT_RETURN_VIEW_SIZE = 64, VT_RETURN_PLACEHOLDER_SIZE = 20 };

/* opt-in live-session return record; excludes VT1 tokens, seat leases,
 * held input, captured media, and operator profiles */
typedef struct {
  char address[VT_INVITE_ADDRESS_SIZE];
  char tls_name[VT_INVITE_NAME_SIZE];
  char app_id[VT_INVITE_APP_SIZE];
  char app_profile[VT_INVITE_PROFILE_SIZE];
  char view[VT_RETURN_VIEW_SIZE];
  uint16_t port;
  uint64_t participant;
  bool player;
  uint8_t credential[VT_INVITE_KEY_SIZE];
  uint8_t trust[VT_INVITE_TRUST_SIZE];
  size_t trust_size;
} vt_return_record;

void vt_return_record_cleanse(vt_return_record *record);
bool vt_return_record_valid(const vt_return_record *record);

bool vt_return_record_save(const char *path, const vt_return_record *record);
/* refresh metadata only for the same saved membership. missing or superseded
 * records are left alone and count as a successful no-op. */
bool vt_return_record_refresh(const char *path, const vt_return_record *record);
bool vt_return_record_remove(const char *path);
/* remove only if the saved record still matches participant and credential */
bool vt_return_record_remove_if_match(const char *path,
                                      const vt_return_record *expected,
                                      bool *removed_out);
/* atomically reserve a unique placeholder token at path (EEXIST if taken) */
bool vt_return_record_create_placeholder(
    const char *path, uint8_t token_out[VT_RETURN_PLACEHOLDER_SIZE]);
/* read an existing launcher placeholder token if path holds one */
bool vt_return_record_read_placeholder(
    const char *path, uint8_t token_out[VT_RETURN_PLACEHOLDER_SIZE]);
/* remove path only if it still holds this exact placeholder token */
void vt_return_record_release_placeholder(
    const char *path, const uint8_t token[VT_RETURN_PLACEHOLDER_SIZE]);
bool vt_return_record_load(const char *path, vt_return_record *record);
bool vt_return_record_read_fd(int fd, vt_return_record *record);
bool vt_return_record_write_fd(int fd, const vt_return_record *record);

#endif
