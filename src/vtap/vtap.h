#ifndef VULTITAP_VTAP_H
#define VULTITAP_VTAP_H

#include "vtap/target.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  VT_VTAP_FORMAT_V1 = 1,
  VT_VTAP_IPC_V2 = 2,
  VT_VTAP_WINDOW_LOG_MAX = 23,
  VT_VTAP_MAX_FILES = 1024,
  VT_VTAP_MANIFEST_MAX = 16384,
  VT_VTAP_PATH_MAX = 99,
  VT_VTAP_MAX_COMPONENTS = 8,
  VT_VTAP_ID_MAX = 64,
  VT_VTAP_VERSION_MAX = 64,
  VT_VTAP_USTAR_BLOCK = 512,
};

#define VT_VTAP_MAX_COMPRESSED (UINT64_C(512) * 1024 * 1024)
#define VT_VTAP_MAX_DECOMPRESSED (UINT64_C(1024) * 1024 * 1024)

typedef struct {
  unsigned format;
  unsigned ipc;
  char id[VT_VTAP_ID_MAX];
  char version[VT_VTAP_VERSION_MAX];
  vt_vtap_target target;
} vt_vtap_manifest;

typedef struct {
  char path[VT_VTAP_PATH_MAX + 1];
  uint64_t size;
  unsigned mode;
  char sha256[65];
} vt_vtap_entry;

typedef struct {
  vt_vtap_manifest manifest;
  char archive_sha256[65];
  uint64_t archive_bytes;
  uint64_t decompressed_bytes;
  size_t count;
  vt_vtap_entry *entries;
} vt_vtap_inventory;

typedef struct {
  bool (*begin_file)(void *ctx, const char *path, uint64_t size, unsigned mode,
                     char *err, size_t err_cap);
  bool (*write_data)(void *ctx, const uint8_t *data, size_t len, char *err,
                     size_t err_cap);
  bool (*end_file)(void *ctx, const char *path, const char sha256[65],
                   char *err, size_t err_cap);
  void *ctx;
} vt_vtap_sink;

void vt_vtap_inventory_free(vt_vtap_inventory *inv);

/* validate a relative archive path against v1 component and prefix rules */
bool vt_vtap_valid_path(const char *path, char *err, size_t err_cap);

/* check new_path against existing paths for case and file/dir collisions */
bool vt_vtap_check_path_collision(const char *const *existing, size_t count,
                                  const char *new_path, char *err,
                                  size_t err_cap);

/* parse and validate manifest.ini text */
bool vt_vtap_parse_manifest(const char *text, size_t len, vt_vtap_manifest *out,
                            char *err, size_t err_cap);

/* stream, verify and optionally extract a .vtap archive */
bool vt_vtap_read_file(const char *path, const vt_vtap_sink *sink,
                       vt_vtap_inventory *out, const atomic_bool *cancelled,
                       char *err, size_t err_cap);

/* pack src_dir into a reproducible .vtap archive at out_path */
bool vt_vtap_pack_dir(const char *src_dir, const char *out_path,
                      vt_vtap_inventory *summary, char *err, size_t err_cap);

#endif
