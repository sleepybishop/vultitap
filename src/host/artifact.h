#ifndef VT_ARTIFACT_H
#define VT_ARTIFACT_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
  char root[512];
} vt_artifact_store;

enum {
  VT_ARTIFACT_FMT_RAW = 0,
  VT_ARTIFACT_FMT_VTAP_V1 = 1,
};

enum {
  VT_ARTIFACT_MISSING = 0,
  VT_ARTIFACT_STAGED = 1,
  VT_ARTIFACT_INSTALLED = 2,
  VT_ARTIFACT_CHECKING = 3,
  VT_ARTIFACT_INVALID = 4,
  VT_ARTIFACT_UNSUPPORTED = 5
};
#define VT_ARTIFACT_MAX_BYTES (UINT64_C(512) * 1024 * 1024)

int vt_artifact_format_code(const char *fmt);
bool vt_artifact_format_supported(int format);

bool vt_artifact_verify(const char *, const char *, uint64_t, bool,
                        const atomic_bool *cancelled);
bool vt_artifact_verify_fmt(const vt_artifact_store *, const char *app_id,
                            int format, const char *sha, uint64_t bytes,
                            const atomic_bool *cancelled);
bool vt_artifact_identity(const char *sha, uint64_t bytes);
bool vt_artifact_init(vt_artifact_store *, const char *state_dir, char *,
                      size_t);
/* metadata and cache only; CHECKING means verification is needed or the
 * object is currently being published; never reports an unsynced object */
int vt_artifact_probe(const vt_artifact_store *, const char *, uint64_t);
int vt_artifact_probe_fmt(const vt_artifact_store *, const char *app_id,
                          int format, const char *sha, uint64_t bytes);
/* verify a cold file and finish interrupted syncs on a worker; an upload
 * passes its cancellation flag to wait for a concurrent check of this file;
 * background scans pass NULL to skip objects already being checked */
int vt_artifact_status(const vt_artifact_store *, const char *, uint64_t,
                       const atomic_bool *cancelled);
int vt_artifact_status_fmt(const vt_artifact_store *, const char *app_id,
                           int format, const char *sha, uint64_t bytes,
                           const atomic_bool *cancelled);
int vt_artifact_begin(const vt_artifact_store *, const char *, uint64_t, char *,
                      size_t, char *, size_t);
bool vt_artifact_commit(const vt_artifact_store *, const char *, const char *,
                        uint64_t, char *, size_t, const atomic_bool *cancelled);
bool vt_artifact_install(const vt_artifact_store *, const char *, uint64_t,
                         char *, size_t, char *, size_t);
bool vt_artifact_install_fmt(const vt_artifact_store *, const char *app_id,
                             int format, const char *sha, uint64_t bytes,
                             char *out, size_t cap, char *err, size_t err_cap,
                             const atomic_bool *cancelled);
bool vt_artifact_last_error(const vt_artifact_store *, const char *app_id,
                            int format, const char *sha, uint64_t bytes,
                            char *err, size_t err_cap);
typedef struct {
  size_t removed;
  size_t kept;
  size_t skipped;
  uint64_t reclaimed_bytes;
} vt_artifact_gc_stats;

bool vt_artifact_path(const vt_artifact_store *, const char *, bool, char *,
                      size_t);
bool vt_artifact_exec_path(const vt_artifact_store *, const char *sha,
                           int format, char *p, size_t n);
/* prune unreferenced digests from staged, installed, archives and bundles
 * directories; never touches partial uploads or active operations */
bool vt_artifact_gc(const vt_artifact_store *, const char *const *keep_shas,
                    size_t keep_count, vt_artifact_gc_stats *, char *, size_t);
#endif
