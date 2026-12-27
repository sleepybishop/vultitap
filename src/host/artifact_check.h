#ifndef VT_ARTIFACT_CHECK_H
#define VT_ARTIFACT_CHECK_H

#include "host/artifact.h"

typedef struct vt_artifact_checker vt_artifact_checker;
vt_artifact_checker *vt_artifact_checker_open(const vt_artifact_store *);
void vt_artifact_checker_close(vt_artifact_checker *);
/* nonblocking; on a cold object, enqueue one check and return CHECKING */
int vt_artifact_check(vt_artifact_checker *, const char *sha, uint64_t bytes);

#endif
