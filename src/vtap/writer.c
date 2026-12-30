#define _POSIX_C_SOURCE 200809L

#include "platform/base.h"
#include "platform/file.h"
#include "vtap/vtap.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zstd.h>

static bool fail(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "could not create bundle");
  }
  return false;
}

typedef struct {
  char rel[VT_VTAP_PATH_MAX + 1];
  uint64_t size;
  unsigned mode;
} pack_item;

typedef struct {
  pack_item *items;
  size_t count;
  size_t cap;
} pack_list;

static bool allowed_dir_prefix(const char *rel) {
  return strcmp(rel, "bin") == 0 || strcmp(rel, "lib") == 0 ||
         strcmp(rel, "assets") == 0 || strcmp(rel, "licenses") == 0 ||
         strncmp(rel, "lib/", 4) == 0 || strncmp(rel, "assets/", 7) == 0 ||
         strncmp(rel, "licenses/", 9) == 0;
}

static bool valid_component(const char *name) {
  if (!name || !*name || !strcmp(name, ".") || !strcmp(name, "..")) {
    return false;
  }
  for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
    if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
          (*p >= '0' && *p <= '9') || *p == '.' || *p == '-' || *p == '_')) {
      return false;
    }
  }
  return true;
}

static bool scan_dir(int dir_fd, const char *prefix, size_t depth,
                     pack_list *list, char *err, size_t err_cap) {
  if (depth >= VT_VTAP_MAX_COMPONENTS) {
    return fail(err, err_cap, "directory depth exceeds 8 components");
  }
  int dup_fd = dup(dir_fd);
  if (dup_fd < 0) {
    return fail(err, err_cap, "could not duplicate directory descriptor");
  }
  (void)fcntl(dup_fd, F_SETFD, FD_CLOEXEC);
  DIR *dir = fdopendir(dup_fd);
  if (!dir) {
    close(dup_fd);
    return fail(err, err_cap, "could not read source directory");
  }

  bool ok = true;
  while (ok) {
    errno = 0;
    struct dirent *de = readdir(dir);
    if (!de) {
      if (errno) {
        ok = fail(err, err_cap, "could not read source directory");
      }
      break;
    }
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
      continue;
    }
    if (!valid_component(de->d_name)) {
      ok = fail(err, err_cap, "disallowed character in source filename");
      break;
    }
    char rel[VT_VTAP_PATH_MAX + 1];
    int n = prefix[0] ? snprintf(rel, sizeof(rel), "%s/%s", prefix, de->d_name)
                      : snprintf(rel, sizeof(rel), "%s", de->d_name);
    if (n <= 0 || (size_t)n >= sizeof(rel)) {
      ok = fail(err, err_cap, "archive path exceeds 99 bytes");
      break;
    }
    struct stat st;
    if (fstatat(dir_fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
      ok = fail(err, err_cap, "could not stat source entry");
      break;
    }
    if (S_ISDIR(st.st_mode)) {
      if (!allowed_dir_prefix(rel)) {
        ok = fail(err, err_cap, "disallowed directory in bundle source");
        break;
      }
      int sub_fd = openat(dir_fd, de->d_name,
                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (sub_fd < 0) {
        ok = fail(err, err_cap, "could not open source subdirectory");
        break;
      }
      ok = scan_dir(sub_fd, rel, depth + 1, list, err, err_cap);
      close(sub_fd);
    } else if (S_ISREG(st.st_mode)) {
      if (!vt_vtap_valid_path(rel, err, err_cap)) {
        ok = false;
        break;
      }
      if (list->count >= VT_VTAP_MAX_FILES) {
        ok = fail(err, err_cap, "bundle exceeds 1024-file limit");
        break;
      }
      if (st.st_size < 0) {
        ok = fail(err, err_cap, "invalid source file size");
        break;
      }
      if (list->count == list->cap) {
        size_t next_cap = list->cap ? list->cap * 2 : 16;
        if (next_cap > VT_VTAP_MAX_FILES) {
          next_cap = VT_VTAP_MAX_FILES;
        }
        pack_item *grown = realloc(list->items, next_cap * sizeof(*grown));
        if (!grown) {
          ok = fail(err, err_cap, "out of memory");
          break;
        }
        list->items = grown;
        list->cap = next_cap;
      }
      pack_item *item = &list->items[list->count++];
      *item = (pack_item){
          .size = (uint64_t)st.st_size,
          .mode = strcmp(rel, "bin/app") == 0 ? 0555u : 0444u,
      };
      vt_str_copy(item->rel, sizeof(item->rel), rel);
    } else {
      ok = fail(err, err_cap, "only regular files and directories are allowed");
      break;
    }
  }
  closedir(dir);
  return ok;
}

static int item_rank(const char *rel) {
  if (strcmp(rel, "manifest.ini") == 0) {
    return 0;
  }
  if (strcmp(rel, "bin/app") == 0) {
    return 1;
  }
  return 2;
}

static int compare_items(const void *a, const void *b) {
  const pack_item *ia = a;
  const pack_item *ib = b;
  int ra = item_rank(ia->rel);
  int rb = item_rank(ib->rel);
  if (ra != rb) {
    return ra - rb;
  }
  return strcmp(ia->rel, ib->rel);
}

static void build_ustar_header(uint8_t hdr[VT_VTAP_USTAR_BLOCK],
                               const pack_item *item) {
  memset(hdr, 0, VT_VTAP_USTAR_BLOCK);
  vt_str_copy((char *)hdr, 100, item->rel);
  snprintf((char *)hdr + 100, 8, "%07o", item->mode);
  snprintf((char *)hdr + 108, 8, "%07o", 0u);
  snprintf((char *)hdr + 116, 8, "%07o", 0u);
  snprintf((char *)hdr + 124, 12, "%011llo", (unsigned long long)item->size);
  snprintf((char *)hdr + 136, 12, "%011o", 0u);
  memset(hdr + 148, ' ', 8);
  hdr[156] = '0';
  memcpy(hdr + 257, "ustar\0", 6);
  memcpy(hdr + 263, "00", 2);
  unsigned sum = 0;
  for (size_t i = 0; i < VT_VTAP_USTAR_BLOCK; i++) {
    sum += hdr[i];
  }
  snprintf((char *)hdr + 148, 7, "%06o", sum);
  hdr[154] = '\0';
  hdr[155] = ' ';
}

typedef struct {
  ZSTD_CCtx *cctx;
  FILE *fp;
  uint8_t *out_buf;
  size_t out_cap;
  uint64_t written;
} zstd_writer;

static bool zstd_write(zstd_writer *w, const void *data, size_t len,
                       ZSTD_EndDirective mode, char *err, size_t err_cap) {
  ZSTD_inBuffer zin = {.src = data, .size = len, .pos = 0};
  while (true) {
    ZSTD_outBuffer zout = {.dst = w->out_buf, .size = w->out_cap, .pos = 0};
    size_t rem = ZSTD_compressStream2(w->cctx, &zout, &zin, mode);
    if (ZSTD_isError(rem)) {
      return fail(err, err_cap, ZSTD_getErrorName(rem));
    }
    if (zout.pos) {
      if (zout.pos > VT_VTAP_MAX_COMPRESSED - w->written) {
        return fail(err, err_cap, "compressed bundle exceeds 512 MiB limit");
      }
      if (fwrite(w->out_buf, 1, zout.pos, w->fp) != zout.pos) {
        return fail(err, err_cap, "failed to write bundle output");
      }
      w->written += zout.pos;
    }
    if (mode == ZSTD_e_end ? (rem == 0) : (zin.pos == zin.size)) {
      break;
    }
  }
  return true;
}

static int open_rel_regular(int root_fd, const char *rel, uint64_t expected_sz,
                            char *err, size_t err_cap) {
  int cur = dup(root_fd);
  if (cur < 0) {
    fail(err, err_cap, "could not duplicate root directory");
    return -1;
  }
  (void)fcntl(cur, F_SETFD, FD_CLOEXEC);
  const char *p = rel;
  while (true) {
    const char *slash = strchr(p, '/');
    if (!slash) {
      int fd = openat(cur, p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
      close(cur);
      if (fd < 0) {
        fail(err, err_cap, "could not open source file");
        return -1;
      }
      struct stat st;
      if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
          (uint64_t)st.st_size != expected_sz) {
        close(fd);
        fail(err, err_cap, "source file changed during pack");
        return -1;
      }
      return fd;
    }
    char comp[VT_VTAP_PATH_MAX + 1];
    size_t clen = (size_t)(slash - p);
    memcpy(comp, p, clen);
    comp[clen] = '\0';
    int next =
        openat(cur, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(cur);
    if (next < 0) {
      fail(err, err_cap, "could not traverse source directory");
      return -1;
    }
    cur = next;
    p = slash + 1;
  }
}

bool vt_vtap_pack_dir(const char *src_dir, const char *out_path,
                      vt_vtap_inventory *summary, char *err, size_t err_cap) {
  if (summary) {
    *summary = (vt_vtap_inventory){0};
  }
  if (!src_dir || !*src_dir || !out_path || !*out_path) {
    return fail(err, err_cap, "invalid pack arguments");
  }
  int root_fd = open(src_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (root_fd < 0) {
    return fail(err, err_cap, "could not open bundle source directory");
  }

  pack_list list = {0};
  bool ok = scan_dir(root_fd, "", 0, &list, err, err_cap);
  if (ok) {
    if (list.count > 1) {
      qsort(list.items, list.count, sizeof(*list.items), compare_items);
    }
    if (list.count < 2 || strcmp(list.items[0].rel, "manifest.ini") != 0 ||
        strcmp(list.items[1].rel, "bin/app") != 0) {
      ok = fail(err, err_cap,
                "bundle source must contain manifest.ini and bin/app");
    }
  }
  if (ok) {
    const char *seen[VT_VTAP_MAX_FILES];
    uint64_t total_decompressed = 2 * VT_VTAP_USTAR_BLOCK;
    for (size_t i = 0; i < list.count; i++) {
      if (!vt_vtap_check_path_collision(seen, i, list.items[i].rel, err,
                                        err_cap)) {
        ok = false;
        break;
      }
      seen[i] = list.items[i].rel;
      uint64_t rem = list.items[i].size % VT_VTAP_USTAR_BLOCK;
      uint64_t pad = rem ? (VT_VTAP_USTAR_BLOCK - rem) : 0;
      uint64_t need = VT_VTAP_USTAR_BLOCK + list.items[i].size + pad;
      if (list.items[i].size > VT_VTAP_MAX_DECOMPRESSED ||
          need > VT_VTAP_MAX_DECOMPRESSED - total_decompressed) {
        ok = fail(err, err_cap, "bundle exceeds 1 GiB decompressed limit");
        break;
      }
      total_decompressed += need;
    }
  }

  /* stage output into a sibling temp file and verify with the shared reader */
  static const char suffix[] = ".tmp.XXXXXX";
  size_t out_len = strlen(out_path);
  char *temp_path = ok ? malloc(out_len + sizeof(suffix)) : NULL;
  if (ok && !temp_path) {
    ok = fail(err, err_cap, "out of memory");
  }
  int out_fd = -1;
  FILE *out_fp = NULL;
  if (ok) {
    memcpy(temp_path, out_path, out_len);
    memcpy(temp_path + out_len, suffix, sizeof(suffix));
    out_fd = mkstemp(temp_path);
    if (out_fd < 0) {
      ok = fail(err, err_cap, "could not create temporary output file");
    } else {
      (void)fcntl(out_fd, F_SETFD, FD_CLOEXEC);
      out_fp = fdopen(out_fd, "wb");
      if (!out_fp) {
        close(out_fd);
        out_fd = -1;
        unlink(temp_path);
        ok = fail(err, err_cap, "could not open temporary output stream");
      }
    }
  }

  ZSTD_CCtx *cctx = ok ? ZSTD_createCCtx() : NULL;
  uint8_t *in_buf = ok ? malloc(65536) : NULL;
  uint8_t *out_buf = ok ? malloc(65536) : NULL;
  if (ok &&
      (!cctx || !in_buf || !out_buf ||
       ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_windowLog,
                                           VT_VTAP_WINDOW_LOG_MAX)) ||
       ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 1)) ||
       ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_nbWorkers, 0)))) {
    ok = fail(err, err_cap, "could not initialize zstd encoder");
  }

  if (ok) {
    zstd_writer w = {
        .cctx = cctx,
        .fp = out_fp,
        .out_buf = out_buf,
        .out_cap = 65536,
    };
    uint8_t zeros[VT_VTAP_USTAR_BLOCK * 2];
    memset(zeros, 0, sizeof(zeros));

    for (size_t i = 0; i < list.count && ok; i++) {
      uint8_t hdr[VT_VTAP_USTAR_BLOCK];
      build_ustar_header(hdr, &list.items[i]);
      if (!zstd_write(&w, hdr, sizeof(hdr), ZSTD_e_continue, err, err_cap)) {
        ok = false;
        break;
      }
      int fd = open_rel_regular(root_fd, list.items[i].rel, list.items[i].size,
                                err, err_cap);
      if (fd < 0) {
        ok = false;
        break;
      }
      uint64_t left = list.items[i].size;
      while (left > 0 && ok) {
        size_t want = left < 65536 ? (size_t)left : 65536;
        ssize_t got = read(fd, in_buf, want);
        if (got < 0) {
          if (errno == EINTR) {
            continue;
          }
          ok = fail(err, err_cap, "failed to read source file");
          break;
        }
        if (got == 0) {
          ok = fail(err, err_cap, "source file truncated during pack");
          break;
        }
        if (!zstd_write(&w, in_buf, (size_t)got, ZSTD_e_continue, err,
                        err_cap)) {
          ok = false;
          break;
        }
        left -= (uint64_t)got;
      }
      if (ok) {
        uint8_t extra;
        ssize_t tail = read(fd, &extra, 1);
        if (tail != 0) {
          ok = fail(err, err_cap, "source file grew during pack");
        }
      }
      close(fd);
      if (ok) {
        size_t rem = (size_t)(list.items[i].size % VT_VTAP_USTAR_BLOCK);
        if (rem) {
          ok = zstd_write(&w, zeros, VT_VTAP_USTAR_BLOCK - rem, ZSTD_e_continue,
                          err, err_cap);
        }
      }
    }
    if (ok) {
      ok = zstd_write(&w, zeros, sizeof(zeros), ZSTD_e_end, err, err_cap);
    }
  }

  free(out_buf);
  free(in_buf);
  ZSTD_freeCCtx(cctx);
  if (out_fp) {
    bool synced = ok && fflush(out_fp) == 0 && fsync(fileno(out_fp)) == 0;
    if (fclose(out_fp) != 0 || !synced) {
      if (ok) {
        ok = fail(err, err_cap, "failed to flush temporary bundle");
      }
    }
  }
  free(list.items);
  close(root_fd);

  if (ok) {
    /* verify the staged archive with the shared bounded reader before publish
     */
    vt_vtap_inventory verified = {0};
    if (!vt_vtap_read_file(temp_path, NULL, &verified, NULL, err, err_cap)) {
      ok = false;
    } else if (rename(temp_path, out_path) != 0) {
      vt_vtap_inventory_free(&verified);
      ok = fail(err, err_cap, "could not rename bundle into place");
    } else {
      if (!vt_file_sync_parent(out_path)) {
        vt_vtap_inventory_free(&verified);
        ok = fail(err, err_cap, "bundle published; directory sync failed");
      } else if (summary) {
        *summary = verified;
      } else {
        vt_vtap_inventory_free(&verified);
      }
    }
  }
  if (!ok && temp_path) {
    unlink(temp_path);
  }
  free(temp_path);
  return ok;
}
