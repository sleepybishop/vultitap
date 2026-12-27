#define _POSIX_C_SOURCE 200809L

#include "fabric/invite.h"
#include "apps/app.h"
#include "ipc/wire.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { HEADER_SIZE = 7 + VT_INVITE_KEY_SIZE };
static const uint64_t invite_lifetime_ns = UINT64_C(900000000000);

static bool valid_label(const char *text, size_t length) {
  for (size_t i = 0; i < length; i++) {
    unsigned char c = (unsigned char)text[i];
    if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
        !(c >= '0' && c <= '9') && c != '-' && c != '_' && c != '.') {
      return false;
    }
  }
  return true;
}

bool vt_invite_valid_endpoint(const char *host, const char *tls_name) {
  struct in_addr address;
  if (!host || inet_pton(AF_INET, host, &address) != 1)
    return false;
  uint32_t ip = ntohl(address.s_addr);
  return ip != INADDR_ANY && ip != INADDR_BROADCAST &&
         (ip & 0xF0000000U) != 0xE0000000U && tls_name && *tls_name &&
         strlen(tls_name) < VT_INVITE_NAME_SIZE &&
         valid_label(tls_name, strlen(tls_name));
}

static bool valid_profile(const vt_invite *invite) {
  return vt_invite_valid_endpoint(invite->address, invite->tls_name) &&
         invite->port && valid_label(invite->app_id, strlen(invite->app_id)) &&
         valid_label(invite->app_profile, strlen(invite->app_profile)) &&
         invite->seat_hint <= VT_MAX_ENDPOINTS && invite->trust_size &&
         invite->trust_size <= sizeof(invite->trust);
}

static size_t encode(const vt_invite *invite, char text[VT_INVITE_TEXT_SIZE]) {
  uint8_t bytes[VT_INVITE_TEXT_SIZE];
  size_t offset = HEADER_SIZE;
  size_t host_size = strlen(invite->address),
         name_size = strlen(invite->tls_name);
  size_t app_size = strlen(invite->app_id);
  vt_put16(bytes, invite->port);
  bytes[2] = (uint8_t)host_size;
  bytes[3] = (uint8_t)name_size;
  bytes[4] = (uint8_t)app_size;
  vt_put16(bytes + 5, (uint16_t)invite->trust_size);
  memcpy(bytes + 7, invite->credential, VT_INVITE_KEY_SIZE);
  memcpy(bytes + offset, invite->address, host_size);
  offset += host_size;
  memcpy(bytes + offset, invite->tls_name, name_size);
  offset += name_size;
  memcpy(bytes + offset, invite->app_id, app_size);
  offset += app_size;
  memcpy(bytes + offset, invite->trust, invite->trust_size);
  offset += invite->trust_size;
  /* optional presentation hint follows the seat byte; conveys no
   * permissions and lets a viewer check compatibility before redemption */
  if (invite->seat_hint || invite->app_profile[0]) {
    bytes[offset++] = invite->seat_hint;
    size_t len = strlen(invite->app_profile);
    memcpy(bytes + offset, invite->app_profile, len);
    offset += len;
  }

  memcpy(text, "VT1-", 4);
  size_t length = 4 + (size_t)EVP_EncodeBlock((unsigned char *)text + 4, bytes,
                                              (int)offset);
  OPENSSL_cleanse(bytes, offset);
  for (size_t i = 4; i < length; i++) {
    if (text[i] == '+') {
      text[i] = '-';
    } else if (text[i] == '/') {
      text[i] = '_';
    }
  }
  while (text[length - 1] == '=') {
    length--;
  }
  text[length] = '\0';
  return length;
}

static bool decode_fields(const uint8_t *data, size_t size, vt_invite *invite) {
  if (size < HEADER_SIZE) {
    return false;
  }
  size_t host_size = data[2], name_size = data[3], app_size = data[4];
  size_t trust_size = vt_get16(data + 5);
  size_t end = HEADER_SIZE + host_size + name_size + app_size + trust_size;
  if (host_size >= sizeof(invite->address) ||
      name_size >= sizeof(invite->tls_name) ||
      app_size >= sizeof(invite->app_id) ||
      trust_size > sizeof(invite->trust) || size < end ||
      size - end > sizeof(invite->app_profile) ||
      memchr(data + HEADER_SIZE, 0, host_size + name_size + app_size)) {
    return false;
  }
  size_t offset = HEADER_SIZE;
  invite->port = vt_get16(data);
  memcpy(invite->credential, data + 7, VT_INVITE_KEY_SIZE);
  memcpy(invite->address, data + offset, host_size);
  offset += host_size;
  memcpy(invite->tls_name, data + offset, name_size);
  offset += name_size;
  memcpy(invite->app_id, data + offset, app_size);
  offset += app_size;
  memcpy(invite->trust, data + offset, trust_size);
  invite->trust_size = trust_size;
  invite->seat_hint = size > end ? data[end] : 0;
  if (size > end + 1) {
    size_t len = size - end - 1;
    if (!app_size || memchr(data + end + 1, 0, len))
      return false;
    memcpy(invite->app_profile, data + end + 1, len);
  }
  return valid_profile(invite);
}

bool vt_invite_encode(const vt_invite *invite, char text[VT_INVITE_TEXT_SIZE]) {
  if (!invite || !text || !valid_profile(invite)) {
    return false;
  }
  return encode(invite, text) > 0;
}

bool vt_invite_decode(const char *text, vt_invite *invite) {
  *invite = (vt_invite){0};
  if (!text) {
    return false;
  }
  size_t length = strnlen(text, VT_INVITE_TEXT_SIZE);
  if (length <= 4 || length >= VT_INVITE_TEXT_SIZE ||
      strncmp(text, "VT1-", 4) || (length - 4) % 4 == 1) {
    return false;
  }
  char base64[VT_INVITE_TEXT_SIZE];
  size_t encoded = length - 4;
  for (size_t i = 0; i < encoded; i++) {
    char c = text[4 + i];
    if (c == '-') {
      c = '+';
    } else if (c == '_') {
      c = '/';
    } else if (!(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') &&
               !(c >= '0' && c <= '9')) {
      OPENSSL_cleanse(base64, i);
      return false;
    }
    base64[i] = c;
  }

  size_t padded = (encoded + 3) & ~(size_t)3;
  memset(base64 + encoded, '=', padded - encoded);
  uint8_t decoded[VT_INVITE_TEXT_SIZE];
  int size = EVP_DecodeBlock(decoded, (unsigned char *)base64, (int)padded);
  OPENSSL_cleanse(base64, padded);
  bool ok = size >= 0 && (size_t)size >= padded - encoded &&
            decode_fields(decoded, (size_t)size - (padded - encoded), invite);
  OPENSSL_cleanse(decoded, sizeof(decoded));
  if (ok) {
    char canonical[VT_INVITE_TEXT_SIZE];
    ok =
        encode(invite, canonical) == length && !memcmp(canonical, text, length);
    OPENSSL_cleanse(canonical, sizeof(canonical));
  }
  if (!ok) {
    OPENSSL_cleanse(invite, sizeof(*invite));
  }
  return ok;
}

bool vt_invite_read(const char *path, vt_invite *invite) {
  if (!path || !*path || !invite) {
    return false;
  }
  int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    close(fd);
    return false;
  }
  FILE *file = fdopen(fd, "rb");
  if (!file) {
    close(fd);
    return false;
  }
  char text[VT_INVITE_TEXT_SIZE + 3];
  size_t length = fread(text, 1, sizeof(text) - 1, file);
  bool bounded = feof(file) && !ferror(file) && !memchr(text, 0, length);
  fclose(file);
  if (length && text[length - 1] == '\n') {
    length--;
  }
  if (length && text[length - 1] == '\r') {
    length--;
  }
  text[length] = '\0';
  bool ok = bounded && vt_invite_decode(text, invite);
  OPENSSL_cleanse(text, sizeof(text));
  return ok;
}

bool vt_invites_init(vt_invites *invites, const char *address, uint16_t port,
                     const char *tls_name, const char *trust_file) {
  if (!invites || !address || !tls_name || !trust_file) {
    return false;
  }
  *invites = (vt_invites){0};
  vt_invite *profile = &invites->profile;
  if (strlen(address) >= sizeof(profile->address) ||
      strlen(tls_name) >= sizeof(profile->tls_name)) {
    return false;
  }
  strcpy(profile->address, address);
  strcpy(profile->tls_name, tls_name);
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
  if (!valid_profile(profile)) {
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
      !valid_label(app_id, strlen(app_id)) ||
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
    strcpy(invite.app_id, app_id);
    if (*app_id && invites->app_profile) {
      const char *profile =
          invites->app_profile(invites->profile_context, app_id);
      if (profile && strlen(profile) < sizeof(invite.app_profile))
        strcpy(invite.app_profile, profile);
    }
    invite.seat_hint = seat_hint;
    if (!valid_profile(&invite) ||
        RAND_bytes(invite.credential, VT_INVITE_KEY_SIZE) != 1) {
      OPENSSL_cleanse(&invite, sizeof(invite));
      return false;
    }
    encode(&invite, text);
    OPENSSL_cleanse(target, sizeof(*target));
    target->id = ++invites->next_invite;
    target->expires_ns = now_ns + ttl;
    target->player = player;
    target->seat_hint = seat_hint;
    strcpy(target->app_id, app_id);
    strcpy(target->nickname, clean_nick);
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
  strcpy(slot->nickname, entry->nickname);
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
      strcpy(invites->members[i].nickname, clean);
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
      !valid_label(app_id, app_len)) {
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
      strcpy(invite.app_profile, profile);
    }
  }
  invite.seat_hint = 0;
  if (!valid_profile(&invite) || !encode(&invite, text)) {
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
