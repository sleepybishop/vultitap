#ifndef VULTITAP_VTAP_TARGET_H
#define VULTITAP_VTAP_TARGET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
  char os[32];
  char arch[32];
  char abi[32];
  char abi_min[32];
  unsigned abi_major;
  unsigned abi_minor;
  unsigned abi_patch;
} vt_vtap_target;

/* check whether bytes start with a Cosmopolitan APE polyglot header */
bool vt_vtap_is_ape_header(const uint8_t *header, size_t header_len);

/* validate target fields and parse abi_min version */
bool vt_vtap_target_validate(vt_vtap_target *target, char *err, size_t err_cap);

/* inspect a native executable header against target without executing it */
bool vt_vtap_target_check_executable(const vt_vtap_target *target,
                                     const uint8_t *header, size_t header_len,
                                     uint64_t file_size, char *err,
                                     size_t err_cap);

/* check whether the current host OS, architecture and ABI satisfy target */
bool vt_vtap_target_host_supports(const vt_vtap_target *target, char *err,
                                  size_t err_cap);

/* check whether explicit host metadata satisfies target */
bool vt_vtap_target_matches_host(const vt_vtap_target *target,
                                 const char *host_os, const char *host_arch,
                                 const char *host_abi,
                                 const char *host_abi_version, char *err,
                                 size_t err_cap);

/* extract version string from ld-musl diagnostic output */
bool vt_vtap_parse_musl_version(const char *output, char *ver, size_t ver_cap);

#endif
