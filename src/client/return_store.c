#define _POSIX_C_SOURCE 200809L

#include "client/return_store.h"
#include "ipc/record.h"
#include "platform/base.h"
#include "platform/file.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint8_t return_magic[4] = {'V', 'T', 'R', '1'};
static const uint8_t placeholder_magic[4] = {'V', 'T', 'R', '0'};

enum {
  RETURN_FIXED_BYTES = 4 + 2 + 8 + 1 + 1 + 1 + 1 + 1 + 1 + 2,
  RETURN_HEADER_SIZE = RETURN_FIXED_BYTES + VT_INVITE_KEY_SIZE,
  RETURN_HOST_BYTES = VT_INVITE_ADDRESS_SIZE + VT_INVITE_NAME_SIZE,
  RETURN_APP_BYTES = VT_INVITE_APP_SIZE + VT_INVITE_PROFILE_SIZE,
  RETURN_BODY_BYTES = RETURN_HOST_BYTES + RETURN_APP_BYTES,
  RETURN_TAIL_BYTES = VT_RETURN_VIEW_SIZE + VT_INVITE_TRUST_SIZE,
  RETURN_PAYLOAD_BYTES = RETURN_BODY_BYTES + RETURN_TAIL_BYTES,
  RETURN_MAX_BYTES = RETURN_HEADER_SIZE + RETURN_PAYLOAD_BYTES,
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
  bool decoded = vt_file_read_fd_bounded(fd, buf, sizeof(buf), &len) &&
                 decode_record(buf, len, record);
  OPENSSL_cleanse(buf, sizeof(buf));
  return decoded;
}

static bool write_record(const char *path, const vt_return_record *record) {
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
  if (!record) {
    errno = EINVAL;
    return false;
  }
  int fd = vt_file_open_regular_ro(path);
  if (fd < 0) {
    return false;
  }
  bool ok = vt_return_record_read_fd(fd, record);
  int err = ok ? 0 : (errno ? errno : EIO);
  close(fd);
  if (!ok) {
    errno = err;
  }
  return ok;
}

/* the record itself changes inode on each atomic save. serialize refreshes,
 * explicit saves and forget-return using the stable containing directory. */
static int lock_returns(const char *path) {
  int fd = vt_file_open_parent(path);
  if (fd >= 0) {
    while (flock(fd, LOCK_EX) < 0) {
      if (errno != EINTR) {
        close(fd);
        return -1;
      }
    }
  }
  return fd;
}

static bool store_record(const char *path, const vt_return_record *record,
                         bool refresh) {
  if (!vt_return_record_valid(record)) {
    return false;
  }
  int lock = lock_returns(path);
  if (lock < 0) {
    return false;
  }
  bool ok = true, save = true;
  if (refresh) {
    vt_return_record current = {0};
    errno = 0;
    if (!vt_return_record_load(path, &current)) {
      ok = errno == ENOENT;
      save = false;
    } else {
      save = current.participant == record->participant &&
             CRYPTO_memcmp(current.credential, record->credential,
                           sizeof(current.credential)) == 0;
    }
    vt_return_record_cleanse(&current);
  }
  if (save) {
    ok = write_record(path, record);
  }
  close(lock);
  return ok;
}

bool vt_return_record_save(const char *path, const vt_return_record *record) {
  return store_record(path, record, false);
}

bool vt_return_record_refresh(const char *path,
                              const vt_return_record *record) {
  return store_record(path, record, true);
}

bool vt_return_record_remove(const char *path) {
  int lock = lock_returns(path);
  if (lock < 0) {
    return errno == ENOENT;
  }
  bool ok = unlink(path) == 0 || errno == ENOENT;
  int error = errno;
  close(lock);
  errno = error;
  return ok;
}

bool vt_return_record_remove_if_match(const char *path,
                                      const vt_return_record *expected,
                                      bool *removed_out) {
  if (removed_out) {
    *removed_out = false;
  }
  if (!path || !*path || !expected) {
    errno = EINVAL;
    return false;
  }
  int lock = lock_returns(path);
  if (lock < 0) {
    return errno == ENOENT;
  }
  vt_return_record current = {0};
  errno = 0;
  bool ok = true;
  if (!vt_return_record_load(path, &current)) {
    ok = errno == ENOENT;
  } else if (current.participant == expected->participant &&
             CRYPTO_memcmp(current.credential, expected->credential,
                           sizeof(current.credential)) == 0) {
    ok = unlink(path) == 0 || errno == ENOENT;
    if (ok && removed_out) {
      *removed_out = true;
    }
  }
  int error = errno;
  vt_return_record_cleanse(&current);
  close(lock);
  errno = error;
  return ok;
}

static bool read_exact_placeholder(const char *path,
                                   uint8_t out[VT_RETURN_PLACEHOLDER_SIZE]) {
  int fd = vt_file_open_regular_ro(path);
  if (fd < 0) {
    return false;
  }
  struct stat st;
  uint8_t buf[VT_RETURN_PLACEHOLDER_SIZE + 1];
  size_t len = 0;
  bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
            st.st_size == VT_RETURN_PLACEHOLDER_SIZE &&
            vt_file_read_fd_bounded(fd, buf, sizeof(buf), &len) &&
            len == VT_RETURN_PLACEHOLDER_SIZE &&
            memcmp(buf, placeholder_magic, sizeof(placeholder_magic)) == 0;
  close(fd);
  if (ok && out) {
    memcpy(out, buf, VT_RETURN_PLACEHOLDER_SIZE);
  }
  return ok;
}

bool vt_return_record_create_placeholder(
    const char *path, uint8_t token_out[VT_RETURN_PLACEHOLDER_SIZE]) {
  if (!path || !*path || !token_out) {
    errno = EINVAL;
    return false;
  }
  uint8_t token[VT_RETURN_PLACEHOLDER_SIZE];
  memcpy(token, placeholder_magic, sizeof(placeholder_magic));
  if (RAND_bytes(token + sizeof(placeholder_magic),
                 (int)(sizeof(token) - sizeof(placeholder_magic))) != 1) {
    errno = EIO;
    return false;
  }
  int lock = lock_returns(path);
  if (lock < 0) {
    return false;
  }
  int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  if (fd < 0) {
    int err = errno;
    close(lock);
    errno = err;
    return false;
  }
  size_t sent = 0;
  bool ok = true;
  while (sent < sizeof(token)) {
    ssize_t w = write(fd, token + sent, sizeof(token) - sent);
    if (w < 0 && errno == EINTR) {
      continue;
    }
    if (w <= 0) {
      ok = false;
      break;
    }
    sent += (size_t)w;
  }
  int err = ok ? 0 : (errno ? errno : EIO);
  if (close(fd) != 0 && ok) {
    ok = false;
    err = errno;
  }
  if (!ok) {
    (void)unlink(path);
  } else {
    memcpy(token_out, token, sizeof(token));
  }
  close(lock);
  errno = err;
  return ok;
}

bool vt_return_record_read_placeholder(
    const char *path, uint8_t token_out[VT_RETURN_PLACEHOLDER_SIZE]) {
  if (!path || !*path || !token_out) {
    return false;
  }
  int lock = lock_returns(path);
  if (lock < 0) {
    return false;
  }
  bool ok = read_exact_placeholder(path, token_out);
  close(lock);
  return ok;
}

void vt_return_record_release_placeholder(
    const char *path, const uint8_t token[VT_RETURN_PLACEHOLDER_SIZE]) {
  if (!path || !*path || !token) {
    return;
  }
  int lock = lock_returns(path);
  if (lock < 0) {
    return;
  }
  uint8_t cur[VT_RETURN_PLACEHOLDER_SIZE];
  if (read_exact_placeholder(path, cur) &&
      CRYPTO_memcmp(cur, token, sizeof(cur)) == 0) {
    (void)unlink(path);
  }
  close(lock);
}
