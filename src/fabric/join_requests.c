#define _POSIX_C_SOURCE 200809L

#include "fabric/join_requests.h"
#include "fabric/invite_internal.h"
#include "ipc/record.h"
#include "platform/base.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const qlinq_stream_config_t vt_net_join_request_stream = {
    .content_type = QLINQ_CONTENT_DATA,
    .delivery = QLINQ_DELIVERY_RELIABLE,
    .name = "join/request",
};

const qlinq_stream_config_t vt_net_join_response_stream = {
    .content_type = QLINQ_CONTENT_DATA,
    .delivery = QLINQ_DELIVERY_RELIABLE,
    .name = "join/response",
};

enum {
  CONTACT_HEADER_SIZE = 8, /* port:2, join_port:2, host:1, tls:1, trust:2 */
  JOIN_REQ_HEADER_SIZE = 4 + VT_JOIN_NONCE_SIZE + 1,
  JOIN_RESP_HEADER_SIZE = 4 + 4 + VT_JOIN_NONCE_SIZE + VT_JOIN_CODE_SIZE + 2,
};

static bool valid_contact(const vt_host_contact *c) {
  return c && c->port > 0 && c->trust_size > 0 &&
         c->trust_size <= sizeof(c->trust) &&
         vt_invite_valid_endpoint(c->address, c->tls_name);
}

static size_t encode_contact(const vt_host_contact *c,
                             char text[VT_INVITE_TEXT_SIZE]) {
  uint8_t bytes[VT_INVITE_TEXT_SIZE];
  size_t host_len = strlen(c->address);
  size_t tls_len = strlen(c->tls_name);
  size_t pos = 0;
  vt_put16(bytes + pos, c->port);
  pos += 2;
  vt_put16(bytes + pos, c->join_port);
  pos += 2;
  bytes[pos++] = (uint8_t)host_len;
  bytes[pos++] = (uint8_t)tls_len;
  vt_put16(bytes + pos, (uint16_t)c->trust_size);
  pos += 2;
  memcpy(bytes + pos, c->address, host_len);
  pos += host_len;
  memcpy(bytes + pos, c->tls_name, tls_len);
  pos += tls_len;
  memcpy(bytes + pos, c->trust, c->trust_size);
  pos += c->trust_size;

  memcpy(text, "VTC1-", 5);
  size_t len =
      5 + (size_t)EVP_EncodeBlock((unsigned char *)text + 5, bytes, (int)pos);
  for (size_t i = 5; i < len; i++) {
    if (text[i] == '+') {
      text[i] = '-';
    } else if (text[i] == '/') {
      text[i] = '_';
    }
  }
  while (len > 5 && text[len - 1] == '=') {
    len--;
  }
  text[len] = '\0';
  return len;
}

bool vt_contact_encode(const vt_host_contact *contact,
                       char text[VT_INVITE_TEXT_SIZE]) {
  if (!valid_contact(contact) || !text) {
    return false;
  }
  return encode_contact(contact, text) > 5;
}

bool vt_contact_decode(const char *text, vt_host_contact *contact) {
  if (!contact) {
    return false;
  }
  *contact = (vt_host_contact){0};
  if (!text) {
    return false;
  }
  size_t len = strnlen(text, VT_INVITE_TEXT_SIZE);
  if (len <= 5 || len >= VT_INVITE_TEXT_SIZE ||
      strncmp(text, "VTC1-", 5) != 0 || (len - 5) % 4 == 1) {
    return false;
  }
  char b64[VT_INVITE_TEXT_SIZE];
  size_t enc = len - 5;
  for (size_t i = 0; i < enc; i++) {
    char ch = text[5 + i];
    if (ch == '-') {
      ch = '+';
    } else if (ch == '_') {
      ch = '/';
    } else if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                 (ch >= '0' && ch <= '9'))) {
      return false;
    }
    b64[i] = ch;
  }
  size_t padded = (enc + 3) & ~(size_t)3;
  memset(b64 + enc, '=', padded - enc);
  uint8_t raw[VT_INVITE_TEXT_SIZE];
  int dec = EVP_DecodeBlock(raw, (unsigned char *)b64, (int)padded);
  if (dec < 0 || (size_t)dec < padded - enc) {
    return false;
  }
  size_t size = (size_t)dec - (padded - enc);
  if (size < CONTACT_HEADER_SIZE) {
    return false;
  }
  contact->port = vt_get16(raw);
  contact->join_port = vt_get16(raw + 2);
  size_t host_len = raw[4];
  size_t tls_len = raw[5];
  size_t trust_len = vt_get16(raw + 6);
  if (host_len >= sizeof(contact->address) ||
      tls_len >= sizeof(contact->tls_name) ||
      trust_len > sizeof(contact->trust) ||
      size != CONTACT_HEADER_SIZE + host_len + tls_len + trust_len ||
      memchr(raw + CONTACT_HEADER_SIZE, 0, host_len + tls_len)) {
    *contact = (vt_host_contact){0};
    return false;
  }
  size_t pos = CONTACT_HEADER_SIZE;
  memcpy(contact->address, raw + pos, host_len);
  pos += host_len;
  memcpy(contact->tls_name, raw + pos, tls_len);
  pos += tls_len;
  memcpy(contact->trust, raw + pos, trust_len);
  contact->trust_size = trust_len;
  if (!valid_contact(contact)) {
    *contact = (vt_host_contact){0};
    return false;
  }
  char canonical[VT_INVITE_TEXT_SIZE];
  if (encode_contact(contact, canonical) != len ||
      memcmp(canonical, text, len) != 0) {
    *contact = (vt_host_contact){0};
    return false;
  }
  return true;
}

bool vt_contact_read(const char *path, vt_host_contact *contact) {
  if (!path || !*path || !contact) {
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
  char text[VT_INVITE_TEXT_SIZE + 3];
  size_t len = 0;
  bool ok = true;
  bool overflow = false;
  for (;;) {
    size_t space = sizeof(text) - 1 - len;
    if (!space) {
      char extra = 0;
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
    ssize_t r = read(fd, text + len, space);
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
  close(fd);
  if (!ok || overflow || memchr(text, 0, len)) {
    return false;
  }
  while (len && (text[len - 1] == '\n' || text[len - 1] == '\r')) {
    len--;
  }
  text[len] = '\0';
  return vt_contact_decode(text, contact);
}

bool vt_contact_write_file(const char *path, const char *text) {
  if (!path || !*path || !text || !*text) {
    return false;
  }
  size_t len = strnlen(text, VT_INVITE_TEXT_SIZE);
  if (!len || len >= VT_INVITE_TEXT_SIZE) {
    return false;
  }
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) {
    return false;
  }
  FILE *f = fdopen(fd, "w");
  if (!f) {
    close(fd);
    return false;
  }
  bool ok = fwrite(text, 1, len, f) == len && fputc('\n', f) != EOF;
  if (fclose(f) != 0) {
    ok = false;
  }
  return ok;
}

static bool clean_guest_name(const char *src, char dst[VT_INVITE_NICK_SIZE]) {
  dst[0] = '\0';
  if (!src) {
    vt_str_copy(dst, VT_INVITE_NICK_SIZE, "Guest");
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
  if (!len) {
    vt_str_copy(dst, VT_INVITE_NICK_SIZE, "Guest");
    return true;
  }
  if (len >= VT_INVITE_NICK_SIZE) {
    len = VT_INVITE_NICK_SIZE - 1;
  }
  size_t out = 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)src[i];
    if (c >= 32 && c <= 126) {
      dst[out++] = (char)c;
    }
  }
  dst[out] = '\0';
  if (!dst[0]) {
    vt_str_copy(dst, VT_INVITE_NICK_SIZE, "Guest");
  }
  return true;
}

size_t vt_join_encode_submit(uint8_t *buf, size_t cap,
                             const uint8_t nonce[VT_JOIN_NONCE_SIZE],
                             bool want_player, const char *name) {
  char clean[VT_INVITE_NICK_SIZE];
  clean_guest_name(name, clean);
  size_t nlen = strlen(clean);
  size_t total = JOIN_REQ_HEADER_SIZE + nlen;
  if (!buf || cap < total || !nonce) {
    return 0;
  }
  buf[0] = VT_JOIN_PROTO_VERSION;
  buf[1] = VT_JOIN_OP_SUBMIT;
  buf[2] = want_player ? 1u : 0u;
  buf[3] = 0;
  memcpy(buf + 4, nonce, VT_JOIN_NONCE_SIZE);
  buf[4 + VT_JOIN_NONCE_SIZE] = (uint8_t)nlen;
  memcpy(buf + JOIN_REQ_HEADER_SIZE, clean, nlen);
  return total;
}

size_t vt_join_encode_cancel(uint8_t *buf, size_t cap,
                             const uint8_t nonce[VT_JOIN_NONCE_SIZE]) {
  if (!buf || cap < JOIN_REQ_HEADER_SIZE || !nonce) {
    return 0;
  }
  buf[0] = VT_JOIN_PROTO_VERSION;
  buf[1] = VT_JOIN_OP_CANCEL;
  buf[2] = 0;
  buf[3] = 0;
  memcpy(buf + 4, nonce, VT_JOIN_NONCE_SIZE);
  buf[4 + VT_JOIN_NONCE_SIZE] = 0;
  return JOIN_REQ_HEADER_SIZE;
}

bool vt_join_decode_request(const uint8_t *buf, size_t len, uint8_t *op,
                            uint8_t nonce[VT_JOIN_NONCE_SIZE],
                            bool *want_player, char name[VT_INVITE_NICK_SIZE]) {
  if (!buf || len < JOIN_REQ_HEADER_SIZE || !op || !nonce || !want_player ||
      !name) {
    return false;
  }
  if (buf[0] != VT_JOIN_PROTO_VERSION ||
      (buf[1] != VT_JOIN_OP_SUBMIT && buf[1] != VT_JOIN_OP_CANCEL) ||
      buf[2] > 1u || buf[3] != 0) {
    return false;
  }
  size_t nlen = buf[4 + VT_JOIN_NONCE_SIZE];
  if (nlen >= VT_INVITE_NICK_SIZE || len != JOIN_REQ_HEADER_SIZE + nlen) {
    return false;
  }
  *op = buf[1];
  *want_player = buf[2] == 1u;
  memcpy(nonce, buf + 4, VT_JOIN_NONCE_SIZE);
  char raw[VT_INVITE_NICK_SIZE] = {0};
  if (nlen) {
    if (memchr(buf + JOIN_REQ_HEADER_SIZE, 0, nlen)) {
      return false;
    }
    memcpy(raw, buf + JOIN_REQ_HEADER_SIZE, nlen);
  }
  clean_guest_name(raw, name);
  return true;
}

size_t vt_join_encode_response(uint8_t *buf, size_t cap, vt_join_status status,
                               bool granted_player, uint32_t req_id,
                               const uint8_t nonce[VT_JOIN_NONCE_SIZE],
                               const char *code, const char *token) {
  size_t tlen = token ? strlen(token) : 0;
  size_t total = JOIN_RESP_HEADER_SIZE + tlen;
  if (!buf || cap < total || !nonce || tlen >= VT_INVITE_TEXT_SIZE) {
    return 0;
  }
  size_t pos = 0;
  buf[pos++] = VT_JOIN_PROTO_VERSION;
  buf[pos++] = (uint8_t)status;
  buf[pos++] = granted_player ? 1u : 0u;
  buf[pos++] = 0;
  vt_put32(buf + pos, req_id);
  pos += 4;
  memcpy(buf + pos, nonce, VT_JOIN_NONCE_SIZE);
  pos += VT_JOIN_NONCE_SIZE;
  memset(buf + pos, 0, VT_JOIN_CODE_SIZE);
  if (code && *code) {
    size_t clen = strnlen(code, VT_JOIN_CODE_SIZE - 1);
    memcpy(buf + pos, code, clen);
  }
  pos += VT_JOIN_CODE_SIZE;
  vt_put16(buf + pos, (uint16_t)tlen);
  pos += 2;
  if (tlen) {
    memcpy(buf + pos, token, tlen);
    pos += tlen;
  }
  return pos;
}

bool vt_join_decode_response(const uint8_t *buf, size_t len,
                             vt_join_status *status, bool *granted_player,
                             uint32_t *req_id,
                             uint8_t nonce[VT_JOIN_NONCE_SIZE],
                             char code[VT_JOIN_CODE_SIZE],
                             char token[VT_INVITE_TEXT_SIZE]) {
  if (!buf || len < JOIN_RESP_HEADER_SIZE || !status || !granted_player ||
      !req_id || !nonce || !code || !token) {
    return false;
  }
  if (buf[0] != VT_JOIN_PROTO_VERSION || buf[2] > 1u || buf[3] != 0) {
    return false;
  }
  size_t pos = 4;
  *status = (vt_join_status)buf[1];
  *granted_player = buf[2] == 1u;
  *req_id = vt_get32(buf + pos);
  pos += 4;
  memcpy(nonce, buf + pos, VT_JOIN_NONCE_SIZE);
  pos += VT_JOIN_NONCE_SIZE;
  memcpy(code, buf + pos, VT_JOIN_CODE_SIZE);
  code[VT_JOIN_CODE_SIZE - 1] = '\0';
  pos += VT_JOIN_CODE_SIZE;
  size_t tlen = vt_get16(buf + pos);
  pos += 2;
  if (tlen >= VT_INVITE_TEXT_SIZE || len != JOIN_RESP_HEADER_SIZE + tlen) {
    return false;
  }
  token[0] = '\0';
  if (tlen) {
    if (memchr(buf + pos, 0, tlen)) {
      return false;
    }
    memcpy(token, buf + pos, tlen);
    token[tlen] = '\0';
  }
  return true;
}

static bool all_zero_nonce(const uint8_t nonce[VT_JOIN_NONCE_SIZE]) {
  uint8_t acc = 0;
  for (size_t i = 0; i < VT_JOIN_NONCE_SIZE; i++) {
    acc |= nonce[i];
  }
  return acc == 0;
}

static void derive_request_code(const uint8_t nonce[VT_JOIN_NONCE_SIZE],
                                char out[VT_JOIN_CODE_SIZE]) {
  /* deterministic 6-digit matching code (NNN-NNN) from client nonce so both
   * devices can independently display and confirm the same request code */
  uint32_t a = vt_get32(nonce) % 1000u;
  uint32_t b = vt_get32(nonce + 4) % 1000u;
  snprintf(out, VT_JOIN_CODE_SIZE, "%03u-%03u", a, b);
}

static void clear_entry(vt_join_request_entry *e, vt_invites *invites,
                        uint64_t now_ns) {
  if (!e) {
    return;
  }
  if (invites && e->invite_id) {
    (void)vt_invites_revoke_id(invites, e->invite_id, now_ns);
  }
  OPENSSL_cleanse(e, sizeof(*e));
}

void vt_join_queue_init(vt_join_queue *q) {
  if (!q) {
    return;
  }
  *q = (vt_join_queue){
      .enabled = false,
      .request_ttl_ns = UINT64_C(60000000000),
      .approval_ttl_ns = UINT64_C(30000000000),
      .rate_window_ns = UINT64_C(2000000000),
  };
  const char *ttl_env = getenv("VULTITAP_JOIN_REQUEST_TTL_MS");
  if (ttl_env && *ttl_env) {
    unsigned long ms = strtoul(ttl_env, NULL, 10);
    if (ms >= 200 && ms <= VT_JOIN_MAX_REQUEST_MS) {
      q->request_ttl_ns = (uint64_t)ms * UINT64_C(1000000);
    }
  }
}

void vt_join_queue_clear(vt_join_queue *q, vt_invites *invites,
                         uint64_t now_ns) {
  if (!q) {
    return;
  }
  for (size_t i = 0; i < VT_JOIN_REQ_CAPACITY; i++) {
    clear_entry(&q->entries[i], invites, now_ns);
  }
}

void vt_join_queue_set_generation(vt_join_queue *q, uint64_t generation,
                                  vt_invites *invites, uint64_t now_ns) {
  if (!q || q->generation == generation) {
    return;
  }
  q->generation = generation;
  /* app switch clears pending requests and revokes unused approvals */
  vt_join_queue_clear(q, invites, now_ns);
}

void vt_join_queue_expire(vt_join_queue *q, vt_invites *invites,
                          uint64_t now_ns) {
  if (!q) {
    return;
  }
  for (size_t i = 0; i < VT_JOIN_REQ_CAPACITY; i++) {
    vt_join_request_entry *e = &q->entries[i];
    if (!e->id) {
      continue;
    }
    if (e->state == VT_JOIN_STATUS_PENDING && now_ns >= e->expires_ns) {
      e->state = VT_JOIN_STATUS_EXPIRED;
      e->notify_pending = e->peer_id != 0;
      if (!e->notify_pending) {
        clear_entry(e, invites, now_ns);
      }
    } else if (e->state != VT_JOIN_STATUS_PENDING && now_ns >= e->expires_ns &&
               (!e->notify_pending || e->state == VT_JOIN_STATUS_APPROVED ||
                now_ns - e->expires_ns >= q->approval_ttl_ns)) {
      /* An expired approval is unusable. Give a terminal status a bounded
       * delivery window when its recipient is still connected. */
      clear_entry(e, invites, now_ns);
    }
  }
}

void vt_join_queue_peer_left(vt_join_queue *q, uint32_t peer_id) {
  if (!q || !peer_id) {
    return;
  }
  for (size_t i = 0; i < VT_JOIN_REQ_CAPACITY; i++) {
    if (q->entries[i].id && q->entries[i].peer_id == peer_id) {
      q->entries[i].peer_id = 0;
      q->entries[i].notify_pending = false;
    }
  }
}

vt_join_status vt_join_queue_submit(vt_join_queue *q, uint32_t peer_id,
                                    const uint8_t nonce[VT_JOIN_NONCE_SIZE],
                                    bool want_player, const char *name,
                                    uint64_t now_ns,
                                    vt_join_request_entry **out_entry) {
  if (out_entry) {
    *out_entry = NULL;
  }
  if (!q || !q->enabled) {
    return VT_JOIN_STATUS_DISABLED;
  }
  if (!nonce || all_zero_nonce(nonce)) {
    return VT_JOIN_STATUS_DECLINED;
  }
  vt_join_queue_expire(q, NULL, now_ns);

  /* deduplicate retries from the same nonce */
  vt_join_request_entry *free_slot = NULL;
  for (size_t i = 0; i < VT_JOIN_REQ_CAPACITY; i++) {
    vt_join_request_entry *e = &q->entries[i];
    if (!e->id) {
      if (!free_slot) {
        free_slot = e;
      }
      continue;
    }
    if (!CRYPTO_memcmp(e->nonce, nonce, VT_JOIN_NONCE_SIZE)) {
      if (e->state == VT_JOIN_STATUS_APPROVED && !e->approval_token[0]) {
        return VT_JOIN_STATUS_EXPIRED;
      }
      e->peer_id = peer_id;
      e->notify_pending = true;
      if (out_entry) {
        *out_entry = e;
      }
      return e->state;
    }
  }

  /* enforce bounded queue and per-nonce rate window */
  if (!free_slot || q->next_id == UINT32_MAX) {
    return VT_JOIN_STATUS_RATE_LIMITED;
  }
  for (size_t i = 0; i < VT_JOIN_REQ_CAPACITY * 2; i++) {
    if (!CRYPTO_memcmp(q->rate_slots[i].nonce, nonce, VT_JOIN_NONCE_SIZE) &&
        q->rate_slots[i].last_submit_ns &&
        now_ns < q->rate_slots[i].last_submit_ns + q->rate_window_ns) {
      return VT_JOIN_STATUS_RATE_LIMITED;
    }
  }
  vt_join_rate_slot *rs =
      &q->rate_slots[q->rate_cursor++ % (VT_JOIN_REQ_CAPACITY * 2)];
  memcpy(rs->nonce, nonce, VT_JOIN_NONCE_SIZE);
  rs->last_submit_ns = now_ns;

  *free_slot = (vt_join_request_entry){
      .id = ++q->next_id,
      .peer_id = peer_id,
      .want_player = want_player,
      .state = VT_JOIN_STATUS_PENDING,
      .generation = q->generation,
      .created_ns = now_ns,
      .expires_ns = now_ns + q->request_ttl_ns,
      .notify_pending = true,
  };
  memcpy(free_slot->nonce, nonce, VT_JOIN_NONCE_SIZE);
  derive_request_code(nonce, free_slot->code);
  clean_guest_name(name, free_slot->name);
  if (out_entry) {
    *out_entry = free_slot;
  }
  return VT_JOIN_STATUS_PENDING;
}

bool vt_join_queue_cancel(vt_join_queue *q,
                          const uint8_t nonce[VT_JOIN_NONCE_SIZE],
                          vt_invites *invites, uint64_t now_ns) {
  if (!q || !nonce) {
    return false;
  }
  for (size_t i = 0; i < VT_JOIN_REQ_CAPACITY; i++) {
    vt_join_request_entry *e = &q->entries[i];
    if (e->id && !CRYPTO_memcmp(e->nonce, nonce, VT_JOIN_NONCE_SIZE)) {
      clear_entry(e, invites, now_ns);
      return true;
    }
  }
  return false;
}

bool vt_join_queue_approve(vt_join_queue *q, uint32_t req_id, bool grant_player,
                           const char *app_id, vt_invites *invites,
                           uint64_t now_ns, char *err, size_t err_cap) {
  if (!q || !invites || !req_id) {
    if (err && err_cap) {
      snprintf(err, err_cap, "invalid approval request");
    }
    return false;
  }
  vt_join_queue_expire(q, invites, now_ns);
  for (size_t i = 0; i < VT_JOIN_REQ_CAPACITY; i++) {
    vt_join_request_entry *e = &q->entries[i];
    if (e->id != req_id) {
      continue;
    }
    if (e->state != VT_JOIN_STATUS_PENDING) {
      if (err && err_cap) {
        snprintf(err, err_cap, "request already resolved");
      }
      return false;
    }
    if (e->generation != q->generation) {
      clear_entry(e, invites, now_ns);
      if (err && err_cap) {
        snprintf(err, err_cap, "request expired after app switch");
      }
      return false;
    }
    char token[VT_INVITE_TEXT_SIZE];
    uint32_t inv_id = 0;
    if (!vt_invites_create(invites, app_id ? app_id : "", grant_player, 0,
                           e->name, q->approval_ttl_ns, now_ns, token,
                           &inv_id)) {
      if (err && err_cap) {
        snprintf(err, err_cap, "could not create approval invite");
      }
      return false;
    }
    e->state = VT_JOIN_STATUS_APPROVED;
    e->granted_player = grant_player;
    e->invite_id = inv_id;
    e->expires_ns = now_ns + q->approval_ttl_ns;
    memcpy(e->approval_token, token, sizeof(e->approval_token));
    OPENSSL_cleanse(token, sizeof(token));
    e->notify_pending = e->peer_id != 0;
    return true;
  }
  if (err && err_cap) {
    snprintf(err, err_cap, "request not found");
  }
  return false;
}

bool vt_join_queue_decline(vt_join_queue *q, uint32_t req_id, char *err,
                           size_t err_cap) {
  if (!q || !req_id) {
    if (err && err_cap) {
      snprintf(err, err_cap, "invalid decline request");
    }
    return false;
  }
  for (size_t i = 0; i < VT_JOIN_REQ_CAPACITY; i++) {
    vt_join_request_entry *e = &q->entries[i];
    if (e->id != req_id) {
      continue;
    }
    if (e->state != VT_JOIN_STATUS_PENDING) {
      if (err && err_cap) {
        snprintf(err, err_cap, "request already resolved");
      }
      return false;
    }
    e->state = VT_JOIN_STATUS_DECLINED;
    e->notify_pending = e->peer_id != 0;
    if (!e->notify_pending) {
      OPENSSL_cleanse(e, sizeof(*e));
    }
    return true;
  }
  if (err && err_cap) {
    snprintf(err, err_cap, "request not found");
  }
  return false;
}
