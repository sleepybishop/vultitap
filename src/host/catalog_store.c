#define _POSIX_C_SOURCE 200809L

#include "host/catalog_store.h"
#include "fabric/stream_source.h"
#include "host/artifact.h"
#include "ipc/adapter.h"
#include "platform/file.h"

#include <ctype.h>
#include <errno.h>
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
  vt_catalog_entry builtins[VT_CATALOG_MAX_APPS];
  size_t builtin_count;
  char persist_path[VT_CATALOG_PATH_MAX];
  char storage_root[VT_CATALOG_PATH_MAX];
  vt_artifact_store artifacts;
  vt_artifact_checker *checker;
  bool allow_missing_observers;
  bool loading_initial;
  bool recovery_required;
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
  return a && b && a->is_helper == b->is_helper &&
         a->artifact_bytes == b->artifact_bytes && a->width == b->width &&
         a->height == b->height && a->layout == b->layout &&
         !strcmp(a->id, b->id) && !strcmp(a->builtin, b->builtin) &&
         !strcmp(a->executable, b->executable) &&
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

static const vt_catalog_entry *find_builtin(const vt_catalog_store *store,
                                            const char *name) {
  for (size_t i = 0; i < store->builtin_count; i++) {
    if (store->builtins[i].id && !strcmp(store->builtins[i].id, name)) {
      return &store->builtins[i];
    }
  }
  return NULL;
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
  return prev && prev->is_helper && !strcmp(prev->executable, def->executable);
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
                              vt_catalog_rev *rev, char *err, size_t err_cap) {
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
    if (fmt < 0 || (managed && (!def->is_helper || def->executable[0] ||
                                !vt_artifact_identity(def->artifact_sha256,
                                                      def->artifact_bytes)))) {
      set_err(err, err_cap, "conflicting or incomplete artifact definition");
      return false;
    }
    if (def->is_helper) {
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
      if (!managed &&
          (!def->executable[0] ||
           (!store->loading_initial && !app_unchanged_from_active(store, def) &&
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
              .layout = def->layout,
              .helper_path = helper,
              .app_id = def->id,
              .save_dir = save_dir[0] ? save_dir : NULL,
              .config_text = def->config_text[0] ? def->config_text : NULL,
              .profile = def->profile[0] ? def->profile : NULL,
              .streams = rev->streams[i],
          }};
    } else {
      const char *bname = def->builtin[0] ? def->builtin : def->id;
      const vt_catalog_entry *b = find_builtin(store, bname);
      if (!b) {
        if (err && err_cap) {
          snprintf(err, err_cap, "app %s references unknown builtin: %s",
                   def->id, bname);
        }
        return false;
      }
      vt_catalog_entry e = *b;
      e.id = def->id;
      if (def->width && def->height) {
        e.config.width = def->width;
        e.config.height = def->height;
      }
      if (def->save_dir[0]) {
        e.config.save_dir = def->save_dir;
      }
      if (def->config_text[0]) {
        e.config.config_text = def->config_text;
      }
      if (def->profile[0]) {
        e.config.profile = def->profile;
      }
      rev->entries[i] = e;
    }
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

vt_catalog_store *vt_catalog_store_create(const vt_catalog_entry *builtins,
                                          size_t builtin_count,
                                          bool seed_builtins) {
  if (builtin_count > VT_CATALOG_MAX_APPS) {
    return NULL;
  }
  vt_catalog_store *store = calloc(1, sizeof(*store));
  if (!store) {
    return NULL;
  }
  if (builtin_count && builtins) {
    memcpy(store->builtins, builtins, builtin_count * sizeof(*builtins));
    store->builtin_count = builtin_count;
  }
  store->next_revision = 1;
  vt_catalog_rev *initial = rev_alloc(store->next_revision++);
  if (!initial) {
    free(store);
    return NULL;
  }
  if (seed_builtins) {
    for (size_t i = 0; i < store->builtin_count; i++) {
      vt_app_def *def = &initial->app_defs[initial->app_count++];
      snprintf(def->id, sizeof(def->id), "%s", store->builtins[i].id);
      snprintf(def->builtin, sizeof(def->builtin), "%s", store->builtins[i].id);
      def->width = store->builtins[i].config.width;
      def->height = store->builtins[i].config.height;
      def->layout = store->builtins[i].config.layout;
      if (store->builtins[i].config.profile) {
        snprintf(def->profile, sizeof(def->profile), "%s",
                 store->builtins[i].config.profile);
      }
    }
  }
  char err[128];
  if (!build_rev_entries(store, initial, err, sizeof(err))) {
    rev_release(initial);
    free(store);
    return NULL;
  }
  store->active = initial;
  return store;
}

void vt_catalog_store_destroy(vt_catalog_store *store) {
  if (!store) {
    return;
  }
  rev_release(store->active);
  rev_release(store->previous);
  rev_release(store->staged);
  free(store);
}

static char *trim(char *s) {
  while (*s && isspace((unsigned char)*s)) {
    s++;
  }
  size_t n = strlen(s);
  while (n && isspace((unsigned char)s[n - 1])) {
    s[--n] = '\0';
  }
  return s;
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

enum { CATALOG_LINE_CAPACITY = 1024 };

static bool parse_catalog_ini(const char *text, vt_catalog_rev *rev, char *err,
                              size_t err_cap) {
  enum { SEC_NONE, SEC_APP, SEC_OBSERVER } sec = SEC_NONE;
  vt_app_def *cur_app = NULL;
  vt_observer_def *cur_obs = NULL;
  const char *p = text ? text : "";
  unsigned line_no = 0;

  while (*p) {
    line_no++;
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    p = nl ? nl + 1 : p + len;
    if (len >= CATALOG_LINE_CAPACITY) {
      if (err && err_cap) {
        snprintf(err, err_cap, "line %u: line too long", line_no);
      }
      return false;
    }
    char buf[CATALOG_LINE_CAPACITY];
    memcpy(buf, nl ? (p - len - 1) : (p - len), len);
    buf[len] = '\0';
    char *line = trim(buf);
    if (!*line || *line == '#' || *line == ';') {
      continue;
    }
    if (*line == '[') {
      size_t slen = strlen(line);
      if (slen < 3 || line[slen - 1] != ']') {
        if (err && err_cap) {
          snprintf(err, err_cap, "line %u: malformed section header", line_no);
        }
        return false;
      }
      line[slen - 1] = '\0';
      char *name = trim(line + 1);
      if (!strncmp(name, "app.", 4)) {
        if (rev->app_count >= VT_CATALOG_MAX_APPS) {
          set_err(err, err_cap, "too many apps in catalog");
          return false;
        }
        cur_app = &rev->app_defs[rev->app_count++];
        *cur_app = (vt_app_def){0};
        if (!catalog_field(cur_app->id, sizeof(cur_app->id), name + 4))
          goto too_long;
        cur_obs = NULL;
        sec = SEC_APP;
      } else if (!strncmp(name, "observer.", 9)) {
        if (rev->observer_count >= VT_CATALOG_MAX_OBSERVERS) {
          set_err(err, err_cap, "too many observers in catalog");
          return false;
        }
        cur_obs = &rev->observers[rev->observer_count++];
        *cur_obs = (vt_observer_def){0};
        if (!catalog_field(cur_obs->id, sizeof(cur_obs->id), name + 9))
          goto too_long;
        cur_app = NULL;
        sec = SEC_OBSERVER;
      } else {
        if (err && err_cap) {
          snprintf(err, err_cap, "line %u: unknown section [%s]", line_no,
                   name);
        }
        return false;
      }
      continue;
    }
    char *eq = strchr(line, '=');
    if (!eq || sec == SEC_NONE) {
      if (err && err_cap) {
        snprintf(err, err_cap, "line %u: expected key = value inside section",
                 line_no);
      }
      return false;
    }
    *eq = '\0';
    char *key = trim(line);
    char *val = trim(eq + 1);
    if (sec == SEC_APP) {
      if (!strcmp(key, "type")) {
        if (!strcmp(val, "helper")) {
          cur_app->is_helper = true;
        } else if (!strcmp(val, "builtin")) {
          cur_app->is_helper = false;
        } else {
          if (err && err_cap) {
            snprintf(err, err_cap, "line %u: unknown app type: %s", line_no,
                     val);
          }
          return false;
        }
      } else if (!strcmp(key, "builtin")) {
        if (!catalog_field(cur_app->builtin, sizeof(cur_app->builtin), val))
          goto too_long;
      } else if (!strcmp(key, "executable")) {
        if (!catalog_field(cur_app->executable, sizeof(cur_app->executable),
                           val))
          goto too_long;
      } else if (!strcmp(key, "artifact_format")) {
        if (!val[0] || strcmp(val, "vtap-v1") != 0) {
          set_err(err, err_cap, "unsupported artifact format");
          return false;
        }
        if (!catalog_field(cur_app->artifact_format,
                           sizeof(cur_app->artifact_format), val))
          goto too_long;
      } else if (!strcmp(key, "artifact_sha256")) {
        if (!val[0]) {
          set_err(err, err_cap, "missing artifact digest");
          return false;
        }
        if (!catalog_field(cur_app->artifact_sha256,
                           sizeof(cur_app->artifact_sha256), val))
          goto too_long;
        for (char *h = cur_app->artifact_sha256; *h; h++)
          *h = (char)tolower((unsigned char)*h);
      } else if (!strcmp(key, "artifact_bytes")) {
        char *end;
        errno = 0;
        unsigned long long bytes = strtoull(val, &end, 10);
        if (!isdigit((unsigned char)*val) || errno || *end || !bytes ||
            bytes > VT_ARTIFACT_MAX_BYTES) {
          set_err(err, err_cap, "invalid artifact byte count");
          return false;
        }
        cur_app->artifact_bytes = (uint64_t)bytes;
      } else if (!strcmp(key, "save_dir")) {
        if (!catalog_field(cur_app->save_dir, sizeof(cur_app->save_dir), val))
          goto too_long;
      } else if (!strcmp(key, "profile")) {
        if (!catalog_field(cur_app->profile, sizeof(cur_app->profile), val))
          goto too_long;
      } else if (!strcmp(key, "observer")) {
        if (!catalog_field(cur_app->default_observer,
                           sizeof(cur_app->default_observer), val))
          goto too_long;
      } else if (!strcmp(key, "width")) {
        if (!parse_u32(val, &cur_app->width)) {
          if (err && err_cap) {
            snprintf(err, err_cap, "line %u: invalid width: %s", line_no, val);
          }
          return false;
        }
      } else if (!strcmp(key, "height")) {
        if (!parse_u32(val, &cur_app->height)) {
          if (err && err_cap) {
            snprintf(err, err_cap, "line %u: invalid height: %s", line_no, val);
          }
          return false;
        }
      } else if (!strncmp(key, "config.", 7) && key[7]) {
        if (!append_config_kv(cur_app, key + 7, val)) {
          set_err(err, err_cap, "app config exceeds capacity");
          return false;
        }
      } else {
        if (err && err_cap) {
          snprintf(err, err_cap, "line %u: unknown app key: %s", line_no, key);
        }
        return false;
      }
    } else if (sec == SEC_OBSERVER) {
      if (!strcmp(key, "executable")) {
        if (!catalog_field(cur_obs->executable, sizeof(cur_obs->executable),
                           val))
          goto too_long;
      } else if (!strcmp(key, "args")) {
        if (!catalog_field(cur_obs->args, sizeof(cur_obs->args), val))
          goto too_long;
      } else if (!strcmp(key, "profile")) {
        if (!catalog_field(cur_obs->profile, sizeof(cur_obs->profile), val))
          goto too_long;
      } else {
        if (err && err_cap) {
          snprintf(err, err_cap, "line %u: unknown observer key: %s", line_no,
                   key);
        }
        return false;
      }
    }
  }
  return true;

too_long:
  if (err && err_cap)
    snprintf(err, err_cap, "line %u: catalog field too long", line_no);
  return false;
}

static bool vt_catalog_store_stage_text(vt_catalog_store *store,
                                        const char *text, char *err,
                                        size_t err_cap) {
  if (!store || !text) {
    set_err(err, err_cap, "invalid arguments");
    return false;
  }
  vt_catalog_rev *cand = rev_alloc(store->next_revision);
  if (!cand) {
    set_err(err, err_cap, "out of memory");
    return false;
  }
  if (!parse_catalog_ini(text, cand, err, err_cap) ||
      !build_rev_entries(store, cand, err, err_cap)) {
    rev_release(cand);
    return false;
  }
  rev_release(store->staged);
  store->staged = cand;
  return true;
}

bool vt_catalog_store_stage_file(vt_catalog_store *store, const char *path,
                                 char *err, size_t err_cap) {
  if (!store || !path || !*path) {
    set_err(err, err_cap, "missing catalog path");
    return false;
  }
  size_t len = 0;
  void *raw = vt_file_read(path, 256 * 1024, &len);
  if (!raw) {
    if (err && err_cap) {
      snprintf(err, err_cap, "could not read catalog file: %s", path);
    }
    return false;
  }
  if (memchr(raw, 0, len)) {
    free(raw);
    set_err(err, err_cap, "invalid NUL in catalog");
    return false;
  }
  char *text = malloc(len + 1);
  if (!text) {
    free(raw);
    set_err(err, err_cap, "out of memory");
    return false;
  }
  memcpy(text, raw, len);
  text[len] = '\0';
  free(raw);
  bool ok = vt_catalog_store_stage_text(store, text, err, err_cap);
  free(text);
  return ok;
}

bool vt_catalog_store_stage_upsert_app(vt_catalog_store *store,
                                       const vt_app_def *def, char *err,
                                       size_t err_cap) {
  if (!store || !def) {
    set_err(err, err_cap, "invalid app definition");
    return false;
  }
  if (!edits_allowed(store, err, err_cap)) {
    return false;
  }
  const vt_catalog_rev *base = store->staged ? store->staged : store->active;
  vt_catalog_rev *cand = rev_clone(base, store->next_revision);
  if (!cand) {
    set_err(err, err_cap, "out of memory");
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
  if (!build_rev_entries(store, cand, err, err_cap)) {
    rev_release(cand);
    return false;
  }
  rev_release(store->staged);
  store->staged = cand;
  return true;
}

bool vt_catalog_store_stage_remove_app(vt_catalog_store *store, const char *id,
                                       char *err, size_t err_cap) {
  if (!store || !id || !*id) {
    set_err(err, err_cap, "invalid app id");
    return false;
  }
  if (!edits_allowed(store, err, err_cap)) {
    return false;
  }
  const vt_catalog_rev *base = store->staged ? store->staged : store->active;
  vt_catalog_rev *cand = rev_clone(base, store->next_revision);
  if (!cand) {
    set_err(err, err_cap, "out of memory");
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
  if (!build_rev_entries(store, cand, err, err_cap)) {
    rev_release(cand);
    return false;
  }
  rev_release(store->staged);
  store->staged = cand;
  return true;
}

bool vt_catalog_store_stage_upsert_observer(vt_catalog_store *store,
                                            const vt_observer_def *def,
                                            char *err, size_t err_cap) {
  if (!store || !def) {
    set_err(err, err_cap, "invalid observer definition");
    return false;
  }
  if (!edits_allowed(store, err, err_cap)) {
    return false;
  }
  const vt_catalog_rev *base = store->staged ? store->staged : store->active;
  vt_catalog_rev *cand = rev_clone(base, store->next_revision);
  if (!cand) {
    set_err(err, err_cap, "out of memory");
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
  if (!build_rev_entries(store, cand, err, err_cap)) {
    rev_release(cand);
    return false;
  }
  rev_release(store->staged);
  store->staged = cand;
  return true;
}

bool vt_catalog_store_stage_remove_observer(vt_catalog_store *store,
                                            const char *id, char *err,
                                            size_t err_cap) {
  if (!store || !id || !*id) {
    set_err(err, err_cap, "invalid observer id");
    return false;
  }
  if (!edits_allowed(store, err, err_cap)) {
    return false;
  }
  const vt_catalog_rev *base = store->staged ? store->staged : store->active;
  vt_catalog_rev *cand = rev_clone(base, store->next_revision);
  if (!cand) {
    set_err(err, err_cap, "out of memory");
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
  if (!build_rev_entries(store, cand, err, err_cap)) {
    rev_release(cand);
    return false;
  }
  rev_release(store->staged);
  store->staged = cand;
  return true;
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
      int state = vt_artifact_check_fmt(rev->checker, a->id, fmt,
                                        a->artifact_sha256, a->artifact_bytes);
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

int vt_catalog_store_artifact_state(const vt_catalog_store *store,
                                    const vt_app_def *def) {
  if (!store || !def || !def->artifact_sha256[0])
    return VT_ARTIFACT_MISSING;
  int fmt = vt_artifact_format_code(def->artifact_format);
  if (fmt < 0)
    return VT_ARTIFACT_UNSUPPORTED;
  if (store->checker)
    return vt_artifact_check_fmt(store->checker, def->id, fmt,
                                 def->artifact_sha256, def->artifact_bytes);
  return vt_artifact_status_fmt(&store->artifacts, def->id, fmt,
                                def->artifact_sha256, def->artifact_bytes,
                                NULL);
}

int vt_catalog_store_artifact_install_async(const vt_catalog_store *store,
                                            const vt_app_def *def) {
  if (!store || !def || !def->artifact_sha256[0])
    return VT_ARTIFACT_MISSING;
  int fmt = vt_artifact_format_code(def->artifact_format);
  if (fmt < 0)
    return VT_ARTIFACT_UNSUPPORTED;
  if (store->checker)
    return vt_artifact_check_install(store->checker, def->id, fmt,
                                     def->artifact_sha256, def->artifact_bytes);
  return vt_artifact_status_fmt(&store->artifacts, def->id, fmt,
                                def->artifact_sha256, def->artifact_bytes,
                                NULL);
}

void vt_catalog_store_set_path(vt_catalog_store *store, const char *path) {
  snprintf(store->persist_path, sizeof(store->persist_path), "%s",
           path ? path : "");
}

static bool write_revision(const vt_catalog_rev *rev, const char *path,
                           char *err, size_t err_cap);

static bool persist_revision(vt_catalog_store *store, vt_catalog_rev *rev,
                             char *err, size_t cap) {
  return !store->persist_path[0] ||
         write_revision(rev, store->persist_path, err, cap);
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
    const vt_app_def *def = &rev->app_defs[i];
    const char *save_dir = rev->entries[i].config.save_dir;
    if (!def->is_helper || !save_dir || !save_dir[0]) {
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

bool vt_catalog_store_activate(vt_catalog_store *store, vt_session *session,
                               char *err, size_t err_cap) {
  if (!store || !store->staged) {
    set_err(err, err_cap, "no staged catalog revision to activate");
    return false;
  }
  if (!edits_allowed(store, err, err_cap)) {
    return false;
  }
  vt_catalog_rev *next = store->staged;
  if (!provision_rev_storage(store, next, err, err_cap) ||
      !persist_revision(store, next, err, err_cap)) {
    return false;
  }
  store->staged = NULL;
  next->revision = store->next_revision++;
  rev_release(store->previous);
  store->previous = store->active;
  store->active = next;
  if (session) {
    vt_catalog_store_bind_session(store, session);
  }
  return true;
}

bool vt_catalog_store_reload_file(vt_catalog_store *store, const char *path,
                                  vt_session *session, char *err,
                                  size_t err_cap) {
  if (!store) {
    set_err(err, err_cap, "invalid catalog store");
    return false;
  }
  if (!vt_catalog_store_stage_file(store, path, err, err_cap))
    return false;
  bool blocked = store->recovery_required;
  store->recovery_required = false;
  if (!vt_catalog_store_activate(store, session, err, err_cap)) {
    store->recovery_required = blocked;
    return false;
  }
  if (blocked) {
    rev_release(store->previous);
    store->previous = NULL;
  }
  return true;
}

bool vt_catalog_store_load_initial_file(vt_catalog_store *store,
                                        const char *path, vt_session *session,
                                        char *err, size_t err_cap) {
  if (!store) {
    set_err(err, err_cap, "invalid catalog store");
    return false;
  }
  store->loading_initial = true;
  bool ok = vt_catalog_store_stage_file(store, path, err, err_cap);
  store->loading_initial = false;
  if (!ok) {
    store->recovery_required = true;
    return false;
  }
  if (!provision_rev_storage(store, store->staged, err, err_cap)) {
    vt_catalog_store_discard(store);
    store->recovery_required = true;
    return false;
  }
  rev_release(store->active);
  rev_release(store->previous);
  store->previous = NULL;
  store->active = store->staged;
  store->staged = NULL;
  store->active->revision = store->next_revision++;
  store->recovery_required = false;
  vt_catalog_store_bind_session(store, session);
  return true;
}

bool vt_catalog_store_rollback(vt_catalog_store *store, vt_session *session,
                               char *err, size_t err_cap) {
  if (!store || !store->previous) {
    set_err(err, err_cap, "no previous catalog revision available");
    return false;
  }
  vt_catalog_rev *target = store->previous;
  if (!provision_rev_storage(store, target, err, err_cap) ||
      !persist_revision(store, target, err, err_cap))
    return false;
  store->previous = store->active;
  store->active = target;
  rev_release(store->staged);
  store->staged = NULL;
  if (session) {
    vt_catalog_store_bind_session(store, session);
  }
  return true;
}

bool vt_catalog_store_save_file(const vt_catalog_store *store, const char *path,
                                char *err, size_t err_cap) {
  if (!store || !store->active || !path || !*path) {
    set_err(err, err_cap, "invalid save path");
    return false;
  }
  if (!edits_allowed(store, err, err_cap))
    return false;
  return write_revision(store->active, path, err, err_cap);
}

static bool write_revision(const vt_catalog_rev *rev, const char *path,
                           char *err, size_t err_cap) {
  /* an empty catalog must also be a readable, nonempty state file */
  if (!rev->app_count && !rev->observer_count) {
    static const char empty[] = "# Empty Vultitap catalog\n";
    if (vt_file_write(path, empty, sizeof(empty) - 1))
      return true;
    set_err(err, err_cap, "could not write empty catalog");
    return false;
  }
  size_t cap = 256 * 1024;
  char *buf = malloc(cap);
  if (!buf) {
    set_err(err, err_cap, "out of memory");
    return false;
  }
  size_t pos = 0;
  for (size_t i = 0; i < rev->observer_count; i++) {
    const vt_observer_def *o = &rev->observers[i];
    int n = snprintf(buf + pos, cap - pos, "[observer.%s]\nexecutable = %s\n",
                     o->id, o->executable);
    if (n < 0 || pos + (size_t)n >= cap) {
      goto overflow;
    }
    pos += (size_t)n;
    if (o->args[0]) {
      n = snprintf(buf + pos, cap - pos, "args = %s\n", o->args);
      if (n < 0 || pos + (size_t)n >= cap) {
        goto overflow;
      }
      pos += (size_t)n;
    }
    if (o->profile[0]) {
      n = snprintf(buf + pos, cap - pos, "profile = %s\n", o->profile);
      if (n < 0 || pos + (size_t)n >= cap) {
        goto overflow;
      }
      pos += (size_t)n;
    }
    if (pos + 2 >= cap) {
      goto overflow;
    }
    buf[pos++] = '\n';
    buf[pos] = '\0';
  }
  for (size_t i = 0; i < rev->app_count; i++) {
    const vt_app_def *a = &rev->app_defs[i];
    int n = snprintf(buf + pos, cap - pos, "[app.%s]\ntype = %s\n", a->id,
                     a->is_helper ? "helper" : "builtin");
    if (n < 0 || pos + (size_t)n >= cap) {
      goto overflow;
    }
    pos += (size_t)n;
    if (a->is_helper) {
      if (a->artifact_sha256[0]) {
        if (a->artifact_format[0])
          n = snprintf(buf + pos, cap - pos,
                       "artifact_format = %s\nartifact_sha256 = "
                       "%s\nartifact_bytes = %llu\n",
                       a->artifact_format, a->artifact_sha256,
                       (unsigned long long)a->artifact_bytes);
        else
          n = snprintf(buf + pos, cap - pos,
                       "artifact_sha256 = %s\nartifact_bytes = %llu\n",
                       a->artifact_sha256,
                       (unsigned long long)a->artifact_bytes);
      } else
        n = snprintf(buf + pos, cap - pos, "executable = %s\n", a->executable);
    } else {
      n = snprintf(buf + pos, cap - pos, "builtin = %s\n",
                   a->builtin[0] ? a->builtin : a->id);
    }
    if (n < 0 || pos + (size_t)n >= cap) {
      goto overflow;
    }
    pos += (size_t)n;
    if (a->profile[0]) {
      n = snprintf(buf + pos, cap - pos, "profile = %s\n", a->profile);
      if (n < 0 || pos + (size_t)n >= cap) {
        goto overflow;
      }
      pos += (size_t)n;
    }
    if (a->default_observer[0]) {
      n = snprintf(buf + pos, cap - pos, "observer = %s\n",
                   a->default_observer);
      if (n < 0 || pos + (size_t)n >= cap) {
        goto overflow;
      }
      pos += (size_t)n;
    }
    if (a->save_dir[0]) {
      n = snprintf(buf + pos, cap - pos, "save_dir = %s\n", a->save_dir);
      if (n < 0 || pos + (size_t)n >= cap) {
        goto overflow;
      }
      pos += (size_t)n;
    }
    if (a->width && a->height) {
      n = snprintf(buf + pos, cap - pos, "width = %u\nheight = %u\n", a->width,
                   a->height);
      if (n < 0 || pos + (size_t)n >= cap) {
        goto overflow;
      }
      pos += (size_t)n;
    }
    const char *cp = a->config_text;
    while (*cp) {
      const char *nl = strchr(cp, '\n');
      size_t clen = nl ? (size_t)(nl - cp) : strlen(cp);
      if (clen) {
        n = snprintf(buf + pos, cap - pos, "config.%.*s\n", (int)clen, cp);
        if (n < 0 || pos + (size_t)n >= cap) {
          goto overflow;
        }
        pos += (size_t)n;
      }
      cp = nl ? nl + 1 : cp + clen;
    }
    if (pos + 2 >= cap) {
      goto overflow;
    }
    buf[pos++] = '\n';
    buf[pos] = '\0';
  }
  /* keep the persisted representation within the reader's line limit */
  for (const char *line = buf; *line;) {
    const char *nl = strchr(line, '\n');
    size_t len = nl ? (size_t)(nl - line) : strlen(line);
    if (len >= CATALOG_LINE_CAPACITY) {
      free(buf);
      set_err(err, err_cap, "serialized catalog line too long");
      return false;
    }
    line += len + (nl != NULL);
  }
  bool ok = vt_file_write(path, buf, pos);
  free(buf);
  if (!ok) {
    set_err(err, err_cap, "could not write catalog file");
  }
  return ok;

overflow:
  free(buf);
  set_err(err, err_cap, "serialized catalog exceeds buffer");
  return false;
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
  return def && (!def->is_helper ||
                 (def->artifact_sha256[0]
                      ? vt_catalog_store_artifact_state(store, def) ==
                            VT_ARTIFACT_INSTALLED
                      : vt_catalog_executable_available(def->executable)));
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
