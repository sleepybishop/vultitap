#define _POSIX_C_SOURCE 200809L

#include "host/control.h"
#include "host/vtap_store.h"
#include "ipc/wire.h"
#include "platform/mp_json.h"
#include "platform/platform.h"
#include "platform/text.h"

#if defined(__linux__) && defined(__GLIBC__)
#include <gnu/libc-version.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

enum {
  CTL_MAX_CLIENTS = 8,
  CTL_MAX_ARGS = 32,
  CTL_LINE_MAX = 8192,
  CTL_REPLY_MAX = 16384,
};

typedef struct {
  cmsgpack_arena_t *arena;
  cmsgpack *root;
  char *buf;
  size_t cap;
} reply_mp;

static _Thread_local bool reply_binary_mode = false;
static _Thread_local size_t reply_binary_len = 0;

static void reply_fallback_error(char *buf, size_t cap, const char *msg) {
  if (!reply_binary_mode) {
    snprintf(buf, cap, "{\"ok\":false,\"error\":\"%s\"}", msg);
    return;
  }
  /* encode {"ok":false,"error":"<short-msg>"} directly without heap */
  size_t mlen = strlen(msg);
  uint8_t *dst = (uint8_t *)buf;
  if (mlen < 32 && cap >= 12 + mlen) {
    size_t pos = 0;
    dst[pos++] = 0x82; /* fixmap(2) */
    dst[pos++] = 0xa2;
    dst[pos++] = 'o';
    dst[pos++] = 'k';
    dst[pos++] = 0xc2; /* false */
    dst[pos++] = 0xa5;
    memcpy(dst + pos, "error", 5);
    pos += 5;
    dst[pos++] = (uint8_t)(0xa0u | mlen);
    memcpy(dst + pos, msg, mlen);
    pos += mlen;
    reply_binary_len = pos;
  } else {
    reply_binary_len = 0;
  }
}

static bool reply_render(reply_mp *r) {
  if (reply_binary_mode) {
    size_t n = cmsgpack_encode_buffer(r->root, (uint8_t *)r->buf, r->cap);
    if (!n) {
      return false;
    }
    reply_binary_len = n;
    return true;
  }
  return vt_mp_render_json(r->root, r->buf, r->cap);
}

static bool reply_begin(reply_mp *r, char *reply, size_t cap, bool ok) {
  r->buf = reply;
  r->cap = cap;
  r->arena = cmsgpack_arena_create(4096);
  if (!r->arena) {
    reply_fallback_error(reply, cap, "out of memory");
    r->root = NULL;
    return false;
  }
  cmsgpack_use_arena(r->arena);
  r->root = cmsgpack_create_map();
  if (!r->root || !cmsgpack_add_bool_to_map(r->root, "ok", ok ? 1 : 0)) {
    cmsgpack_use_arena(NULL);
    cmsgpack_arena_destroy(r->arena);
    r->arena = NULL;
    r->root = NULL;
    reply_fallback_error(reply, cap, "out of memory");
    return false;
  }
  return true;
}

static void reply_end(reply_mp *r) {
  if (!r->arena) {
    return;
  }
  bool ok = reply_render(r);
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(r->arena);
  r->arena = NULL;
  r->root = NULL;
  if (!ok) {
    reply_fallback_error(r->buf, r->cap, "reply too large");
  }
}

static void reply_error(char *reply, size_t cap, const char *msg) {
  reply_mp r;
  if (!reply_begin(&r, reply, cap, false)) {
    return;
  }
  vt_mp_add_str(r.root, "error", msg ? msg : "error");
  reply_end(&r);
}

static void reply_ok_msg(char *reply, size_t cap, const char *msg) {
  reply_mp r;
  if (!reply_begin(&r, reply, cap, true)) {
    return;
  }
  vt_mp_add_str(r.root, "message", msg ? msg : "ok");
  reply_end(&r);
}

static bool parse_u32_arg(const char *s, uint32_t *out) {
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

static bool parse_u64_arg(const char *s, uint64_t *out) {
  if (!s || !*s || *s < '0' || *s > '9') {
    return false;
  }
  char *end = NULL;
  errno = 0;
  unsigned long long val = strtoull(s, &end, 10);
  if (errno != 0 || !end || *end != '\0') {
    return false;
  }
  *out = (uint64_t)val;
  return true;
}

static bool copy_field(char *dst, size_t cap, const char *src) {
  size_t len = strlen(src);
  if (len >= cap) {
    return false;
  }
  memcpy(dst, src, len + 1);
  return true;
}

static void reply_catalog_revision(char *reply, size_t reply_cap,
                                   const vt_catalog_store *catalog) {
  reply_mp r;
  if (!reply_begin(&r, reply, reply_cap, true)) {
    return;
  }
  vt_mp_add_u64(r.root, "catalog_revision", vt_catalog_store_revision(catalog));
  reply_end(&r);
}

static void handle_stats(vt_net_host *network, const char *track, char *reply,
                         size_t cap) {
  if (!network) {
    reply_error(reply, cap, "network not active");
    return;
  }
  reply_mp r;
  if (!reply_begin(&r, reply, cap, true)) {
    return;
  }
  vt_net_host_info info;
  vt_net_host_get_info(network, &info);
  const vt_net_delivery_stats *stats = &info.delivery;
  vt_mp_add_bool(r.root, "multicast", stats->multicast_enabled);
  vt_mp_add_str(r.root, "group", stats->group_address);
  vt_mp_add_u64(r.root, "port", stats->group_port);
  vt_mp_add_str(r.root, "interface", stats->interface_address);
  vt_mp_add_u64(r.root, "group_packets_sent", stats->group_packets_sent);
  vt_mp_add_u64(r.root, "group_native_packets_sent",
                stats->group_native_packets_sent);
  vt_mp_add_u64(r.root, "group_fallbacks", stats->group_fallbacks);
  vt_mp_add_u64(r.root, "group_rekeys", stats->group_rekeys);
  vt_mp_add_u64(r.root, "active_group_flows", stats->active_group_flows);
  vt_mp_add_u64(r.root, "active_group_members", stats->active_group_members);
  vt_mp_add_u64(r.root, "active_connections", stats->active_connections);
  vt_mp_add_u64(r.root, "udp_packets_sent", stats->udp_packets_sent);
  vt_mp_add_u64(r.root, "udp_bytes_sent", stats->udp_bytes_sent);
  vt_mp_add_u64(r.root, "proactive_source_bytes_sent",
                stats->proactive_source_bytes_sent);
  vt_mp_add_u64(r.root, "proactive_parity_bytes_sent",
                stats->proactive_parity_bytes_sent);
  vt_mp_add_u64(r.root, "reactive_repair_bytes_sent",
                stats->reactive_repair_bytes_sent);
  vt_mp_add_u64(r.root, "publish_blocked_path_budget",
                stats->publish_blocked_path_budget);
  vt_mp_add_u64(r.root, "publish_blocked_quic_datagram_queue",
                stats->publish_blocked_quic_datagram_queue);
  vt_mp_add_u64(r.root, "publish_blocked_cwnd", stats->publish_blocked_cwnd);
  vt_mp_add_u64(r.root, "publish_blocked_sent_cache",
                stats->publish_blocked_sent_cache);
  vt_mp_add_u64(r.root, "publish_expired_before_wire",
                stats->publish_expired_before_wire);
  vt_mp_add_u64(r.root, "video_deadline_skips", stats->video_deadline_skips);
  vt_mp_add_u64(r.root, "obsolete_repairs_dropped",
                stats->obsolete_repairs_dropped);
  vt_mp_add_bool(r.root, "adapt_enabled", info.adapt_enabled);
  vt_mp_add_u64(r.root, "adapt_level", info.adapt_level);
  vt_mp_add_u64(r.root, "adapt_step_downs", info.adapt_step_downs);
  vt_mp_add_u64(r.root, "adapt_recoveries", info.adapt_recoveries);
  vt_mp_add_u64(r.root, "video_fps_cap", info.video_fps_cap);

  vt_stream_send_view view =
      vt_outputs_net_send_view(vt_net_host_outputs(network));
  const vt_stream_catalog *catalog = view.catalog;
  vt_mp_add_u64(r.root, "generation", catalog ? catalog->generation : 0);
  cmsgpack *streams = vt_mp_add_array(r.root, "streams");
  cmsgpack *trunc = cmsgpack_add_bool_to_map(r.root, "streams_truncated", 0);
  for (size_t i = 0; streams && catalog && i < catalog->count; i++) {
    const vt_stream_offer *offer = &catalog->tracks[i];
    if (track && strcmp(track, offer->name)) {
      continue;
    }
    const vt_track_send_stats *s = &view.tracks[i];
    const char *type = offer->type == QLINQ_CONTENT_VIDEO   ? "video"
                       : offer->type == QLINQ_CONTENT_AUDIO ? "audio"
                                                            : "data";
    cmsgpack *row = cmsgpack_create_map();
    if (!row) {
      break;
    }
    vt_mp_add_str(row, "track", offer->name);
    vt_mp_add_str(row, "type", type);
    vt_mp_add_u64(row, "binding", offer->binding);
    vt_mp_add_u64(row, "sent", s->sent);
    vt_mp_add_u64(row, "partial", s->partial);
    vt_mp_add_u64(row, "blocked", s->blocked);
    vt_mp_add_u64(row, "failed", s->failed);
    vt_mp_add_u64(row, "no_subscribers", s->no_subscribers);
    vt_mp_add_u64(row, "expired", s->expired);
    vt_mp_add_u64(row, "replaced", s->replaced);
    (void)cmsgpack_add_item_to_array(streams, row);
  }
  /* trim whole trailing rows if a large catalog exceeds the reply buffer */
  while (streams && !reply_render(&r)) {
    int count = cmsgpack_get_array_size(streams);
    if (count <= 0) {
      reply_end(&r);
      return;
    }
    cmsgpack_delete_item_from_array(streams, count - 1);
    if (trunc) {
      trunc->valueint = 1;
    }
  }
  if (!streams) {
    reply_end(&r);
    return;
  }
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(r.arena);
  r.arena = NULL;
  r.root = NULL;
}

static void add_host_target(cmsgpack *root) {
#if defined(__linux__)
  const char *os = "linux";
#elif defined(__APPLE__)
  const char *os = "macos";
#elif defined(__FreeBSD__)
  const char *os = "freebsd";
#elif defined(__OpenBSD__)
  const char *os = "openbsd";
#elif defined(__NetBSD__)
  const char *os = "netbsd";
#else
  const char *os = "unknown";
#endif
#if defined(__x86_64__) || defined(_M_X64)
  const char *arch = "x86_64";
#elif defined(__aarch64__) || defined(__arm64__)
  const char *arch = "aarch64";
#elif defined(__arm__)
  const char *arch = "arm";
#else
  const char *arch = "unknown";
#endif
#if defined(__linux__) && defined(__GLIBC__)
  const char *abi = "glibc";
  const char *abi_version = gnu_get_libc_version();
#elif defined(__linux__)
  const char *abi = "musl";
  const char *abi_version = "";
#elif defined(__APPLE__)
  const char *abi = "darwin";
  char darwin_ver[64] = {0};
  size_t darwin_len = sizeof(darwin_ver) - 1u;
  const char *abi_version = sysctlbyname("kern.osproductversion", darwin_ver,
                                         &darwin_len, NULL, 0) == 0
                                ? darwin_ver
                                : "";
#else
  const char *abi = "";
  const char *abi_version = "";
#endif
  cmsgpack *target = vt_mp_add_map(root, "target");
  if (!target) {
    return;
  }
  vt_mp_add_str(target, "os", os);
  vt_mp_add_str(target, "arch", arch);
  vt_mp_add_str(target, "abi", abi);
  vt_mp_add_str(target, "abi_version", abi_version ? abi_version : "");
  bool ape = (strcmp(os, "linux") == 0 || strcmp(os, "macos") == 0 ||
              strcmp(os, "freebsd") == 0 || strcmp(os, "openbsd") == 0 ||
              strcmp(os, "netbsd") == 0) &&
             (strcmp(arch, "x86_64") == 0 || strcmp(arch, "aarch64") == 0);
  vt_mp_add_bool(target, "ape", ape);
  vt_mp_add_u64(target, "ipc_version", VT_IPC_VERSION);
  cmsgpack *formats = vt_mp_add_array(target, "artifact_formats");
  if (formats) {
    (void)cmsgpack_add_item_to_array(formats, cmsgpack_create_string("raw"));
    if (vt_vtap_store_supported()) {
      (void)cmsgpack_add_item_to_array(formats,
                                       cmsgpack_create_string("vtap-v1"));
    }
  }
}

static void handle_status(vt_control_env *env, bool owner, char *reply,
                          size_t cap) {
  if (env->operators && env->operators->sync_pending) {
    if (!vt_file_sync_parent(env->operators->store_path)) {
      reply_error(reply, cap,
                  "operator registry published; directory sync failed");
      return;
    }
    env->operators->sync_pending = false;
  }
  vt_session_view view = vt_session_status(env->session);
  vt_display_status disp;
  vt_display_get_status(env->display, &disp);
  reply_mp r;
  if (!reply_begin(&r, reply, cap, true)) {
    return;
  }
  vt_mp_add_str(r.root, "role", owner ? "owner" : "operator");
  vt_mp_add_str(r.root, "device_id",
                env->profile ? env->profile->device_id : "");
  add_host_target(r.root);
  vt_mp_add_u64(r.root, "port", env->invites ? env->invites->profile.port : 0);
  vt_mp_add_u64(r.root, "pid", (uint64_t)getpid());
  vt_mp_add_str(r.root, "bind", env->bind_address ? env->bind_address : "");
  vt_mp_add_str(r.root, "advertise",
                env->advertise_address ? env->advertise_address : "");
  vt_mp_add_str(r.root, "tls_name", env->tls_name ? env->tls_name : "");
  vt_mp_add_bool(r.root, "idle", !view.app_id);
  vt_mp_add_bool(r.root, "switching", view.switching);
  vt_mp_add_str(r.root, "app", view.app_id ? view.app_id : "");
  if (view.definition && view.definition->artifact_sha256[0]) {
    vt_mp_add_str(r.root, "running_artifact_sha256",
                  view.definition->artifact_sha256);
  }
  vt_mp_add_str(r.root, "profile", view.manifest ? view.manifest->profile : "");
  vt_mp_add_u64(r.root, "generation", view.generation);
  vt_mp_add_u64(r.root, "revision", view.revision);
  vt_mp_add_u64(r.root, "catalog_revision",
                vt_catalog_store_revision(env->catalog));
  vt_mp_add_bool(r.root, "has_staged",
                 vt_catalog_store_has_staged(env->catalog));
  vt_mp_add_bool(r.root, "has_previous",
                 vt_catalog_store_has_previous(env->catalog));
  vt_mp_add_bool(r.root, "catalog_recovery_required",
                 vt_catalog_store_needs_recovery(env->catalog));
  vt_mp_add_str(r.root, "display_state", vt_display_state_name(disp.state));
  vt_mp_add_str(r.root, "observer", disp.observer_id);
  vt_mp_add_i64(r.root, "observer_pid", (int64_t)disp.observer_pid);
  vt_mp_add_i64(r.root, "waiting_pid", (int64_t)disp.waiting_pid);
  vt_mp_add_u64(r.root, "observer_ready_count", disp.ready_count);
  vt_mp_add_u64(r.root, "observer_crash_count", disp.crash_count);
  vt_mp_add_str(r.root, "display_error", disp.last_error);
  vt_selection_status selection = vt_session_selection_status(env->session);
  cmsgpack *sel = vt_mp_add_map(r.root, "selection");
  if (sel) {
    vt_mp_add_str(sel, "app", selection.app_id);
    vt_mp_add_u64(sel, "generation", selection.generation);
    vt_mp_add_str(sel, "result", selection.result);
    vt_mp_add_str(sel, "error", selection.error);
  }
  vt_mp_add_str(r.root, "checkpoint_result",
                env->checkpoint_result ? env->checkpoint_result : "none");
  vt_mp_add_str(r.root, "last_notice", env->last_notice);
  if (env->network) {
    vt_net_host_info info;
    vt_net_host_get_info(env->network, &info);
    uint16_t join_port = 0;
    bool join_on = vt_net_host_join_requests_enabled(env->network, &join_port);
    vt_mp_add_u64(r.root, "online_count", info.online_count);
    double fps = info.video_fps >= 0.0
                     ? (double)(int64_t)(info.video_fps * 10.0 + 0.5) / 10.0
                     : 0.0;
    (void)cmsgpack_add_number_to_map(r.root, "video_fps", fps);
    vt_mp_add_bool(r.root, "join_requests", join_on);
    vt_mp_add_u64(r.root, "join_port", join_port);
  }
  reply_end(&r);
}

static void reply_checking(char *reply, size_t cap);

static void handle_list(vt_control_env *env, const vt_catalog_store *catalog,
                        bool owner, bool include_revision, char *reply,
                        size_t cap) {
  vt_session_view view = vt_session_status(env->session);
  const char *active = view.app_id;
  reply_mp r;
  if (!reply_begin(&r, reply, cap, true)) {
    return;
  }
  if (include_revision) {
    vt_mp_add_u64(r.root, "catalog_revision",
                  vt_catalog_store_revision(catalog));
  }
  cmsgpack *apps = vt_mp_add_array(r.root, "apps");
  if (catalog) {
    size_t app_count = vt_catalog_store_app_count(catalog);
    for (size_t i = 0; apps && i < app_count; i++) {
      const vt_app_def *a = vt_catalog_store_app_at(catalog, i);
      cmsgpack *entry = cmsgpack_create_map();
      if (!entry) {
        break;
      }
      vt_mp_add_str(entry, "id", a->id);
      bool running = vt_catalog_store_app_active(catalog, &view, a->id);
      vt_mp_add_str(entry, "type", "helper");
      vt_mp_add_bool(entry, "active", running);
      vt_mp_add_str(entry, "profile", a->profile);
      int status = vt_catalog_store_list_state(catalog, a);
      bool available = a->artifact_sha256[0]
                           ? status == VT_ARTIFACT_INSTALLED
                           : vt_catalog_store_app_available(catalog, a->id);
      vt_mp_add_bool(entry, "available", available);
      if (a->artifact_sha256[0]) {
        if (a->artifact_format[0]) {
          vt_mp_add_str(entry, "artifact_format", a->artifact_format);
        }
        vt_mp_add_str(entry, "artifact_state",
                      status == VT_ARTIFACT_INSTALLED     ? "installed"
                      : status == VT_ARTIFACT_STAGED      ? "staged"
                      : status == VT_ARTIFACT_CHECKING    ? "checking"
                      : status == VT_ARTIFACT_INVALID     ? "invalid"
                      : status == VT_ARTIFACT_UNSUPPORTED ? "unsupported"
                                                          : "missing");
        vt_mp_add_u64(entry, "artifact_bytes", a->artifact_bytes);
        vt_mp_add_str(entry, "artifact_sha256", a->artifact_sha256);
      }
      vt_mp_add_str(entry, "observer", a->default_observer);
      (void)cmsgpack_add_item_to_array(apps, entry);
    }
  } else {
    size_t n = 0;
    const vt_catalog_entry *entries = vt_session_catalog(env->session, &n);
    for (size_t i = 0; apps && i < n; i++) {
      cmsgpack *entry = cmsgpack_create_map();
      if (!entry) {
        break;
      }
      vt_mp_add_str(entry, "id", entries[i].id);
      vt_mp_add_bool(entry, "active", active && !strcmp(active, entries[i].id));
      (void)cmsgpack_add_item_to_array(apps, entry);
    }
  }
  cmsgpack *observers = vt_mp_add_array(r.root, "observers");
  if (catalog) {
    size_t n = vt_catalog_store_observer_count(catalog);
    for (size_t i = 0; observers && i < n; i++) {
      const vt_observer_def *o = vt_catalog_store_observer_at(catalog, i);
      cmsgpack *entry = cmsgpack_create_map();
      if (!entry) {
        break;
      }
      vt_mp_add_str(entry, "id", o->id);
      vt_mp_add_bool(entry, "available",
                     vt_catalog_executable_available(o->executable));
      if (owner) {
        vt_mp_add_str(entry, "executable", o->executable);
      }
      vt_mp_add_str(entry, "profile", o->profile);
      (void)cmsgpack_add_item_to_array(observers, entry);
    }
  }
  reply_end(&r);
}

/* only send this reply before any mutation; the admin may issue the
 * command again, with the current identity, catalog and owner approval */
static void reply_checking(char *reply, size_t cap) {
  reply_mp r;
  if (!reply_begin(&r, reply, cap, false)) {
    return;
  }
  vt_mp_add_bool(r.root, "checking", true);
  vt_mp_add_str(r.root, "error", "verifying app artifact");
  reply_end(&r);
}

static int fresh_artifact(vt_control_env *env, const vt_catalog_store *catalog,
                          const vt_app_def *def) {
  char key[256];
  snprintf(key, sizeof(key), "%s:%s:%s:%llu", def->id, def->artifact_format,
           def->artifact_sha256, (unsigned long long)def->artifact_bytes);
  size_t slot = 0;
  for (size_t i = 0; i < 2 * VT_CATALOG_MAX_APPS; ++i) {
    if (!strcmp(env->deploy_artifacts[i].key, key)) {
      slot = i;
      break;
    }
    if (!env->deploy_artifacts[i].key[0] ||
        env->deploy_artifacts[i].since < env->deploy_artifacts[slot].since)
      slot = i;
  }
  char *saved = env->deploy_artifacts[slot].key;
  uint64_t *since = &env->deploy_artifacts[slot].since;
  if (strcmp(key, saved)) {
    vt_str_copy(saved, 256, key);
    *since = 0;
  }
  int state = vt_catalog_store_artifact_fresh(catalog, def, since);
  if (state != VT_ARTIFACT_CHECKING)
    *since = 0;
  return state;
}

static void handle_select(vt_control_env *env, const char *app_id,
                          const char *observer_override, char *reply,
                          size_t cap) {
  if (!app_id || !*app_id) {
    reply_error(reply, cap, "usage: select <app-id> [observer-id|none]");
    return;
  }
  if (observer_override && *observer_override &&
      strcmp(observer_override, "none") != 0) {
    if (!env->catalog ||
        !vt_catalog_store_find_observer(env->catalog, observer_override)) {
      vt_session_selection_rejected(env->session, app_id, VT_SELECT_INVALID,
                                    "unknown observer id");
      reply_error(reply, cap, "unknown observer id");
      return;
    }
  }
  const vt_app_def *def =
      env->catalog ? vt_catalog_store_find_app(env->catalog, app_id) : NULL;
  if (def && def->artifact_sha256[0]) {
    int state = vt_catalog_store_artifact_select(env->catalog, def);
    char worker_error[160] = {0};
    if (state == VT_ARTIFACT_INVALID &&
        vt_catalog_store_artifact_error(env->catalog, def, worker_error,
                                        sizeof(worker_error))) {
      vt_session_selection_rejected(env->session, app_id, VT_SELECT_INVALID,
                                    worker_error);
      reply_error(reply, cap, worker_error);
      return;
    }
    if (state == VT_ARTIFACT_CHECKING) {
      vt_session_selection_rejected(env->session, app_id, VT_SELECT_VERIFYING,
                                    NULL);
      reply_checking(reply, cap);
      return;
    }
    if (state != VT_ARTIFACT_INSTALLED) {
      char detail[160] = {0};
      int fmt = vt_artifact_format_code(def->artifact_format);
      const char *error = "app executable unavailable";
      if (state == VT_ARTIFACT_UNSUPPORTED) {
        error = "bundle format vtap-v1 is not supported by this host";
      } else if (state == VT_ARTIFACT_INVALID) {
        if (fmt != VT_ARTIFACT_FMT_VTAP_V1 && env->artifacts &&
            vt_artifact_last_error(env->artifacts, def->id, fmt,
                                   def->artifact_sha256, def->artifact_bytes,
                                   detail, sizeof(detail)) &&
            detail[0]) {
          error = detail;
        } else {
          error = "app artifact failed verification";
        }
      }
      vt_session_selection_rejected(env->session, app_id, VT_SELECT_INVALID,
                                    error);
      reply_error(reply, cap, error);
      return;
    }
  } else if (def && !vt_catalog_store_app_available(env->catalog, app_id)) {
    vt_session_selection_rejected(env->session, app_id, VT_SELECT_INVALID,
                                  "app executable unavailable");
    reply_error(reply, cap, "app executable unavailable");
    return;
  }
  vt_select_result res = vt_session_select_begin(env->session, app_id);
  if (res == VT_SELECT_VERIFYING) {
    reply_checking(reply, cap);
    return;
  }
  if (res == VT_SELECT_OK || res == VT_SELECT_PENDING) {
    if (env->on_select_started)
      env->on_select_started(env->context, app_id, observer_override);
    reply_mp r;
    if (reply_begin(&r, reply, cap, true)) {
      vt_mp_add_bool(r.root, "pending", res == VT_SELECT_PENDING);
      vt_mp_add_str(r.root, "app", app_id);
      vt_mp_add_u64(r.root, "generation",
                    vt_session_status(env->session).generation);
      reply_end(&r);
    }
    return;
  }
  vt_selection_status sel = vt_session_selection_status(env->session);
  /* A failed inline open has already retired the previous generation. */
  if (res == VT_SELECT_FAILED && sel.generation) {
    vt_display_stop_observer(env->display, env->network);
  }
  const char *msg = (res == VT_SELECT_FAILED && sel.error[0])
                        ? sel.error
                        : "could not start app";
  if (res == VT_SELECT_UNKNOWN) {
    msg = "unknown app";
  } else if (res == VT_SELECT_INVALID) {
    msg = "invalid catalog entry";
  } else if (res == VT_SELECT_BUSY) {
    msg = "a checkpoint or app switch is in progress";
  }
  reply_error(reply, cap, msg);
}

/* read the owner file on every request; a failed read must never fall back to
 * previously approved entries; missing binaries only disable their own IDs */
bool vt_control_load_approvals(vt_catalog_store *store, const char *path,
                               char *err, size_t cap) {
  return store && path && *path &&
         vt_catalog_store_load_initial_file(store, path, NULL, err, cap);
}

static void handle_artifact_gc(vt_control_env *env, char *reply, size_t cap) {
  if (!env->artifacts || !env->artifacts->root[0]) {
    reply_error(reply, cap, "artifact store unavailable");
    return;
  }
  if (!env->catalog) {
    reply_error(reply, cap, "catalog store unavailable");
    return;
  }
  if (vt_catalog_store_needs_recovery(env->catalog)) {
    reply_error(reply, cap, "catalog recovery required before artifact gc");
    return;
  }
  vt_session_view view = vt_session_status(env->session);
  if (view.switching) {
    reply_error(reply, cap, "app switch in progress");
    return;
  }
  bool has_approved = false;
  if (env->approved && env->approved_path && env->approved_path[0]) {
    struct stat st;
    if (lstat(env->approved_path, &st) == 0) {
      char aerr[256] = {0};
      if (!vt_control_load_approvals(env->approved, env->approved_path, aerr,
                                     sizeof(aerr))) {
        reply_error(reply, cap,
                    aerr[0] ? aerr : "approved definitions unavailable");
        return;
      }
      has_approved = true;
    } else if (errno != ENOENT) {
      reply_error(reply, cap, "approved definitions unavailable");
      return;
    }
  }
  const char *keep[4 * VT_CATALOG_MAX_APPS + 2];
  size_t keep_cap = sizeof(keep) / sizeof(keep[0]);
  size_t keep_count =
      vt_catalog_store_collect_artifacts(env->catalog, keep, keep_cap);
  if (has_approved && keep_count < keep_cap) {
    keep_count += vt_catalog_store_collect_artifacts(
        env->approved, keep + keep_count, keep_cap - keep_count);
  }
  if (view.definition && view.definition->artifact_sha256[0] &&
      keep_count < keep_cap) {
    keep[keep_count++] = view.definition->artifact_sha256;
  }
  vt_artifact_gc_stats stats = {0};
  char err[256] = {0};
  if (!vt_artifact_gc(env->artifacts, keep, keep_count, &stats, err,
                      sizeof(err))) {
    reply_error(reply, cap, err[0] ? err : "artifact gc failed");
    return;
  }
  reply_mp r;
  if (!reply_begin(&r, reply, cap, true)) {
    return;
  }
  vt_mp_add_u64(r.root, "removed", stats.removed);
  vt_mp_add_u64(r.root, "kept", stats.kept);
  vt_mp_add_u64(r.root, "skipped", stats.skipped);
  vt_mp_add_u64(r.root, "reclaimed_bytes", stats.reclaimed_bytes);
  reply_end(&r);
}

static bool read_approvals(vt_control_env *env, bool owner, char *reply,
                           size_t cap) {
  if (!env->approved || !env->approved_path || !env->approved_path[0]) {
    reply_error(reply, cap, "approved definitions unavailable");
    return false;
  }
  struct stat st;
  if (stat(env->approved_path, &st) != 0) {
    if (errno == ENOENT) {
      /* no approvals recorded yet; report an empty approved list */
      vt_catalog_store_clear(env->approved);
      return true;
    }
    reply_error(reply, cap, "approved definitions unavailable");
    return false;
  }
  char err[256] = {0};
  if (vt_control_load_approvals(env->approved, env->approved_path, err,
                                sizeof err))
    return true;
  bool safe = err[0] && !strpbrk(err, "/\\");
  reply_error(reply, cap,
              (owner || safe) && err[0] ? err
                                        : "approved definitions unavailable");
  return false;
}

static void reply_artifact_error(vt_control_env *env, const vt_app_def *def,
                                 int fmt, const char *fallback, char *reply,
                                 size_t reply_cap) {
  char detail[160] = {0};
  if (fmt != VT_ARTIFACT_FMT_VTAP_V1 && env->artifacts &&
      vt_artifact_last_error(env->artifacts, def->id, fmt, def->artifact_sha256,
                             def->artifact_bytes, detail, sizeof(detail)) &&
      detail[0]) {
    reply_error(reply, reply_cap, detail);
  } else {
    reply_error(reply, reply_cap, fallback);
  }
}

static void handle_deploy_approved(vt_control_env *env, bool owner, bool is_app,
                                   const char *id, char *reply,
                                   size_t reply_cap) {
  char err[256] = {0};
  if (!env->catalog || vt_catalog_store_has_staged(env->catalog)) {
    reply_error(reply, reply_cap,
                "activate or discard the staged catalog first");
    return;
  }
  if (!read_approvals(env, owner, reply, reply_cap))
    return;
  bool staged = false;
  if (is_app) {
    const vt_app_def *def = vt_catalog_store_find_app(env->approved, id);
    if (def && def->artifact_sha256[0]) {
      int fmt = vt_artifact_format_code(def->artifact_format);
      int state = fresh_artifact(env, env->approved, def);
      char worker_error[160] = {0};
      if (vt_catalog_store_artifact_error(env->approved, def, worker_error,
                                          sizeof(worker_error))) {
        reply_error(reply, reply_cap, worker_error);
        return;
      }
      if (state == VT_ARTIFACT_UNSUPPORTED) {
        reply_error(reply, reply_cap,
                    "bundle format vtap-v1 is not supported by this host");
        return;
      }
      if (state == VT_ARTIFACT_CHECKING) {
        reply_checking(reply, reply_cap);
        return;
      }
      if (state == VT_ARTIFACT_INVALID) {
        reply_artifact_error(env, def, fmt,
                             "invalid artifact, owner repair required", reply,
                             reply_cap);
        return;
      }
      if (fmt == VT_ARTIFACT_FMT_VTAP_V1) {
        if (state != VT_ARTIFACT_INSTALLED) {
          int next =
              vt_catalog_store_artifact_install_async(env->approved, def);
          if (next == VT_ARTIFACT_CHECKING) {
            reply_checking(reply, reply_cap);
            return;
          }
          if (next != VT_ARTIFACT_INSTALLED) {
            reply_artifact_error(env, def, fmt,
                                 "bundle installation failed or not uploaded",
                                 reply, reply_cap);
            return;
          }
        }
      } else {
        char installed[VT_CATALOG_PATH_MAX];
        if (!env->artifacts ||
            !vt_artifact_install(env->artifacts, def->artifact_sha256,
                                 def->artifact_bytes, installed,
                                 sizeof installed, err, sizeof err)) {
          reply_error(reply, reply_cap,
                      err[0] ? err : "artifact store unavailable");
          return;
        }
      }
    }
    if (def && !vt_catalog_store_app_available(env->approved, id)) {
      reply_error(reply, reply_cap, "approved app executable unavailable");
      return;
    }
    /* a lost reply must not consume the rollback slot; check availability
     * first so re-delivery of a missing binary can still repair the app */
    if (def && !vt_catalog_store_needs_recovery(env->catalog) &&
        vt_app_def_equal(def, vt_catalog_store_find_app(env->catalog, id))) {
      if (vt_catalog_store_confirm(env->catalog, err, sizeof(err)))
        reply_catalog_revision(reply, reply_cap, env->catalog);
      else
        reply_error(reply, reply_cap, err);
      return;
    }
    if (def)
      staged = vt_catalog_store_stage_upsert_app(env->catalog, def, err,
                                                 sizeof(err));
  } else {
    const vt_observer_def *def =
        vt_catalog_store_find_observer(env->approved, id);
    if (def && !vt_catalog_executable_available(def->executable)) {
      reply_error(reply, reply_cap, "approved observer executable unavailable");
      return;
    }
    const vt_observer_def *active =
        vt_catalog_store_find_observer(env->catalog, id);
    if (def && active && !vt_catalog_store_needs_recovery(env->catalog) &&
        !strcmp(def->id, active->id) &&
        !strcmp(def->executable, active->executable) &&
        !strcmp(def->args, active->args) &&
        !strcmp(def->profile, active->profile)) {
      if (vt_catalog_store_confirm(env->catalog, err, sizeof(err)))
        reply_catalog_revision(reply, reply_cap, env->catalog);
      else
        reply_error(reply, reply_cap, err);
      return;
    }
    if (def)
      staged = vt_catalog_store_stage_upsert_observer(env->catalog, def, err,
                                                      sizeof(err));
  }
  if (!staged || !vt_catalog_store_activate(env->catalog, env->session, err,
                                            sizeof(err))) {
    vt_catalog_store_discard(env->catalog);
    reply_error(reply, reply_cap, err[0] ? err : "unknown approved id");
  } else {
    reply_catalog_revision(reply, reply_cap, env->catalog);
  }
}

static bool save_approval_entry(vt_control_env *env, const vt_app_def *app,
                                const vt_observer_def *obs, char *err,
                                size_t err_cap) {
  if (!env->approved_path || !env->approved_path[0]) {
    snprintf(err, err_cap, "approvals path unavailable");
    return false;
  }
  vt_catalog_store *tmp = vt_catalog_store_create();
  if (!tmp) {
    snprintf(err, err_cap, "out of memory");
    return false;
  }
  vt_catalog_store_allow_missing_observers(tmp, true);
  if (env->artifacts) {
    vt_catalog_store_set_artifacts(tmp, env->artifacts);
  }
  struct stat st;
  if (lstat(env->approved_path, &st) == 0) {
    if (!vt_control_load_approvals(tmp, env->approved_path, err, err_cap)) {
      vt_catalog_store_destroy(tmp);
      return false;
    }
  } else if (errno != ENOENT) {
    snprintf(err, err_cap, "could not inspect approved definitions");
    vt_catalog_store_destroy(tmp);
    return false;
  }
  bool ok =
      (app ? vt_catalog_store_stage_upsert_app(tmp, app, err, err_cap)
           : vt_catalog_store_stage_upsert_observer(tmp, obs, err, err_cap)) &&
      vt_catalog_store_activate(tmp, NULL, err, err_cap) &&
      vt_catalog_store_save_file(tmp, env->approved_path, err, err_cap);
  if (ok) {
    (void)chmod(env->approved_path, 0600);
  }
  vt_catalog_store_destroy(tmp);
  return ok;
}

static bool parse_observer_def(size_t argc, char *argv[], vt_observer_def *def,
                               char *reply, size_t reply_cap) {
  if (!copy_field(def->id, sizeof(def->id), argv[1]) ||
      !copy_field(def->executable, sizeof(def->executable), argv[2])) {
    reply_error(reply, reply_cap, "observer field too long");
    return false;
  }
  for (size_t i = 3; i < argc; i++) {
    if (!strncmp(argv[i], "profile=", 8)) {
      if (!copy_field(def->profile, sizeof(def->profile), argv[i] + 8)) {
        reply_error(reply, reply_cap, "observer profile too long");
        return false;
      }
    } else if (!strncmp(argv[i], "args=", 5)) {
      if (!copy_field(def->args, sizeof(def->args), argv[i] + 5)) {
        reply_error(reply, reply_cap, "observer args too long");
        return false;
      }
    } else {
      reply_error(reply, reply_cap, "unknown observer option");
      return false;
    }
  }
  return true;
}

static bool parse_app_common_opt(const char *arg, vt_app_def *def, char *reply,
                                 size_t reply_cap, bool *handled) {
  *handled = true;
  if (!strncmp(arg, "observer=", 9)) {
    if (!copy_field(def->default_observer, sizeof(def->default_observer),
                    arg + 9)) {
      reply_error(reply, reply_cap, "observer id too long");
      return false;
    }
    return true;
  }
  if (!strncmp(arg, "profile=", 8)) {
    if (!copy_field(def->profile, sizeof(def->profile), arg + 8)) {
      reply_error(reply, reply_cap, "app profile too long");
      return false;
    }
    return true;
  }
  if (!strncmp(arg, "save_dir=", 9)) {
    if (!copy_field(def->save_dir, sizeof(def->save_dir), arg + 9)) {
      reply_error(reply, reply_cap, "save_dir path too long");
      return false;
    }
    return true;
  }
  if (!strncmp(arg, "config.", 7)) {
    const char *kv = arg + 7;
    const char *eq = strchr(kv, '=');
    if (!eq || eq == kv || strchr(kv, '\n') || strchr(kv, '\r')) {
      reply_error(reply, reply_cap, "invalid config.<key>=<value>");
      return false;
    }
    size_t cur = strlen(def->config_text);
    size_t add = strlen(kv);
    if (cur + add + 2 > sizeof(def->config_text)) {
      reply_error(reply, reply_cap, "app config exceeds capacity");
      return false;
    }
    memcpy(def->config_text + cur, kv, add);
    def->config_text[cur + add] = '\n';
    def->config_text[cur + add + 1] = '\0';
    return true;
  }
  *handled = false;
  return true;
}

enum { CTL_ASYNC_MAX = 8 };

typedef enum {
  CTL_ASYNC_MESSAGE = 1,
  CTL_ASYNC_RECONFIGURE = 2,
} ctl_async_kind;

typedef struct {
  bool active;
  bool started;
  bool is_remote;
  bool binary_mode;
  ctl_async_kind kind;
  uint32_t remote_peer;
  uint64_t remote_req_id;
  uint64_t local_client_id;
  uint64_t generation;
  uint64_t order;
  char *payload;
  size_t payload_len;
} ctl_async_op;

struct vt_control_async {
  ctl_async_op ops[CTL_ASYNC_MAX];
  uint64_t next_order;
  uint64_t current_local_client_id;
  bool deferred;
};

static bool enqueue_async_op(vt_control_env *env, ctl_async_kind kind,
                             const char *payload, size_t payload_len,
                             char *reply, size_t reply_cap) {
  vt_control_async *q = env ? env->async : NULL;
  if (!q || !vt_session_message_threaded(env->session)) {
    return false;
  }
  uint32_t remote_peer = 0;
  uint64_t remote_req_id = 0;
  bool is_remote = !q->current_local_client_id && env->network &&
                   vt_net_host_current_admin_request(env->network, &remote_peer,
                                                     &remote_req_id);
  if (!is_remote && !q->current_local_client_id) {
    return false;
  }
  vt_session_view view = vt_session_status(env->session);
  if (!view.app_id || view.switching) {
    reply_error(reply, reply_cap,
                kind == CTL_ASYNC_MESSAGE
                    ? "active app rejected or does not support app-message"
                    : "active app rejected or does not support reconfigure");
    return true;
  }
  if (kind == CTL_ASYNC_MESSAGE &&
      !vt_session_message_available(env->session)) {
    reply_error(reply, reply_cap,
                "active app rejected or does not support app-message");
    return true;
  }
  if (kind == CTL_ASYNC_RECONFIGURE &&
      !vt_session_reconfigure_available(env->session)) {
    reply_error(reply, reply_cap,
                "active app rejected or does not support reconfigure");
    return true;
  }
  ctl_async_op *slot = NULL;
  for (size_t i = 0; i < CTL_ASYNC_MAX; i++) {
    if (!q->ops[i].active) {
      slot = &q->ops[i];
      break;
    }
  }
  if (!slot) {
    reply_error(reply, reply_cap, "too many pending async admin operations");
    return true;
  }
  char *copy = malloc(payload_len + 1);
  if (!copy) {
    reply_error(reply, reply_cap, "out of memory");
    return true;
  }
  if (payload_len) {
    memcpy(copy, payload, payload_len);
  }
  copy[payload_len] = '\0';
  *slot = (ctl_async_op){
      .active = true,
      .started = false,
      .is_remote = is_remote,
      .binary_mode = reply_binary_mode,
      .kind = kind,
      .remote_peer = remote_peer,
      .remote_req_id = remote_req_id,
      .local_client_id = q->current_local_client_id,
      .generation = view.generation,
      .order = ++q->next_order,
      .payload = copy,
      .payload_len = payload_len,
  };
  bool any_started = false;
  for (size_t i = 0; i < CTL_ASYNC_MAX; i++) {
    if (q->ops[i].active && q->ops[i].started) {
      any_started = true;
      break;
    }
  }
  if (!any_started) {
    if (kind == CTL_ASYNC_MESSAGE) {
      slot->started = vt_session_message_start(
          env->session, (const uint8_t *)slot->payload, slot->payload_len);
    } else {
      slot->started = vt_session_reconfigure_start(env->session, slot->payload);
    }
  }
  q->deferred = true;
  return true;
}

static void format_app_message_reply(bool ok, const uint8_t *resp,
                                     size_t resp_len, char *reply,
                                     size_t reply_cap) {
  char buf[VT_APP_MSG_MAX + 1];
  if (resp_len > VT_APP_MSG_MAX) {
    resp_len = 0;
  }
  if (resp_len && resp) {
    memcpy(buf, resp, resp_len);
  }
  buf[resp_len] = '\0';
  reply_mp r;
  if (!reply_begin(&r, reply, reply_cap, ok)) {
    return;
  }
  if (ok) {
    vt_mp_add_str(r.root, "reply", buf);
  } else {
    vt_mp_add_str(r.root, "error",
                  resp_len ? buf
                           : "active app rejected or does not support "
                             "app-message");
    if (resp_len) {
      vt_mp_add_str(r.root, "reply", buf);
    }
  }
  reply_end(&r);
}

static void handle_app_message_cmd(vt_control_env *env, size_t argc,
                                   char *argv[], char *reply,
                                   size_t reply_cap) {
  if (argc < 2) {
    reply_error(reply, reply_cap, "usage: app-message <payload>");
    return;
  }
  char req[VT_APP_MSG_MAX + 1] = {0};
  size_t req_len = 0;
  for (size_t i = 1; i < argc; i++) {
    size_t n = strlen(argv[i]);
    if (req_len + (i > 1 ? 1u : 0u) + n > VT_APP_MSG_MAX) {
      reply_error(reply, reply_cap, "app message too large");
      return;
    }
    if (i > 1) {
      req[req_len++] = ' ';
    }
    memcpy(req + req_len, argv[i], n);
    req_len += n;
  }
  if (enqueue_async_op(env, CTL_ASYNC_MESSAGE, req, req_len, reply,
                       reply_cap)) {
    return;
  }
  uint8_t resp[VT_APP_MSG_MAX + 1];
  size_t resp_len = VT_APP_MSG_MAX;
  bool ok = vt_session_message(env->session, (const uint8_t *)req, req_len,
                               resp, &resp_len);
  format_app_message_reply(ok, resp, resp_len, reply, reply_cap);
}

static void handle_deploy_observer_cmd(vt_control_env *env, size_t argc,
                                       char *argv[], char *reply,
                                       size_t reply_cap) {
  if (argc == 2) {
    handle_deploy_approved(env, true, false, argv[1], reply, reply_cap);
    return;
  }
  if (env->catalog && vt_catalog_store_has_staged(env->catalog)) {
    reply_error(reply, reply_cap,
                "activate or discard the staged catalog first");
    return;
  }
  /* deploy-observer <id> <executable> [profile=<p>] [args=<a...>] */
  if (!env->catalog || argc < 3) {
    reply_error(reply, reply_cap,
                "usage: deploy-observer <id> <executable> [profile=...] "
                "[args=...]");
    return;
  }
  vt_observer_def def = {0};
  if (!parse_observer_def(argc, argv, &def, reply, reply_cap)) {
    return;
  }
  char err[256] = {0};
  if (!vt_catalog_store_stage_upsert_observer(env->catalog, &def, err,
                                              sizeof(err)) ||
      !vt_catalog_store_activate(env->catalog, env->session, err,
                                 sizeof(err))) {
    vt_catalog_store_discard(env->catalog);
    reply_error(reply, reply_cap, err);
  } else {
    reply_catalog_revision(reply, reply_cap, env->catalog);
  }
}

static void handle_deploy_app_cmd(vt_control_env *env, size_t argc,
                                  char *argv[], char *reply, size_t reply_cap) {
  if (argc == 2) {
    handle_deploy_approved(env, true, true, argv[1], reply, reply_cap);
    return;
  }
  if (env->catalog && vt_catalog_store_has_staged(env->catalog)) {
    reply_error(reply, reply_cap,
                "activate or discard the staged catalog first");
    return;
  }
  /* deploy-app <id> helper:<exec> [observer=<id>]
   * [profile=<p>] [save_dir=<d>] [config.<k>=<v>...] */
  if (!env->catalog || argc < 3) {
    reply_error(reply, reply_cap,
                "usage: deploy-app <id> helper:<exec> "
                "[observer=...] [profile=...] [save_dir=...] "
                "[config.k=v...]");
    return;
  }
  vt_app_def def = {0};
  if (!copy_field(def.id, sizeof(def.id), argv[1])) {
    reply_error(reply, reply_cap, "app id too long");
    return;
  }
  if (!strncmp(argv[2], "helper:", 7)) {
    if (!copy_field(def.executable, sizeof(def.executable), argv[2] + 7)) {
      reply_error(reply, reply_cap, "executable path too long");
      return;
    }
  } else {
    reply_error(reply, reply_cap, "target must start with helper:");
    return;
  }
  for (size_t i = 3; i < argc; i++) {
    bool handled = false;
    if (!parse_app_common_opt(argv[i], &def, reply, reply_cap, &handled)) {
      return;
    }
    if (!handled) {
      reply_error(reply, reply_cap, "unknown deploy-app option");
      return;
    }
  }
  char err[256] = {0};
  if (!vt_catalog_store_stage_upsert_app(env->catalog, &def, err,
                                         sizeof(err)) ||
      !vt_catalog_store_activate(env->catalog, env->session, err,
                                 sizeof(err))) {
    vt_catalog_store_discard(env->catalog);
    reply_error(reply, reply_cap, err);
  } else {
    reply_catalog_revision(reply, reply_cap, env->catalog);
  }
}

static void handle_approve_observer_cmd(vt_control_env *env, size_t argc,
                                        char *argv[], char *reply,
                                        size_t reply_cap) {
  if (argc < 3) {
    reply_error(reply, reply_cap,
                "usage: approve-observer <id> <executable> [profile=...] "
                "[args=...]");
    return;
  }
  vt_observer_def def = {0};
  if (!parse_observer_def(argc, argv, &def, reply, reply_cap)) {
    return;
  }
  char err[256] = {0};
  if (!save_approval_entry(env, NULL, &def, err, sizeof(err))) {
    reply_error(reply, reply_cap, err);
  } else {
    reply_mp r;
    if (reply_begin(&r, reply, reply_cap, true)) {
      vt_mp_add_str(r.root, "approved_observer", def.id);
      reply_end(&r);
    }
  }
}

static void handle_approve_app_cmd(vt_control_env *env, size_t argc,
                                   char *argv[], char *reply,
                                   size_t reply_cap) {
  if (argc < 4) {
    reply_error(reply, reply_cap,
                "usage: approve-app <id> sha256=<hex> bytes=<n> "
                "[format=vtap-v1|raw] [observer=...] [width=...] "
                "[height=...] [profile=...] [save_dir=...] [config.k=v...]");
    return;
  }
  vt_app_def def = {0};
  if (!copy_field(def.id, sizeof(def.id), argv[1])) {
    reply_error(reply, reply_cap, "app id too long");
    return;
  }
  for (size_t i = 2; i < argc; i++) {
    bool handled = false;
    if (!parse_app_common_opt(argv[i], &def, reply, reply_cap, &handled)) {
      return;
    }
    if (handled) {
      continue;
    }
    if (!strncmp(argv[i], "sha256=", 7)) {
      if (!copy_field(def.artifact_sha256, sizeof(def.artifact_sha256),
                      argv[i] + 7)) {
        reply_error(reply, reply_cap, "invalid sha256");
        return;
      }
    } else if (!strncmp(argv[i], "bytes=", 6)) {
      if (!parse_u64_arg(argv[i] + 6, &def.artifact_bytes) ||
          !def.artifact_bytes) {
        reply_error(reply, reply_cap, "invalid bytes");
        return;
      }
    } else if (!strncmp(argv[i], "format=", 7)) {
      if (!strcmp(argv[i] + 7, "raw")) {
        def.artifact_format[0] = '\0';
      } else if (!copy_field(def.artifact_format, sizeof(def.artifact_format),
                             argv[i] + 7)) {
        reply_error(reply, reply_cap, "invalid artifact format");
        return;
      }
    } else if (!strncmp(argv[i], "width=", 6)) {
      if (!parse_u32_arg(argv[i] + 6, &def.width)) {
        reply_error(reply, reply_cap, "invalid width");
        return;
      }
    } else if (!strncmp(argv[i], "height=", 7)) {
      if (!parse_u32_arg(argv[i] + 7, &def.height)) {
        reply_error(reply, reply_cap, "invalid height");
        return;
      }
    } else {
      reply_error(reply, reply_cap, "unknown approve-app option");
      return;
    }
  }
  if (!def.artifact_sha256[0] || !def.artifact_bytes) {
    reply_error(reply, reply_cap, "approve-app requires sha256 and bytes");
    return;
  }
  char err[256] = {0};
  if (!save_approval_entry(env, &def, NULL, err, sizeof(err))) {
    reply_error(reply, reply_cap, err);
  } else {
    reply_mp r;
    if (reply_begin(&r, reply, reply_cap, true)) {
      vt_mp_add_str(r.root, "approved", def.id);
      reply_end(&r);
    }
  }
}

static void handle_default_app_cmd(vt_control_env *env, size_t argc,
                                   char *argv[], char *reply,
                                   size_t reply_cap) {
  if (!env->profile || argc != 2) {
    reply_error(reply, reply_cap, "usage: default-app <app-id|none>");
    return;
  }
  bool clear = !strcmp(argv[1], "none") || !strcmp(argv[1], "-");
  if (!clear &&
      (!env->catalog || !vt_catalog_store_find_app(env->catalog, argv[1]))) {
    reply_error(reply, reply_cap, "unknown app");
    return;
  }
  char prev[VT_INVITE_APP_SIZE];
  snprintf(prev, sizeof(prev), "%s", env->profile->default_app);
  if (clear) {
    env->profile->default_app[0] = '\0';
  } else if (!copy_field(env->profile->default_app,
                         sizeof(env->profile->default_app), argv[1])) {
    reply_error(reply, reply_cap, "app id too long");
    return;
  }
  if (env->profile->state_dir[0]) {
    char conf[600];
    char err[256] = {0};
    snprintf(conf, sizeof(conf), "%s/host.conf", env->profile->state_dir);
    vt_write_result result =
        vt_provision_save_profile(conf, env->profile, err, sizeof(err));
    if (result != VT_WRITE_OK) {
      if (result == VT_WRITE_FAILED)
        snprintf(env->profile->default_app, sizeof(env->profile->default_app),
                 "%s", prev);
      reply_error(reply, reply_cap, err);
      return;
    }
  }
  reply_ok_msg(reply, reply_cap, clear ? "default app cleared" : argv[1]);
}

static void handle_invite_cmd(vt_control_env *env, size_t argc, char *argv[],
                              char *reply, size_t reply_cap) {
  if (!env->invites || !env->invites->profile.port || argc < 3) {
    reply_error(reply, reply_cap,
                "usage: invite watch|player <app-or-> [seat] [nick=<name>] "
                "[ttl_s=<seconds>]");
    return;
  }
  bool player = !strcmp(argv[1], "player");
  if (!player && strcmp(argv[1], "watch") != 0) {
    reply_error(reply, reply_cap, "role must be watch or player");
    return;
  }
  const char *app = !strcmp(argv[2], "-") ? "" : argv[2];
  if (*app) {
    size_t cnt = 0;
    const vt_catalog_entry *entries = vt_session_catalog(env->session, &cnt);
    bool found = false;
    for (size_t i = 0; i < cnt; i++) {
      if (entries[i].id && !strcmp(entries[i].id, app)) {
        found = true;
        break;
      }
    }
    if (!found) {
      reply_error(reply, reply_cap, "unknown app for invite");
      return;
    }
  }
  uint8_t seat = 0;
  const char *nick = NULL;
  uint32_t ttl_s = 0;
  for (size_t i = 3; i < argc; i++) {
    if (!strncmp(argv[i], "nick=", 5)) {
      nick = argv[i] + 5;
    } else if (!strncmp(argv[i], "ttl_s=", 6)) {
      if (ttl_s || !parse_u32_arg(argv[i] + 6, &ttl_s) || !ttl_s ||
          ttl_s > 3600) {
        reply_error(reply, reply_cap, "invite ttl_s must be 1..3600");
        return;
      }
    } else if (argv[i][0] >= '1' && argv[i][0] <= '0' + VT_MAX_ENDPOINTS &&
               argv[i][1] == '\0') {
      seat = (uint8_t)(argv[i][0] - '0');
    } else {
      reply_error(reply, reply_cap, "invalid invite option");
      return;
    }
  }
  if (seat && !player) {
    reply_error(reply, reply_cap, "seat hint requires player role");
    return;
  }
  char token[VT_INVITE_TEXT_SIZE];
  uint32_t inv_id = 0;
  if (!vt_invites_create(env->invites, app, player, seat, nick,
                         ttl_s * UINT64_C(1000000000), vt_ipc_now(), token,
                         &inv_id)) {
    reply_error(reply, reply_cap, "could not create invite");
    return;
  }
  reply_mp r;
  if (reply_begin(&r, reply, reply_cap, true)) {
    vt_mp_add_u64(r.root, "id", inv_id);
    vt_mp_add_str(r.root, "token", token);
    reply_end(&r);
  }
  vt_secure_zero(token, sizeof(token));
}

static void handle_invites_cmd(vt_control_env *env, char *reply,
                               size_t reply_cap) {
  if (!env->invites || !env->invites->profile.port) {
    reply_error(reply, reply_cap, "invites not enabled");
    return;
  }
  uint64_t now = vt_ipc_now();
  reply_mp r;
  if (!reply_begin(&r, reply, reply_cap, true)) {
    return;
  }
  cmsgpack *invites = vt_mp_add_array(r.root, "invites");
  for (size_t i = 0; invites && i < VT_INVITE_CAPACITY; i++) {
    const vt_invite_entry *e = &env->invites->entries[i];
    if (e->expires_ns > now) {
      cmsgpack *entry = cmsgpack_create_map();
      if (!entry) {
        break;
      }
      vt_mp_add_u64(entry, "id", e->id);
      vt_mp_add_bool(entry, "player", e->player);
      vt_mp_add_u64(entry, "ttl_s",
                    (e->expires_ns - now) / UINT64_C(1000000000));
      vt_mp_add_u64(entry, "seat_hint", e->seat_hint);
      vt_mp_add_str(entry, "app", e->app_id);
      vt_mp_add_str(entry, "name", e->nickname);
      (void)cmsgpack_add_item_to_array(invites, entry);
    }
  }
  reply_end(&r);
}

static void handle_members_cmd(vt_control_env *env, char *reply,
                               size_t reply_cap) {
  if (!env->network) {
    reply_error(reply, reply_cap, "network not active");
    return;
  }
  vt_net_host_info info;
  vt_net_host_get_info(env->network, &info);
  reply_mp r;
  if (!reply_begin(&r, reply, reply_cap, true)) {
    return;
  }
  cmsgpack *members = vt_mp_add_array(r.root, "members");
  for (size_t i = 0; members && i < info.roster.count; i++) {
    const vt_net_participant *p = &info.roster.entries[i];
    cmsgpack *entry = cmsgpack_create_map();
    if (!entry) {
      break;
    }
    vt_mp_add_u64(entry, "id", p->member_id);
    vt_mp_add_bool(entry, "online", p->online);
    vt_mp_add_bool(entry, "player", p->player);
    vt_mp_add_u64(entry, "seat", p->seat);
    vt_mp_add_str(entry, "name", p->nickname);
    vt_mp_add_i64(entry, "rtt_ms", p->rtt_ms);
    vt_mp_add_bool(entry, "has_quality", p->has_quality);
    (void)cmsgpack_add_number_to_map(entry, "fps",
                                     (double)p->fps_tenths / 10.0);
    vt_mp_add_u64(entry, "max_freeze_ms", p->max_freeze_ms);
    vt_mp_add_u64(entry, "freezes", p->freeze_count);
    vt_mp_add_u64(entry, "audio_gaps", p->audio_gaps);
    vt_mp_add_u64(entry, "video_dropped", p->video_dropped);
    vt_mp_add_str(entry, "quality", vt_net_quality_label(p));
    (void)cmsgpack_add_item_to_array(members, entry);
  }
  reply_end(&r);
}

static void handle_contact_cmd(vt_control_env *env, char *reply,
                               size_t reply_cap) {
  if (!env->invites || !env->invites->profile.port || !env->network) {
    reply_error(reply, reply_cap, "network listener not active");
    return;
  }
  uint16_t join_port = 0;
  bool join_on = vt_net_host_join_requests_enabled(env->network, &join_port);
  vt_host_contact c = {
      .port = env->invites->profile.port,
      .join_port = join_port,
      .trust_size = env->invites->profile.trust_size,
  };
  snprintf(c.address, sizeof(c.address), "%s", env->invites->profile.address);
  snprintf(c.tls_name, sizeof(c.tls_name), "%s",
           env->invites->profile.tls_name);
  memcpy(c.trust, env->invites->profile.trust, c.trust_size);
  char token[VT_INVITE_TEXT_SIZE];
  if (!vt_contact_encode(&c, token)) {
    reply_error(reply, reply_cap, "could not encode host contact");
    return;
  }
  reply_mp r;
  if (reply_begin(&r, reply, reply_cap, true)) {
    vt_mp_add_bool(r.root, "join_requests", join_on);
    vt_mp_add_u64(r.root, "join_port", join_port);
    vt_mp_add_str(r.root, "contact", token);
    reply_end(&r);
  }
}

static void handle_join_requests_cmd(vt_control_env *env, size_t argc,
                                     char *argv[], char *reply,
                                     size_t reply_cap) {
  if (!env->network) {
    reply_error(reply, reply_cap, "network not active");
    return;
  }
  if (argc >= 2 && (!strcmp(argv[1], "on") || !strcmp(argv[1], "off"))) {
    bool enable = !strcmp(argv[1], "on");
    uint32_t jport = 0;
    if (enable && argc >= 3) {
      if (!parse_u32_arg(argv[2], &jport) || jport > 65535) {
        reply_error(reply, reply_cap, "invalid join request port");
        return;
      }
    }
    if (!vt_net_host_set_join_requests(env->network, enable, (uint16_t)jport)) {
      reply_error(reply, reply_cap,
                  "could not configure join request listener");
      return;
    }
    uint16_t bound = 0;
    bool active = vt_net_host_join_requests_enabled(env->network, &bound);
    reply_mp r;
    if (reply_begin(&r, reply, reply_cap, true)) {
      vt_mp_add_bool(r.root, "join_requests", active);
      vt_mp_add_u64(r.root, "join_port", bound);
      reply_end(&r);
    }
    return;
  }
  uint16_t bound = 0;
  bool active = vt_net_host_join_requests_enabled(env->network, &bound);
  vt_join_request_entry list[VT_JOIN_REQ_CAPACITY];
  size_t count =
      vt_net_host_list_join_requests(env->network, list, VT_JOIN_REQ_CAPACITY);
  uint64_t now = vt_ipc_now();
  reply_mp r;
  if (!reply_begin(&r, reply, reply_cap, true)) {
    return;
  }
  vt_mp_add_bool(r.root, "join_requests", active);
  vt_mp_add_u64(r.root, "join_port", bound);
  cmsgpack *requests = vt_mp_add_array(r.root, "requests");
  for (size_t i = 0; requests && i < count; i++) {
    uint64_t ttl_s = list[i].expires_ns > now
                         ? (list[i].expires_ns - now) / UINT64_C(1000000000)
                         : 0;
    cmsgpack *entry = cmsgpack_create_map();
    if (!entry) {
      break;
    }
    vt_mp_add_u64(entry, "id", list[i].id);
    vt_mp_add_bool(entry, "want_player", list[i].want_player);
    vt_mp_add_str(entry, "code", list[i].code);
    vt_mp_add_str(entry, "name", list[i].name);
    vt_mp_add_u64(entry, "generation", list[i].generation);
    vt_mp_add_u64(entry, "ttl_s", ttl_s);
    (void)cmsgpack_add_item_to_array(requests, entry);
  }
  reply_end(&r);
}

static void handle_pair_create_cmd(vt_control_env *env, size_t argc,
                                   char *argv[], char *reply,
                                   size_t reply_cap) {
  if (!env->operators || !env->operators->profile.port) {
    reply_error(reply, reply_cap, "operator pairing unavailable");
    return;
  }
  const char *name = argc >= 2 ? argv[1] : "operator";
  bool grant_owner = false;
  if (argc >= 3) {
    if (!strcmp(argv[2], "owner")) {
      grant_owner = true;
    } else if (strcmp(argv[2], "operator") != 0) {
      reply_error(reply, reply_cap,
                  "usage: pair-create [name] [operator|owner]");
      return;
    }
  }
  char token[VT_INVITE_TEXT_SIZE];
  uint32_t pair_id = 0;
  if (!vt_operators_create_pair_role(env->operators, name, grant_owner, 0,
                                     vt_ipc_now(), token, &pair_id)) {
    reply_error(reply, reply_cap, "could not create pairing token");
    return;
  }
  reply_mp r;
  if (reply_begin(&r, reply, reply_cap, true)) {
    vt_mp_add_u64(r.root, "id", pair_id);
    vt_mp_add_bool(r.root, "owner", grant_owner);
    vt_mp_add_str(r.root, "token", token);
    reply_end(&r);
  }
  vt_secure_zero(token, sizeof(token));
}

static void handle_operators_cmd(vt_control_env *env, char *reply,
                                 size_t reply_cap) {
  if (!env->operators) {
    reply_error(reply, reply_cap, "operators unavailable");
    return;
  }
  reply_mp r;
  if (!reply_begin(&r, reply, reply_cap, true)) {
    return;
  }
  cmsgpack *ops = vt_mp_add_array(r.root, "operators");
  for (size_t i = 0; ops && i < VT_OPERATOR_CAPACITY; i++) {
    const vt_operator_entry *e = &env->operators->entries[i];
    if (!e->active) {
      continue;
    }
    cmsgpack *entry = cmsgpack_create_map();
    if (!entry) {
      break;
    }
    vt_mp_add_u64(entry, "id", e->id);
    vt_mp_add_bool(entry, "online", e->peer_count != 0);
    vt_mp_add_bool(entry, "owner", e->owner);
    vt_mp_add_str(entry, "name", e->name);
    (void)cmsgpack_add_item_to_array(ops, entry);
  }
  reply_end(&r);
}

static void execute(vt_control_env *env, const char *command, char *reply,
                    size_t reply_cap, bool owner) {
  if (!env || !command || !reply || reply_cap < 32) {
    return;
  }
  char copy[CTL_LINE_MAX];
  if (strlen(command) >= sizeof(copy)) {
    reply_error(reply, reply_cap, "command too long");
    return;
  }
  snprintf(copy, sizeof(copy), "%s", command);
  char *argv[CTL_MAX_ARGS + 1];
  size_t argc = vt_split_quoted_args(copy, argv, CTL_MAX_ARGS + 1);
  if (argc > CTL_MAX_ARGS) {
    reply_error(reply, reply_cap, "too many command arguments");
    return;
  }
  if (!argc) {
    reply_error(reply, reply_cap, "empty command");
    return;
  }
  const char *cmd = argv[0];
  char err[256] = {0};
  if (!owner) {
    static const char *const allowed[] = {"status",
                                          "list",
                                          "select",
                                          "restart",
                                          "stop-app",
                                          "reconfigure",
                                          "app-message",
                                          "observer-attach",
                                          "observer-stop",
                                          "deploy-app",
                                          "deploy-observer",
                                          "invite",
                                          "invites",
                                          "revoke-invite-id",
                                          "members",
                                          "remove-member",
                                          "release-seat",
                                          "video-fps",
                                          "stats",
                                          "operators",
                                          "list-approved",
                                          "nickname",
                                          "release-member-seat",
                                          "contact",
                                          "join-requests",
                                          "join-approve",
                                          "join-decline"};
    bool permitted = false;
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++)
      if (!strcmp(cmd, allowed[i]))
        permitted = true;
    if (!permitted) {
      reply_error(reply, reply_cap, "owner authorization required");
      return;
    }
    if (!strcmp(cmd, "deploy-app") || !strcmp(cmd, "deploy-observer")) {
      if (argc != 2) {
        reply_error(reply, reply_cap,
                    "remote deployment requires one approved id");
        return;
      }
      handle_deploy_approved(env, false, !strcmp(cmd, "deploy-app"), argv[1],
                             reply, reply_cap);
      return;
    }
  }

  if (!strcmp(cmd, "status")) {
    handle_status(env, owner, reply, reply_cap);
  } else if (!strcmp(cmd, "list")) {
    handle_list(env, env->catalog, owner, true, reply, reply_cap);
  } else if (!strcmp(cmd, "list-approved")) {
    if (read_approvals(env, owner, reply, reply_cap))
      handle_list(env, env->approved, owner, false, reply, reply_cap);
  } else if (!strcmp(cmd, "select")) {
    handle_select(env, argc >= 2 ? argv[1] : NULL, argc >= 3 ? argv[2] : NULL,
                  reply, reply_cap);
  } else if (!strcmp(cmd, "restart")) {
    const char *active = vt_session_status(env->session).app_id;
    if (!active) {
      reply_error(reply, reply_cap, "no active app to restart");
    } else {
      char active_copy[VT_NET_APP_ID_MAX + 1];
      snprintf(active_copy, sizeof(active_copy), "%s", active);
      handle_select(env, active_copy, argc >= 2 ? argv[1] : NULL, reply,
                    reply_cap);
    }
  } else if (!strcmp(cmd, "stop-app")) {
    if (!vt_session_unload(env->session)) {
      reply_error(reply, reply_cap, "a checkpoint or switch is in progress");
    } else {
      if (env->display)
        vt_display_stop_observer(env->display, env->network);
      reply_ok_msg(reply, reply_cap, "unloaded");
    }
  } else if (!strcmp(cmd, "reconfigure")) {
    if (argc < 2) {
      reply_error(reply, reply_cap, "usage: reconfigure <key=value|directive>");
      return;
    }
    /* The tokenized command fits CTL_LINE_MAX, including its separators.
     * Reuse its storage so a long argument reaches the app intact. */
    char *cfg = argv[1];
    char *end = cfg + strlen(cfg);
    for (size_t i = 2; i < argc; i++) {
      *end++ = '\n';
      size_t len = strlen(argv[i]);
      memmove(end, argv[i], len + 1);
      end += len;
    }
    if (enqueue_async_op(env, CTL_ASYNC_RECONFIGURE, cfg, strlen(cfg), reply,
                         reply_cap)) {
      return;
    }
    if (!vt_session_reconfigure(env->session, cfg)) {
      reply_error(reply, reply_cap,
                  "active app rejected or does not support reconfigure");
    } else {
      reply_ok_msg(reply, reply_cap, "reconfigured");
    }
  } else if (!strcmp(cmd, "app-message")) {
    handle_app_message_cmd(env, argc, argv, reply, reply_cap);
  } else if (!strcmp(cmd, "observer-attach")) {
    if (argc != 2) {
      reply_error(reply, reply_cap, "usage: observer-attach <observer-id>");
      return;
    }
    vt_session_view view = vt_session_status(env->session);
    if (!view.app_id) {
      reply_error(reply, reply_cap, "no active app for observer");
      return;
    }
    const vt_observer_def *obs =
        env->catalog ? vt_catalog_store_find_observer(env->catalog, argv[1])
                     : NULL;
    if (!obs) {
      reply_error(reply, reply_cap, "unknown observer");
      return;
    }
    if (!vt_display_attach_observer(env->display, obs, view.generation,
                                    view.app_id, env->invites, env->network,
                                    err, sizeof(err))) {
      reply_error(reply, reply_cap, err);
    } else {
      reply_ok_msg(reply, reply_cap, "observer starting");
    }
  } else if (!strcmp(cmd, "observer-stop")) {
    if (!env->display) {
      reply_error(reply, reply_cap, "local display is disabled");
      return;
    }
    vt_display_stop_observer(env->display, env->network);
    reply_ok_msg(reply, reply_cap, "observer stopped");
  } else if (!strcmp(cmd, "catalog-stage")) {
    if (!env->catalog || argc != 2) {
      reply_error(reply, reply_cap, "usage: catalog-stage <file>");
    } else if (!vt_catalog_store_stage_file(env->catalog, argv[1], err,
                                            sizeof(err))) {
      reply_error(reply, reply_cap, err);
    } else {
      reply_ok_msg(reply, reply_cap, "staged");
    }
  } else if (!strcmp(cmd, "catalog-discard")) {
    if (!vt_catalog_store_has_staged(env->catalog)) {
      reply_error(reply, reply_cap, "no staged catalog");
    } else {
      vt_catalog_store_discard(env->catalog);
      reply_ok_msg(reply, reply_cap, "discarded");
    }
  } else if (!strcmp(cmd, "catalog-activate")) {
    if (!env->catalog) {
      reply_error(reply, reply_cap, "catalog store unavailable");
    } else if (!vt_catalog_store_activate(env->catalog, env->session, err,
                                          sizeof(err))) {
      reply_error(reply, reply_cap, err);
    } else {
      reply_catalog_revision(reply, reply_cap, env->catalog);
    }
  } else if (!strcmp(cmd, "catalog-reload")) {
    if (!env->catalog) {
      reply_error(reply, reply_cap, "catalog store unavailable");
      return;
    }
    const char *path =
        argc >= 2 ? argv[1] : (env->profile ? env->profile->catalog_path : "");
    if (!path || !*path) {
      reply_error(reply, reply_cap, "usage: catalog-reload <file>");
    } else if (!vt_catalog_store_reload_file(env->catalog, path, env->session,
                                             err, sizeof(err))) {
      reply_error(reply, reply_cap, err);
    } else {
      reply_catalog_revision(reply, reply_cap, env->catalog);
    }
  } else if (!strcmp(cmd, "catalog-rollback")) {
    if (!env->catalog || !vt_catalog_store_rollback(env->catalog, env->session,
                                                    err, sizeof(err))) {
      reply_error(reply, reply_cap,
                  err[0] ? err : "could not roll back catalog");
    } else {
      reply_catalog_revision(reply, reply_cap, env->catalog);
    }
  } else if (!strcmp(cmd, "deploy-observer")) {
    handle_deploy_observer_cmd(env, argc, argv, reply, reply_cap);
  } else if (!strcmp(cmd, "deploy-app")) {
    handle_deploy_app_cmd(env, argc, argv, reply, reply_cap);
  } else if (!strcmp(cmd, "approve-observer")) {
    handle_approve_observer_cmd(env, argc, argv, reply, reply_cap);
  } else if (!strcmp(cmd, "approve-app")) {
    handle_approve_app_cmd(env, argc, argv, reply, reply_cap);
  } else if (!strcmp(cmd, "remove-app") || !strcmp(cmd, "remove-observer")) {
    bool obs = !strcmp(cmd, "remove-observer");
    if (env->catalog && vt_catalog_store_has_staged(env->catalog)) {
      reply_error(reply, reply_cap,
                  "activate or discard the staged catalog first");
      return;
    }
    if (!env->catalog || argc != 2) {
      reply_error(reply, reply_cap,
                  obs ? "usage: remove-observer <id>"
                      : "usage: remove-app <id>");
      return;
    }
    bool staged = obs ? vt_catalog_store_stage_remove_observer(
                            env->catalog, argv[1], err, sizeof(err))
                      : vt_catalog_store_stage_remove_app(env->catalog, argv[1],
                                                          err, sizeof(err));
    if (!staged || !vt_catalog_store_activate(env->catalog, env->session, err,
                                              sizeof(err))) {
      vt_catalog_store_discard(env->catalog);
      reply_error(reply, reply_cap, err);
    } else {
      reply_catalog_revision(reply, reply_cap, env->catalog);
    }
  } else if (!strcmp(cmd, "default-app")) {
    handle_default_app_cmd(env, argc, argv, reply, reply_cap);
  } else if (!strcmp(cmd, "save-state") || !strcmp(cmd, "load-state")) {
    bool load = !strcmp(cmd, "load-state");
    if (argc < 2 || !env->start_checkpoint) {
      reply_error(reply, reply_cap, "usage: save-state|load-state <path>");
    } else if (!env->start_checkpoint(env->context, argv[1], load)) {
      reply_error(reply, reply_cap, "checkpoint failed or unavailable");
    } else {
      reply_ok_msg(reply, reply_cap, load ? "loading state" : "saving state");
    }
  } else if (!strcmp(cmd, "invite")) {
    handle_invite_cmd(env, argc, argv, reply, reply_cap);
  } else if (!strcmp(cmd, "invites")) {
    handle_invites_cmd(env, reply, reply_cap);
  } else if (!strcmp(cmd, "revoke-invite-id") && argc == 2) {
    uint32_t id = 0;
    if (!env->invites || !parse_u32_arg(argv[1], &id) || !id ||
        !vt_invites_revoke_id(env->invites, id, vt_ipc_now())) {
      reply_error(reply, reply_cap, "invite not active");
    } else {
      reply_ok_msg(reply, reply_cap, "invite revoked");
    }
  } else if (!strcmp(cmd, "members")) {
    handle_members_cmd(env, reply, reply_cap);
  } else if (!strcmp(cmd, "nickname") && argc == 3) {
    uint32_t id = 0;
    if (!env->network || !parse_u32_arg(argv[1], &id) ||
        !vt_net_host_set_nickname(env->network, id, argv[2])) {
      reply_error(reply, reply_cap, "could not update nickname");
    } else {
      reply_ok_msg(reply, reply_cap, "nickname updated");
    }
  } else if (!strcmp(cmd, "release-member-seat") && argc == 2) {
    uint32_t id = 0;
    if (!env->network || !parse_u32_arg(argv[1], &id) ||
        !vt_net_host_release_member_seat(env->network, id)) {
      reply_error(reply, reply_cap, "member has no seat");
    } else {
      reply_ok_msg(reply, reply_cap, "seat released");
    }
  } else if (!strcmp(cmd, "remove-member") && argc == 2) {
    uint32_t id = 0;
    if (!env->network || !parse_u32_arg(argv[1], &id) || !id ||
        !vt_net_host_remove_member(env->network, id)) {
      reply_error(reply, reply_cap, "member not found");
    } else {
      reply_ok_msg(reply, reply_cap, "member removed");
    }
  } else if (!strcmp(cmd, "release-seat") && argc == 2) {
    uint32_t seat = 0;
    if (!env->network || !parse_u32_arg(argv[1], &seat) || !seat ||
        seat > VT_MAX_ENDPOINTS ||
        !vt_net_host_release_seat(env->network, seat)) {
      reply_error(reply, reply_cap, "seat not occupied");
    } else {
      reply_ok_msg(reply, reply_cap, "seat released");
    }
  } else if (!strcmp(cmd, "video-fps") && argc == 2) {
    uint32_t fps = 0;
    if (!env->network || !parse_u32_arg(argv[1], &fps) || fps > 120) {
      reply_error(reply, reply_cap, "video-fps must be 0..120");
    } else {
      vt_net_host_set_video_fps(env->network, (unsigned)fps);
      reply_ok_msg(reply, reply_cap, "video-fps updated");
    }
  } else if (!strcmp(cmd, "contact")) {
    handle_contact_cmd(env, reply, reply_cap);
  } else if (!strcmp(cmd, "join-requests")) {
    handle_join_requests_cmd(env, argc, argv, reply, reply_cap);
  } else if (!strcmp(cmd, "join-approve") && (argc == 2 || argc == 3)) {
    uint32_t req_id = 0;
    bool grant_player = false;
    if (argc == 3) {
      if (!strcmp(argv[2], "player")) {
        grant_player = true;
      } else if (strcmp(argv[2], "watch") != 0) {
        reply_error(reply, reply_cap, "role must be watch or player");
        return;
      }
    }
    if (!env->network || !parse_u32_arg(argv[1], &req_id) || !req_id) {
      reply_error(reply, reply_cap, "usage: join-approve <id> [watch|player]");
      return;
    }
    if (!vt_net_host_approve_join_request(env->network, req_id, grant_player,
                                          err, sizeof(err))) {
      reply_error(reply, reply_cap, err[0] ? err : "could not approve request");
    } else {
      reply_mp r;
      if (reply_begin(&r, reply, reply_cap, true)) {
        vt_mp_add_u64(r.root, "id", req_id);
        vt_mp_add_bool(r.root, "player", grant_player);
        reply_end(&r);
      }
    }
  } else if (!strcmp(cmd, "join-decline") && argc == 2) {
    uint32_t req_id = 0;
    if (!env->network || !parse_u32_arg(argv[1], &req_id) || !req_id) {
      reply_error(reply, reply_cap, "usage: join-decline <id>");
      return;
    }
    if (!vt_net_host_decline_join_request(env->network, req_id, err,
                                          sizeof(err))) {
      reply_error(reply, reply_cap, err[0] ? err : "could not decline request");
    } else {
      reply_ok_msg(reply, reply_cap, "request declined");
    }
  } else if (!strcmp(cmd, "stats")) {
    if (argc > 2) {
      reply_error(reply, reply_cap, "usage: stats [track]");
      return;
    }
    handle_stats(env->network, argc == 2 ? argv[1] : NULL, reply, reply_cap);
  } else if (!strcmp(cmd, "pair-create")) {
    handle_pair_create_cmd(env, argc, argv, reply, reply_cap);
  } else if (!strcmp(cmd, "operators")) {
    handle_operators_cmd(env, reply, reply_cap);
  } else if (!strcmp(cmd, "operator-revoke") && argc == 2) {
    uint32_t id = 0;
    if (!env->network || !parse_u32_arg(argv[1], &id) || !id ||
        !vt_net_host_revoke_operator(env->network, id)) {
      reply_error(reply, reply_cap, "operator not found");
    } else if (env->operators && env->operators->sync_pending) {
      reply_error(reply, reply_cap, "operator revoked; directory sync failed");
    } else {
      reply_ok_msg(reply, reply_cap, "operator revoked");
    }
  } else if (!strcmp(cmd, "artifact-gc")) {
    if (argc != 1) {
      reply_error(reply, reply_cap, "usage: artifact-gc");
    } else {
      handle_artifact_gc(env, reply, reply_cap);
    }
  } else if (!strcmp(cmd, "shutdown")) {
    if (env->on_shutdown) {
      env->on_shutdown(env->context);
    }
    reply_ok_msg(reply, reply_cap, "shutting down");
  } else {
    reply_error(reply, reply_cap, "unknown command");
  }
}

static size_t execute_mp(vt_control_env *env, bool owner, const char *command,
                         uint8_t *reply, size_t reply_cap) {
  if (env && env->async) {
    env->async->deferred = false;
  }
  reply_binary_mode = true;
  reply_binary_len = 0;
  if (command)
    execute(env, command, (char *)reply, reply_cap, owner);
  else
    reply_ok_msg((char *)reply, reply_cap, "msgpack-v1");
  size_t len = reply_binary_len;
  reply_binary_mode = false;
  reply_binary_len = 0;
  if (env && env->async && env->async->deferred) {
    return VT_NET_ADMIN_DEFERRED;
  }
  return len;
}

size_t vt_control_execute_remote(vt_control_env *env, bool owner,
                                 const char *command, uint8_t *reply,
                                 size_t reply_cap) {
  if ((uint8_t)command[0] == VT_ADMIN_MSGPACK_PREFIX)
    return execute_mp(env, owner, command[1] ? command + 1 : NULL, reply,
                      reply_cap);
  if (env && env->async) {
    env->async->deferred = false;
  }
  reply_binary_mode = false;
  execute(env, command, (char *)reply, reply_cap, owner);
  if (env && env->async && env->async->deferred) {
    return VT_NET_ADMIN_DEFERRED;
  }
  return strnlen((const char *)reply, reply_cap);
}

size_t vt_control_execute_owner_mp(vt_control_env *env, const char *command,
                                   uint8_t *reply, size_t reply_cap) {
  return execute_mp(env, true, command, reply, reply_cap);
}

void vt_control_execute_owner(vt_control_env *env, const char *command,
                              char *reply, size_t reply_cap) {
  if (env && env->async) {
    env->async->deferred = false;
  }
  reply_binary_mode = false;
  execute(env, command, reply, reply_cap, true);
}

typedef struct {
  int fd;
  uint64_t id;
  bool awaiting_async;
  char in_buf[CTL_LINE_MAX];
  size_t in_len;
  char out_buf[CTL_REPLY_MAX + 4];
  size_t out_len;
  size_t out_sent;
} ctl_client;

struct vt_control_server {
  int listen_fd;
  uint64_t next_client_id;
  char path[512];
  ctl_client clients[CTL_MAX_CLIENTS];
};

static bool dir_is_owner_only(const char *dir) {
  struct stat st;
  return stat(dir, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() &&
         (st.st_mode & 0077) == 0;
}

static bool socket_path_replaceable(const char *socket_path) {
  struct stat st;
  if (lstat(socket_path, &st) != 0) {
    return errno == ENOENT;
  }
  if (!S_ISSOCK(st.st_mode)) {
    return false;
  }
  int probe = socket(AF_UNIX, SOCK_STREAM, 0);
  if (probe < 0) {
    return false;
  }
  (void)fcntl(probe, F_SETFL, O_NONBLOCK);
  (void)fcntl(probe, F_SETFD, FD_CLOEXEC);
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
  bool active = connect(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0 ||
                errno == EAGAIN || errno == EINPROGRESS;
  close(probe);
  return !active;
}

vt_control_server *vt_control_server_open(const char *socket_path) {
  if (!socket_path || !*socket_path || strlen(socket_path) >= 104 ||
      !socket_path_replaceable(socket_path)) {
    return NULL;
  }
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    return NULL;
  }
  (void)fcntl(fd, F_SETFL, O_NONBLOCK);
  (void)fcntl(fd, F_SETFD, FD_CLOEXEC);

  const char *slash = strrchr(socket_path, '/');
  char parent[104];
  char stage_dir[104];
  int dn;
  if (!slash) {
    vt_str_copy(parent, sizeof(parent), ".");
    dn = snprintf(stage_dir, sizeof(stage_dir), ".vXXXXXX");
  } else if (slash == socket_path) {
    vt_str_copy(parent, sizeof(parent), "/");
    dn = snprintf(stage_dir, sizeof(stage_dir), "/.vXXXXXX");
  } else {
    size_t plen = (size_t)(slash - socket_path);
    if (plen >= sizeof(parent)) {
      close(fd);
      return NULL;
    }
    memcpy(parent, socket_path, plen);
    parent[plen] = '\0';
    dn = snprintf(stage_dir, sizeof(stage_dir), "%s/.vXXXXXX", parent);
  }

  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  /* bind inside a 0700 staging dir so we never mutate process-wide umask */
  if (dn > 0 && (size_t)dn < sizeof(stage_dir) &&
      (size_t)dn + 2 < sizeof(addr.sun_path)) {
    if (!mkdtemp(stage_dir)) {
      close(fd);
      return NULL;
    }
    int sn = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/s", stage_dir);
    bool ok = sn > 0 && (size_t)sn < sizeof(addr.sun_path) &&
              bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
              chmod(addr.sun_path, 0600) == 0 && listen(fd, 8) == 0 &&
              rename(addr.sun_path, socket_path) == 0;
    if (!ok) {
      unlink(addr.sun_path);
      rmdir(stage_dir);
      close(fd);
      return NULL;
    }
    rmdir(stage_dir);
  } else if (dir_is_owner_only(parent)) {
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
    unlink(socket_path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        chmod(socket_path, 0600) != 0 || listen(fd, 8) != 0) {
      close(fd);
      unlink(socket_path);
      return NULL;
    }
  } else {
    close(fd);
    return NULL;
  }
  vt_control_server *srv = calloc(1, sizeof(*srv));
  if (!srv) {
    close(fd);
    unlink(socket_path);
    return NULL;
  }
  srv->listen_fd = fd;
  snprintf(srv->path, sizeof(srv->path), "%s", socket_path);
  for (size_t i = 0; i < CTL_MAX_CLIENTS; i++) {
    srv->clients[i].fd = -1;
  }
  return srv;
}

void vt_control_server_close(vt_control_server *srv) {
  if (!srv) {
    return;
  }
  for (size_t i = 0; i < CTL_MAX_CLIENTS; i++) {
    if (srv->clients[i].fd >= 0) {
      close(srv->clients[i].fd);
    }
  }
  if (srv->listen_fd >= 0) {
    close(srv->listen_fd);
  }
  if (srv->path[0]) {
    unlink(srv->path);
  }
  free(srv);
}

size_t vt_control_server_fill_poll(const vt_control_server *srv,
                                   struct pollfd *fds, size_t cap) {
  if (!srv || srv->listen_fd < 0 || !cap) {
    return 0;
  }
  size_t n = 0;
  fds[n++] = (struct pollfd){.fd = srv->listen_fd, .events = POLLIN};
  for (size_t i = 0; i < CTL_MAX_CLIENTS && n < cap; i++) {
    if (srv->clients[i].fd >= 0) {
      short ev =
          srv->clients[i].awaiting_async
              ? 0
              : (srv->clients[i].out_sent < srv->clients[i].out_len ? POLLOUT
                                                                    : POLLIN);
      fds[n++] = (struct pollfd){.fd = srv->clients[i].fd, .events = ev};
    }
  }
  return n;
}

static void close_client(ctl_client *c) {
  if (c->fd >= 0) {
    close(c->fd);
  }
  *c = (ctl_client){.fd = -1};
}

static bool dispatch_pending_line(ctl_client *c, vt_control_env *env) {
  if (c->awaiting_async || c->out_sent < c->out_len || !c->in_len) {
    return true;
  }
  char *nl = memchr(c->in_buf, '\n', c->in_len);
  if (!nl) {
    return c->in_len < sizeof(c->in_buf) - 1;
  }
  size_t line_len = (size_t)(nl - c->in_buf);
  if (memchr(c->in_buf, '\0', line_len)) {
    return false;
  }
  *nl = '\0';
  bool deferred = false;
  if (env && env->async) {
    env->async->current_local_client_id = c->id;
    env->async->deferred = false;
  }
  if (line_len > 0 && (uint8_t)c->in_buf[0] == VT_ADMIN_MSGPACK_PREFIX) {
    size_t mp_len = vt_control_execute_owner_mp(
        env, c->in_buf + 1, (uint8_t *)c->out_buf + 4, CTL_REPLY_MAX);
    if (mp_len == VT_NET_ADMIN_DEFERRED) {
      deferred = true;
    } else if (!mp_len) {
      if (env && env->async) {
        env->async->current_local_client_id = 0;
      }
      return false;
    } else {
      vt_put32((uint8_t *)c->out_buf, (uint32_t)mp_len);
      c->out_len = 4 + mp_len;
    }
  } else {
    char reply[CTL_REPLY_MAX];
    vt_control_execute_owner(env, c->in_buf, reply, sizeof(reply));
    if (env && env->async && env->async->deferred) {
      deferred = true;
    } else {
      int out_n = snprintf(c->out_buf, sizeof(c->out_buf), "%s\n", reply);
      if (out_n <= 0 || (size_t)out_n >= sizeof(c->out_buf)) {
        out_n = snprintf(c->out_buf, sizeof(c->out_buf),
                         "{\"ok\":false,\"error\":\"reply too large\"}\n");
      }
      c->out_len = (size_t)out_n;
    }
  }
  if (env && env->async) {
    env->async->current_local_client_id = 0;
    env->async->deferred = false;
  }
  if (deferred) {
    c->awaiting_async = true;
  } else {
    c->out_sent = 0;
  }
  size_t rest = c->in_len - (line_len + 1);
  if (rest) {
    memmove(c->in_buf, nl + 1, rest);
  }
  c->in_len = rest;
  c->in_buf[c->in_len] = '\0';
  return true;
}

static bool flush_client_output(ctl_client *c, vt_control_env *env) {
  while (c->out_sent < c->out_len) {
    ssize_t n = vt_send_nosigpipe(c->fd, c->out_buf + c->out_sent,
                                  c->out_len - c->out_sent);
    if (n > 0) {
      c->out_sent += (size_t)n;
      if (c->out_sent == c->out_len) {
        c->out_len = c->out_sent = 0;
        if (!dispatch_pending_line(c, env)) {
          return false;
        }
      }
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      break;
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

vt_control_async *vt_control_async_create(void) {
  return calloc(1, sizeof(vt_control_async));
}

void vt_control_async_destroy(vt_control_async *q) {
  if (!q) {
    return;
  }
  for (size_t i = 0; i < CTL_ASYNC_MAX; i++) {
    free(q->ops[i].payload);
  }
  free(q);
}

bool vt_control_async_has_waiting(const vt_control_async *q) {
  if (!q) {
    return false;
  }
  for (size_t i = 0; i < CTL_ASYNC_MAX; i++) {
    if (q->ops[i].active && !q->ops[i].started) {
      return true;
    }
  }
  return false;
}

static void deliver_async_reply(vt_control_server *srv, vt_control_env *env,
                                const ctl_async_op *op, const uint8_t *bytes,
                                size_t len) {
  if (op->is_remote) {
    if (env && env->network) {
      vt_net_host_send_admin_reply(env->network, op->remote_peer,
                                   op->remote_req_id, bytes, len);
    }
    return;
  }
  if (!srv || !op->local_client_id) {
    return;
  }
  for (size_t i = 0; i < CTL_MAX_CLIENTS; i++) {
    ctl_client *c = &srv->clients[i];
    if (c->fd < 0 || c->id != op->local_client_id) {
      continue;
    }
    c->awaiting_async = false;
    if (op->binary_mode) {
      if (!len || len > CTL_REPLY_MAX) {
        close_client(c);
        return;
      }
      vt_put32((uint8_t *)c->out_buf, (uint32_t)len);
      memcpy(c->out_buf + 4, bytes, len);
      c->out_len = 4 + len;
    } else {
      int out_n =
          snprintf(c->out_buf, sizeof(c->out_buf), "%.*s\n", (int)len, bytes);
      if (out_n <= 0 || (size_t)out_n >= sizeof(c->out_buf)) {
        out_n = snprintf(c->out_buf, sizeof(c->out_buf),
                         "{\"ok\":false,\"error\":\"reply too large\"}\n");
      }
      c->out_len = (size_t)out_n;
    }
    c->out_sent = 0;
    if (!flush_client_output(c, env)) {
      close_client(c);
    }
    return;
  }
}

static void finish_async_error(vt_control_server *srv, vt_control_env *env,
                               ctl_async_op *op, const char *msg) {
  uint8_t buf[CTL_REPLY_MAX];
  reply_binary_mode = op->binary_mode;
  reply_binary_len = 0;
  reply_error((char *)buf, sizeof(buf), msg);
  size_t len = op->binary_mode ? reply_binary_len
                               : strnlen((const char *)buf, sizeof(buf));
  reply_binary_mode = false;
  reply_binary_len = 0;
  deliver_async_reply(srv, env, op, buf, len);
  free(op->payload);
  *op = (ctl_async_op){0};
}

void vt_control_async_poll(vt_control_async *q, vt_control_server *srv,
                           vt_control_env *env) {
  if (!q || !env || !env->session) {
    return;
  }
  vt_session_view view = vt_session_status(env->session);
  bool any_started = false;
  for (size_t i = 0; i < CTL_ASYNC_MAX; i++) {
    ctl_async_op *op = &q->ops[i];
    if (!op->active || !op->started) {
      continue;
    }
    if (view.generation != op->generation) {
      finish_async_error(srv, env, op,
                         "app changed; operation outcome unknown");
      continue;
    }
    if (op->kind == CTL_ASYNC_MESSAGE) {
      uint8_t resp[VT_APP_MSG_MAX];
      size_t resp_len = sizeof(resp);
      bool ok = false;
      if (vt_session_message_take(env->session, resp, &resp_len, &ok)) {
        uint8_t buf[CTL_REPLY_MAX];
        reply_binary_mode = op->binary_mode;
        reply_binary_len = 0;
        format_app_message_reply(ok, resp, resp_len, (char *)buf, sizeof(buf));
        size_t len = op->binary_mode ? reply_binary_len
                                     : strnlen((const char *)buf, sizeof(buf));
        reply_binary_mode = false;
        reply_binary_len = 0;
        deliver_async_reply(srv, env, op, buf, len);
        free(op->payload);
        *op = (ctl_async_op){0};
      } else {
        any_started = true;
      }
    } else {
      bool ok = false;
      if (vt_session_reconfigure_take(env->session, &ok)) {
        uint8_t buf[CTL_REPLY_MAX];
        reply_binary_mode = op->binary_mode;
        reply_binary_len = 0;
        if (ok) {
          reply_ok_msg((char *)buf, sizeof(buf), "reconfigured");
        } else {
          reply_error((char *)buf, sizeof(buf),
                      "active app rejected or does not support reconfigure");
        }
        size_t len = op->binary_mode ? reply_binary_len
                                     : strnlen((const char *)buf, sizeof(buf));
        reply_binary_mode = false;
        reply_binary_len = 0;
        deliver_async_reply(srv, env, op, buf, len);
        free(op->payload);
        *op = (ctl_async_op){0};
      } else {
        any_started = true;
      }
    }
  }
  while (!any_started) {
    ctl_async_op *next = NULL;
    for (size_t i = 0; i < CTL_ASYNC_MAX; i++) {
      if (q->ops[i].active && !q->ops[i].started &&
          (!next || q->ops[i].order < next->order)) {
        next = &q->ops[i];
      }
    }
    if (!next) {
      break;
    }
    if (view.generation != next->generation) {
      finish_async_error(srv, env, next,
                         "app changed; request cancelled before dispatch");
      continue;
    }
    if (next->kind == CTL_ASYNC_MESSAGE) {
      if (!vt_session_message_available(env->session)) {
        finish_async_error(
            srv, env, next,
            "active app rejected or does not support app-message");
        continue;
      }
      next->started = vt_session_message_start(
          env->session, (const uint8_t *)next->payload, next->payload_len);
    } else {
      if (!vt_session_reconfigure_available(env->session)) {
        finish_async_error(
            srv, env, next,
            "active app rejected or does not support reconfigure");
        continue;
      }
      next->started = vt_session_reconfigure_start(env->session, next->payload);
    }
    if (!next->started) {
      break;
    }
    any_started = true;
  }
}

void vt_control_server_service(vt_control_server *srv, vt_control_env *env,
                               const struct pollfd *fds, size_t nfds) {
  if (!srv || srv->listen_fd < 0) {
    return;
  }
  for (size_t f = 0; f < nfds; f++) {
    if (fds[f].fd == srv->listen_fd && (fds[f].revents & POLLIN)) {
      for (;;) {
        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) {
          break;
        }
        (void)fcntl(cfd, F_SETFL, O_NONBLOCK);
        (void)fcntl(cfd, F_SETFD, FD_CLOEXEC);
        bool placed = false;
        for (size_t i = 0; i < CTL_MAX_CLIENTS; i++) {
          if (srv->clients[i].fd < 0) {
            srv->clients[i] =
                (ctl_client){.fd = cfd, .id = ++srv->next_client_id};
            placed = true;
            break;
          }
        }
        if (!placed) {
          close(cfd);
        }
      }
      continue;
    }
    for (size_t i = 0; i < CTL_MAX_CLIENTS; i++) {
      ctl_client *c = &srv->clients[i];
      if (c->fd != fds[f].fd) {
        continue;
      }
      if (fds[f].revents & (POLLERR | POLLNVAL)) {
        close_client(c);
        break;
      }
      if ((fds[f].revents & POLLHUP) && !(fds[f].revents & POLLIN) &&
          c->out_sent == c->out_len) {
        close_client(c);
        break;
      }
      if ((fds[f].revents & POLLIN) && !c->awaiting_async &&
          c->out_sent == c->out_len) {
        ssize_t n = read(c->fd, c->in_buf + c->in_len,
                         sizeof(c->in_buf) - 1 - c->in_len);
        if (n > 0) {
          c->in_len += (size_t)n;
          c->in_buf[c->in_len] = '\0';
          if (!dispatch_pending_line(c, env)) {
            close_client(c);
            break;
          }
        } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
          close_client(c);
          break;
        }
      }
      if (!flush_client_output(c, env)) {
        close_client(c);
        break;
      }
      break;
    }
  }
}
