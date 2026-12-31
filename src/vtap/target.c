#define _POSIX_C_SOURCE 200809L

#include "vtap/target.h"

#include <stdio.h>
#include <string.h>

#if defined(__linux__) && defined(__GLIBC__)
#include <gnu/libc-version.h>
#elif defined(__linux__)
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif

static bool fail(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "invalid target");
  }
  return false;
}

static bool parse_version(const char *s, unsigned *maj, unsigned *min,
                          unsigned *patch) {
  if (!s || !*s) {
    return false;
  }
  unsigned parts[3] = {0, 0, 0};
  size_t count = 0;
  const char *p = s;
  while (true) {
    if (count >= 3 || *p < '0' || *p > '9') {
      return false;
    }
    if (*p == '0' && p[1] >= '0' && p[1] <= '9') {
      return false;
    }
    unsigned val = 0;
    size_t digits = 0;
    while (*p >= '0' && *p <= '9') {
      if (digits >= 4) {
        return false;
      }
      val = val * 10u + (unsigned)(*p - '0');
      p++;
      digits++;
    }
    parts[count++] = val;
    if (*p == '\0') {
      break;
    }
    if (*p != '.') {
      return false;
    }
    p++;
  }
  if (count < 2) {
    return false;
  }
  *maj = parts[0];
  *min = parts[1];
  *patch = parts[2];
  return true;
}

static uint16_t read_le16(const uint8_t *b) {
  return (uint16_t)b[0] | (uint16_t)((uint16_t)b[1] << 8);
}

static uint32_t read_le32(const uint8_t *b) {
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
         ((uint32_t)b[3] << 24);
}

static uint64_t read_le64(const uint8_t *b) {
  return (uint64_t)read_le32(b) | ((uint64_t)read_le32(b + 4) << 32);
}

static uint32_t read_be32(const uint8_t *b) {
  return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
         ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

static uint64_t read_be64(const uint8_t *b) {
  return ((uint64_t)read_be32(b) << 32) | (uint64_t)read_be32(b + 4);
}

bool vt_vtap_is_ape_header(const uint8_t *header, size_t header_len) {
  return header && header_len >= 8 &&
         (memcmp(header, "MZqFpD='", 8) == 0 ||
          memcmp(header, "jartsr='", 8) == 0);
}

bool vt_vtap_target_validate(vt_vtap_target *target, char *err,
                             size_t err_cap) {
  if (!target) {
    return fail(err, err_cap, "missing target");
  }
  if (strcmp(target->abi, "ape") == 0) {
    if (strcmp(target->os, "any") != 0 && strcmp(target->os, "linux") != 0 &&
        strcmp(target->os, "macos") != 0 &&
        strcmp(target->os, "freebsd") != 0 &&
        strcmp(target->os, "openbsd") != 0 &&
        strcmp(target->os, "netbsd") != 0) {
      return fail(err, err_cap, "unsupported target os");
    }
    if (strcmp(target->arch, "any") != 0 &&
        strcmp(target->arch, "x86_64") != 0 &&
        strcmp(target->arch, "aarch64") != 0) {
      return fail(err, err_cap, "unsupported target arch");
    }
    if (!parse_version(target->abi_min, &target->abi_major, &target->abi_minor,
                       &target->abi_patch)) {
      return fail(err, err_cap, "invalid target abi_min");
    }
    return true;
  }
  if (strcmp(target->os, "macos") == 0) {
    if (strcmp(target->arch, "x86_64") != 0 &&
        strcmp(target->arch, "aarch64") != 0 &&
        strcmp(target->arch, "any") != 0) {
      return fail(err, err_cap, "unsupported target arch");
    }
    if (strcmp(target->abi, "darwin") != 0) {
      return fail(err, err_cap, "unsupported target abi");
    }
    if (!parse_version(target->abi_min, &target->abi_major, &target->abi_minor,
                       &target->abi_patch)) {
      return fail(err, err_cap, "invalid target abi_min");
    }
    return true;
  }
  if (strcmp(target->os, "linux") != 0) {
    return fail(err, err_cap, "unsupported target os");
  }
  if (strcmp(target->arch, "x86_64") != 0 &&
      strcmp(target->arch, "aarch64") != 0) {
    return fail(err, err_cap, "unsupported target arch");
  }
  if (strcmp(target->abi, "glibc") != 0 && strcmp(target->abi, "musl") != 0) {
    return fail(err, err_cap, "unsupported target abi");
  }
  if (!parse_version(target->abi_min, &target->abi_major, &target->abi_minor,
                     &target->abi_patch)) {
    return fail(err, err_cap, "invalid target abi_min");
  }
  return true;
}

static bool check_macho_executable(const vt_vtap_target *target,
                                   const uint8_t *header, size_t header_len,
                                   uint64_t file_size, char *err,
                                   size_t err_cap) {
  const uint32_t macho_magic_64 = 0xfeedfacfu;
  const uint32_t macho_fat_magic = 0xcafebabeu;
  const uint32_t macho_fat_magic_64 = 0xcafebabfu;
  const uint32_t macho_cpu_x86_64 = 0x01000007u;
  const uint32_t macho_cpu_arm64 = 0x0100000cu;
  const uint32_t macho_execute = 2u;
  const uint32_t macho_max_fat_arches = 8u;
  if (header_len < 32 || file_size < 32) {
    return fail(err, err_cap, "bin/app is too small to be a Mach-O executable");
  }
  uint32_t magic_le = read_le32(header);
  uint32_t magic_be = read_be32(header);
  if (magic_le == macho_magic_64) {
    if (strcmp(target->arch, "any") == 0) {
      return fail(err, err_cap,
                  "universal macos target requires a fat Mach-O executable");
    }
    uint32_t cputype = read_le32(header + 4);
    uint32_t filetype = read_le32(header + 12);
    uint32_t ncmds = read_le32(header + 16);
    uint32_t sizeofcmds = read_le32(header + 20);
    if (filetype != macho_execute) {
      return fail(err, err_cap, "bin/app is not an executable Mach-O image");
    }
    uint32_t want_cpu = strcmp(target->arch, "x86_64") == 0 ? macho_cpu_x86_64
                                                            : macho_cpu_arm64;
    if (cputype != want_cpu) {
      return fail(err, err_cap, "bin/app architecture does not match target");
    }
    if (!ncmds || !sizeofcmds || (uint64_t)sizeofcmds > file_size - 32u) {
      return fail(err, err_cap, "bin/app has an invalid Mach-O load table");
    }
    return true;
  }
  if (magic_be == macho_fat_magic || magic_be == macho_fat_magic_64) {
    bool is_fat64 = magic_be == macho_fat_magic_64;
    uint32_t nfat = read_be32(header + 4);
    size_t entry_size = is_fat64 ? 32u : 20u;
    if (!nfat || nfat > macho_max_fat_arches) {
      return fail(err, err_cap, "bin/app has an invalid fat Mach-O header");
    }
    size_t table_end = 8u + (size_t)nfat * entry_size;
    if (table_end > header_len || table_end > file_size) {
      return fail(err, err_cap, "bin/app fat Mach-O header exceeds bounds");
    }
    bool has_x86_64 = false;
    bool has_arm64 = false;
    for (uint32_t i = 0; i < nfat; i++) {
      const uint8_t *e = header + 8u + (size_t)i * entry_size;
      uint32_t cputype = read_be32(e);
      uint64_t offset =
          is_fat64 ? read_be64(e + 8) : (uint64_t)read_be32(e + 8);
      uint64_t size =
          is_fat64 ? read_be64(e + 16) : (uint64_t)read_be32(e + 12);
      if (offset < table_end || size < 32u || offset > file_size ||
          size > file_size - offset) {
        return fail(err, err_cap, "bin/app fat Mach-O slice exceeds file size");
      }
      if (cputype == macho_cpu_x86_64) {
        has_x86_64 = true;
      } else if (cputype == macho_cpu_arm64) {
        has_arm64 = true;
      }
    }
    if (strcmp(target->arch, "any") == 0) {
      if (!has_x86_64 || !has_arm64) {
        return fail(err, err_cap,
                    "universal macos bundle requires both x86_64 and aarch64 "
                    "slices");
      }
      return true;
    }
    bool matched = strcmp(target->arch, "x86_64") == 0 ? has_x86_64 : has_arm64;
    if (!matched) {
      return fail(err, err_cap, "bin/app architecture does not match target");
    }
    return true;
  }
  return fail(err, err_cap, "bin/app is not a 64-bit Mach-O executable");
}

bool vt_vtap_target_check_executable(const vt_vtap_target *target,
                                     const uint8_t *header, size_t header_len,
                                     uint64_t file_size, char *err,
                                     size_t err_cap) {
  if (!target || !header) {
    return fail(err, err_cap, "missing executable header");
  }
  if (strcmp(target->abi, "ape") == 0) {
    if (header_len < 8 || file_size < 64) {
      return fail(err, err_cap, "bin/app is too small to be an APE executable");
    }
    if (!vt_vtap_is_ape_header(header, header_len)) {
      return fail(err, err_cap, "bin/app is not a Cosmopolitan APE executable");
    }
    return true;
  }
  if (strcmp(target->os, "macos") == 0 && strcmp(target->abi, "darwin") == 0) {
    return check_macho_executable(target, header, header_len, file_size, err,
                                  err_cap);
  }
  if (strcmp(target->os, "linux") != 0) {
    return fail(err, err_cap, "unsupported target os");
  }
  if (header_len < 64 || file_size < 64) {
    return fail(err, err_cap, "bin/app is too small to be a 64-bit ELF");
  }
  if (header[0] != 0x7f || header[1] != 'E' || header[2] != 'L' ||
      header[3] != 'F') {
    return fail(err, err_cap, "bin/app is not an ELF executable");
  }
  /* require 64-bit little-endian ELF version 1 */
  if (header[4] != 2 || header[5] != 1 || header[6] != 1) {
    return fail(err, err_cap, "bin/app must be a 64-bit little-endian ELF");
  }
  uint16_t e_type = read_le16(header + 16);
  uint16_t e_machine = read_le16(header + 18);
  uint32_t e_version = read_le32(header + 20);
  uint64_t e_phoff = read_le64(header + 32);
  uint16_t e_ehsize = read_le16(header + 52);
  uint16_t e_phentsize = read_le16(header + 54);
  uint16_t e_phnum = read_le16(header + 56);

  /* accept ET_EXEC (2) and ET_DYN (3, PIE) */
  if (e_type != 2 && e_type != 3) {
    return fail(err, err_cap, "bin/app is not an executable ELF image");
  }
  uint16_t expected_machine = strcmp(target->arch, "x86_64") == 0 ? 62 : 183;
  if (e_machine != expected_machine) {
    return fail(err, err_cap, "bin/app architecture does not match target");
  }
  if (e_version != 1 || e_ehsize < 64 || !e_phoff || e_phentsize < 56 ||
      !e_phnum) {
    return fail(err, err_cap, "bin/app has an invalid ELF header");
  }
  uint64_t ph_bytes = (uint64_t)e_phentsize * (uint64_t)e_phnum;
  if (e_phoff > file_size || ph_bytes > file_size - e_phoff) {
    return fail(err, err_cap, "bin/app program headers exceed file size");
  }
  return true;
}

bool vt_vtap_parse_musl_version(const char *output, char *ver, size_t ver_cap) {
  if (!output || !ver || ver_cap < 4) {
    return false;
  }
  const char *p = strstr(output, "Version ");
  if (!p) {
    return false;
  }
  p += 8;
  size_t n = 0;
  while (p[n] && ((p[n] >= '0' && p[n] <= '9') || p[n] == '.')) {
    if (n + 1 >= ver_cap) {
      return false;
    }
    ver[n] = p[n];
    n++;
  }
  ver[n] = '\0';
  unsigned maj = 0, min = 0, patch = 0;
  return parse_version(ver, &maj, &min, &patch);
}

#if defined(__linux__) && !defined(__GLIBC__)
static bool detect_musl_version(const char *arch, char *ver, size_t ver_cap) {
  static bool probed = false;
  static bool have_ver = false;
  static char cached[32];
  if (!probed) {
    probed = true;
    char loader[64];
    snprintf(loader, sizeof(loader), "/lib/ld-musl-%s.so.1", arch);
    int pipefd[2];
    if (pipe(pipefd) == 0) {
      pid_t pid = fork();
      if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDERR_FILENO);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
          dup2(devnull, STDIN_FILENO);
          close(devnull);
        }
        char *argv[] = {loader, NULL};
        execv(loader, argv);
        _exit(127);
      }
      close(pipefd[1]);
      if (pid > 0) {
        char buf[512];
        size_t total = 0;
        ssize_t n;
        while (total + 1 < sizeof(buf) &&
               (n = read(pipefd[0], buf + total, sizeof(buf) - 1 - total)) >
                   0) {
          total += (size_t)n;
        }
        buf[total] = '\0';
        int status = 0;
        (void)waitpid(pid, &status, 0);
        have_ver = vt_vtap_parse_musl_version(buf, cached, sizeof(cached));
      }
      close(pipefd[0]);
    }
  }
  if (!have_ver) {
    return false;
  }
  snprintf(ver, ver_cap, "%s", cached);
  return true;
}
#endif

static bool version_at_least(const char *host_ver, const vt_vtap_target *target,
                             const char *parse_err, const char *older_err,
                             char *err, size_t err_cap) {
  unsigned hm = 0, hn = 0, hp = 0;
  if (!host_ver || !*host_ver || !parse_version(host_ver, &hm, &hn, &hp)) {
    return fail(err, err_cap, parse_err);
  }
  if (hm < target->abi_major ||
      (hm == target->abi_major && hn < target->abi_minor) ||
      (hm == target->abi_major && hn == target->abi_minor &&
       hp < target->abi_patch)) {
    return fail(err, err_cap, older_err);
  }
  return true;
}

bool vt_vtap_target_matches_host(const vt_vtap_target *target,
                                 const char *host_os, const char *host_arch,
                                 const char *host_abi,
                                 const char *host_abi_version, char *err,
                                 size_t err_cap) {
  if (!target) {
    return fail(err, err_cap, "missing target");
  }
  if (strcmp(target->abi, "ape") == 0) {
    if (!host_os || !*host_os) {
      return fail(err, err_cap, "host OS does not support APE bundles");
    }
    if (strcmp(target->os, "any") != 0 && strcmp(target->os, host_os) != 0) {
      return fail(err, err_cap, "bundle target os does not match host");
    }
    if (!host_arch || !*host_arch) {
      return fail(err, err_cap, "host architecture does not support APE");
    }
    if (strcmp(target->arch, "any") != 0 &&
        strcmp(target->arch, host_arch) != 0) {
      return fail(err, err_cap, "bundle architecture does not match host");
    }
    return true;
  }
  if (!host_os || !*host_os) {
    return fail(err, err_cap, "host OS does not support native bundles");
  }
  if (strcmp(host_os, "macos") == 0) {
    if (strcmp(target->os, "macos") != 0) {
      return fail(err, err_cap, "bundle target os does not match host");
    }
    if (strcmp(target->abi, "darwin") != 0) {
      return fail(err, err_cap, "bundle ABI does not match host");
    }
    if (!host_arch || !*host_arch ||
        (strcmp(target->arch, "any") != 0 &&
         strcmp(target->arch, host_arch) != 0)) {
      return fail(err, err_cap, "bundle architecture does not match host");
    }
    return version_at_least(
        host_abi_version, target, "could not parse host macos version",
        "host macos version is older than abi_min", err, err_cap);
  }
  if (strcmp(host_os, "linux") != 0) {
    return fail(err, err_cap, "host OS does not support native bundles");
  }
  if (strcmp(target->os, "linux") != 0) {
    return fail(err, err_cap, "bundle target os does not match host");
  }
  if (!host_arch || !*host_arch || strcmp(target->arch, host_arch) != 0) {
    return fail(err, err_cap, "bundle architecture does not match host");
  }
  if (!host_abi || strcmp(target->abi, host_abi) != 0) {
    return fail(err, err_cap,
                host_abi && strcmp(host_abi, "musl") == 0
                    ? "bundle ABI does not match host musl libc"
                    : "bundle ABI does not match host");
  }
  if (strcmp(host_abi, "musl") == 0) {
    return version_at_least(
        host_abi_version, target, "could not determine host musl version",
        "host musl version is older than abi_min", err, err_cap);
  }
  return version_at_least(
      host_abi_version, target, "could not parse host glibc version",
      "host glibc version is older than abi_min", err, err_cap);
}

bool vt_vtap_target_host_supports(const vt_vtap_target *target, char *err,
                                  size_t err_cap) {
  if (!target) {
    return fail(err, err_cap, "missing target");
  }
#if defined(__linux__)
  const char *host_os = "linux";
#elif defined(__APPLE__)
  const char *host_os = "macos";
#elif defined(__FreeBSD__)
  const char *host_os = "freebsd";
#elif defined(__OpenBSD__)
  const char *host_os = "openbsd";
#elif defined(__NetBSD__)
  const char *host_os = "netbsd";
#else
  const char *host_os = "";
#endif
#if defined(__x86_64__) || defined(_M_X64)
  const char *host_arch = "x86_64";
#elif defined(__aarch64__) || defined(__arm64__)
  const char *host_arch = "aarch64";
#else
  const char *host_arch = "";
#endif
#if defined(__APPLE__)
  char ver[64] = {0};
  size_t ver_len = sizeof(ver) - 1u;
  if (strcmp(target->abi, "ape") != 0 &&
      (sysctlbyname("kern.osproductversion", ver, &ver_len, NULL, 0) != 0 ||
       !ver[0])) {
    return fail(err, err_cap, "could not query host macos version");
  }
  return vt_vtap_target_matches_host(target, host_os, host_arch, "darwin", ver,
                                     err, err_cap);
#elif defined(__linux__)
#if defined(__GLIBC__)
  return vt_vtap_target_matches_host(target, host_os, host_arch, "glibc",
                                     gnu_get_libc_version(), err, err_cap);
#else
  char ver[32] = "";
  if (strcmp(target->abi, "musl") == 0) {
    (void)detect_musl_version(host_arch, ver, sizeof(ver));
  }
  return vt_vtap_target_matches_host(target, host_os, host_arch, "musl", ver,
                                     err, err_cap);
#endif
#else
  return vt_vtap_target_matches_host(target, host_os, host_arch, "", "", err,
                                     err_cap);
#endif
}
