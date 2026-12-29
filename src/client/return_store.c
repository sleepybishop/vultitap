#define _POSIX_C_SOURCE 200809L

#include "client/return_store.h"
#include "ipc/record.h"
#include "platform/base.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint8_t return_magic[4] = {'V', 'T', 'R', '1'};

enum {
  RETURN_HEADER_SIZE =
      4 + 2 + 8 + 1 + 1 + 1 + 1 + 1 + 1 + 2 + VT_INVITE_KEY_SIZE,
  RETURN_MAX_BYTES = RETURN_HEADER_SIZE + VT_INVITE_ADDRESS_SIZE +
                     VT_INVITE_NAME_SIZE + VT_INVITE_APP_SIZE +
                     VT_INVITE_PROFILE_SIZE + VT_RETURN_VIEW_SIZE +
                     VT_INVITE_TRUST_SIZE,
};

static bool all_zero_key(const uint8_t key[VT_INVITE_KEY_SIZE]) {
  uint8_t acc = 0;
  for (size_t i = 0; i < VT_INVITE_KEY_SIZE; i++) {
    acc |= key[i];
  }
  return acc == 0;
}

void vt_return_record_cleanse(vt_return_record *record) {
  if (record) {
    OPENSSL_cleanse(record, sizeof(*record));
  }
}

bool vt_return_record_valid(const vt_return_record *r) {
  if (!r || !r->port || !r->participant || !r->trust_size ||
      r->trust_size > sizeof(r->trust) || all_zero_key(r->credential)) {
    return false;
  }
  if (!vt_invite_valid_endpoint(r->address, r->tls_name)) {
    return false;
  }
  if (strnlen(r->app_id, sizeof(r->app_id)) >= sizeof(r->app_id) ||
      strnlen(r->app_profile, sizeof(r->app_profile)) >=
          sizeof(r->app_profile) ||
      strnlen(r->view, sizeof(r->view)) >= sizeof(r->view)) {
    return false;
  }
  return true;
}

static size_t encode_record(const vt_return_record *r, uint8_t *buf,
                            size_t cap) {
  if (!vt_return_record_valid(r)) {
    return 0;
  }
  size_t addr_len = strlen(r->address);
  size_t tls_len = strlen(r->tls_name);
  size_t app_len = strlen(r->app_id);
  size_t prof_len = strlen(r->app_profile);
  size_t view_len = strlen(r->view);
  size_t total = RETURN_HEADER_SIZE + addr_len + tls_len + app_len + prof_len +
                 view_len + r->trust_size;
  if (total > cap) {
    return 0;
  }
  size_t pos = 0;
  memcpy(buf + pos, return_magic, 4);
  pos += 4;
  vt_put16(buf + pos, r->port);
  pos += 2;
  vt_put64(buf + pos, r->participant);
  pos += 8;
  buf[pos++] = r->player ? 1u : 0u;
  buf[pos++] = (uint8_t)addr_len;
  buf[pos++] = (uint8_t)tls_len;
  buf[pos++] = (uint8_t)app_len;
  buf[pos++] = (uint8_t)prof_len;
  buf[pos++] = (uint8_t)view_len;
  vt_put16(buf + pos, (uint16_t)r->trust_size);
  pos += 2;
  memcpy(buf + pos, r->credential, VT_INVITE_KEY_SIZE);
  pos += VT_INVITE_KEY_SIZE;
  memcpy(buf + pos, r->address, addr_len);
  pos += addr_len;
  memcpy(buf + pos, r->tls_name, tls_len);
  pos += tls_len;
  memcpy(buf + pos, r->app_id, app_len);
  pos += app_len;
  memcpy(buf + pos, r->app_profile, prof_len);
  pos += prof_len;
  memcpy(buf + pos, r->view, view_len);
  pos += view_len;
  memcpy(buf + pos, r->trust, r->trust_size);
  pos += r->trust_size;
  return pos;
}

static bool decode_record(const uint8_t *buf, size_t len,
                          vt_return_record *out) {
  vt_return_record_cleanse(out);
  if (!buf || len < RETURN_HEADER_SIZE || memcmp(buf, return_magic, 4) != 0) {
    return false;
  }
  size_t pos = 4;
  out->port = vt_get16(buf + pos);
  pos += 2;
  out->participant = vt_get64(buf + pos);
  pos += 8;
  uint8_t flags = buf[pos++];
  if (flags > 1u) {
    vt_return_record_cleanse(out);
    return false;
  }
  out->player = flags == 1u;
  size_t addr_len = buf[pos++];
  size_t tls_len = buf[pos++];
  size_t app_len = buf[pos++];
  size_t prof_len = buf[pos++];
  size_t view_len = buf[pos++];
  size_t trust_len = vt_get16(buf + pos);
  pos += 2;
  if (addr_len >= sizeof(out->address) || tls_len >= sizeof(out->tls_name) ||
      app_len >= sizeof(out->app_id) || prof_len >= sizeof(out->app_profile) ||
      view_len >= sizeof(out->view) || trust_len > sizeof(out->trust)) {
    vt_return_record_cleanse(out);
    return false;
  }
  size_t need = RETURN_HEADER_SIZE + addr_len + tls_len + app_len + prof_len +
                view_len + trust_len;
  if (len != need) {
    vt_return_record_cleanse(out);
    return false;
  }
  memcpy(out->credential, buf + pos, VT_INVITE_KEY_SIZE);
  pos += VT_INVITE_KEY_SIZE;
  if (memchr(buf + pos, 0,
             addr_len + tls_len + app_len + prof_len + view_len)) {
    vt_return_record_cleanse(out);
    return false;
  }
  memcpy(out->address, buf + pos, addr_len);
  pos += addr_len;
  memcpy(out->tls_name, buf + pos, tls_len);
  pos += tls_len;
  memcpy(out->app_id, buf + pos, app_len);
  pos += app_len;
  memcpy(out->app_profile, buf + pos, prof_len);
  pos += prof_len;
  memcpy(out->view, buf + pos, view_len);
  pos += view_len;
  memcpy(out->trust, buf + pos, trust_len);
  out->trust_size = trust_len;
  if (!vt_return_record_valid(out)) {
    vt_return_record_cleanse(out);
    return false;
  }
  return true;
}

bool vt_return_record_write_fd(int fd, const vt_return_record *record) {
  if (fd < 0 || !record) {
    return false;
  }
  uint8_t buf[RETURN_MAX_BYTES];
  size_t len = encode_record(record, buf, sizeof(buf));
  if (!len) {
    OPENSSL_cleanse(buf, sizeof(buf));
    return false;
  }
  size_t sent = 0;
  bool ok = true;
  while (sent < len) {
    ssize_t w = write(fd, buf + sent, len - sent);
    if (w < 0 && errno == EINTR) {
      continue;
    }
    if (w <= 0) {
      ok = false;
      break;
    }
    sent += (size_t)w;
  }
  OPENSSL_cleanse(buf, sizeof(buf));
  return ok;
}

bool vt_return_record_read_fd(int fd, vt_return_record *record) {
  if (fd < 0 || !record) {
    return false;
  }
  uint8_t buf[RETURN_MAX_BYTES];
  size_t len = 0;
  bool ok = true;
  bool overflow = false;
  for (;;) {
    size_t space = sizeof(buf) - len;
    if (!space) {
      uint8_t extra = 0;
      ssize_t r = read(fd, &extra, 1);
      if (r < 0 && errno == EINTR) {
        continue;
      }
      if (r > 0) {
        overflow = true;
      } else if (r < 0) {
        ok = false;
      }
      break;
    }
    ssize_t r = read(fd, buf + len, space);
    if (r < 0 && errno == EINTR) {
      continue;
    }
    if (r < 0) {
      ok = false;
      break;
    }
    if (r == 0) {
      break;
    }
    len += (size_t)r;
  }
  bool decoded = ok && !overflow && decode_record(buf, len, record);
  OPENSSL_cleanse(buf, sizeof(buf));
  return decoded;
}

bool vt_return_record_save(const char *path, const vt_return_record *record) {
  if (!path || !*path || !record || !vt_return_record_valid(record)) {
    return false;
  }
  size_t plen = strlen(path);
  static const char suffix[] = ".tmp.XXXXXX";
  char *tmp = malloc(plen + sizeof(suffix));
  if (!tmp) {
    return false;
  }
  memcpy(tmp, path, plen);
  memcpy(tmp + plen, suffix, sizeof(suffix));
  int fd = mkstemp(tmp);
  if (fd < 0) {
    free(tmp);
    return false;
  }
  (void)fchmod(fd, 0600);
  bool ok = vt_return_record_write_fd(fd, record) && fsync(fd) == 0;
  if (close(fd) != 0) {
    ok = false;
  }
  if (!ok || rename(tmp, path) != 0) {
    unlink(tmp);
    free(tmp);
    return false;
  }
  free(tmp);
  return true;
}

bool vt_return_record_load(const char *path, vt_return_record *record) {
  if (!path || !*path || !record) {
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
  bool ok = vt_return_record_read_fd(fd, record);
  close(fd);
  return ok;
}
