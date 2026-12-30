#ifndef VT_ARTIFACT_CHECK_H
#define VT_ARTIFACT_CHECK_H

#include "host/artifact.h"

typedef struct vt_artifact_checker vt_artifact_checker;
vt_artifact_checker *vt_artifact_checker_open(const vt_artifact_store *);
void vt_artifact_checker_close(vt_artifact_checker *);
/* nonblocking; on a cold object, enqueue one check and return CHECKING */
int vt_artifact_check_fmt(vt_artifact_checker *, const char *app_id, int format,
                          const char *sha, uint64_t bytes);
/* Independent worker snapshots, invalidated by archive/root identity changes.
 * Pending entries return CHECKING without delaying unrelated entries. */
bool vt_artifact_list_bundle(vt_artifact_checker *, const char *app_id,
                             const char *sha, uint64_t bytes, int *state);
/* Worker observation completed after this operation began. Poll with the same
 * cursor; reset it after accepting the result. No filesystem work here. */
int vt_artifact_check_select(vt_artifact_checker *, const char *, int,
                             const char *, uint64_t, bool consume);
int vt_artifact_check_fresh(vt_artifact_checker *, const char *app_id,
                            int format, const char *sha, uint64_t bytes,
                            uint64_t *since);
/* enqueue bundle extraction on the worker; coalesces retries for the same
 * revision and returns current nonblocking state */
int vt_artifact_check_install(vt_artifact_checker *, const char *app_id,
                              int format, const char *sha, uint64_t bytes);

bool vt_artifact_checker_error(vt_artifact_checker *, const char *app_id,
                               int format, const char *sha, uint64_t bytes,
                               char *err, size_t cap);

#endif
