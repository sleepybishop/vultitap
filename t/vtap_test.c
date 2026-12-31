#define _POSIX_C_SOURCE 200809L

#include "platform/file.h"
#include "vtap/vtap.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zstd.h>

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);               \
      exit(EXIT_FAILURE);                                                      \
    }                                                                          \
  } while (0)

static void write_le16(uint8_t *b, uint16_t v) {
  b[0] = (uint8_t)(v & 0xffu);
  b[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void write_le32(uint8_t *b, uint32_t v) {
  b[0] = (uint8_t)(v & 0xffu);
  b[1] = (uint8_t)((v >> 8) & 0xffu);
  b[2] = (uint8_t)((v >> 16) & 0xffu);
  b[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void write_le64(uint8_t *b, uint64_t v) {
  write_le32(b, (uint32_t)(v & 0xffffffffu));
  write_le32(b + 4, (uint32_t)(v >> 32));
}

static void write_be32(uint8_t *b, uint32_t v) {
  b[0] = (uint8_t)((v >> 24) & 0xffu);
  b[1] = (uint8_t)((v >> 16) & 0xffu);
  b[2] = (uint8_t)((v >> 8) & 0xffu);
  b[3] = (uint8_t)(v & 0xffu);
}

static void write_be64(uint8_t *b, uint64_t v) {
  write_be32(b, (uint32_t)(v >> 32));
  write_be32(b + 4, (uint32_t)(v & 0xffffffffu));
}

static void make_macho64(uint8_t buf[256], uint32_t cputype,
                         uint32_t filetype) {
  memset(buf, 0, 256);
  write_le32(buf + 0, 0xfeedfacfu); /* MH_MAGIC_64 */
  write_le32(buf + 4, cputype);     /* CPU_TYPE_X86_64 or CPU_TYPE_ARM64 */
  write_le32(buf + 8, 0);           /* cpusubtype */
  write_le32(buf + 12, filetype);   /* MH_EXECUTE=2 */
  write_le32(buf + 16, 1);          /* ncmds */
  write_le32(buf + 20, 64);         /* sizeofcmds */
  for (size_t i = 32; i < 256; i++) {
    buf[i] = (uint8_t)(i ^ 0x3cu);
  }
}

static void make_fat_macho(uint8_t buf[512], bool fat64, uint32_t nfat,
                           const uint32_t *cpus) {
  memset(buf, 0, 512);
  write_be32(buf + 0, fat64 ? 0xcafebabfu : 0xcafebabeu);
  write_be32(buf + 4, nfat);
  size_t entry = fat64 ? 32u : 20u;
  uint64_t off = 128u;
  for (uint32_t i = 0; i < nfat; i++) {
    uint8_t *e = buf + 8u + (size_t)i * entry;
    write_be32(e + 0, cpus[i]);
    write_be32(e + 4, 0);
    if (fat64) {
      write_be64(e + 8, off);
      write_be64(e + 16, 128u);
      write_be32(e + 24, 12);
      write_be32(e + 28, 0);
    } else {
      write_be32(e + 8, (uint32_t)off);
      write_be32(e + 12, 128u);
      write_be32(e + 16, 12);
    }
    off += 128u;
  }
}

static void make_elf64(uint8_t buf[256], uint16_t machine) {
  memset(buf, 0, 256);
  buf[0] = 0x7f;
  buf[1] = 'E';
  buf[2] = 'L';
  buf[3] = 'F';
  buf[4] = 2;                    /* ELFCLASS64 */
  buf[5] = 1;                    /* ELFDATA2LSB */
  buf[6] = 1;                    /* EV_CURRENT */
  write_le16(buf + 16, 3);       /* ET_DYN */
  write_le16(buf + 18, machine); /* EM_X86_64=62, EM_AARCH64=183 */
  write_le32(buf + 20, 1);       /* EV_CURRENT */
  write_le64(buf + 32, 64);      /* e_phoff */
  write_le16(buf + 52, 64);      /* e_ehsize */
  write_le16(buf + 54, 56);      /* e_phentsize */
  write_le16(buf + 56, 1);       /* e_phnum */
  for (size_t i = 128; i < 256; i++) {
    buf[i] = (uint8_t)(i ^ 0x5au);
  }
}

static void write_text(const char *path, const char *text) {
  CHECK(vt_file_ensure_parent_dirs(path));
  CHECK(vt_file_write(path, text, strlen(text)));
}

static void write_bytes(const char *path, const void *data, size_t len) {
  CHECK(vt_file_ensure_parent_dirs(path));
  CHECK(vt_file_write(path, data, len));
}

typedef struct {
  size_t files;
  uint64_t bytes;
} sink_stats;

static bool sink_begin(void *ctx, const char *path, uint64_t size,
                       unsigned mode, char *err, size_t err_cap) {
  (void)path;
  (void)size;
  (void)mode;
  (void)err;
  (void)err_cap;
  sink_stats *s = ctx;
  s->files++;
  return true;
}

static bool sink_write(void *ctx, const uint8_t *data, size_t len, char *err,
                       size_t err_cap) {
  (void)data;
  (void)err;
  (void)err_cap;
  sink_stats *s = ctx;
  s->bytes += len;
  return true;
}

static bool sink_end(void *ctx, const char *path, const char sha256[65],
                     char *err, size_t err_cap) {
  (void)ctx;
  (void)path;
  (void)err;
  (void)err_cap;
  CHECK(strlen(sha256) == 64);
  return true;
}

typedef struct {
  uint8_t *data;
  size_t len;
  size_t cap;
} byte_buf;

static void buf_append(byte_buf *b, const void *src, size_t n) {
  if (b->len + n > b->cap) {
    size_t next = b->cap ? b->cap * 2 : 4096;
    while (next < b->len + n) {
      next *= 2;
    }
    uint8_t *grown = realloc(b->data, next);
    CHECK(grown != NULL);
    b->data = grown;
    b->cap = next;
  }
  memcpy(b->data + b->len, src, n);
  b->len += n;
}

static void append_ustar_entry(byte_buf *b, const char *name, unsigned mode,
                               char typeflag, const void *data, size_t size) {
  uint8_t hdr[512];
  memset(hdr, 0, sizeof(hdr));
  snprintf((char *)hdr, 100, "%s", name);
  snprintf((char *)hdr + 100, 8, "%07o", mode);
  snprintf((char *)hdr + 108, 8, "%07o", 0u);
  snprintf((char *)hdr + 116, 8, "%07o", 0u);
  snprintf((char *)hdr + 124, 12, "%011llo", (unsigned long long)size);
  snprintf((char *)hdr + 136, 12, "%011o", 0u);
  memset(hdr + 148, ' ', 8);
  hdr[156] = (uint8_t)typeflag;
  memcpy(hdr + 257, "ustar\0", 6);
  memcpy(hdr + 263, "00", 2);
  unsigned sum = 0;
  for (size_t i = 0; i < 512; i++) {
    sum += hdr[i];
  }
  snprintf((char *)hdr + 148, 7, "%06o", sum);
  hdr[154] = '\0';
  hdr[155] = ' ';
  buf_append(b, hdr, 512);
  if (size) {
    buf_append(b, data, size);
    size_t rem = size % 512;
    if (rem) {
      uint8_t pad[512] = {0};
      buf_append(b, pad, 512 - rem);
    }
  }
}

static void append_zero_blocks(byte_buf *b, size_t count) {
  uint8_t zeros[512] = {0};
  for (size_t i = 0; i < count; i++) {
    buf_append(b, zeros, 512);
  }
}

static void compress_to_file(const char *path, const uint8_t *raw, size_t len,
                             const uint8_t *extra, size_t extra_len) {
  size_t bound = ZSTD_compressBound(len);
  uint8_t *out = malloc(bound + extra_len);
  CHECK(out != NULL);
  size_t csz = ZSTD_compress(out, bound, raw, len, 3);
  CHECK(!ZSTD_isError(csz));
  if (extra && extra_len) {
    memcpy(out + csz, extra, extra_len);
    csz += extra_len;
  }
  CHECK(vt_file_write(path, out, csz));
  free(out);
}

static const char valid_manifest_x86[] = "[bundle]\n"
                                         "format = 1\n"
                                         "id = survey\n"
                                         "version = 1.2.0\n"
                                         "ipc = 2\n"
                                         "\n"
                                         "[target]\n"
                                         "os = linux\n"
                                         "arch = x86_64\n"
                                         "abi = glibc\n"
                                         "abi_min = 2.34\n";

static const char valid_manifest_arm[] = "[bundle]\n"
                                         "format = 1\n"
                                         "id = survey\n"
                                         "ipc = 2\n"
                                         "\n"
                                         "[target]\n"
                                         "os = linux\n"
                                         "arch = aarch64\n"
                                         "abi = glibc\n"
                                         "abi_min = 2.34\n";

static void test_pack_reproducible_and_inspect(const char *tmp) {
  char src[512], p[600], out1[600], out2[600];
  snprintf(src, sizeof(src), "%s/survey", tmp);
  uint8_t elf[256];
  make_elf64(elf, 62);

  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, valid_manifest_x86);
  CHECK(vt_file_mkdir_p(src) && !vt_file_mkdir_p(p));
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, elf, sizeof(elf));
  snprintf(p, sizeof(p), "%s/lib/libsurvey.so.1", src);
  write_text(p, "fake shared library bytes");
  snprintf(p, sizeof(p), "%s/assets/data/calibration.bin", src);
  write_text(p, "calibration-v1");
  snprintf(p, sizeof(p), "%s/licenses/survey.txt", src);
  write_text(p, "MIT");

  snprintf(out1, sizeof(out1), "%s/survey-1.vtap", tmp);
  snprintf(out2, sizeof(out2), "%s/survey-2.vtap", tmp);
  vt_vtap_inventory inv1 = {0}, inv2 = {0};
  char err[256] = {0};
  CHECK(vt_vtap_pack_dir(src, out1, &inv1, err, sizeof(err)));
  CHECK(vt_vtap_pack_dir(src, out2, &inv2, err, sizeof(err)));

  /* reproducible byte-for-byte archive */
  CHECK(inv1.archive_bytes == inv2.archive_bytes);
  CHECK(strcmp(inv1.archive_sha256, inv2.archive_sha256) == 0);
  size_t len1 = 0, len2 = 0;
  void *raw1 = vt_file_read(out1, 1024 * 1024, &len1);
  void *raw2 = vt_file_read(out2, 1024 * 1024, &len2);
  CHECK(raw1 && raw2 && len1 == len2 && memcmp(raw1, raw2, len1) == 0);
  free(raw1);
  free(raw2);

  /* verify manifest, inventory order, modes and sink streaming */
  CHECK(inv1.count == 5);
  CHECK(strcmp(inv1.manifest.id, "survey") == 0);
  CHECK(strcmp(inv1.manifest.version, "1.2.0") == 0);
  CHECK(inv1.manifest.format == 1 && inv1.manifest.ipc == 2);
  CHECK(strcmp(inv1.manifest.target.arch, "x86_64") == 0);
  CHECK(inv1.manifest.target.abi_major == 2 &&
        inv1.manifest.target.abi_minor == 34);
  CHECK(strcmp(inv1.entries[0].path, "manifest.ini") == 0 &&
        inv1.entries[0].mode == 0444);
  CHECK(strcmp(inv1.entries[1].path, "bin/app") == 0 &&
        inv1.entries[1].mode == 0555);
  CHECK(strcmp(inv1.entries[2].path, "assets/data/calibration.bin") == 0 &&
        inv1.entries[2].mode == 0444);
  CHECK(strcmp(inv1.entries[3].path, "lib/libsurvey.so.1") == 0);
  CHECK(strcmp(inv1.entries[4].path, "licenses/survey.txt") == 0);

  sink_stats stats = {0};
  vt_vtap_sink sink = {
      .begin_file = sink_begin,
      .write_data = sink_write,
      .end_file = sink_end,
      .ctx = &stats,
  };
  vt_vtap_inventory reread = {0};
  CHECK(vt_vtap_read_file(out1, &sink, &reread, NULL, err, sizeof(err)));
  CHECK(stats.files == 5);
  uint64_t expected_bytes = 0;
  for (size_t i = 0; i < reread.count; i++) {
    expected_bytes += reread.entries[i].size;
  }
  CHECK(stats.bytes == expected_bytes);
  vt_vtap_inventory_free(&reread);

  /* cancellation aborts cleanly */
  atomic_bool cancelled = true;
  vt_vtap_inventory cancelled_inv = {0};
  CHECK(!vt_vtap_read_file(out1, NULL, &cancelled_inv, &cancelled, err,
                           sizeof(err)));
  CHECK(cancelled_inv.entries == NULL);

  /* independent zstd + tar reader check when both tools are installed */
  if (system("command -v tar >/dev/null 2>&1") == 0 &&
      system("command -v zstd >/dev/null 2>&1") == 0) {
    char tar_path[620], cmd[1400];
    snprintf(tar_path, sizeof(tar_path), "%s.tar", out1);
    snprintf(cmd, sizeof(cmd),
             "zstd -q -dc '%s' -o '%s' && tar -tf '%s' >/dev/null", out1,
             tar_path, tar_path);
    CHECK(system(cmd) == 0);
    (void)unlink(tar_path);
  }

  /* cross-target aarch64 bundle without optional version */
  char arm_src[512], arm_out[600];
  snprintf(arm_src, sizeof(arm_src), "%s/arm", tmp);
  make_elf64(elf, 183);
  snprintf(p, sizeof(p), "%s/manifest.ini", arm_src);
  write_text(p, valid_manifest_arm);
  snprintf(p, sizeof(p), "%s/bin/app", arm_src);
  write_bytes(p, elf, sizeof(elf));
  snprintf(arm_out, sizeof(arm_out), "%s/arm.vtap", tmp);
  vt_vtap_inventory arm_inv = {0};
  CHECK(vt_vtap_pack_dir(arm_src, arm_out, &arm_inv, err, sizeof(err)));
  CHECK(arm_inv.manifest.version[0] == '\0');
  CHECK(strcmp(arm_inv.manifest.target.arch, "aarch64") == 0);
  vt_vtap_inventory_free(&arm_inv);

  /* host target support checks: exercise architecture and libc independently */
  vt_vtap_target bad_t = inv1.manifest.target;
  bad_t.abi_major = 99;
  CHECK(!vt_vtap_target_host_supports(&bad_t, err, sizeof(err)));
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
  const char *host_arch =
#if defined(__x86_64__)
      "x86_64";
  const char *other_arch = "aarch64";
#else
      "aarch64";
  const char *other_arch = "x86_64";
#endif
  vt_vtap_target ok_t = inv1.manifest.target;
  snprintf(ok_t.arch, sizeof(ok_t.arch), "%s", host_arch);
#if defined(__GLIBC__)
  snprintf(ok_t.abi, sizeof(ok_t.abi), "glibc");
  snprintf(ok_t.abi_min, sizeof(ok_t.abi_min), "2.17");
  CHECK(vt_vtap_target_validate(&ok_t, err, sizeof(err)));
  CHECK(vt_vtap_target_host_supports(&ok_t, err, sizeof(err)));
  vt_vtap_target other_libc = ok_t;
  snprintf(other_libc.abi, sizeof(other_libc.abi), "musl");
  snprintf(other_libc.abi_min, sizeof(other_libc.abi_min), "1.2");
  CHECK(vt_vtap_target_validate(&other_libc, err, sizeof(err)));
  CHECK(!vt_vtap_target_host_supports(&other_libc, err, sizeof(err)));
#else
  snprintf(ok_t.abi, sizeof(ok_t.abi), "musl");
  snprintf(ok_t.abi_min, sizeof(ok_t.abi_min), "1.1");
  CHECK(vt_vtap_target_validate(&ok_t, err, sizeof(err)));
  CHECK(vt_vtap_target_host_supports(&ok_t, err, sizeof(err)));
  vt_vtap_target too_new_musl = ok_t;
  snprintf(too_new_musl.abi_min, sizeof(too_new_musl.abi_min), "9.9");
  CHECK(vt_vtap_target_validate(&too_new_musl, err, sizeof(err)));
  CHECK(!vt_vtap_target_host_supports(&too_new_musl, err, sizeof(err)));
  vt_vtap_target other_libc = ok_t;
  snprintf(other_libc.abi, sizeof(other_libc.abi), "glibc");
  snprintf(other_libc.abi_min, sizeof(other_libc.abi_min), "2.17");
  CHECK(vt_vtap_target_validate(&other_libc, err, sizeof(err)));
  CHECK(!vt_vtap_target_host_supports(&other_libc, err, sizeof(err)));
#endif
  vt_vtap_target wrong_arch = ok_t;
  snprintf(wrong_arch.arch, sizeof(wrong_arch.arch), "%s", other_arch);
  CHECK(!vt_vtap_target_host_supports(&wrong_arch, err, sizeof(err)));
#endif

  /* explicit musl version parsing and abi_min enforcement across arches */
  char parsed_musl[32] = "";
  CHECK(vt_vtap_parse_musl_version(
      "musl libc (aarch64)\nVersion 1.2.5\nDynamic Program Loader\n",
      parsed_musl, sizeof(parsed_musl)));
  CHECK(strcmp(parsed_musl, "1.2.5") == 0);
  CHECK(!vt_vtap_parse_musl_version("no version here\n", parsed_musl,
                                    sizeof(parsed_musl)));

  vt_vtap_target musl_req = {.os = "linux", .arch = "aarch64", .abi = "musl"};
  snprintf(musl_req.abi_min, sizeof(musl_req.abi_min), "1.2.4");
  CHECK(vt_vtap_target_validate(&musl_req, err, sizeof(err)));
  CHECK(vt_vtap_target_matches_host(&musl_req, "linux", "aarch64", "musl",
                                    "1.2.5", err, sizeof(err)));
  CHECK(vt_vtap_target_matches_host(&musl_req, "linux", "aarch64", "musl",
                                    "1.2.4", err, sizeof(err)));
  CHECK(!vt_vtap_target_matches_host(&musl_req, "linux", "aarch64", "musl",
                                     "1.2.3", err, sizeof(err)));
  CHECK(!vt_vtap_target_matches_host(&musl_req, "linux", "aarch64", "musl", "",
                                     err, sizeof(err)));
  CHECK(!vt_vtap_target_matches_host(&musl_req, "linux", "aarch64", "glibc",
                                     "2.39", err, sizeof(err)));
  CHECK(!vt_vtap_target_matches_host(&musl_req, "linux", "x86_64", "musl",
                                     "1.2.5", err, sizeof(err)));

  vt_vtap_inventory_free(&inv1);
  vt_vtap_inventory_free(&inv2);
}

static void test_pack_rejections(const char *tmp) {
  char src[512], p[600], out[600], err[256];
  uint8_t elf[256];
  make_elf64(elf, 62);

  snprintf(out, sizeof(out), "%s/bad.vtap", tmp);
  snprintf(src, sizeof(src), "%s/empty", tmp);
  CHECK(mkdir(src, 0700) == 0);
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));
  CHECK(strstr(err, "manifest.ini and bin/app") && access(out, F_OK) != 0);

  /* wrong ELF arch */
  snprintf(src, sizeof(src), "%s/bad-arch", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, valid_manifest_arm);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, elf, sizeof(elf));
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));

  /* script instead of ELF */
  snprintf(src, sizeof(src), "%s/bad-script", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, valid_manifest_x86);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_text(p, "#!/bin/sh\necho hi                                         "
                "                              \n");
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));

  /* symlink in source tree */
  snprintf(src, sizeof(src), "%s/bad-link", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, valid_manifest_x86);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, elf, sizeof(elf));
  snprintf(p, sizeof(p), "%s/lib/real.so", src);
  write_text(p, "so");
  char linkp[600];
  snprintf(linkp, sizeof(linkp), "%s/lib/link.so", src);
  CHECK(symlink("real.so", linkp) == 0);
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));
  unlink(linkp);

  /* disallowed top-level directory */
  snprintf(p, sizeof(p), "%s/extra/nope.txt", src);
  write_text(p, "no");
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));
  unlink(p);
  snprintf(p, sizeof(p), "%s/extra", src);
  rmdir(p);

  /* case collision on parent dir */
  snprintf(p, sizeof(p), "%s/assets/Dir/a.bin", src);
  write_text(p, "a");
  snprintf(p, sizeof(p), "%s/assets/dir/b.bin", src);
  write_text(p, "b");
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));
}

static void expect_malformed(const char *path, const byte_buf *raw,
                             const uint8_t *extra, size_t extra_len) {
  compress_to_file(path, raw->data, raw->len, extra, extra_len);
  vt_vtap_inventory inv = {0};
  char err[256] = {0};
  CHECK(!vt_vtap_read_file(path, NULL, &inv, NULL, err, sizeof(err)));
  CHECK(inv.entries == NULL);
}

static void test_reader_malformed(const char *tmp) {
  char path[512];
  snprintf(path, sizeof(path), "%s/malformed.vtap", tmp);
  uint8_t elf[256];
  make_elf64(elf, 62);

  /* 1. valid baseline raw tar */
  byte_buf base = {0};
  append_ustar_entry(&base, "manifest.ini", 0444, '0', valid_manifest_x86,
                     strlen(valid_manifest_x86));
  append_ustar_entry(&base, "bin/app", 0555, '0', elf, sizeof(elf));
  append_zero_blocks(&base, 2);
  compress_to_file(path, base.data, base.len, NULL, 0);
  vt_vtap_inventory ok_inv = {0};
  char err[256] = {0};
  CHECK(vt_vtap_read_file(path, NULL, &ok_inv, NULL, err, sizeof(err)));
  vt_vtap_inventory_free(&ok_inv);

  /* 2. trailing garbage after zstd frame */
  const uint8_t junk[4] = {1, 2, 3, 4};
  expect_malformed(path, &base, junk, sizeof(junk));

  /* 3. concatenated second zstd frame */
  size_t c2_cap = ZSTD_compressBound(base.len);
  uint8_t *c2 = malloc(c2_cap);
  CHECK(c2 != NULL);
  size_t c2_len = ZSTD_compress(c2, c2_cap, base.data, base.len, 3);
  CHECK(!ZSTD_isError(c2_len));
  expect_malformed(path, &base, c2, c2_len);
  free(c2);

  /* 4. bad ustar checksum */
  byte_buf b = {0};
  buf_append(&b, base.data, base.len);
  b.data[153] = (b.data[153] == '0') ? '1' : '0';
  expect_malformed(path, &b, NULL, 0);
  free(b.data);

  /* 5. non-zero padding byte */
  b = (byte_buf){0};
  buf_append(&b, base.data, base.len);
  b.data[512 + strlen(valid_manifest_x86) + 5] = 0x01;
  expect_malformed(path, &b, NULL, 0);
  free(b.data);

  /* 6. only 1 terminal zero block */
  b = (byte_buf){0};
  buf_append(&b, base.data, base.len - 512);
  expect_malformed(path, &b, NULL, 0);
  free(b.data);

  /* 7. 3 terminal zero blocks */
  b = (byte_buf){0};
  buf_append(&b, base.data, base.len);
  append_zero_blocks(&b, 1);
  expect_malformed(path, &b, NULL, 0);
  free(b.data);

  /* 8. bin/app before manifest.ini */
  b = (byte_buf){0};
  append_ustar_entry(&b, "bin/app", 0555, '0', elf, sizeof(elf));
  append_ustar_entry(&b, "manifest.ini", 0444, '0', valid_manifest_x86,
                     strlen(valid_manifest_x86));
  append_zero_blocks(&b, 2);
  expect_malformed(path, &b, NULL, 0);
  free(b.data);

  /* 9. unsorted entries after bin/app */
  b = (byte_buf){0};
  append_ustar_entry(&b, "manifest.ini", 0444, '0', valid_manifest_x86,
                     strlen(valid_manifest_x86));
  append_ustar_entry(&b, "bin/app", 0555, '0', elf, sizeof(elf));
  append_ustar_entry(&b, "lib/z.so", 0444, '0', "z", 1);
  append_ustar_entry(&b, "assets/a.bin", 0444, '0', "a", 1);
  append_zero_blocks(&b, 2);
  expect_malformed(path, &b, NULL, 0);
  free(b.data);

  /* 10. file/directory conflict */
  b = (byte_buf){0};
  append_ustar_entry(&b, "manifest.ini", 0444, '0', valid_manifest_x86,
                     strlen(valid_manifest_x86));
  append_ustar_entry(&b, "bin/app", 0555, '0', elf, sizeof(elf));
  append_ustar_entry(&b, "assets/item", 0444, '0', "x", 1);
  append_ustar_entry(&b, "assets/item/sub", 0444, '0', "y", 1);
  append_zero_blocks(&b, 2);
  expect_malformed(path, &b, NULL, 0);
  free(b.data);

  /* 11. symlink typeflag */
  b = (byte_buf){0};
  append_ustar_entry(&b, "manifest.ini", 0444, '0', valid_manifest_x86,
                     strlen(valid_manifest_x86));
  append_ustar_entry(&b, "bin/app", 0555, '0', elf, sizeof(elf));
  append_ustar_entry(&b, "lib/l.so", 0444, '2', NULL, 0);
  append_zero_blocks(&b, 2);
  expect_malformed(path, &b, NULL, 0);
  free(b.data);

  /* 12. unsupported [requires] section in manifest */
  const char *bad_man = "[bundle]\nformat = 1\nid = survey\nipc = 2\n"
                        "[target]\nos = linux\narch = x86_64\nabi = glibc\n"
                        "abi_min = 2.34\n[requires]\nsandbox = headless-v1\n";
  b = (byte_buf){0};
  append_ustar_entry(&b, "manifest.ini", 0444, '0', bad_man, strlen(bad_man));
  append_ustar_entry(&b, "bin/app", 0555, '0', elf, sizeof(elf));
  append_zero_blocks(&b, 2);
  expect_malformed(path, &b, NULL, 0);
  free(b.data);

  /* 13. traversal path */
  b = (byte_buf){0};
  append_ustar_entry(&b, "manifest.ini", 0444, '0', valid_manifest_x86,
                     strlen(valid_manifest_x86));
  append_ustar_entry(&b, "bin/app", 0555, '0', elf, sizeof(elf));
  append_ustar_entry(&b, "assets/../escape", 0444, '0', "x", 1);
  append_zero_blocks(&b, 2);
  expect_malformed(path, &b, NULL, 0);
  free(b.data);

  free(base.data);
}

static void test_manifest_and_paths(void) {
  char err[128];
  vt_vtap_manifest m;

  CHECK(vt_vtap_valid_path("manifest.ini", err, sizeof(err)));
  CHECK(vt_vtap_valid_path("bin/app", err, sizeof(err)));
  CHECK(vt_vtap_valid_path("lib/libfoo.so.1", err, sizeof(err)));
  CHECK(vt_vtap_valid_path("assets/a/b/c/d/e/f/g", err, sizeof(err)));
  CHECK(!vt_vtap_valid_path("assets/a/b/c/d/e/f/g/h", err, sizeof(err)));
  CHECK(!vt_vtap_valid_path("/bin/app", err, sizeof(err)));
  CHECK(!vt_vtap_valid_path("bin/other", err, sizeof(err)));
  CHECK(!vt_vtap_valid_path("assets//x", err, sizeof(err)));
  CHECK(!vt_vtap_valid_path("assets/./x", err, sizeof(err)));
  CHECK(!vt_vtap_valid_path("assets/../x", err, sizeof(err)));
  CHECK(!vt_vtap_valid_path("assets/bad space", err, sizeof(err)));

  char long_path[110];
  memset(long_path, 'a', sizeof(long_path) - 1);
  memcpy(long_path, "assets/", 7);
  long_path[99] = '\0';
  CHECK(vt_vtap_valid_path(long_path, err, sizeof(err)));
  long_path[99] = 'a';
  long_path[100] = '\0';
  CHECK(!vt_vtap_valid_path(long_path, err, sizeof(err)));

  CHECK(vt_vtap_parse_manifest(valid_manifest_x86, strlen(valid_manifest_x86),
                               &m, err, sizeof(err)));
  const char *dup_key = "[bundle]\nformat = 1\nid = a\nid = b\nipc = 2\n"
                        "[target]\nos = linux\narch = x86_64\nabi = glibc\n"
                        "abi_min = 2.34\n";
  CHECK(
      !vt_vtap_parse_manifest(dup_key, strlen(dup_key), &m, err, sizeof(err)));
  const char *bad_ipc = "[bundle]\nformat = 1\nid = a\nipc = 3\n"
                        "[target]\nos = linux\narch = x86_64\nabi = glibc\n"
                        "abi_min = 2.34\n";
  CHECK(
      !vt_vtap_parse_manifest(bad_ipc, strlen(bad_ipc), &m, err, sizeof(err)));
  const char *bad_abi = "[bundle]\nformat = 1\nid = a\nipc = 2\n"
                        "[target]\nos = linux\narch = x86_64\nabi = glibc\n"
                        "abi_min = 2\n";
  CHECK(
      !vt_vtap_parse_manifest(bad_abi, strlen(bad_abi), &m, err, sizeof(err)));

  const char *ape_any = "[bundle]\nformat = 1\nid = ape-app\nipc = 2\n"
                        "[target]\nos = any\narch = any\nabi = ape\n"
                        "abi_min = 1.0\n";
  CHECK(vt_vtap_parse_manifest(ape_any, strlen(ape_any), &m, err, sizeof(err)));
  CHECK(strcmp(m.target.os, "any") == 0 && strcmp(m.target.arch, "any") == 0 &&
        strcmp(m.target.abi, "ape") == 0);
  const char *ape_bad_os = "[bundle]\nformat = 1\nid = ape-app\nipc = 2\n"
                           "[target]\nos = plan9\narch = any\nabi = ape\n"
                           "abi_min = 1.0\n";
  CHECK(!vt_vtap_parse_manifest(ape_bad_os, strlen(ape_bad_os), &m, err,
                                sizeof(err)));
  const char *ape_bad_arch = "[bundle]\nformat = 1\nid = ape-app\nipc = 2\n"
                             "[target]\nos = any\narch = riscv64\nabi = ape\n"
                             "abi_min = 1.0\n";
  CHECK(!vt_vtap_parse_manifest(ape_bad_arch, strlen(ape_bad_arch), &m, err,
                                sizeof(err)));
}

static void test_ape_bundles(const char *tmp) {
  char src[512], p[600], out[600], err[256];
  uint8_t ape_mz[128], ape_jart[128], elf[256];
  memset(ape_mz, '\n', sizeof(ape_mz));
  memcpy(ape_mz, "MZqFpD='\n'\nexit 0\n", 18);
  memset(ape_jart, '\n', sizeof(ape_jart));
  memcpy(ape_jart, "jartsr='\n'\nexit 0\n", 18);
  make_elf64(elf, 62);

  CHECK(vt_vtap_is_ape_header(ape_mz, sizeof(ape_mz)));
  CHECK(vt_vtap_is_ape_header(ape_jart, sizeof(ape_jart)));
  CHECK(!vt_vtap_is_ape_header(elf, sizeof(elf)));
  CHECK(!vt_vtap_is_ape_header((const uint8_t *)"#!/bin/sh", 9));

  const char *ape_any_manifest = "[bundle]\nformat = 1\nid = ape-any\n"
                                 "version = 1.0.0\nipc = 2\n[target]\n"
                                 "os = any\narch = any\nabi = ape\n"
                                 "abi_min = 1.0\n";
  snprintf(src, sizeof(src), "%s/ape-any", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, ape_any_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, ape_mz, sizeof(ape_mz));
  snprintf(out, sizeof(out), "%s/ape-any.vtap", tmp);
  vt_vtap_inventory inv = {0};
  CHECK(vt_vtap_pack_dir(src, out, &inv, err, sizeof(err)));
  CHECK(vt_vtap_target_host_supports(&inv.manifest.target, err, sizeof(err)));
  vt_vtap_inventory_free(&inv);

  const char *ape_jart_manifest = "[bundle]\nformat = 1\nid = ape-jart\n"
                                  "ipc = 2\n[target]\nos = linux\n"
                                  "arch = x86_64\nabi = ape\nabi_min = 1.0\n";
  snprintf(src, sizeof(src), "%s/ape-jart", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, ape_jart_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, ape_jart, sizeof(ape_jart));
  snprintf(out, sizeof(out), "%s/ape-jart.vtap", tmp);
  CHECK(vt_vtap_pack_dir(src, out, &inv, err, sizeof(err)));
#if defined(__linux__) && defined(__x86_64__)
  CHECK(vt_vtap_target_host_supports(&inv.manifest.target, err, sizeof(err)));
#elif defined(__linux__) && defined(__aarch64__)
  CHECK(!vt_vtap_target_host_supports(&inv.manifest.target, err, sizeof(err)));
#endif
  vt_vtap_target wrong_os = inv.manifest.target;
  snprintf(wrong_os.os, sizeof(wrong_os.os), "macos");
#if defined(__linux__)
  CHECK(!vt_vtap_target_host_supports(&wrong_os, err, sizeof(err)));
#endif
  vt_vtap_inventory_free(&inv);

  /* BSD targets are accepted for APE bundles */
  const char *const bsd_oses[] = {"freebsd", "openbsd", "netbsd"};
  for (size_t i = 0; i < sizeof(bsd_oses) / sizeof(*bsd_oses); i++) {
    char manifest[256];
    snprintf(manifest, sizeof(manifest),
             "[bundle]\nformat = 1\nid = ape-%s\nipc = 2\n[target]\n"
             "os = %s\narch = any\nabi = ape\nabi_min = 1.0\n",
             bsd_oses[i], bsd_oses[i]);
    snprintf(src, sizeof(src), "%s/ape-%s", tmp, bsd_oses[i]);
    snprintf(p, sizeof(p), "%s/manifest.ini", src);
    write_text(p, manifest);
    snprintf(p, sizeof(p), "%s/bin/app", src);
    write_bytes(p, ape_mz, sizeof(ape_mz));
    snprintf(out, sizeof(out), "%s/ape-%s.vtap", tmp, bsd_oses[i]);
    CHECK(vt_vtap_pack_dir(src, out, &inv, err, sizeof(err)));
    CHECK(strcmp(inv.manifest.target.os, bsd_oses[i]) == 0);
#if defined(__linux__) || defined(__APPLE__)
    CHECK(
        !vt_vtap_target_host_supports(&inv.manifest.target, err, sizeof(err)));
#endif
    vt_vtap_inventory_free(&inv);
  }

  /* reject ELF or shell script declared as APE */
  snprintf(src, sizeof(src), "%s/ape-elf", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, ape_any_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, elf, sizeof(elf));
  snprintf(out, sizeof(out), "%s/ape-bad.vtap", tmp);
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));

  snprintf(src, sizeof(src), "%s/ape-script", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, ape_any_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_text(p, "#!/bin/sh\necho hi                                         "
                "                              \n");
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));

  /* reject APE binary declared as native ELF glibc */
  snprintf(src, sizeof(src), "%s/elf-with-ape", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, valid_manifest_x86);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, ape_mz, sizeof(ape_mz));
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));
}

static void test_macos_macho_bundles(const char *tmp) {
  char src[512], p[600], out[600], err[256];
  uint8_t macho_arm[256], macho_x64[256], macho_dylib[256];
  uint8_t fat_uni[512], fat64_uni[512], fat_single[512], java_class[256];
  make_macho64(macho_arm, 0x0100000cu, 2u);
  make_macho64(macho_x64, 0x01000007u, 2u);
  make_macho64(macho_dylib, 0x0100000cu, 6u);
  const uint32_t both_cpus[2] = {0x01000007u, 0x0100000cu};
  const uint32_t arm_only[1] = {0x0100000cu};
  make_fat_macho(fat_uni, false, 2, both_cpus);
  make_fat_macho(fat64_uni, true, 2, both_cpus);
  make_fat_macho(fat_single, false, 1, arm_only);
  memset(java_class, 0, sizeof(java_class));
  write_be32(java_class + 0, 0xcafebabeu);
  write_be32(java_class + 4, 52u); /* Java 8 class version */

  const char *arm_manifest = "[bundle]\nformat = 1\nid = mac-arm\n"
                             "version = 1.0.0\nipc = 2\n[target]\n"
                             "os = macos\narch = aarch64\nabi = darwin\n"
                             "abi_min = 14.0\n";
  const char *x64_manifest = "[bundle]\nformat = 1\nid = mac-x64\n"
                             "ipc = 2\n[target]\nos = macos\narch = x86_64\n"
                             "abi = darwin\nabi_min = 13.0\n";
  const char *uni_manifest = "[bundle]\nformat = 1\nid = mac-uni\n"
                             "ipc = 2\n[target]\nos = macos\narch = any\n"
                             "abi = darwin\nabi_min = 13.0\n";
  const char *bad_abi_manifest = "[bundle]\nformat = 1\nid = mac-bad\n"
                                 "ipc = 2\n[target]\nos = macos\n"
                                 "arch = aarch64\nabi = glibc\n"
                                 "abi_min = 14.0\n";

  /* thin arm64 Mach-O */
  snprintf(src, sizeof(src), "%s/mac-arm", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, arm_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, macho_arm, sizeof(macho_arm));
  snprintf(out, sizeof(out), "%s/mac-arm.vtap", tmp);
  vt_vtap_inventory inv = {0};
  CHECK(vt_vtap_pack_dir(src, out, &inv, err, sizeof(err)));
  CHECK(strcmp(inv.manifest.target.os, "macos") == 0 &&
        strcmp(inv.manifest.target.abi, "darwin") == 0 &&
        inv.manifest.target.abi_major == 14);
#if defined(__linux__)
  CHECK(!vt_vtap_target_host_supports(&inv.manifest.target, err, sizeof(err)));
#elif defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
  vt_vtap_target low = inv.manifest.target;
  low.abi_major = 10;
  low.abi_minor = 0;
  CHECK(vt_vtap_target_host_supports(&low, err, sizeof(err)));
  vt_vtap_target high = inv.manifest.target;
  high.abi_major = 99;
  CHECK(!vt_vtap_target_host_supports(&high, err, sizeof(err)));
#endif
  vt_vtap_inventory_free(&inv);

  /* thin x86_64 Mach-O */
  snprintf(src, sizeof(src), "%s/mac-x64", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, x64_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, macho_x64, sizeof(macho_x64));
  snprintf(out, sizeof(out), "%s/mac-x64.vtap", tmp);
  CHECK(vt_vtap_pack_dir(src, out, &inv, err, sizeof(err)));
  vt_vtap_inventory_free(&inv);

  /* universal fat Mach-O (32-bit and 64-bit fat headers) */
  snprintf(src, sizeof(src), "%s/mac-uni", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, uni_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, fat_uni, sizeof(fat_uni));
  snprintf(out, sizeof(out), "%s/mac-uni.vtap", tmp);
  CHECK(vt_vtap_pack_dir(src, out, &inv, err, sizeof(err)));
#if defined(__APPLE__)
  vt_vtap_target uni_low = inv.manifest.target;
  uni_low.abi_major = 10;
  uni_low.abi_minor = 0;
  CHECK(vt_vtap_target_host_supports(&uni_low, err, sizeof(err)));
#else
  CHECK(!vt_vtap_target_host_supports(&inv.manifest.target, err, sizeof(err)));
#endif
  vt_vtap_inventory_free(&inv);

  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, fat64_uni, sizeof(fat64_uni));
  CHECK(vt_vtap_pack_dir(src, out, &inv, err, sizeof(err)));
  vt_vtap_inventory_free(&inv);

  /* 8-arch FAT_MAGIC_64 header (8 + 8 * 32 = 264 bytes) must fit in reader */
  uint8_t fat64_eight[1024];
  memset(fat64_eight, 0, sizeof(fat64_eight));
  write_be32(fat64_eight + 0, 0xcafebabfu);
  write_be32(fat64_eight + 4, 8u);
  for (uint32_t i = 0; i < 8u; i++) {
    uint8_t *e = fat64_eight + 8u + (size_t)i * 32u;
    uint32_t cpu = i == 6u ? 0x01000007u : (i == 7u ? 0x0100000cu : 0x12u);
    write_be32(e + 0, cpu);
    write_be32(e + 4, i);
    write_be64(e + 8, 288u + (uint64_t)i * 64u);
    write_be64(e + 16, 64u);
    write_be32(e + 24, 12u);
  }
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, fat64_eight, sizeof(fat64_eight));
  CHECK(vt_vtap_pack_dir(src, out, &inv, err, sizeof(err)));
  vt_vtap_inventory_free(&inv);

  /* universal fat Mach-O also satisfies a single-arch manifest */
  snprintf(src, sizeof(src), "%s/mac-fat-arm", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, arm_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, fat_uni, sizeof(fat_uni));
  snprintf(out, sizeof(out), "%s/mac-fat-arm.vtap", tmp);
  CHECK(vt_vtap_pack_dir(src, out, &inv, err, sizeof(err)));
  vt_vtap_inventory_free(&inv);

  /* rejections: wrong arch, dylib, thin as universal, incomplete fat, java
   * class, wrong ABI */
  snprintf(out, sizeof(out), "%s/mac-bad.vtap", tmp);

  snprintf(src, sizeof(src), "%s/mac-bad-arch", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, x64_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, macho_arm, sizeof(macho_arm));
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));

  snprintf(src, sizeof(src), "%s/mac-bad-dylib", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, arm_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, macho_dylib, sizeof(macho_dylib));
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));

  snprintf(src, sizeof(src), "%s/mac-bad-thin-uni", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, uni_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, macho_arm, sizeof(macho_arm));
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));

  snprintf(src, sizeof(src), "%s/mac-bad-fat-uni", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, uni_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, fat_single, sizeof(fat_single));
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));

  snprintf(src, sizeof(src), "%s/mac-bad-java", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, uni_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, java_class, sizeof(java_class));
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));

  snprintf(src, sizeof(src), "%s/mac-bad-abi", tmp);
  snprintf(p, sizeof(p), "%s/manifest.ini", src);
  write_text(p, bad_abi_manifest);
  snprintf(p, sizeof(p), "%s/bin/app", src);
  write_bytes(p, macho_arm, sizeof(macho_arm));
  CHECK(!vt_vtap_pack_dir(src, out, NULL, err, sizeof(err)));
}

int main(void) {
  test_manifest_and_paths();

  char tpl[] = "/tmp/vt-vtap-XXXXXX";
  char *tmp = mkdtemp(tpl);
  CHECK(tmp != NULL);

  test_pack_reproducible_and_inspect(tmp);
  test_ape_bundles(tmp);
  test_macos_macho_bundles(tmp);
  test_pack_rejections(tmp);
  test_reader_malformed(tmp);

  char rm_cmd[256];
  snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf -- '%s'", tmp);
  CHECK(system(rm_cmd) == 0);
  puts("vtap reader, writer, target validation and malformed-archive tests "
       "passed.");
  return EXIT_SUCCESS;
}
