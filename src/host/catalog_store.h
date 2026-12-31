#ifndef VULTITAP_CATALOG_STORE_H
#define VULTITAP_CATALOG_STORE_H

#include "host/artifact_check.h"
#include "host/session.h"

enum {
  VT_CATALOG_MAX_APPS = 32,
  VT_CATALOG_MAX_OBSERVERS = 32,
  VT_CATALOG_ID_MAX = 64,
  VT_CATALOG_PATH_MAX = 512,
  VT_CATALOG_ARGS_MAX = 512,
  VT_CATALOG_CONFIG_MAX = 4096,
};

typedef struct {
  char id[VT_CATALOG_ID_MAX];
  char executable[VT_CATALOG_PATH_MAX];
  char args[VT_CATALOG_ARGS_MAX];
  char profile[VT_PROFILE_MAX];
} vt_observer_def;

typedef struct vt_app_def {
  char id[VT_CATALOG_ID_MAX];
  char executable[VT_CATALOG_PATH_MAX];
  char artifact_format[32];
  char artifact_sha256[65];
  uint64_t artifact_bytes;
  char save_dir[VT_CATALOG_PATH_MAX];
  char profile[VT_PROFILE_MAX];
  char default_observer[VT_CATALOG_ID_MAX];
  char config_text[VT_CATALOG_CONFIG_MAX];
  uint32_t width, height;
} vt_app_def;

bool vt_app_def_equal(const vt_app_def *, const vt_app_def *);
typedef struct vt_catalog_rev vt_catalog_rev;
typedef struct vt_catalog_store vt_catalog_store;
bool vt_catalog_store_app_active(const vt_catalog_store *,
                                 const vt_session_view *, const char *id);

/* create an empty declarative catalog store */
vt_catalog_store *vt_catalog_store_create(void);
void vt_catalog_store_clear(vt_catalog_store *);
void vt_catalog_store_destroy(vt_catalog_store *);

/* parse and validate a declarative INI catalog without activating it */
bool vt_catalog_store_stage_file(vt_catalog_store *, const char *path,
                                 char *err, size_t err_cap);
/* copy active (or staged) revision, upsert an app or observer, validate, stage
 */
bool vt_catalog_store_stage_upsert_app(vt_catalog_store *, const vt_app_def *,
                                       char *err, size_t err_cap);
bool vt_catalog_store_stage_remove_app(vt_catalog_store *, const char *id,
                                       char *err, size_t err_cap);
bool vt_catalog_store_stage_upsert_observer(vt_catalog_store *,
                                            const vt_observer_def *, char *err,
                                            size_t err_cap);
bool vt_catalog_store_stage_remove_observer(vt_catalog_store *, const char *id,
                                            char *err, size_t err_cap);

void vt_catalog_store_allow_missing_observers(vt_catalog_store *, bool allow);
void vt_catalog_store_set_storage_root(vt_catalog_store *, const char *root);
void vt_catalog_store_set_artifacts(vt_catalog_store *,
                                    const vt_artifact_store *);
void vt_catalog_store_set_checker(vt_catalog_store *, vt_artifact_checker *);
int vt_catalog_store_artifact_select(const vt_catalog_store *,
                                     const vt_app_def *);
int vt_catalog_store_artifact_fresh(const vt_catalog_store *,
                                    const vt_app_def *, uint64_t *since);
int vt_catalog_store_artifact_state(const vt_catalog_store *,
                                    const vt_app_def *);
int vt_catalog_store_list_state(const vt_catalog_store *, const vt_app_def *);
int vt_catalog_store_artifact_install_async(const vt_catalog_store *,
                                            const vt_app_def *);
void vt_catalog_store_set_path(vt_catalog_store *, const char *path);

/* activate staged revision (preserving active as previous for rollback) */
bool vt_catalog_store_confirm(vt_catalog_store *, char *err, size_t cap);
bool vt_catalog_store_activate(vt_catalog_store *, vt_session *session,
                               char *err, size_t err_cap);
void vt_catalog_store_discard(vt_catalog_store *);
/* convenience: stage file and activate in one atomic step */
bool vt_catalog_store_reload_file(vt_catalog_store *, const char *path,
                                  vt_session *session, char *err,
                                  size_t err_cap);
/* startup import: retain unavailable helpers, no synthetic rollback revision;
 * failure blocks implicit edits until a successful explicit reload */
bool vt_catalog_store_load_initial_file(vt_catalog_store *, const char *path,
                                        vt_session *, char *err,
                                        size_t err_cap);
/* dynamic check; restored helper executables become available immediately */
bool vt_catalog_store_app_available(const vt_catalog_store *, const char *id);
/* restore last known-good revision */
bool vt_catalog_store_rollback(vt_catalog_store *, vt_session *session,
                               char *err, size_t err_cap);
/* persist active catalog to disk atomically */
bool vt_catalog_store_save_file(const vt_catalog_store *, const char *path,
                                char *err, size_t err_cap);
/* attach current active revision to session */
void vt_catalog_store_bind_session(vt_catalog_store *, vt_session *session);

uint64_t vt_catalog_store_revision(const vt_catalog_store *);
bool vt_catalog_store_has_staged(const vt_catalog_store *);
bool vt_catalog_store_has_previous(const vt_catalog_store *);
bool vt_catalog_store_needs_recovery(const vt_catalog_store *);
size_t vt_catalog_store_app_count(const vt_catalog_store *);
const vt_app_def *vt_catalog_store_app_at(const vt_catalog_store *, size_t idx);
const vt_app_def *vt_catalog_store_find_app(const vt_catalog_store *,
                                            const char *id);
size_t vt_catalog_store_observer_count(const vt_catalog_store *);
const vt_observer_def *vt_catalog_store_observer_at(const vt_catalog_store *,
                                                    size_t idx);
const vt_observer_def *vt_catalog_store_find_observer(const vt_catalog_store *,
                                                      const char *id);
/* collect artifact digests referenced by active, previous and staged revisions
 */
size_t vt_catalog_store_collect_artifacts(const vt_catalog_store *,
                                          const char **out, size_t cap);

bool vt_catalog_store_artifact_error(const vt_catalog_store *,
                                     const vt_app_def *, char *, size_t);

#endif
