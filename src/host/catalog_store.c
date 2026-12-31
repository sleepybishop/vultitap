#define _POSIX_C_SOURCE 200809L

#include "host/catalog_store.h"
#include "fabric/stream_source.h"
#include "host/artifact.h"
#include "ipc/adapter.h"
#include "platform/file.h"
#include "platform/ini.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct vt_catalog_rev {
  atomic_size_t refs;
  vt_artifact_store artifacts;
  vt_artifact_checker *checker;
  uint64_t revision;
  size_t app_count;
  vt_app_def app_defs[VT_CATALOG_MAX_APPS];
  vt_catalog_entry entries[VT_CATALOG_MAX_APPS];
  vt_stream_source *streams[VT_CATALOG_MAX_APPS];
  char helper_paths[VT_CATALOG_MAX_APPS][VT_CATALOG_PATH_MAX];
  char effective_save_dirs[VT_CATALOG_MAX_APPS][VT_CATALOG_PATH_MAX];
  size_t observer_count;
  vt_observer_def observers[VT_CATALOG_MAX_OBSERVERS];
};

struct vt_catalog_store {
  char persist_path[VT_CATALOG_PATH_MAX];
  char storage_root[VT_CATALOG_PATH_MAX];
  vt_artifact_store artifacts;
  vt_artifact_checker *checker;
  bool allow_missing_observers;
  bool recovery_required;
  bool durability_pending;
  uint64_t next_revision;
  vt_catalog_rev *active;
  vt_catalog_rev *previous;
  vt_catalog_rev *staged;
};

static void set_err(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "error");
  }
}

/* compare fields rather than padding; an owner can change configuration
 * independently of the executable */
bool vt_app_def_equal(const vt_app_def *a, const vt_app_def *b) {
  return a && b && a->artifact_bytes == b->artifact_bytes &&
         a->width == b->width && a->height == b->height &&
         !strcmp(a->id, b->id) && !strcmp(a->executable, b->executable) &&
         !strcmp(a->artifact_format, b->artifact_format) &&
         !strcmp(a->artifact_sha256, b->artifact_sha256) &&
         !strcmp(a->save_dir, b->save_dir) && !strcmp(a->profile, b->profile) &&
         !strcmp(a->default_observer, b->default_observer) &&
         !strcmp(a->config_text, b->config_text);
}

static bool valid_id(const char *s) {
  if (!s || !*s || !strcmp(s, ".") || !strcmp(s, "..")) {
    return false;
  }
  size_t n = strlen(s);
  if (n >= VT_CATALOG_ID_MAX) {
    return false;
  }
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
        !(c >= '0' && c <= '9') && c != '-' && c != '_' && c != '.') {
      return false;
    }
  }
  return true;
}

static void rev_retain(void *opaque) {
  vt_catalog_rev *rev = opaque;
  if (rev) {
    atomic_fetch_add_explicit(&rev->refs, 1, memory_order_relaxed);
  }
}

static void rev_release(void *opaque) {
  vt_catalog_rev *rev = opaque;
  if (!rev) {
    return;
  }
  if (atomic_fetch_sub_explicit(&rev->refs, 1, memory_order_acq_rel) == 1) {
    for (size_t i = 0; i < rev->app_count; i++) {
      vt_stream_source_destroy(rev->streams[i]);
    }
    free(rev);
  }
}

static bool parse_u32(const char *s, uint32_t *out) {
  if (!s || !isdigit((unsigned char)s[0])) {
    return false;
  }
  errno = 0;
  char *end = NULL;
  unsigned long val = strtoul(s, &end, 10);
  if (errno != 0 || !end || *end || val > UINT32_MAX) {
    return false;
  }
  *out = (uint32_t)val;
  return true;
}

static bool observer_unchanged_from_active(const vt_catalog_store *store,
                                           const vt_observer_def *obs) {
  if (!store || !store->active) {
    return false;
  }
  for (size_t i = 0; i < store->active->observer_count; i++) {
    const vt_observer_def *prev = &store->active->observers[i];
    if (!strcmp(prev->id, obs->id) &&
        !strcmp(prev->executable, obs->executable)) {
      return true;
    }
  }
  return false;
}

static bool app_unchanged_from_active(const vt_catalog_store *store,
                                      const vt_app_def *def) {
  const vt_app_def *prev = vt_catalog_store_find_app(store, def->id);
  return prev && !strcmp(prev->executable, def->executable);
}

static bool edits_allowed(const vt_catalog_store *store, char *err,
                          size_t cap) {
  if (store && store->recovery_required) {
    set_err(err, cap,
            "catalog recovery required: repair file and explicitly reload");
    return false;
  }
  return true;
}

static bool build_rev_entries(const vt_catalog_store *store,
                              vt_catalog_rev *rev, bool initial, char *err,
                              size_t err_cap) {
  for (size_t i = 0; i < rev->observer_count; i++) {
    const vt_observer_def *obs = &rev->observers[i];
    if (!valid_id(obs->id) || !strcmp(obs->id, "none")) {
      set_err(err, err_cap, "invalid observer id");
      return false;
    }
    if (obs->profile[0] && !valid_id(obs->profile)) {
      set_err(err, err_cap, "invalid observer profile");
      return false;
    }
    for (size_t j = 0; j < i; j++) {
      if (!strcmp(obs->id, rev->observers[j].id)) {
        set_err(err, err_cap, "duplicate observer id");
        return false;
      }
    }
    if (!store->allow_missing_observers &&
        !observer_unchanged_from_active(store, obs) &&
        !vt_catalog_executable_available(obs->executable)) {
      if (err && err_cap) {
        snprintf(err, err_cap, "observer %s executable not runnable: %s",
                 obs->id, obs->executable);
      }
      return false;
    }
  }

  for (size_t i = 0; i < rev->app_count; i++) {
    vt_app_def *def = &rev->app_defs[i];
    if (!valid_id(def->id)) {
      set_err(err, err_cap, "invalid app id");
      return false;
    }
    if (def->profile[0] && !valid_id(def->profile)) {
      set_err(err, err_cap, "invalid app profile");
      return false;
    }
    if ((def->width == 0) != (def->height == 0) ||
        (def->width && (def->width > VT_VIDEO_MAX_WIDTH ||
                        def->height > VT_VIDEO_MAX_HEIGHT ||
                        def->width > VT_VIDEO_MAX_PIXELS / def->height))) {
      set_err(err, err_cap, "invalid app video dimensions");
      return false;
    }
    for (size_t j = 0; j < i; j++) {
      if (!strcmp(def->id, rev->app_defs[j].id)) {
        set_err(err, err_cap, "duplicate app id");
        return false;
      }
    }
    if (def->default_observer[0] &&
        strcmp(def->default_observer, "none") != 0) {
      if (!store->allow_missing_observers) {
        bool found = false;
        for (size_t j = 0; j < rev->observer_count; j++) {
          if (!strcmp(rev->observers[j].id, def->default_observer)) {
            found = true;
            break;
          }
        }
        if (!found) {
          if (err && err_cap) {
            snprintf(err, err_cap, "app %s references unknown observer: %s",
                     def->id, def->default_observer);
          }
          return false;
        }
      }
    } else {
      def->default_observer[0] = '\0';
    }

    int fmt = vt_artifact_format_code(def->artifact_format);
    bool managed = def->artifact_sha256[0] || def->artifact_bytes ||
                   def->artifact_format[0];
    if (fmt < 0 || (managed && (def->executable[0] ||
                                !vt_artifact_identity(def->artifact_sha256,
                                                      def->artifact_bytes)))) {
      set_err(err, err_cap, "conflicting or incomplete artifact definition");
      return false;
    }
    char *helper = rev->helper_paths[i];
    if (managed) {
      if (!vt_artifact_exec_path(&store->artifacts, def->artifact_sha256, fmt,
                                 helper, VT_CATALOG_PATH_MAX)) {
        /* approval catalogs may be parsed without configured storage */
        helper[0] = 0;
      }
    } else
      snprintf(helper, VT_CATALOG_PATH_MAX, "%s", def->executable);
    char *save_dir = rev->effective_save_dirs[i];
    snprintf(save_dir, VT_CATALOG_PATH_MAX, "%s", def->save_dir);
    if (!save_dir[0] && store->storage_root[0]) {
      int n = snprintf(save_dir, VT_CATALOG_PATH_MAX, "%s/%s",
                       store->storage_root, def->id);
      if (n < 0 || (size_t)n >= VT_CATALOG_PATH_MAX) {
        set_err(err, err_cap, "app storage path too long");
        return false;
      }
    }
    if (!managed && (!def->executable[0] ||
                     (!initial && !app_unchanged_from_active(store, def) &&
                      !vt_catalog_executable_available(def->executable)))) {
      if (err && err_cap) {
        snprintf(err, err_cap, "app %s executable not runnable: %s", def->id,
                 def->executable);
      }
      return false;
    }
    rev->streams[i] = vt_stream_source_create();
    if (!rev->streams[i]) {
      set_err(err, err_cap, "out of memory creating stream source");
      return false;
    }
    rev->entries[i] = (vt_catalog_entry){
        .id = def->id,
        .ops = &vt_uds_ops,
        .config = {
            .width = def->width,
            .height = def->height,
            .helper_path = helper,
            .app_id = def->id,
            .save_dir = save_dir[0] ? save_dir : NULL,
            .config_text = def->config_text[0] ? def->config_text : NULL,
            .profile = def->profile[0] ? def->profile : NULL,
            .streams = rev->streams[i],
        }};
  }
  return true;
}

static vt_catalog_rev *rev_alloc(uint64_t revision) {
  vt_catalog_rev *rev = calloc(1, sizeof(*rev));
  if (rev) {
    atomic_init(&rev->refs, 1);
    rev->revision = revision;
  }
  return rev;
}

static vt_catalog_rev *rev_clone(const vt_catalog_rev *src, uint64_t revision) {
  vt_catalog_rev *rev = rev_alloc(revision);
  if (!rev) {
    return NULL;
  }
  if (src) {
    rev->app_count = src->app_count;
    memcpy(rev->app_defs, src->app_defs,
           src->app_count * sizeof(*src->app_defs));
    rev->observer_count = src->observer_count;
    memcpy(rev->observers, src->observers,
           src->observer_count * sizeof(*src->observers));
  }
  return rev;
}

vt_catalog_store *vt_catalog_store_create(void) {
  vt_catalog_store *store = calloc(1, sizeof(*store));
  if (!store) {
    return NULL;
  }
  store->next_revision = 1;
  store->active = rev_alloc(store->next_revision++);
  if (!store->active) {
    free(store);
    return NULL;
  }
  return store;
}

void vt_catalog_store_clear(vt_catalog_store *store) {
  if (!store) {
    return;
  }
  rev_release(store->active);
  rev_release(store->previous);
  rev_release(store->staged);
  store->active = NULL;
  store->previous = NULL;
  store->staged = NULL;
  store->recovery_required = false;
  store->durability_pending = false;
}

void vt_catalog_store_destroy(vt_catalog_store *store) {
  if (!store) {
    return;
  }
  vt_catalog_store_clear(store);
  free(store);
}

static bool append_config_kv(vt_app_def *def, const char *key,
                             const char *val) {
  size_t cur = strlen(def->config_text);
  size_t add = strlen(key) + 1 + strlen(val) + 1;
  if (cur + add >= sizeof(def->config_text)) {
    return false;
  }
  snprintf(def->config_text + cur, sizeof(def->config_text) - cur, "%s=%s\n",
           key, val);
  return true;
}

/* owner must approve the exact ID, executable and arguments used */
static bool catalog_field(char *dest, size_t cap, const char *value) {
  size_t n = strlen(value);
  if (n >= cap)
    return false;
  memcpy(dest, value, n + 1);
  return true;
}

typedef struct {
  vt_catalog_rev *rev;
  char *err;
  size_t err_cap;
  enum { CAT_SEC_NONE, CAT_SEC_APP, CAT_SEC_OBSERVER } sec;
  vt_app_def *cur_app;
  vt_observer_def *cur_obs;
} catalog_ini_ctx;

static bool catalog_ini_cb(void *opaque, unsigned line_no, vt_ini_event ev,
                           const char *sec_name, const char *key,
                           const char *val) {
  (void)sec_name;
  catalog_ini_ctx *c = opaque;
  if (ev == VT_INI_LINE_TOO_LONG) {
    if (c->err && c->err_cap) {
      snprintf(c->err, c->err_cap, "line %u: line too long", line_no);
    }
    return false;
  }
  if (ev == VT_INI_BAD_SECTION) {
    if (c->err && c->err_cap) {
      snprintf(c->err, c->err_cap, "line %u: malformed section header",
               line_no);
    }
    return false;
  }
  if (ev == VT_INI_SECTION) {
    if (!strncmp(key, "app.", 4)) {
      if (c->rev->app_count >= VT_CATALOG_MAX_APPS) {
        set_err(c->err, c->err_cap, "too many apps in catalog");
        return false;
      }
      c->cur_app = &c->rev->app_defs[c->rev->app_count++];
      *c->cur_app = (vt_app_def){0};
      if (!catalog_field(c->cur_app->id, sizeof(c->cur_app->id), key + 4))
        goto too_long;
      c->cur_obs = NULL;
      c->sec = CAT_SEC_APP;
    } else if (!strncmp(key, "observer.", 9)) {
      if (c->rev->observer_count >= VT_CATALOG_MAX_OBSERVERS) {
        set_err(c->err, c->err_cap, "too many observers in catalog");
        return false;
      }
      c->cur_obs = &c->rev->observers[c->rev->observer_count++];
      *c->cur_obs = (vt_observer_def){0};
      if (!catalog_field(c->cur_obs->id, sizeof(c->cur_obs->id), key + 9))
        goto too_long;
      c->cur_app = NULL;
      c->sec = CAT_SEC_OBSERVER;
    } else {
      if (c->err && c->err_cap) {
        snprintf(c->err, c->err_cap, "line %u: unknown section [%s]", line_no,
                 key);
      }
      return false;
    }
    return true;
  }
  if (ev == VT_INI_BAD_LINE || c->sec == CAT_SEC_NONE) {
    if (c->err && c->err_cap) {
      snprintf(c->err, c->err_cap,
               "line %u: expected key = value inside section", line_no);
    }
    return false;
  }
  if (c->sec == CAT_SEC_APP) {
    if (!strcmp(key, "type")) {
      if (strcmp(val, "helper") != 0) {
        if (c->err && c->err_cap) {
          snprintf(c->err, c->err_cap, "line %u: unknown app type: %s", line_no,
                   val);
        }
        return false;
      }
    } else if (!strcmp(key, "executable")) {
      if (!catalog_field(c->cur_app->executable, sizeof(c->cur_app->executable),
                         val))
        goto too_long;
    } else if (!strcmp(key, "artifact_format")) {
      if (!val[0] || strcmp(val, "vtap-v1") != 0) {
        set_err(c->err, c->err_cap, "unsupported artifact format");
        return false;
      }
      if (!catalog_field(c->cur_app->artifact_format,
                         sizeof(c->cur_app->artifact_format), val))
        goto too_long;
    } else if (!strcmp(key, "artifact_sha256")) {
      if (!val[0]) {
        set_err(c->err, c->err_cap, "missing artifact digest");
        return false;
      }
      if (!catalog_field(c->cur_app->artifact_sha256,
                         sizeof(c->cur_app->artifact_sha256), val))
        goto too_long;
      for (char *h = c->cur_app->artifact_sha256; *h; h++)
        *h = (char)tolower((unsigned char)*h);
    } else if (!strcmp(key, "artifact_bytes")) {
      char *end;
      errno = 0;
      unsigned long long bytes = strtoull(val, &end, 10);
      if (!isdigit((unsigned char)*val) || errno || *end || !bytes ||
          bytes > VT_ARTIFACT_MAX_BYTES) {
        set_err(c->err, c->err_cap, "invalid artifact byte count");
        return false;
      }
      c->cur_app->artifact_bytes = (uint64_t)bytes;
    } else if (!strcmp(key, "save_dir")) {
      if (!catalog_field(c->cur_app->save_dir, sizeof(c->cur_app->save_dir),
                         val))
        goto too_long;
    } else if (!strcmp(key, "profile")) {
      if (!catalog_field(c->cur_app->profile, sizeof(c->cur_app->profile), val))
        goto too_long;
    } else if (!strcmp(key, "observer")) {
      if (!catalog_field(c->cur_app->default_observer,
                         sizeof(c->cur_app->default_observer), val))
        goto too_long;
    } else if (!strcmp(key, "width")) {
      if (!parse_u32(val, &c->cur_app->width)) {
        if (c->err && c->err_cap) {
          snprintf(c->err, c->err_cap, "line %u: invalid width: %s", line_no,
                   val);
        }
        return false;
      }
    } else if (!strcmp(key, "height")) {
      if (!parse_u32(val, &c->cur_app->height)) {
        if (c->err && c->err_cap) {
          snprintf(c->err, c->err_cap, "line %u: invalid height: %s", line_no,
                   val);
        }
        return false;
      }
    } else if (!strncmp(key, "config.", 7) && key[7]) {
      if (!append_config_kv(c->cur_app, key + 7, val)) {
        set_err(c->err, c->err_cap, "app config exceeds capacity");
        return false;
      }
    } else {
      if (c->err && c->err_cap) {
        snprintf(c->err, c->err_cap, "line %u: unknown app key: %s", line_no,
                 key);
      }
      return false;
    }
  } else if (c->sec == CAT_SEC_OBSERVER) {
    if (!strcmp(key, "executable")) {
      if (!catalog_field(c->cur_obs->executable, sizeof(c->cur_obs->executable),
                         val))
        goto too_long;
    } else if (!strcmp(key, "args")) {
      if (!catalog_field(c->cur_obs->args, sizeof(c->cur_obs->args), val))
        goto too_long;
    } else if (!strcmp(key, "profile")) {
      if (!catalog_field(c->cur_obs->profile, sizeof(c->cur_obs->profile), val))
        goto too_long;
    } else {
      if (c->err && c->err_cap) {
        snprintf(c->err, c->err_cap, "line %u: unknown observer key: %s",
                 line_no, key);
      }
      return false;
    }
  }
  return true;

too_long:
  if (c->err && c->err_cap)
    snprintf(c->err, c->err_cap, "line %u: catalog field too long", line_no);
  return false;
}

static bool parse_catalog_ini(const char *text, vt_catalog_rev *rev, char *err,
                              size_t err_cap) {
  catalog_ini_ctx ctx = {.rev = rev, .err = err, .err_cap = err_cap};
  return vt_ini_parse(text, catalog_ini_cb, &ctx);
}

/* A reload must not replace pending edits until it can publish the file. */
static vt_catalog_rev *read_revision(const vt_catalog_store *store,
                                     const char *path, bool initial, char *err,
                                     size_t err_cap) {
  if (!store || !path || !*path) {
    set_err(err, err_cap, "missing catalog path");
    return NULL;
  }
  size_t len = 0;
  void *raw = vt_file_read(path, 256 * 1024, &len);
  if (!raw) {
    if (err && err_cap) {
      snprintf(err, err_cap, "could not read catalog file: %s", path);
    }
    return NULL;
  }
  if (memchr(raw, 0, len)) {
    free(raw);
    set_err(err, err_cap, "invalid NUL in catalog");
    return NULL;
  }
  char *text = realloc(raw, len + 1);
  if (!text) {
    free(raw);
    set_err(err, err_cap, "out of memory");
    return NULL;
  }
  text[len] = '\0';
  vt_catalog_rev *cand = rev_alloc(store->next_revision);
  if (!cand) {
    set_err(err, err_cap, "out of memory");
  } else if (!parse_catalog_ini(text, cand, err, err_cap) ||
             !build_rev_entries(store, cand, initial, err, err_cap)) {
    rev_release(cand);
    cand = NULL;
  }
  free(text);
  return cand;
}

bool vt_catalog_store_stage_file(vt_catalog_store *store, const char *path,
                                 char *err, size_t err_cap) {
  vt_catalog_rev *cand = read_revision(store, path, false, err, err_cap);
  if (!cand)
    return false;
  rev_release(store->staged);
  store->staged = cand;
  return true;
}

static vt_catalog_rev *stage_begin(vt_catalog_store *store, char *err,
                                   size_t err_cap) {
  if (!edits_allowed(store, err, err_cap)) {
    return NULL;
  }
  const vt_catalog_rev *base = store->staged ? store->staged : store->active;
  vt_catalog_rev *cand = rev_clone(base, store->next_revision);
  if (!cand) {
    set_err(err, err_cap, "out of memory");
  }
  return cand;
}

static bool stage_commit(vt_catalog_store *store, vt_catalog_rev *cand,
                         char *err, size_t err_cap) {
  if (!build_rev_entries(store, cand, false, err, err_cap)) {
    rev_release(cand);
    return false;
  }
  rev_release(store->staged);
  store->staged = cand;
  return true;
}

bool vt_catalog_store_stage_upsert_app(vt_catalog_store *store,
                                       const vt_app_def *def, char *err,
                                       size_t err_cap) {
  if (!store || !def) {
    set_err(err, err_cap, "invalid app definition");
    return false;
  }
  vt_catalog_rev *cand = stage_begin(store, err, err_cap);
  if (!cand) {
    return false;
  }
  bool replaced = false;
  for (size_t i = 0; i < cand->app_count; i++) {
    if (!strcmp(cand->app_defs[i].id, def->id)) {
      cand->app_defs[i] = *def;
      replaced = true;
      break;
    }
  }
  if (!replaced) {
    if (cand->app_count >= VT_CATALOG_MAX_APPS) {
      rev_release(cand);
      set_err(err, err_cap, "catalog app capacity reached");
      return false;
    }
    cand->app_defs[cand->app_count++] = *def;
  }
  return stage_commit(store, cand, err, err_cap);
}

bool vt_catalog_store_stage_remove_app(vt_catalog_store *store, const char *id,
                                       char *err, size_t err_cap) {
  if (!store || !id || !*id) {
    set_err(err, err_cap, "invalid app id");
    return false;
  }
  vt_catalog_rev *cand = stage_begin(store, err, err_cap);
  if (!cand) {
    return false;
  }
  bool found = false;
  for (size_t i = 0; i < cand->app_count; i++) {
    if (!strcmp(cand->app_defs[i].id, id)) {
      memmove(&cand->app_defs[i], &cand->app_defs[i + 1],
              (cand->app_count - i - 1) * sizeof(*cand->app_defs));
      cand->app_count--;
      found = true;
      break;
    }
  }
  if (!found) {
    rev_release(cand);
    set_err(err, err_cap, "app not found in catalog");
    return false;
  }
  return stage_commit(store, cand, err, err_cap);
}

bool vt_catalog_store_stage_upsert_observer(vt_catalog_store *store,
                                            const vt_observer_def *def,
                                            char *err, size_t err_cap) {
  if (!store || !def) {
    set_err(err, err_cap, "invalid observer definition");
    return false;
  }
  vt_catalog_rev *cand = stage_begin(store, err, err_cap);
  if (!cand) {
    return false;
  }
  bool replaced = false;
  for (size_t i = 0; i < cand->observer_count; i++) {
    if (!strcmp(cand->observers[i].id, def->id)) {
      cand->observers[i] = *def;
      replaced = true;
      break;
    }
  }
  if (!replaced) {
    if (cand->observer_count >= VT_CATALOG_MAX_OBSERVERS) {
      rev_release(cand);
      set_err(err, err_cap, "catalog observer capacity reached");
      return false;
    }
    cand->observers[cand->observer_count++] = *def;
  }
  return stage_commit(store, cand, err, err_cap);
}

bool vt_catalog_store_stage_remove_observer(vt_catalog_store *store,
                                            const char *id, char *err,
                                            size_t err_cap) {
  if (!store || !id || !*id) {
    set_err(err, err_cap, "invalid observer id");
    return false;
  }
  vt_catalog_rev *cand = stage_begin(store, err, err_cap);
  if (!cand) {
    return false;
  }
  bool found = false;
  for (size_t i = 0; i < cand->observer_count; i++) {
    if (!strcmp(cand->observers[i].id, id)) {
      memmove(&cand->observers[i], &cand->observers[i + 1],
              (cand->observer_count - i - 1) * sizeof(*cand->observers));
      cand->observer_count--;
      found = true;
      break;
    }
  }
  if (!found) {
    rev_release(cand);
    set_err(err, err_cap, "observer not found in catalog");
    return false;
  }
  return stage_commit(store, cand, err, err_cap);
}

static vt_select_result resolve_app(void *opaque, const char *id, bool async,
                                    const vt_app_def **definition) {
  const vt_catalog_rev *rev = opaque;
  for (size_t i = 0; i < rev->app_count; i++) {
    const vt_app_def *a = &rev->app_defs[i];
    if (strcmp(a->id, id))
      continue;
    *definition = a;
    if (!a->artifact_sha256[0])
      return VT_SELECT_OK;
    int fmt = vt_artifact_format_code(a->artifact_format);
    if (fmt < 0 || !vt_artifact_format_supported(fmt))
      return VT_SELECT_INVALID;
    /* startup can verify before the event loop starts; interactive requests
     * leave the live generation intact until verification completes */
    if (async && rev->checker) {
      int state =
          vt_artifact_check_select(rev->checker, a->id, fmt, a->artifact_sha256,
                                   a->artifact_bytes, true);
      if (state == VT_ARTIFACT_CHECKING)
        return VT_SELECT_VERIFYING;
      return state == VT_ARTIFACT_INSTALLED ? VT_SELECT_OK : VT_SELECT_INVALID;
    }
    return vt_artifact_verify_fmt(&rev->artifacts, a->id, fmt,
                                  a->artifact_sha256, a->artifact_bytes, NULL)
               ? VT_SELECT_OK
               : VT_SELECT_INVALID;
  }
  return VT_SELECT_UNKNOWN;
}

void vt_catalog_store_bind_session(vt_catalog_store *store,
                                   vt_session *session) {
  if (!store || !session || !store->active) {
    return;
  }
  store->active->artifacts = store->artifacts;
  store->active->checker = store->checker;
  vt_session_set_catalog(session, store->active->entries,
                         store->active->app_count, store->active, rev_retain,
                         rev_release);
  vt_session_set_catalog_resolver(session, resolve_app);
}

void vt_catalog_store_allow_missing_observers(vt_catalog_store *store,
                                              bool allow) {
  store->allow_missing_observers = allow;
}

void vt_catalog_store_set_storage_root(vt_catalog_store *store,
                                       const char *root) {
  snprintf(store->storage_root, sizeof(store->storage_root), "%s",
           root ? root : "");
}

void vt_catalog_store_set_artifacts(vt_catalog_store *store,
                                    const vt_artifact_store *artifacts) {
  if (store && artifacts)
    store->artifacts = *artifacts;
}

void vt_catalog_store_set_checker(vt_catalog_store *store,
                                  vt_artifact_checker *checker) {
  store->checker = checker;
}

bool vt_catalog_store_artifact_error(const vt_catalog_store *store,
                                     const vt_app_def *def, char *err,
                                     size_t cap) {
  return store && store->checker && def &&
         vt_artifact_checker_error(
             store->checker, def->id,
             vt_artifact_format_code(def->artifact_format),
             def->artifact_sha256, def->artifact_bytes, err, cap);
}

static int artifact_state_query(const vt_catalog_store *store,
                                const vt_app_def *def, bool install) {
  if (!store || !def || !def->artifact_sha256[0])
    return VT_ARTIFACT_MISSING;
  int fmt = vt_artifact_format_code(def->artifact_format);
  if (fmt < 0 || !vt_artifact_format_supported(fmt))
    return VT_ARTIFACT_UNSUPPORTED;
  if (store->checker)
    return install ? vt_artifact_check_install(store->checker, def->id, fmt,
                                               def->artifact_sha256,
                                               def->artifact_bytes)
                   : vt_artifact_check_fmt(store->checker, def->id, fmt,
                                           def->artifact_sha256,
                                           def->artifact_bytes);
  return vt_artifact_status_fmt(&store->artifacts, def->id, fmt,
                                def->artifact_sha256, def->artifact_bytes,
                                NULL);
}

int vt_catalog_store_artifact_select(const vt_catalog_store *store,
                                     const vt_app_def *def) {
  int fmt = vt_artifact_format_code(def->artifact_format);
  if (fmt < 0 || !vt_artifact_format_supported(fmt))
    return VT_ARTIFACT_UNSUPPORTED;
  return store->checker ? vt_artifact_check_select(store->checker, def->id, fmt,
                                                   def->artifact_sha256,
                                                   def->artifact_bytes, false)
                        : vt_catalog_store_artifact_state(store, def);
}

int vt_catalog_store_artifact_fresh(const vt_catalog_store *store,
                                    const vt_app_def *def, uint64_t *since) {
  int fmt = vt_artifact_format_code(def->artifact_format);
  if (fmt < 0 || !vt_artifact_format_supported(fmt))
    return VT_ARTIFACT_UNSUPPORTED;
  return store->checker ? vt_artifact_check_fresh(store->checker, def->id, fmt,
                                                  def->artifact_sha256,
                                                  def->artifact_bytes, since)
                        : vt_catalog_store_artifact_state(store, def);
}

int vt_catalog_store_artifact_state(const vt_catalog_store *store,
                                    const vt_app_def *def) {
  return artifact_state_query(store, def, false);
}

int vt_catalog_store_list_state(const vt_catalog_store *store,
                                const vt_app_def *def) {
  if (store->checker && def->artifact_sha256[0] &&
      vt_artifact_format_code(def->artifact_format) ==
          VT_ARTIFACT_FMT_VTAP_V1 &&
      vt_artifact_format_supported(VT_ARTIFACT_FMT_VTAP_V1)) {
    int state;
    vt_artifact_list_bundle(store->checker, def->id, def->artifact_sha256,
                            def->artifact_bytes, &state);
    return state;
  }
  return vt_catalog_store_artifact_state(store, def);
}

int vt_catalog_store_artifact_install_async(const vt_catalog_store *store,
                                            const vt_app_def *def) {
  return artifact_state_query(store, def, true);
}

void vt_catalog_store_set_path(vt_catalog_store *store, const char *path) {
  snprintf(store->persist_path, sizeof(store->persist_path), "%s",
           path ? path : "");
  /* After a restart, the visible catalog may be a rename whose parent the
   * previous process never synced. Confirm it on the first unchanged deploy. */
  store->durability_pending = store->persist_path[0] != '\0';
}

static vt_write_result write_revision(const vt_catalog_rev *rev,
                                      const char *path, char *err,
                                      size_t err_cap);

static vt_write_result persist_revision(vt_catalog_store *store,
                                        vt_catalog_rev *rev, char *err,
                                        size_t cap) {
  return store->persist_path[0]
             ? write_revision(rev, store->persist_path, err, cap)
             : VT_WRITE_OK;
}

void vt_catalog_store_discard(vt_catalog_store *store) {
  if (store) {
    rev_release(store->staged);
    store->staged = NULL;
  }
}

static bool provision_rev_storage(const vt_catalog_store *store,
                                  const vt_catalog_rev *rev, char *err,
                                  size_t err_cap) {
  if (!store->storage_root[0]) {
    return true;
  }
  size_t root_len = strlen(store->storage_root);
  for (size_t i = 0; i < rev->app_count; i++) {
    const char *save_dir = rev->entries[i].config.save_dir;
    if (!save_dir || !save_dir[0]) {
      continue;
    }
    if (!strncmp(save_dir, store->storage_root, root_len) &&
        save_dir[root_len] == '/' && mkdir(save_dir, 0700) != 0 &&
        errno != EEXIST) {
      set_err(err, err_cap, "cannot provision app storage");
      return false;
    }
  }
  return true;
}

/* Once published, take ownership of next even if directory sync failed. */
static vt_write_result activate_revision(vt_catalog_store *store,
                                         vt_catalog_rev *next,
                                         vt_session *session, bool initial,
                                         char *err, size_t err_cap) {
  if (!provision_rev_storage(store, next, err, err_cap))
    return VT_WRITE_FAILED;
  vt_write_result result =
      initial ? VT_WRITE_OK : persist_revision(store, next, err, err_cap);
  if (result == VT_WRITE_FAILED)
    return result;
  if (next != store->staged)
    rev_release(store->staged);
  store->staged = NULL;
  next->revision = store->next_revision++;
  rev_release(store->previous);
  if (initial || store->recovery_required) {
    rev_release(store->active);
    store->previous = NULL;
  } else {
    store->previous = store->active;
  }
  store->active = next;
  store->recovery_required = false;
  store->durability_pending = result == VT_WRITE_UNCONFIRMED;
  vt_catalog_store_bind_session(store, session);
  return result;
}

bool vt_catalog_store_confirm(vt_catalog_store *store, char *err, size_t cap) {
  if (!store || !store->durability_pending)
    return true;
  if (!vt_file_sync_parent(store->persist_path)) {
    set_err(err, cap, "catalog published; directory sync failed");
    return false;
  }
  store->durability_pending = false;
  return true;
}

bool vt_catalog_store_activate(vt_catalog_store *store, vt_session *session,
                               char *err, size_t err_cap) {
  if (!store || !store->staged) {
    set_err(err, err_cap, "no staged catalog revision to activate");
    return false;
  }
  return edits_allowed(store, err, err_cap) &&
         activate_revision(store, store->staged, session, false, err,
                           err_cap) == VT_WRITE_OK;
}

bool vt_catalog_store_reload_file(vt_catalog_store *store, const char *path,
                                  vt_session *session, char *err,
                                  size_t err_cap) {
  vt_catalog_rev *next = read_revision(store, path, false, err, err_cap);
  if (!next)
    return false;
  vt_write_result result =
      activate_revision(store, next, session, false, err, err_cap);
  if (result == VT_WRITE_FAILED)
    rev_release(next);
  return result == VT_WRITE_OK;
}

bool vt_catalog_store_load_initial_file(vt_catalog_store *store,
                                        const char *path, vt_session *session,
                                        char *err, size_t err_cap) {
  if (!store) {
    set_err(err, err_cap, "invalid catalog store");
    return false;
  }
  vt_catalog_rev *next = read_revision(store, path, true, err, err_cap);
  if (!next || !activate_revision(store, next, session, true, err, err_cap)) {
    rev_release(next);
    store->recovery_required = true;
    return false;
  }
  return true;
}

bool vt_catalog_store_rollback(vt_catalog_store *store, vt_session *session,
                               char *err, size_t err_cap) {
  if (!store || !store->previous) {
    set_err(err, err_cap, "no previous catalog revision available");
    return false;
  }
  vt_catalog_rev *target = store->previous;
  if (!provision_rev_storage(store, target, err, err_cap))
    return false;
  vt_write_result result = persist_revision(store, target, err, err_cap);
  if (result == VT_WRITE_FAILED)
    return false;
  store->durability_pending = result == VT_WRITE_UNCONFIRMED;
  store->previous = store->active;
  store->active = target;
  rev_release(store->staged);
  store->staged = NULL;
  if (session) {
    vt_catalog_store_bind_session(store, session);
  }
  return result == VT_WRITE_OK;
}

bool vt_catalog_store_save_file(const vt_catalog_store *store, const char *path,
                                char *err, size_t err_cap) {
  if (!store || !store->active || !path || !*path) {
    set_err(err, err_cap, "invalid save path");
    return false;
  }
  if (!edits_allowed(store, err, err_cap))
    return false;
  return write_revision(store->active, path, err, err_cap) == VT_WRITE_OK;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 4, 5)))
#endif
static bool rev_appendf(char *buf, size_t cap, size_t *pos, const char *fmt,
                        ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf + *pos, cap - *pos, fmt, ap);
  va_end(ap);
  if (n < 0 || *pos + (size_t)n >= cap) {
    return false;
  }
  *pos += (size_t)n;
  return true;
}

static vt_write_result publish_catalog_file(const char *path, const char *data,
                                            size_t length, char *err,
                                            size_t cap) {
  vt_write_result result =
      vt_file_replace(path, data, length, NULL, true, NULL);
  if (result == VT_WRITE_UNCONFIRMED)
    set_err(err, cap, "catalog published; directory sync failed");
  else if (result == VT_WRITE_FAILED)
    set_err(err, cap, "could not write catalog file");
  return result;
}

static vt_write_result write_revision(const vt_catalog_rev *rev,
                                      const char *path, char *err,
                                      size_t err_cap) {
  /* an empty catalog must also be a readable, nonempty state file */
  if (!rev->app_count && !rev->observer_count) {
    static const char empty[] = "# Empty Vultitap catalog\n";
    return publish_catalog_file(path, empty, sizeof(empty) - 1, err, err_cap);
  }
  size_t cap = 256 * 1024;
  char *buf = malloc(cap);
  if (!buf) {
    set_err(err, err_cap, "out of memory");
    return VT_WRITE_FAILED;
  }
  size_t pos = 0;
  for (size_t i = 0; i < rev->observer_count; i++) {
    const vt_observer_def *o = &rev->observers[i];
    if (!rev_appendf(buf, cap, &pos, "[observer.%s]\nexecutable = %s\n", o->id,
                     o->executable) ||
        (o->args[0] && !rev_appendf(buf, cap, &pos, "args = %s\n", o->args)) ||
        (o->profile[0] &&
         !rev_appendf(buf, cap, &pos, "profile = %s\n", o->profile)) ||
        !rev_appendf(buf, cap, &pos, "\n")) {
      goto overflow;
    }
  }
  for (size_t i = 0; i < rev->app_count; i++) {
    const vt_app_def *a = &rev->app_defs[i];
    if (!rev_appendf(buf, cap, &pos, "[app.%s]\ntype = helper\n", a->id)) {
      goto overflow;
    }
    if (a->artifact_sha256[0]) {
      if ((a->artifact_format[0] &&
           !rev_appendf(buf, cap, &pos, "artifact_format = %s\n",
                        a->artifact_format)) ||
          !rev_appendf(
              buf, cap, &pos, "artifact_sha256 = %s\nartifact_bytes = %llu\n",
              a->artifact_sha256, (unsigned long long)a->artifact_bytes)) {
        goto overflow;
      }
    } else if (!rev_appendf(buf, cap, &pos, "executable = %s\n",
                            a->executable)) {
      goto overflow;
    }
    if ((a->profile[0] &&
         !rev_appendf(buf, cap, &pos, "profile = %s\n", a->profile)) ||
        (a->default_observer[0] &&
         !rev_appendf(buf, cap, &pos, "observer = %s\n",
                      a->default_observer)) ||
        (a->save_dir[0] &&
         !rev_appendf(buf, cap, &pos, "save_dir = %s\n", a->save_dir)) ||
        (a->width && a->height &&
         !rev_appendf(buf, cap, &pos, "width = %u\nheight = %u\n", a->width,
                      a->height))) {
      goto overflow;
    }
    const char *cp = a->config_text;
    while (*cp) {
      const char *nl = strchr(cp, '\n');
      size_t clen = nl ? (size_t)(nl - cp) : strlen(cp);
      if (clen &&
          !rev_appendf(buf, cap, &pos, "config.%.*s\n", (int)clen, cp)) {
        goto overflow;
      }
      cp = nl ? nl + 1 : cp + clen;
    }
    if (!rev_appendf(buf, cap, &pos, "\n")) {
      goto overflow;
    }
  }
  /* keep the persisted representation within the reader's line limit */
  for (const char *line = buf; *line;) {
    const char *nl = strchr(line, '\n');
    size_t len = nl ? (size_t)(nl - line) : strlen(line);
    if (len >= VT_INI_LINE_MAX) {
      free(buf);
      set_err(err, err_cap, "serialized catalog line too long");
      return VT_WRITE_FAILED;
    }
    line += len + (nl != NULL);
  }
  vt_write_result result = publish_catalog_file(path, buf, pos, err, err_cap);
  free(buf);
  return result;

overflow:
  free(buf);
  set_err(err, err_cap, "serialized catalog exceeds buffer");
  return VT_WRITE_FAILED;
}

uint64_t vt_catalog_store_revision(const vt_catalog_store *store) {
  return store && store->active ? store->active->revision : 0;
}

bool vt_catalog_store_has_staged(const vt_catalog_store *store) {
  return store && store->staged != NULL;
}

bool vt_catalog_store_has_previous(const vt_catalog_store *store) {
  return store && store->previous != NULL;
}

bool vt_catalog_store_needs_recovery(const vt_catalog_store *store) {
  return store && store->recovery_required;
}

size_t vt_catalog_store_app_count(const vt_catalog_store *store) {
  return store && store->active ? store->active->app_count : 0;
}

const vt_app_def *vt_catalog_store_app_at(const vt_catalog_store *store,
                                          size_t idx) {
  if (!store || !store->active || idx >= store->active->app_count) {
    return NULL;
  }
  return &store->active->app_defs[idx];
}

const vt_app_def *vt_catalog_store_find_app(const vt_catalog_store *store,
                                            const char *id) {
  if (!store || !store->active || !id) {
    return NULL;
  }
  for (size_t i = 0; i < store->active->app_count; i++) {
    if (!strcmp(store->active->app_defs[i].id, id)) {
      return &store->active->app_defs[i];
    }
  }
  return NULL;
}

bool vt_catalog_store_app_active(const vt_catalog_store *store,
                                 const vt_session_view *view, const char *id) {
  return view->app_id && !strcmp(view->app_id, id) &&
         (!view->definition ||
          vt_app_def_equal(view->definition,
                           vt_catalog_store_find_app(store, id)));
}

size_t vt_catalog_store_observer_count(const vt_catalog_store *store) {
  return store && store->active ? store->active->observer_count : 0;
}

const vt_observer_def *
vt_catalog_store_observer_at(const vt_catalog_store *store, size_t idx) {
  if (!store || !store->active || idx >= store->active->observer_count) {
    return NULL;
  }
  return &store->active->observers[idx];
}

const vt_observer_def *
vt_catalog_store_find_observer(const vt_catalog_store *store, const char *id) {
  if (!store || !store->active || !id) {
    return NULL;
  }
  for (size_t i = 0; i < store->active->observer_count; i++) {
    if (!strcmp(store->active->observers[i].id, id)) {
      return &store->active->observers[i];
    }
  }
  return NULL;
}

bool vt_catalog_store_app_available(const vt_catalog_store *store,
                                    const char *id) {
  const vt_app_def *def = vt_catalog_store_find_app(store, id);
  return def && (def->artifact_sha256[0]
                     ? vt_catalog_store_artifact_state(store, def) ==
                           VT_ARTIFACT_INSTALLED
                     : vt_catalog_executable_available(def->executable));
}

static void collect_rev_artifacts(const vt_catalog_rev *rev, const char **out,
                                  size_t cap, size_t *count) {
  if (!rev)
    return;
  for (size_t i = 0; i < rev->app_count; i++) {
    const char *sha = rev->app_defs[i].artifact_sha256;
    if (!sha[0])
      continue;
    bool dup = false;
    for (size_t j = 0; j < *count; j++) {
      if (!strcmp(out[j], sha)) {
        dup = true;
        break;
      }
    }
    if (!dup && *count < cap)
      out[(*count)++] = sha;
  }
}

size_t vt_catalog_store_collect_artifacts(const vt_catalog_store *store,
                                          const char **out, size_t cap) {
  if (!store || !out || !cap)
    return 0;
  size_t count = 0;
  collect_rev_artifacts(store->active, out, cap, &count);
  collect_rev_artifacts(store->previous, out, cap, &count);
  collect_rev_artifacts(store->staged, out, cap, &count);
  return count;
}
