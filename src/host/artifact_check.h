#ifndef VT_ARTIFACT_CHECK_H
#define VT_ARTIFACT_CHECK_H

#include "host/artifact.h"

typedef struct vt_artifact_checker vt_artifact_checker;
vt_artifact_checker *vt_artifact_checker_open(const vt_artifact_store *);
void vt_artifact_checker_close(vt_artifact_checker *);
/* nonblocking; on a cold object, enqueue one check and return CHECKING */
int vt_artifact_check_fmt(vt_artifact_checker *, const char *app_id, int format,
                          const char *sha, uint64_t bytes);
/* A listing shares one sequence across its bundles and polling retries.
 * A new listing starts at zero and requests fresh worker observations. */
bool vt_artifact_list_bundle(vt_artifact_checker *, const char *app_id,
                             const char *sha, uint64_t bytes, uint64_t *since,
                             int *state);
/* enqueue bundle extraction on the worker; coalesces retries for the same
 * revision and returns current nonblocking state */
int vt_artifact_check_install(vt_artifact_checker *, const char *app_id,
                              int format, const char *sha, uint64_t bytes);

bool vt_artifact_checker_error(vt_artifact_checker *, const char *app_id,
                               int format, const char *sha, uint64_t bytes,
                               char *err, size_t cap);

#endif
