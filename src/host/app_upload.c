#define _POSIX_C_SOURCE 200809L

#include "host/app_upload.h"
#include "fabric/transfer.h"
#include "host/control.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* the control thread may be listing or deploying a different app; read the
 * same owner file on a private catalog without mutating its live revisions */
static bool approved(const vt_app_upload *u, const char *app, const char *sha,
                     uint64_t bytes, int *out_fmt) {
  if (out_fmt)
    *out_fmt = VT_ARTIFACT_FMT_RAW;
  if (!vt_artifact_identity(sha, bytes))
    return false;
  vt_catalog_store *defs = vt_catalog_store_create(
      vt_builtin_catalog, vt_builtin_catalog_count, false);
  if (!defs)
    return false;
  vt_catalog_store_set_artifacts(defs, u->store);
  vt_catalog_store_allow_missing_observers(defs, true);
  char error[256];
  const vt_app_def *def =
      vt_control_load_approvals(defs, u->approved_path, error, sizeof(error))
          ? vt_catalog_store_find_app(defs, app)
          : NULL;
  int fmt = def ? vt_artifact_format_code(def->artifact_format) : -1;
  bool ok = def && def->is_helper && def->artifact_bytes == bytes &&
            !strcmp(def->artifact_sha256, sha) &&
            vt_artifact_format_supported(fmt);
  if (ok && out_fmt)
    *out_fmt = fmt;
  vt_catalog_store_destroy(defs);
  return ok;
}

void vt_app_upload_reset(vt_app_upload *u) {
  if (u->fd >= 0)
    close(u->fd);
  if (u->partial[0])
    unlink(u->partial);
  u->fd = -1;
  u->written = 0;
  u->partial[0] = '\0';
}

static bool write_chunk(vt_app_upload *u, const uint8_t *src, size_t bytes) {
  while (bytes) {
    ssize_t n = write(u->fd, src, bytes);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return false;
    u->written += (uint64_t)n;
    src += n;
    bytes -= (size_t)n;
  }
  return true;
}

int vt_app_upload_handle(void *context, unsigned op, const char *app,
                         const char *sha, uint64_t size, uint64_t offset,
                         const void *data, size_t length,
                         const atomic_bool *cancelled) {
  vt_app_upload *u = context;
  if (op == VT_XFER_CANCEL || atomic_load(cancelled)) {
    vt_app_upload_reset(u);
    return op == VT_XFER_CANCEL;
  }
  if (op == VT_XFER_OFFER) {
    vt_app_upload_reset(u);
    int fmt = VT_ARTIFACT_FMT_RAW;
    if (!approved(u, app, sha, size, &fmt))
      return -VT_XFER_REJECTED;
    int state =
        vt_artifact_status_fmt(u->store, app, fmt, sha, size, cancelled);
    if (atomic_load(cancelled))
      return 0;
    if (!approved(u, app, sha, size, &fmt))
      return -VT_XFER_REJECTED;
    if (state == VT_ARTIFACT_UNSUPPORTED)
      return -VT_XFER_REJECTED;
    if (state == VT_ARTIFACT_INSTALLED)
      return VT_XFER_INSTALLED;
    if (state == VT_ARTIFACT_STAGED)
      return VT_XFER_STAGED;
    if (state == VT_ARTIFACT_CHECKING || state == VT_ARTIFACT_INVALID)
      return -VT_XFER_STORAGE;
    u->fd = vt_artifact_begin(u->store, sha, size, u->partial,
                              sizeof(u->partial), NULL, 0);
    if (u->fd < 0) {
      u->partial[0] = '\0';
      return -VT_XFER_STORAGE;
    }
    return VT_XFER_OK;
  }
  if (op == VT_XFER_DATA && u->fd >= 0 && offset == u->written &&
      offset < size && length && length <= size - offset)
    return write_chunk(u, data, length) ? VT_XFER_OK : -VT_XFER_STORAGE;

  int result = -VT_XFER_INVALID;
  if (op == VT_XFER_FINISH && u->fd >= 0 && u->written == size) {
    bool synced = fchmod(u->fd, 0400) == 0 && fsync(u->fd) == 0;
    int closed = close(u->fd);
    u->fd = -1;
    if (!synced || closed)
      result = -VT_XFER_STORAGE;
    else if (!vt_artifact_verify(u->partial, sha, size, false, cancelled))
      result = atomic_load(cancelled) ? 0 : -VT_XFER_VERIFY;
    else if (!approved(u, app, sha, size, NULL))
      result = -VT_XFER_REJECTED;
    else
      result = vt_artifact_commit(u->store, u->partial, sha, size, NULL, 0,
                                  cancelled)
                   ? VT_XFER_OK
                   : -VT_XFER_STORAGE;
  }
  vt_app_upload_reset(u);
  return result;
}
