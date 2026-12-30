#define _POSIX_C_SOURCE 200809L

#include "platform/base.h"
#include "vtap/vtap.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zstd.h>

static bool fail(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "invalid bundle");
  }
  return false;
}

static char ascii_lower(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool ascii_ieq_n(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (ascii_lower(a[i]) != ascii_lower(b[i])) {
      return false;
    }
  }
  return true;
}

static bool valid_id_char(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
}

static bool valid_app_id(const char *s) {
  if (!s || !*s || !strcmp(s, ".") || !strcmp(s, "..")) {
    return false;
  }
  size_t len = strlen(s);
  if (len >= VT_VTAP_ID_MAX) {
    return false;
  }
  for (size_t i = 0; i < len; i++) {
    if (!valid_id_char((unsigned char)s[i])) {
      return false;
    }
  }
  return true;
}

void vt_vtap_inventory_free(vt_vtap_inventory *inv) {
  if (!inv) {
    return;
  }
  free(inv->entries);
  *inv = (vt_vtap_inventory){0};
}

bool vt_vtap_valid_path(const char *path, char *err, size_t err_cap) {
  if (!path || !*path) {
    return fail(err, err_cap, "empty archive path");
  }
  size_t len = strlen(path);
  if (len > VT_VTAP_PATH_MAX) {
    return fail(err, err_cap, "archive path exceeds 99 bytes");
  }
  if (path[0] == '/' || path[len - 1] == '/') {
    return fail(err, err_cap, "archive path must be relative");
  }
  size_t components = 0;
  const char *p = path;
  while (*p) {
    const char *slash = strchr(p, '/');
    size_t clen = slash ? (size_t)(slash - p) : strlen(p);
    if (!clen) {
      return fail(err, err_cap, "empty path component");
    }
    if ((clen == 1 && p[0] == '.') ||
        (clen == 2 && p[0] == '.' && p[1] == '.')) {
      return fail(err, err_cap, "dot path component not allowed");
    }
    for (size_t i = 0; i < clen; i++) {
      if (!valid_id_char((unsigned char)p[i])) {
        return fail(err, err_cap, "disallowed character in archive path");
      }
    }
    components++;
    if (components > VT_VTAP_MAX_COMPONENTS) {
      return fail(err, err_cap, "archive path exceeds 8 components");
    }
    if (!slash) {
      break;
    }
    p = slash + 1;
  }
  if (!strcmp(path, "manifest.ini") || !strcmp(path, "bin/app")) {
    return true;
  }
  if (components >= 2 &&
      (strncmp(path, "lib/", 4) == 0 || strncmp(path, "assets/", 7) == 0 ||
       strncmp(path, "licenses/", 9) == 0)) {
    return true;
  }
  return fail(err, err_cap,
              "path must be manifest.ini, bin/app, or under lib/, assets/, "
              "or licenses/");
}

static bool paths_collide(const char *a, const char *b) {
  /* compare component by component to catch exact duplicates, case collisions
   * on files or implicit parent directories, and file/directory conflicts */
  const char *pa = a;
  const char *pb = b;
  while (*pa && *pb) {
    const char *sa = strchr(pa, '/');
    const char *sb = strchr(pb, '/');
    size_t la = sa ? (size_t)(sa - pa) : strlen(pa);
    size_t lb = sb ? (size_t)(sb - pb) : strlen(pb);
    if (la != lb || !ascii_ieq_n(pa, pb, la)) {
      return false;
    }
    if (!sa || !sb) {
      /* either both ended (duplicate/case-collision) or one ended while the
       * other has more components (file vs directory conflict) */
      return true;
    }
    if (memcmp(pa, pb, la) != 0) {
      /* same parent directory prefix with differing case */
      return true;
    }
    pa = sa + 1;
    pb = sb + 1;
  }
  return true;
}

bool vt_vtap_check_path_collision(const char *const *existing, size_t count,
                                  const char *new_path, char *err,
                                  size_t err_cap) {
  for (size_t i = 0; i < count; i++) {
    if (paths_collide(existing[i], new_path)) {
      return fail(err, err_cap, "duplicate, case, or directory path collision");
    }
  }
  return true;
}

static char *trim_ascii(char *s) {
  while (*s == ' ' || *s == '\t') {
    s++;
  }
  size_t n = strlen(s);
  while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) {
    s[--n] = '\0';
  }
  return s;
}

bool vt_vtap_parse_manifest(const char *text, size_t len, vt_vtap_manifest *out,
                            char *err, size_t err_cap) {
  if (!text || !len || len > VT_VTAP_MANIFEST_MAX || !out) {
    return fail(err, err_cap, "invalid manifest size");
  }
  if (memchr(text, '\0', len)) {
    return fail(err, err_cap, "manifest contains NUL byte");
  }
  *out = (vt_vtap_manifest){0};
  char *copy = malloc(len + 1);
  if (!copy) {
    return fail(err, err_cap, "out of memory");
  }
  memcpy(copy, text, len);
  copy[len] = '\0';

  enum { SEC_NONE = 0, SEC_BUNDLE = 1, SEC_TARGET = 2 } sec = SEC_NONE;
  bool seen_bundle = false, seen_target = false;
  bool has_format = false, has_id = false, has_version = false, has_ipc = false;
  bool has_os = false, has_arch = false, has_abi = false, has_abi_min = false;

  char *line = copy;
  bool ok = true;
  while (line && ok) {
    char *nl = strchr(line, '\n');
    if (nl) {
      *nl = '\0';
    }
    char *s = trim_ascii(line);
    if (*s && *s != '#' && *s != ';') {
      if (s[0] == '[') {
        size_t slen = strlen(s);
        if (slen < 3 || s[slen - 1] != ']') {
          ok = fail(err, err_cap, "malformed manifest section");
          break;
        }
        s[slen - 1] = '\0';
        const char *name = s + 1;
        if (strcmp(name, "bundle") == 0) {
          if (seen_bundle) {
            ok = fail(err, err_cap, "duplicate [bundle] section");
            break;
          }
          seen_bundle = true;
          sec = SEC_BUNDLE;
        } else if (strcmp(name, "target") == 0) {
          if (seen_target) {
            ok = fail(err, err_cap, "duplicate [target] section");
            break;
          }
          seen_target = true;
          sec = SEC_TARGET;
        } else {
          ok = fail(err, err_cap, "unsupported manifest section");
          break;
        }
      } else {
        if (sec == SEC_NONE) {
          ok = fail(err, err_cap, "manifest key outside section");
          break;
        }
        char *eq = strchr(s, '=');
        if (!eq) {
          ok = fail(err, err_cap, "malformed manifest line");
          break;
        }
        *eq = '\0';
        const char *key = trim_ascii(s);
        const char *val = trim_ascii(eq + 1);
        if (!*key || !*val) {
          ok = fail(err, err_cap, "empty manifest key or value");
          break;
        }
        if (sec == SEC_BUNDLE) {
          if (strcmp(key, "format") == 0) {
            if (has_format || strcmp(val, "1") != 0) {
              ok = fail(err, err_cap, "unsupported or duplicate bundle format");
              break;
            }
            has_format = true;
            out->format = VT_VTAP_FORMAT_V1;
          } else if (strcmp(key, "id") == 0) {
            if (has_id || !valid_app_id(val) ||
                !vt_str_copy(out->id, sizeof(out->id), val)) {
              ok = fail(err, err_cap, "invalid or duplicate bundle id");
              break;
            }
            has_id = true;
          } else if (strcmp(key, "version") == 0) {
            if (has_version ||
                !vt_str_copy(out->version, sizeof(out->version), val)) {
              ok = fail(err, err_cap, "invalid or duplicate bundle version");
              break;
            }
            for (const unsigned char *p = (const unsigned char *)val; *p; p++) {
              if (*p < 0x20 || *p >= 0x7f) {
                ok = fail(err, err_cap, "non-ASCII bundle version");
                break;
              }
            }
            has_version = true;
          } else if (strcmp(key, "ipc") == 0) {
            if (has_ipc || strcmp(val, "2") != 0) {
              ok = fail(err, err_cap, "unsupported or duplicate bundle ipc");
              break;
            }
            has_ipc = true;
            out->ipc = VT_VTAP_IPC_V2;
          } else {
            ok = fail(err, err_cap, "unsupported key in [bundle]");
            break;
          }
        } else {
          if (strcmp(key, "os") == 0) {
            if (has_os ||
                !vt_str_copy(out->target.os, sizeof(out->target.os), val)) {
              ok = fail(err, err_cap, "invalid or duplicate target os");
              break;
            }
            has_os = true;
          } else if (strcmp(key, "arch") == 0) {
            if (has_arch ||
                !vt_str_copy(out->target.arch, sizeof(out->target.arch), val)) {
              ok = fail(err, err_cap, "invalid or duplicate target arch");
              break;
            }
            has_arch = true;
          } else if (strcmp(key, "abi") == 0) {
            if (has_abi ||
                !vt_str_copy(out->target.abi, sizeof(out->target.abi), val)) {
              ok = fail(err, err_cap, "invalid or duplicate target abi");
              break;
            }
            has_abi = true;
          } else if (strcmp(key, "abi_min") == 0) {
            if (has_abi_min || !vt_str_copy(out->target.abi_min,
                                            sizeof(out->target.abi_min), val)) {
              ok = fail(err, err_cap, "invalid or duplicate target abi_min");
              break;
            }
            has_abi_min = true;
          } else {
            ok = fail(err, err_cap, "unsupported key in [target]");
            break;
          }
        }
      }
    }
    line = nl ? nl + 1 : NULL;
  }
  free(copy);
  if (!ok) {
    return false;
  }
  if (!has_format || !has_id || !has_ipc) {
    return fail(err, err_cap, "missing required [bundle] field");
  }
  if (!has_os || !has_arch || !has_abi || !has_abi_min) {
    return fail(err, err_cap, "missing required [target] field");
  }
  return vt_vtap_target_validate(&out->target, err, err_cap);
}

static bool all_zero(const uint8_t *buf, size_t len) {
  uint8_t acc = 0;
  for (size_t i = 0; i < len; i++) {
    acc |= buf[i];
  }
  return acc == 0;
}

static bool parse_octal(const uint8_t *field, size_t len, uint64_t *out,
                        bool allow_empty) {
  size_t i = 0;
  while (i < len && field[i] == ' ') {
    i++;
  }
  if (i == len || field[i] == '\0') {
    if (!allow_empty) {
      return false;
    }
    for (; i < len; i++) {
      if (field[i] != '\0' && field[i] != ' ') {
        return false;
      }
    }
    *out = 0;
    return true;
  }
  uint64_t val = 0;
  bool have_digit = false;
  while (i < len && field[i] >= '0' && field[i] <= '7') {
    if (val > (UINT64_MAX >> 3)) {
      return false;
    }
    val = (val << 3) | (uint64_t)(field[i] - '0');
    have_digit = true;
    i++;
  }
  if (!have_digit) {
    return false;
  }
  for (; i < len; i++) {
    if (field[i] != '\0' && field[i] != ' ') {
      return false;
    }
  }
  *out = val;
  return true;
}

static void digest_to_hex(const uint8_t digest[32], char hex[65]) {
  static const char table[] = "0123456789abcdef";
  for (size_t i = 0; i < 32; i++) {
    hex[i * 2] = table[digest[i] >> 4];
    hex[i * 2 + 1] = table[digest[i] & 0x0f];
  }
  hex[64] = '\0';
}

enum ustar_state {
  USTAR_HEADER = 0,
  USTAR_PAYLOAD = 1,
  USTAR_PAD = 2,
  USTAR_ZERO_ONE = 3,
  USTAR_DONE = 4,
};

typedef struct {
  enum ustar_state state;
  uint8_t block[VT_VTAP_USTAR_BLOCK];
  size_t block_len;
  uint64_t decompressed;
  uint64_t file_rem;
  size_t pad_rem;
  vt_vtap_inventory *inv;
  size_t inv_cap;
  const vt_vtap_sink *sink;
  EVP_MD_CTX *file_md;
  char manifest_buf[VT_VTAP_MANIFEST_MAX];
  size_t manifest_len;
  uint8_t exec_hdr[256];
  size_t exec_hdr_len;
  bool have_manifest;
  bool have_app;
} ustar_reader;

static bool finish_current_file(ustar_reader *r, char *err, size_t err_cap) {
  vt_vtap_entry *cur = &r->inv->entries[r->inv->count - 1];
  uint8_t digest[32];
  unsigned dlen = 0;
  if (EVP_DigestFinal_ex(r->file_md, digest, &dlen) != 1 || dlen != 32) {
    return fail(err, err_cap, "failed to finalize file digest");
  }
  digest_to_hex(digest, cur->sha256);

  if (r->inv->count == 1) {
    if (!vt_vtap_parse_manifest(r->manifest_buf, r->manifest_len,
                                &r->inv->manifest, err, err_cap)) {
      return false;
    }
    r->have_manifest = true;
  } else if (r->inv->count == 2) {
    if (!vt_vtap_target_check_executable(&r->inv->manifest.target, r->exec_hdr,
                                         r->exec_hdr_len, cur->size, err,
                                         err_cap)) {
      return false;
    }
    r->have_app = true;
  }
  if (r->sink && r->sink->end_file &&
      !r->sink->end_file(r->sink->ctx, cur->path, cur->sha256, err, err_cap)) {
    return false;
  }
  return true;
}

static bool handle_header_block(ustar_reader *r, char *err, size_t err_cap) {
  const uint8_t *h = r->block;
  if (all_zero(h, VT_VTAP_USTAR_BLOCK)) {
    if (!r->have_manifest || !r->have_app) {
      return fail(err, err_cap, "bundle missing manifest.ini or bin/app");
    }
    r->state = USTAR_ZERO_ONE;
    return true;
  }

  /* verify ustar magic, version, typeflag and empty link/prefix fields */
  if (memcmp(h + 257, "ustar\0", 6) != 0 || memcmp(h + 263, "00", 2) != 0) {
    return fail(err, err_cap, "invalid ustar magic or version");
  }
  if (h[156] != '0') {
    return fail(err, err_cap, "only regular files are allowed in vtap");
  }
  if (!all_zero(h + 157, 100) || !all_zero(h + 345, 155) ||
      !all_zero(h + 500, 12)) {
    return fail(err, err_cap, "unsupported non-zero ustar header field");
  }
  uint64_t chksum = 0, mode = 0, uid = 0, gid = 0, size = 0, mtime = 0;
  uint64_t devmaj = 0, devmin = 0;
  if (!parse_octal(h + 148, 8, &chksum, false) ||
      !parse_octal(h + 100, 8, &mode, false) ||
      !parse_octal(h + 108, 8, &uid, false) ||
      !parse_octal(h + 116, 8, &gid, false) ||
      !parse_octal(h + 124, 12, &size, false) ||
      !parse_octal(h + 136, 12, &mtime, false) ||
      !parse_octal(h + 329, 8, &devmaj, true) ||
      !parse_octal(h + 337, 8, &devmin, true) || devmaj != 0 || devmin != 0) {
    return fail(err, err_cap, "invalid octal field in ustar header");
  }
  uint64_t computed = 0;
  for (size_t i = 0; i < VT_VTAP_USTAR_BLOCK; i++) {
    computed += (i >= 148 && i < 156) ? (uint64_t)' ' : (uint64_t)h[i];
  }
  if (computed != chksum) {
    return fail(err, err_cap, "invalid ustar header checksum");
  }

  /* name must be NUL-terminated within 100 bytes with zero tail */
  const uint8_t *nul = memchr(h, '\0', 100);
  if (!nul || !all_zero(nul, (size_t)((h + 100) - nul))) {
    return fail(err, err_cap, "invalid ustar name field");
  }
  const char *name = (const char *)h;
  if (!vt_vtap_valid_path(name, err, err_cap)) {
    return false;
  }

  size_t idx = r->inv->count;
  if (idx >= VT_VTAP_MAX_FILES) {
    return fail(err, err_cap, "bundle exceeds 1024-file limit");
  }
  if (idx == 0) {
    if (strcmp(name, "manifest.ini") != 0) {
      return fail(err, err_cap, "first entry must be manifest.ini");
    }
    if (!size || size > VT_VTAP_MANIFEST_MAX) {
      return fail(err, err_cap, "manifest.ini exceeds 16 KiB limit");
    }
  } else if (idx == 1) {
    if (strcmp(name, "bin/app") != 0) {
      return fail(err, err_cap, "second entry must be bin/app");
    }
    if (size < 64) {
      return fail(err, err_cap, "bin/app is too small");
    }
  } else {
    if (strncmp(name, "lib/", 4) != 0 && strncmp(name, "assets/", 7) != 0 &&
        strncmp(name, "licenses/", 9) != 0) {
      return fail(err, err_cap, "unexpected entry after bin/app");
    }
    if (idx >= 3 && strcmp(r->inv->entries[idx - 1].path, name) >= 0) {
      return fail(err, err_cap,
                  "entries after bin/app must be strictly sorted");
    }
  }
  /* check case and file/directory collisions against all prior entries */
  for (size_t i = 0; i < idx; i++) {
    if (paths_collide(r->inv->entries[i].path, name)) {
      return fail(err, err_cap, "duplicate, case, or directory path collision");
    }
  }

  /* check decompressed budget before reading payload, padding and EOF blocks */
  uint64_t rem = size % VT_VTAP_USTAR_BLOCK;
  uint64_t pad = rem ? (VT_VTAP_USTAR_BLOCK - rem) : 0;
  uint64_t eof_blocks = 2 * VT_VTAP_USTAR_BLOCK;
  if (size > VT_VTAP_MAX_DECOMPRESSED ||
      pad > VT_VTAP_MAX_DECOMPRESSED - size ||
      eof_blocks > VT_VTAP_MAX_DECOMPRESSED - (size + pad) ||
      size + pad + eof_blocks > VT_VTAP_MAX_DECOMPRESSED - r->decompressed) {
    return fail(err, err_cap, "bundle exceeds 1 GiB decompressed limit");
  }

  if (r->inv->count == r->inv_cap) {
    size_t next_cap = r->inv_cap ? r->inv_cap * 2 : 16;
    if (next_cap > VT_VTAP_MAX_FILES) {
      next_cap = VT_VTAP_MAX_FILES;
    }
    vt_vtap_entry *grown =
        realloc(r->inv->entries, next_cap * sizeof(*r->inv->entries));
    if (!grown) {
      return fail(err, err_cap, "out of memory");
    }
    r->inv->entries = grown;
    r->inv_cap = next_cap;
  }
  vt_vtap_entry *entry = &r->inv->entries[r->inv->count++];
  *entry = (vt_vtap_entry){
      .size = size,
      .mode = (idx == 1) ? 0555u : 0444u,
  };
  vt_str_copy(entry->path, sizeof(entry->path), name);
  if (EVP_DigestInit_ex(r->file_md, EVP_sha256(), NULL) != 1) {
    return fail(err, err_cap, "failed to initialize file digest");
  }
  if (r->sink && r->sink->begin_file &&
      !r->sink->begin_file(r->sink->ctx, entry->path, entry->size, entry->mode,
                           err, err_cap)) {
    return false;
  }

  r->file_rem = size;
  r->pad_rem = (size_t)pad;
  if (size == 0) {
    if (!finish_current_file(r, err, err_cap)) {
      return false;
    }
    r->state = USTAR_HEADER;
  } else {
    r->state = USTAR_PAYLOAD;
  }
  return true;
}

static bool feed_ustar(ustar_reader *r, const uint8_t *data, size_t len,
                       char *err, size_t err_cap) {
  if (len > VT_VTAP_MAX_DECOMPRESSED - r->decompressed) {
    return fail(err, err_cap, "bundle exceeds 1 GiB decompressed limit");
  }
  size_t off = 0;
  while (off < len) {
    switch (r->state) {
    case USTAR_HEADER:
    case USTAR_ZERO_ONE: {
      size_t take = VT_VTAP_USTAR_BLOCK - r->block_len;
      if (take > len - off) {
        take = len - off;
      }
      memcpy(r->block + r->block_len, data + off, take);
      r->block_len += take;
      r->decompressed += take;
      off += take;
      if (r->block_len == VT_VTAP_USTAR_BLOCK) {
        r->block_len = 0;
        if (r->state == USTAR_HEADER) {
          if (!handle_header_block(r, err, err_cap)) {
            return false;
          }
        } else {
          if (!all_zero(r->block, VT_VTAP_USTAR_BLOCK)) {
            return fail(err, err_cap, "expected second terminal zero block");
          }
          r->state = USTAR_DONE;
        }
      }
      break;
    }
    case USTAR_PAYLOAD: {
      size_t take = (r->file_rem < (uint64_t)(len - off)) ? (size_t)r->file_rem
                                                          : (len - off);
      const uint8_t *chunk = data + off;
      if (EVP_DigestUpdate(r->file_md, chunk, take) != 1) {
        return fail(err, err_cap, "failed to hash file payload");
      }
      if (r->inv->count == 1) {
        if (take > VT_VTAP_MANIFEST_MAX - r->manifest_len) {
          return fail(err, err_cap, "manifest.ini exceeds 16 KiB limit");
        }
        memcpy(r->manifest_buf + r->manifest_len, chunk, take);
        r->manifest_len += take;
      } else if (r->inv->count == 2 && r->exec_hdr_len < sizeof(r->exec_hdr)) {
        size_t hdr_take = sizeof(r->exec_hdr) - r->exec_hdr_len;
        if (hdr_take > take) {
          hdr_take = take;
        }
        memcpy(r->exec_hdr + r->exec_hdr_len, chunk, hdr_take);
        r->exec_hdr_len += hdr_take;
      }
      if (r->sink && r->sink->write_data &&
          !r->sink->write_data(r->sink->ctx, chunk, take, err, err_cap)) {
        return false;
      }
      r->file_rem -= take;
      r->decompressed += take;
      off += take;
      if (r->file_rem == 0) {
        if (!finish_current_file(r, err, err_cap)) {
          return false;
        }
        r->state = r->pad_rem ? USTAR_PAD : USTAR_HEADER;
      }
      break;
    }
    case USTAR_PAD: {
      size_t take = r->pad_rem;
      if (take > len - off) {
        take = len - off;
      }
      if (!all_zero(data + off, take)) {
        return fail(err, err_cap, "non-zero ustar padding byte");
      }
      r->pad_rem -= take;
      r->decompressed += take;
      off += take;
      if (r->pad_rem == 0) {
        r->state = USTAR_HEADER;
      }
      break;
    }
    case USTAR_DONE:
      return fail(err, err_cap, "trailing data after terminal zero blocks");
    }
  }
  return true;
}

bool vt_vtap_read_file(const char *path, const vt_vtap_sink *sink,
                       vt_vtap_inventory *out, const atomic_bool *cancelled,
                       char *err, size_t err_cap) {
  if (!path || !*path || !out) {
    return fail(err, err_cap, "invalid vtap read arguments");
  }
  *out = (vt_vtap_inventory){0};
  int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    return fail(err, err_cap, "could not open bundle file");
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      (uint64_t)st.st_size > VT_VTAP_MAX_COMPRESSED) {
    close(fd);
    return fail(err, err_cap, "invalid or oversized bundle file");
  }
  FILE *fp = fdopen(fd, "rb");
  if (!fp) {
    close(fd);
    return fail(err, err_cap, "could not open bundle stream");
  }

  ZSTD_DCtx *dctx = ZSTD_createDCtx();
  EVP_MD_CTX *archive_md = EVP_MD_CTX_new();
  EVP_MD_CTX *file_md = EVP_MD_CTX_new();
  uint8_t *in_buf = malloc(65536);
  uint8_t *out_buf = malloc(65536);
  bool ok = dctx && archive_md && file_md && in_buf && out_buf &&
            !ZSTD_isError(ZSTD_DCtx_setParameter(dctx, ZSTD_d_windowLogMax,
                                                 VT_VTAP_WINDOW_LOG_MAX)) &&
            EVP_DigestInit_ex(archive_md, EVP_sha256(), NULL) == 1;
  if (!ok) {
    fail(err, err_cap, "could not initialize bundle decoder");
  }

  ustar_reader reader = {
      .state = USTAR_HEADER,
      .inv = out,
      .sink = sink,
      .file_md = file_md,
  };
  bool frame_done = false;
  uint64_t archive_bytes = 0;

  while (ok) {
    if (cancelled && atomic_load(cancelled)) {
      ok = fail(err, err_cap, "bundle verification cancelled");
      break;
    }
    size_t nread = fread(in_buf, 1, 65536, fp);
    if (nread == 0) {
      if (ferror(fp)) {
        ok = fail(err, err_cap, "error reading bundle file");
      }
      break;
    }
    if (frame_done) {
      ok = fail(err, err_cap, "trailing bytes or extra frame after zstd frame");
      break;
    }
    if (nread > VT_VTAP_MAX_COMPRESSED - archive_bytes) {
      ok = fail(err, err_cap, "bundle exceeds 512 MiB limit");
      break;
    }
    archive_bytes += nread;
    if (EVP_DigestUpdate(archive_md, in_buf, nread) != 1) {
      ok = fail(err, err_cap, "failed to hash bundle archive");
      break;
    }
    ZSTD_inBuffer zin = {.src = in_buf, .size = nread, .pos = 0};
    size_t zrc = 0;
    ZSTD_outBuffer zout = {0};
    do {
      if (cancelled && atomic_load(cancelled)) {
        ok = fail(err, err_cap, "bundle verification cancelled");
        break;
      }
      if (frame_done) {
        ok = fail(err, err_cap,
                  "trailing bytes or extra frame after zstd frame");
        break;
      }
      zout = (ZSTD_outBuffer){.dst = out_buf, .size = 65536, .pos = 0};
      zrc = ZSTD_decompressStream(dctx, &zout, &zin);
      if (ZSTD_isError(zrc)) {
        ok = fail(err, err_cap, ZSTD_getErrorName(zrc));
        break;
      }
      if (zout.pos && !feed_ustar(&reader, out_buf, zout.pos, err, err_cap)) {
        ok = false;
        break;
      }
      if (zrc == 0) {
        frame_done = true;
      }
    } while (ok && (zin.pos < zin.size || (zrc > 0 && zout.pos == zout.size)));
  }

  if (ok) {
    if (!frame_done) {
      ok = fail(err, err_cap, "truncated zstd frame");
    } else if (reader.state != USTAR_DONE || reader.block_len != 0) {
      ok = fail(err, err_cap, "truncated or malformed ustar archive");
    } else if (archive_bytes != (uint64_t)st.st_size) {
      ok = fail(err, err_cap, "bundle size changed while reading");
    } else {
      uint8_t digest[32];
      unsigned dlen = 0;
      if (EVP_DigestFinal_ex(archive_md, digest, &dlen) != 1 || dlen != 32) {
        ok = fail(err, err_cap, "failed to finalize archive digest");
      } else {
        digest_to_hex(digest, out->archive_sha256);
        out->archive_bytes = archive_bytes;
        out->decompressed_bytes = reader.decompressed;
      }
    }
  }

  free(out_buf);
  free(in_buf);
  EVP_MD_CTX_free(file_md);
  EVP_MD_CTX_free(archive_md);
  ZSTD_freeDCtx(dctx);
  fclose(fp);
  if (!ok) {
    vt_vtap_inventory_free(out);
  }
  return ok;
}
