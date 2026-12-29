#define _POSIX_C_SOURCE 200809L

#include "fabric/invite_internal.h"
#include "ipc/record.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { HEADER_SIZE = 7 + VT_INVITE_KEY_SIZE };

bool vt_invite_valid_endpoint(const char *host, const char *tls_name) {
  struct in_addr address;
  if (!host || inet_pton(AF_INET, host, &address) != 1)
    return false;
  uint32_t ip = ntohl(address.s_addr);
  return ip != INADDR_ANY && ip != INADDR_BROADCAST &&
         (ip & 0xF0000000U) != 0xE0000000U && tls_name && *tls_name &&
         strlen(tls_name) < VT_INVITE_NAME_SIZE &&
         vt_invite_valid_label(tls_name, strlen(tls_name));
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
  return vt_invite_valid_profile(invite);
}

bool vt_invite_encode(const vt_invite *invite, char text[VT_INVITE_TEXT_SIZE]) {
  if (!invite || !text || !vt_invite_valid_profile(invite)) {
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

bool vt_invite_read_fd(int fd, vt_invite *invite) {
  if (fd < 0 || !invite) {
    return false;
  }
  char text[VT_INVITE_TEXT_SIZE + 3];
  size_t length = 0;
  bool overflow = false;
  bool read_ok = true;
  for (;;) {
    size_t space = sizeof(text) - 1 - length;
    if (!space) {
      char extra = 0;
      ssize_t r = read(fd, &extra, 1);
      if (r < 0 && errno == EINTR) {
        continue;
      }
      if (r > 0) {
        overflow = true;
      } else if (r < 0) {
        read_ok = false;
      }
      break;
    }
    ssize_t r = read(fd, text + length, space);
    if (r < 0 && errno == EINTR) {
      continue;
    }
    if (r < 0) {
      read_ok = false;
      break;
    }
    if (r == 0) {
      break;
    }
    length += (size_t)r;
  }
  bool bounded = read_ok && !overflow && !memchr(text, 0, length);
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
  bool ok = vt_invite_read_fd(fd, invite);
  close(fd);
  return ok;
}
