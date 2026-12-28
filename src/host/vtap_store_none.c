#include "host/vtap_store.h"

#include <stdio.h>

static bool unsupported(char *err, size_t cap) {
  if (err && cap) {
    snprintf(err, cap, "bundle format vtap-v1 is not supported by this host");
  }
  return false;
}

bool vt_vtap_store_supported(void) { return false; }

int vt_vtap_store_probe(const vt_artifact_store *s, const char *app_id,
                        const char *sha, uint64_t bytes) {
  (void)s;
  (void)app_id;
  (void)sha;
  (void)bytes;
  return VT_ARTIFACT_UNSUPPORTED;
}

int vt_vtap_store_status(const vt_artifact_store *s, const char *app_id,
                         const char *sha, uint64_t bytes,
                         const atomic_bool *cancelled) {
  (void)s;
  (void)app_id;
  (void)sha;
  (void)bytes;
  (void)cancelled;
  return VT_ARTIFACT_UNSUPPORTED;
}

bool vt_vtap_store_install(const vt_artifact_store *s, const char *app_id,
                           const char *sha, uint64_t bytes, char *out,
                           size_t cap, char *err, size_t err_cap,
                           const atomic_bool *cancelled) {
  (void)s;
  (void)app_id;
  (void)sha;
  (void)bytes;
  (void)out;
  (void)cap;
  (void)cancelled;
  return unsupported(err, err_cap);
}

bool vt_vtap_store_last_error(const vt_artifact_store *s, const char *app_id,
                              const char *sha, uint64_t bytes, char *err,
                              size_t err_cap) {
  (void)s;
  (void)app_id;
  (void)sha;
  (void)bytes;
  unsupported(err, err_cap);
  return true;
}

void vt_vtap_store_forget(const vt_artifact_store *s, const char *sha) {
  (void)s;
  (void)sha;
}
