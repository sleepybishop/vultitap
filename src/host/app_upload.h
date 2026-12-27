#ifndef VT_HOST_APP_UPLOAD_H
#define VT_HOST_APP_UPLOAD_H

#include "host/artifact.h"

/* owned by the transfer worker until vt_net_host_close() joins it */
typedef struct {
  const vt_artifact_store *store;
  const char *approved_path;
  int fd;
  uint64_t written;
  char partial[1024];
} vt_app_upload;

void vt_app_upload_reset(vt_app_upload *);
int vt_app_upload_handle(void *, unsigned, const char *app, const char *sha,
                         uint64_t size, uint64_t offset, const void *, size_t,
                         const atomic_bool *cancelled);

#endif
