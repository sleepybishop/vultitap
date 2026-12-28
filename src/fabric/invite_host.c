#define _POSIX_C_SOURCE 200809L

#include "fabric/invite.h"
#include "fabric/invite_internal.h"
#include "platform/base.h"

#include <fcntl.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const uint64_t invite_lifetime_ns = UINT64_C(900000000000);

bool vt_invites_init(vt_invites *invites, const char *address, uint16_t port,
                     const char *tls_name, const char *trust_file) {
  if (!invites || !address || !tls_name || !trust_file) {
    return false;
  }
  *invites = (vt_invites){0};
  vt_invite *profile = &invites->profile;
  if (!vt_str_copy(profile->address, sizeof(profile->address), address) ||
      !vt_str_copy(profile->tls_name, sizeof(profile->tls_name), tls_name)) {
    return false;
  }
  profile->port = port;

  /* only the public certificate goes into an invite, even if the source
   * file contains additional PEM objects */
  BIO *file = BIO_new_file(trust_file, "r");
  X509 *cert = file ? PEM_read_bio_X509(file, NULL, NULL, NULL) : NULL;
  BIO *pem = BIO_new(BIO_s_mem());
  const char *bytes;
  long size = cert && pem && PEM_write_bio_X509(pem, cert) == 1
                  ? BIO_get_mem_data(pem, &bytes)
                  : 0;
  if (size > 0 && (size_t)size <= sizeof(profile->trust)) {
    memcpy(profile->trust, bytes, (size_t)size);
    profile->trust_size = (size_t)size;
  }
  X509_free(cert);
  BIO_free(pem);
  BIO_free(file);
  if (!vt_invite_valid_profile(profile)) {
    OPENSSL_cleanse(invites, sizeof(*invites));
    return false;
  }
  return true;
}

static bool copy_nickname(char dest[VT_INVITE_NICK_SIZE], const char *src) {
  dest[0] = '\0';
  if (!src) {
    return true;
  }
  while (*src == ' ' || *src == '\t') {
    src++;
  }
  size_t len = strlen(src);
  while (len && (src[len - 1] == ' ' || src[len - 1] == '\t' ||
                 src[len - 1] == '\r' || src[len - 1] == '\n')) {
    len--;
  }
  if (len >= VT_INVITE_NICK_SIZE) {
    return false;
  }
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)src[i];
    if (c < 32 || c > 126) {
      return false;
    }
  }
  memcpy(dest, src, len);
  dest[len] = '\0';
  return true;
}

static bool write_invite(const char *path, const char *text, size_t length) {
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) {
    return false;
  }
  FILE *file = fdopen(fd, "w");
  if (!file) {
    close(fd);
    unlink(path);
    return false;
  }
  bool written =
      fwrite(text, 1, length, file) == length && fputc('\n', file) != EOF;
  if (fclose(file) != 0 || !written) {
    unlink(path);
    return false;
  }
  return true;
}

bool vt_invite_write_file(const char *path, const char *text) {
  if (!path || !*path || !text || !*text) {
    return false;
  }
  size_t length = strnlen(text, VT_INVITE_TEXT_SIZE);
  if (!length || length >= VT_INVITE_TEXT_SIZE) {
    return false;
  }
  return write_invite(path, text, length);
}

bool vt_invites_create(vt_invites *invites, const char *app_id, bool player,
                       uint8_t seat_hint, const char *nickname,
                       uint64_t lifetime_ns, uint64_t now_ns,
                       char text[VT_INVITE_TEXT_SIZE], uint32_t *invite_id) {
  if (!invites || !app_id || !text) {
    return false;
  }
  uint64_t ttl = lifetime_ns ? lifetime_ns : invite_lifetime_ns;
  char clean_nick[VT_INVITE_NICK_SIZE];
  if ((!player && seat_hint) || strlen(app_id) >= VT_INVITE_APP_SIZE ||
      !vt_invite_valid_label(app_id, strlen(app_id)) ||
      !copy_nickname(clean_nick, nickname) || now_ns > UINT64_MAX - ttl ||
      invites->next_invite == UINT32_MAX) {
    return false;
  }
  bool has_member_slot = false;
  for (size_t i = 0; i < VT_MEMBERSHIP_CAPACITY; i++) {
    if (!invites->members[i].id) {
      has_member_slot = true;
      break;
    }
  }
  if (!has_member_slot) {
    return false;
  }
  /* cleanse expired secrets opportunistically */
  vt_invite_entry *target = NULL;
  for (size_t i = 0; i < VT_INVITE_CAPACITY; i++) {
    vt_invite_entry *entry = &invites->entries[i];
    if (entry->expires_ns <= now_ns) {
      if (entry->id) {
        OPENSSL_cleanse(entry, sizeof(*entry));
      }
      if (!target) {
        target = entry;
      }
    }
  }
  if (target) {
    vt_invite invite = invites->profile;
    vt_str_copy(invite.app_id, sizeof(invite.app_id), app_id);
    if (*app_id && invites->app_profile) {
      const char *profile =
          invites->app_profile(invites->profile_context, app_id);
      if (profile && strlen(profile) < sizeof(invite.app_profile))
        vt_str_copy(invite.app_profile, sizeof(invite.app_profile), profile);
    }
    invite.seat_hint = seat_hint;
    if (RAND_bytes(invite.credential, VT_INVITE_KEY_SIZE) != 1 ||
        !vt_invite_encode(&invite, text)) {
      OPENSSL_cleanse(&invite, sizeof(invite));
      return false;
    }
    OPENSSL_cleanse(target, sizeof(*target));
    target->id = ++invites->next_invite;
    target->expires_ns = now_ns + ttl;
    target->player = player;
    target->seat_hint = seat_hint;
    vt_str_copy(target->app_id, sizeof(target->app_id), app_id);
    vt_str_copy(target->nickname, sizeof(target->nickname), clean_nick);
    memcpy(target->credential, invite.credential, VT_INVITE_KEY_SIZE);
    if (invite_id) {
      *invite_id = target->id;
    }
    OPENSSL_cleanse(&invite, sizeof(invite));
    return true;
  }
  return false;
}

bool vt_invites_issue(vt_invites *invites, const char *app_id, bool player,
                      uint8_t seat_hint, const char *path, uint64_t now_ns) {
  char text[VT_INVITE_TEXT_SIZE];
  uint32_t id = 0;
  if (!vt_invites_create(invites, app_id, player, seat_hint, NULL, 0, now_ns,
                         text, &id)) {
    return false;
  }
  bool ok = vt_invite_write_file(path, text);
  OPENSSL_cleanse(text, sizeof(text));
  if (!ok) {
    vt_invites_revoke_id(invites, id, now_ns);
  }
  return ok;
}

static vt_invite_entry *
find_invite(vt_invites *invites, const uint8_t *credential, uint64_t now_ns) {
  for (size_t i = 0; i < VT_INVITE_CAPACITY; i++) {
    vt_invite_entry *entry = &invites->entries[i];
    if (entry->expires_ns > now_ns &&
        !CRYPTO_memcmp(entry->credential, credential, VT_INVITE_KEY_SIZE)) {
      return entry;
    }
  }
  return NULL;
}

static bool all_zero_key(const uint8_t key[VT_INVITE_KEY_SIZE]) {
  uint8_t acc = 0;
  for (size_t i = 0; i < VT_INVITE_KEY_SIZE; i++) {
    acc |= key[i];
  }
  return acc == 0;
}

bool vt_invites_admit(vt_invites *invites, uint32_t peer_id,
                      const uint8_t *credential, size_t size, uint64_t now_ns) {
  if (!invites || !peer_id || !credential ||
      (size != VT_INVITE_KEY_SIZE && size != VT_INVITE_AUTH_SIZE)) {
    return false;
  }
  const uint8_t *resume =
      size == VT_INVITE_AUTH_SIZE ? credential + VT_INVITE_KEY_SIZE : NULL;
  if (resume && all_zero_key(resume)) {
    return false;
  }
  if (invites->local_observer.active && !invites->local_observer.peer_id &&
      !CRYPTO_memcmp(invites->local_observer.credential, credential,
                     VT_INVITE_KEY_SIZE)) {
    invites->local_observer.peer_id = peer_id;
    return true;
  }
  vt_membership *slot = NULL;
  for (size_t i = 0; i < VT_MEMBERSHIP_CAPACITY; i++) {
    vt_membership *member = &invites->members[i];
    if (!member->id && !slot) {
      slot = member;
    }
    if (member->id && member->can_reconnect && resume &&
        !CRYPTO_memcmp(member->credential, resume, VT_INVITE_KEY_SIZE)) {
      if (member->displaced_peer) {
        return false;
      }
      member->displaced_peer = member->peer_id;
      member->peer_id = peer_id;
      return true;
    }
  }
  if (resume && !CRYPTO_memcmp(resume, credential, VT_INVITE_KEY_SIZE)) {
    return false;
  }
  vt_invite_entry *entry = find_invite(invites, credential, now_ns);
  if (!entry || !slot || invites->next_member == UINT32_MAX) {
    return false;
  }
  *slot = (vt_membership){
      .id = ++invites->next_member,
      .peer_id = peer_id,
      .player = entry->player,
      .can_reconnect = resume != NULL,
  };
  vt_str_copy(slot->nickname, sizeof(slot->nickname), entry->nickname);
  if (resume) {
    memcpy(slot->credential, resume, VT_INVITE_KEY_SIZE);
  }
  OPENSSL_cleanse(entry, sizeof(*entry));
  return true;
}

bool vt_invites_bind_participant(vt_invites *invites, uint32_t peer_id,
                                 uint64_t participant) {
  if (!invites || !peer_id || !participant) {
    return false;
  }
  vt_membership *target = NULL;
  for (size_t i = 0; i < VT_MEMBERSHIP_CAPACITY; i++) {
    vt_membership *member = &invites->members[i];
    if (!member->id) {
      continue;
    }
    if (member->peer_id == peer_id) {
      target = member;
    } else if (member->participant == participant) {
      return false;
    }
  }
  if (!target) {
    return false;
  }
  if (target->participant && target->participant != participant) {
    return false;
  }
  target->participant = participant;
  return true;
}

const vt_membership *vt_invites_member(const vt_invites *invites,
                                       uint32_t peer_id) {
  for (size_t i = 0; peer_id && i < VT_MEMBERSHIP_CAPACITY; i++) {
    if (invites->members[i].peer_id == peer_id) {
      return &invites->members[i];
    }
  }
  return NULL;
}

bool vt_invites_set_nickname(vt_invites *invites, uint32_t member_id,
                             const char *nickname) {
  char clean[VT_INVITE_NICK_SIZE];
  if (!invites || !member_id || !copy_nickname(clean, nickname)) {
    return false;
  }
  for (size_t i = 0; i < VT_MEMBERSHIP_CAPACITY; i++) {
    if (invites->members[i].id == member_id) {
      vt_str_copy(invites->members[i].nickname,
                  sizeof(invites->members[i].nickname), clean);
      return true;
    }
  }
  return false;
}

void vt_invites_detach(vt_invites *invites, uint32_t peer_id) {
  if (!invites || !peer_id) {
    return;
  }
  if (invites->local_observer.active &&
      invites->local_observer.peer_id == peer_id) {
    OPENSSL_cleanse(&invites->local_observer, sizeof(invites->local_observer));
    return;
  }
  for (size_t i = 0; i < VT_MEMBERSHIP_CAPACITY; i++) {
    vt_membership *member = &invites->members[i];
    if (member->peer_id == peer_id) {
      member->peer_id = 0;
      if (!member->can_reconnect) {
        OPENSSL_cleanse(member, sizeof(*member));
      }
      return;
    }
  }
}

bool vt_invites_remove(vt_invites *invites, uint32_t id, uint32_t *peer_id) {
  for (size_t i = 0; id && i < VT_MEMBERSHIP_CAPACITY; i++) {
    vt_membership *member = &invites->members[i];
    if (member->id == id) {
      *peer_id = member->peer_id;
      OPENSSL_cleanse(member, sizeof(*member));
      return true;
    }
  }
  return false;
}

bool vt_invites_revoke(vt_invites *invites, const char *path, uint64_t now_ns) {
  vt_invite invite;
  if (!vt_invite_read(path, &invite)) {
    return false;
  }
  vt_invite_entry *entry = find_invite(invites, invite.credential, now_ns);
  OPENSSL_cleanse(&invite, sizeof(invite));
  if (entry) {
    OPENSSL_cleanse(entry, sizeof(*entry));
  }
  return entry != NULL;
}

bool vt_invites_revoke_id(vt_invites *invites, uint32_t invite_id,
                          uint64_t now_ns) {
  if (!invites || !invite_id) {
    return false;
  }
  for (size_t i = 0; i < VT_INVITE_CAPACITY; i++) {
    vt_invite_entry *entry = &invites->entries[i];
    if (entry->id == invite_id && entry->expires_ns > now_ns) {
      OPENSSL_cleanse(entry, sizeof(*entry));
      return true;
    }
  }
  return false;
}

bool vt_invites_create_local_observer(vt_invites *invites, uint64_t generation,
                                      const char *app_id,
                                      char text[VT_INVITE_TEXT_SIZE]) {
  if (!invites || !invites->profile.port || !generation || !text) {
    return false;
  }
  if (!app_id) {
    app_id = "";
  }
  size_t app_len = strlen(app_id);
  if (app_len >= sizeof(invites->profile.app_id) ||
      !vt_invite_valid_label(app_id, app_len)) {
    return false;
  }
  uint8_t key[VT_INVITE_KEY_SIZE];
  if (RAND_bytes(key, sizeof(key)) != 1 || all_zero_key(key)) {
    return false;
  }
  vt_invite invite = invites->profile;
  memcpy(invite.credential, key, sizeof(key));
  memcpy(invite.app_id, app_id, app_len + 1);
  if (*app_id && invites->app_profile) {
    const char *profile =
        invites->app_profile(invites->profile_context, app_id);
    if (profile && strlen(profile) < sizeof(invite.app_profile)) {
      vt_str_copy(invite.app_profile, sizeof(invite.app_profile), profile);
    }
  }
  invite.seat_hint = 0;
  if (!vt_invite_encode(&invite, text)) {
    OPENSSL_cleanse(key, sizeof(key));
    OPENSSL_cleanse(&invite, sizeof(invite));
    return false;
  }
  OPENSSL_cleanse(&invite, sizeof(invite));
  OPENSSL_cleanse(&invites->local_observer, sizeof(invites->local_observer));
  invites->local_observer.active = true;
  invites->local_observer.generation = generation;
  memcpy(invites->local_observer.credential, key, sizeof(key));
  OPENSSL_cleanse(key, sizeof(key));
  return true;
}

uint32_t vt_invites_revoke_local_observer(vt_invites *invites) {
  if (!invites) {
    return 0;
  }
  uint32_t peer_id =
      invites->local_observer.active ? invites->local_observer.peer_id : 0;
  OPENSSL_cleanse(&invites->local_observer, sizeof(invites->local_observer));
  return peer_id;
}

bool vt_invites_is_local_observer(const vt_invites *invites, uint32_t peer_id) {
  return invites && peer_id && invites->local_observer.active &&
         invites->local_observer.peer_id == peer_id;
}

void vt_invites_clear(vt_invites *invites) {
  if (invites) {
    OPENSSL_cleanse(invites, sizeof(*invites));
  }
}
