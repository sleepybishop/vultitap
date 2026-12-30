#ifndef VT_HOST_VTAP_STORE_H
#define VT_HOST_VTAP_STORE_H

#include "host/artifact.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>

/* internal coordination hooks shared between artifact.c and vtap_store.c */
typedef struct vt_artifact_op {
  const char *root;
  const char *sha;
  struct vt_artifact_op *next;
} vt_artifact_op;

bool vt_artifact_op_busy(const vt_artifact_store *s, const char *sha);
bool vt_artifact_op_claim(vt_artifact_op *op, const vt_artifact_store *s,
                          const char *sha);
void vt_artifact_op_release(vt_artifact_op *op);
bool vt_artifact_same_stat(const struct stat *a, const struct stat *b);
/* Borrow parent_fd and optionally add the bytes freed on the last unlink. */
bool vt_artifact_remove_bundle_tree(int parent_fd, const char *name,
                                    uint64_t *reclaimed);
bool vt_artifact_sync_parent_path(const char *p);
int vt_artifact_fsync_fd(int fd);
bool vt_artifact_has_space(const vt_artifact_store *s, uint64_t bytes);
int vt_artifact_inspect_raw(const vt_artifact_store *s, const char *sha,
                            uint64_t bytes);

bool vt_vtap_store_supported(void);
int vt_vtap_store_probe(const vt_artifact_store *s, const char *app_id,
                        const char *sha, uint64_t bytes);
int vt_vtap_store_status(const vt_artifact_store *s, const char *app_id,
                         const char *sha, uint64_t bytes,
                         const atomic_bool *cancelled);
bool vt_vtap_store_install(const vt_artifact_store *s, const char *app_id,
                           const char *sha, uint64_t bytes, char *out,
                           size_t cap, char *err, size_t err_cap,
                           const atomic_bool *cancelled);
bool vt_vtap_store_last_error(const vt_artifact_store *s, const char *app_id,
                              const char *sha, uint64_t bytes, char *err,
                              size_t err_cap);
void vt_vtap_store_forget(const vt_artifact_store *s, const char *sha);

#endif
