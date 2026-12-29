#define _POSIX_C_SOURCE 200809L

#include "host/control.h"
#include "host/vtap_store.h"
#include "ipc/wire.h"
#include "platform/json.h"
#include "platform/platform.h"

#if defined(__linux__) && defined(__GLIBC__)
#include <gnu/libc-version.h>
#endif

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

enum {
  CTL_MAX_CLIENTS = 8,
  CTL_LINE_MAX = 8192,
  CTL_REPLY_MAX = 16384,
};

typedef struct {
  char *buf;
  size_t len;
  size_t cap;
  bool overflow;
} json_buf;

static void jb_append_n(json_buf *jb, const char *s, size_t n) {
  if (!s || !n) {
    return;
  }
  if (jb->len >= jb->cap - 1 || n > jb->cap - 1 - jb->len) {
    jb->overflow = true;
    return;
  }
  memcpy(jb->buf + jb->len, s, n);
  jb->len += n;
  jb->buf[jb->len] = '\0';
}

static void jb_append(json_buf *jb, const char *s) {
  if (s) {
    jb_append_n(jb, s, strlen(s));
  }
}

static void jb_printf(json_buf *jb, const char *fmt, ...) {
  if (jb->len >= jb->cap - 1) {
    jb->overflow = true;
    return;
  }
  va_list args;
  va_start(args, fmt);
  int n = vsnprintf(jb->buf + jb->len, jb->cap - jb->len, fmt, args);
  va_end(args);
  if (n < 0 || (size_t)n >= jb->cap - jb->len) {
    jb->overflow = true;
    jb->buf[jb->len] = '\0';
    return;
  }
  jb->len += (size_t)n;
}

static void jb_string(json_buf *jb, const char *s) {
  jb_append_n(jb, "\"", 1);
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p;) {
    char esc[7];
    size_t consumed = 0;
    size_t n = vt_json_escape_next(p, &consumed, esc);
    jb_append_n(jb, esc, n);
    p += consumed;
  }
  jb_append_n(jb, "\"", 1);
}

static void reply_error(char *reply, size_t cap, const char *msg) {
  json_buf jb = {reply, 0, cap, false};
  jb_append(&jb, "{\"ok\":false,\"error\":");
  jb_string(&jb, msg ? msg : "error");
  jb_append(&jb, "}");
  if (jb.overflow) {
    snprintf(reply, cap, "{\"ok\":false,\"error\":\"error\"}");
  }
}

static void jb_finish(json_buf *jb) {
  if (jb->overflow) {
    reply_error(jb->buf, jb->cap, "reply too large");
  }
}

static void reply_ok_msg(char *reply, size_t cap, const char *msg) {
  json_buf jb = {reply, 0, cap, false};
  jb_append(&jb, "{\"ok\":true,\"message\":");
  jb_string(&jb, msg ? msg : "ok");
  jb_append(&jb, "}");
  jb_finish(&jb);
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

/* tokenize respecting single/double quotes */
static size_t split_tokens(char *line, char *argv[], size_t max_args) {
  size_t argc = 0;
  char *p = line;
  while (*p && argc < max_args) {
    while (*p && isspace((unsigned char)*p)) {
      p++;
    }
    if (!*p) {
      break;
    }
    if (*p == '"' || *p == '\'') {
      char q = *p++;
      argv[argc++] = p;
      while (*p && *p != q) {
        p++;
      }
      if (*p == q) {
        *p++ = '\0';
      }
    } else {
      argv[argc++] = p;
      while (*p && !isspace((unsigned char)*p)) {
        p++;
      }
      if (*p) {
        *p++ = '\0';
      }
    }
  }
  return argc;
}

static void append_stream_stats(json_buf *jb, vt_stream_send_view view,
                                const char *track) {
  const vt_stream_catalog *catalog = view.catalog;
  jb_printf(jb, ",\"generation\":%" PRIu64 ",\"streams\":[",
            catalog ? catalog->generation : 0);
  bool first = true, truncated = false;
  for (size_t i = 0; catalog && i < catalog->count; i++) {
    const vt_stream_offer *offer = &catalog->tracks[i];
    if (track && strcmp(track, offer->name)) {
      continue;
    }
    const vt_track_send_stats *s = &view.tracks[i];
    const char *type = offer->type == QLINQ_CONTENT_VIDEO   ? "video"
                       : offer->type == QLINQ_CONTENT_AUDIO ? "audio"
                                                            : "data";
    /* commit only whole rows; large catalogs can be queried by track */
    json_buf row = *jb;
    jb_append(&row, first ? "{\"track\":" : ",{\"track\":");
    jb_string(&row, offer->name);
    jb_printf(&row,
              ",\"type\":\"%s\",\"binding\":%" PRIu64 ",\"sent\":%" PRIu64
              ",\"partial\":%" PRIu64 ",\"blocked\":%" PRIu64
              ",\"failed\":%" PRIu64 ",\"no_subscribers\":%" PRIu64
              ",\"expired\":%" PRIu64 ",\"replaced\":%" PRIu64 "}",
              type, offer->binding, s->sent, s->partial, s->blocked, s->failed,
              s->no_subscribers, s->expired, s->replaced);
    if (row.overflow ||
        row.cap - row.len < sizeof("],\"streams_truncated\":false}")) {
      truncated = true;
      break;
    }
    *jb = row;
    first = false;
  }
  jb_printf(jb, "],\"streams_truncated\":%s}", truncated ? "true" : "false");
}

static void handle_stats(vt_net_host *network, const char *track, char *reply,
                         size_t cap) {
  if (!network) {
    reply_error(reply, cap, "network not active");
    return;
  }
  json_buf jb = {.buf = reply, .cap = cap};
  vt_net_host_info info;
  vt_net_host_get_info(network, &info);
  const vt_net_delivery_stats *stats = &info.delivery;
  jb_printf(&jb, "{\"ok\":true,\"multicast\":%s,\"group\":",
            stats->multicast_enabled ? "true" : "false");
  jb_string(&jb, stats->group_address);
  jb_printf(&jb, ",\"port\":%u,\"interface\":", (unsigned)stats->group_port);
  jb_string(&jb, stats->interface_address);
  jb_printf(
      &jb,
      ",\"group_packets_sent\":%" PRIu64
      ",\"group_native_packets_sent\":%" PRIu64 ",\"group_fallbacks\":%" PRIu64
      ",\"group_rekeys\":%" PRIu64
      ",\"active_group_flows\":%zu,\"active_group_members\":%zu"
      ",\"active_connections\":%zu,\"udp_packets_sent\":%" PRIu64
      ",\"udp_bytes_sent\":%" PRIu64 ",\"proactive_source_bytes_sent\":%" PRIu64
      ",\"proactive_parity_bytes_sent\":%" PRIu64
      ",\"reactive_repair_bytes_sent\":%" PRIu64
      ",\"publish_blocked_path_budget\":%" PRIu64
      ",\"publish_blocked_quic_datagram_queue\":%" PRIu64
      ",\"publish_blocked_cwnd\":%" PRIu64
      ",\"publish_blocked_sent_cache\":%" PRIu64
      ",\"publish_expired_before_wire\":%" PRIu64
      ",\"obsolete_repairs_dropped\":%" PRIu64
      ",\"adapt_enabled\":%s,\"adapt_level\":%u"
      ",\"adapt_step_downs\":%" PRIu64 ",\"adapt_recoveries\":%" PRIu64
      ",\"video_fps_cap\":%u",
      stats->group_packets_sent, stats->group_native_packets_sent,
      stats->group_fallbacks, stats->group_rekeys, stats->active_group_flows,
      stats->active_group_members, stats->active_connections,
      stats->udp_packets_sent, stats->udp_bytes_sent,
      stats->proactive_source_bytes_sent, stats->proactive_parity_bytes_sent,
      stats->reactive_repair_bytes_sent, stats->publish_blocked_path_budget,
      stats->publish_blocked_quic_datagram_queue, stats->publish_blocked_cwnd,
      stats->publish_blocked_sent_cache, stats->publish_expired_before_wire,
      stats->obsolete_repairs_dropped, info.adapt_enabled ? "true" : "false",
      info.adapt_level, info.adapt_step_downs, info.adapt_recoveries,
      info.video_fps_cap);
  append_stream_stats(
      &jb, vt_outputs_net_send_view(vt_net_host_outputs(network)), track);
  jb_finish(&jb);
}

static void append_host_target(json_buf *jb) {
#if defined(__linux__)
  const char *os = "linux";
#elif defined(__APPLE__)
  const char *os = "macos";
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
  const char *abi_version = "";
#else
  const char *abi = "";
  const char *abi_version = "";
#endif
  jb_append(jb, ",\"target\":{\"os\":");
  jb_string(jb, os);
  jb_append(jb, ",\"arch\":");
  jb_string(jb, arch);
  jb_append(jb, ",\"abi\":");
  jb_string(jb, abi);
  jb_append(jb, ",\"abi_version\":");
  jb_string(jb, abi_version ? abi_version : "");
  bool ape = (strcmp(os, "linux") == 0 || strcmp(os, "macos") == 0) &&
             (strcmp(arch, "x86_64") == 0 || strcmp(arch, "aarch64") == 0);
  jb_printf(jb,
            ",\"ape\":%s,\"ipc_version\":%u,\"artifact_formats\":[\"%s\"%s]}",
            ape ? "true" : "false", (unsigned)VT_IPC_VERSION, "raw",
            vt_vtap_store_supported() ? ",\"vtap-v1\"" : "");
}

static void handle_status(vt_control_env *env, bool owner, char *reply,
                          size_t cap) {
  vt_session_view view = vt_session_status(env->session);
  vt_display_status disp;
  vt_display_get_status(env->display, &disp);
  json_buf jb = {.buf = reply, .cap = cap};
  jb_append(&jb, "{\"ok\":true,\"role\":");
  jb_string(&jb, owner ? "owner" : "operator");
  jb_append(&jb, ",\"device_id\":");
  jb_string(&jb, env->profile ? env->profile->device_id : "");
  append_host_target(&jb);
  jb_printf(&jb, ",\"idle\":%s,\"switching\":%s,\"app\":",
            view.app_id ? "false" : "true", view.switching ? "true" : "false");
  jb_string(&jb, view.app_id ? view.app_id : "");
  if (view.definition && view.definition->artifact_sha256[0]) {
    jb_append(&jb, ",\"running_artifact_sha256\":");
    jb_string(&jb, view.definition->artifact_sha256);
  }
  jb_append(&jb, ",\"profile\":");
  jb_string(&jb, view.manifest ? view.manifest->profile : "");
  jb_printf(
      &jb,
      ",\"generation\":%" PRIu64 ",\"revision\":%" PRIu64
      ",\"catalog_revision\":%" PRIu64 ",\"has_staged\":%s,\"has_previous\":%s"
      ",\"catalog_recovery_required\":%s,\"display_state\":",
      view.generation, view.revision, vt_catalog_store_revision(env->catalog),
      vt_catalog_store_has_staged(env->catalog) ? "true" : "false",
      vt_catalog_store_has_previous(env->catalog) ? "true" : "false",
      vt_catalog_store_needs_recovery(env->catalog) ? "true" : "false");
  jb_string(&jb, vt_display_state_name(disp.state));
  jb_append(&jb, ",\"observer\":");
  jb_string(&jb, disp.observer_id);
  jb_printf(&jb,
            ",\"observer_pid\":%ld,\"waiting_pid\":%ld"
            ",\"observer_ready_count\":%" PRIu64
            ",\"observer_crash_count\":%" PRIu64 ",\"display_error\":",
            (long)disp.observer_pid, (long)disp.waiting_pid, disp.ready_count,
            disp.crash_count);
  jb_string(&jb, disp.last_error);
  vt_selection_status selection = vt_session_selection_status(env->session);
  jb_append(&jb, ",\"selection\":{\"app\":");
  jb_string(&jb, selection.app_id);
  jb_printf(&jb,
            ",\"generation\":%" PRIu64 ",\"result\":", selection.generation);
  jb_string(&jb, selection.result);
  jb_append(&jb, ",\"error\":");
  jb_string(&jb, selection.error);
  jb_append(&jb, "}");
  jb_append(&jb, ",\"checkpoint_result\":");
  jb_string(&jb, env->checkpoint_result ? env->checkpoint_result : "none");
  jb_append(&jb, ",\"last_notice\":");
  jb_string(&jb, env->last_notice);
  if (env->network) {
    vt_net_host_info info;
    vt_net_host_get_info(env->network, &info);
    uint16_t join_port = 0;
    bool join_on = vt_net_host_join_requests_enabled(env->network, &join_port);
    jb_printf(&jb,
              ",\"online_count\":%zu,\"video_fps\":%.1f,"
              "\"join_requests\":%s,\"join_port\":%u",
              info.online_count, info.video_fps, join_on ? "true" : "false",
              (unsigned)join_port);
  }
  jb_append(&jb, "}");
  jb_finish(&jb);
}

static void handle_list(vt_control_env *env, const vt_catalog_store *catalog,
                        bool owner, bool include_revision, char *reply,
                        size_t cap) {
  vt_session_view view = vt_session_status(env->session);
  const char *active = view.app_id;
  json_buf jb = {.buf = reply, .cap = cap};
  if (include_revision) {
    jb_printf(&jb, "{\"ok\":true,\"catalog_revision\":%" PRIu64 ",\"apps\":[",
              vt_catalog_store_revision(catalog));
  } else {
    jb_append(&jb, "{\"ok\":true,\"apps\":[");
  }
  if (catalog) {
    size_t n = vt_catalog_store_app_count(catalog);
    for (size_t i = 0; i < n; i++) {
      const vt_app_def *a = vt_catalog_store_app_at(catalog, i);
      if (i) {
        jb_append(&jb, ",");
      }
      jb_append(&jb, "{\"id\":");
      jb_string(&jb, a->id);
      bool running = vt_catalog_store_app_active(catalog, &view, a->id);
      jb_printf(&jb, ",\"type\":\"helper\",\"active\":%s,\"profile\":",
                running ? "true" : "false");
      jb_string(&jb, a->profile);
      int status = vt_catalog_store_artifact_state(catalog, a);
      bool available = a->artifact_sha256[0]
                           ? status == VT_ARTIFACT_INSTALLED
                           : vt_catalog_store_app_available(catalog, a->id);
      jb_printf(&jb, ",\"available\":%s", available ? "true" : "false");
      if (a->artifact_sha256[0]) {
        if (a->artifact_format[0]) {
          jb_append(&jb, ",\"artifact_format\":");
          jb_string(&jb, a->artifact_format);
        }
        jb_printf(&jb,
                  ",\"artifact_state\":\"%s\",\"artifact_bytes\":%" PRIu64
                  ",\"artifact_sha256\":",
                  status == VT_ARTIFACT_INSTALLED     ? "installed"
                  : status == VT_ARTIFACT_STAGED      ? "staged"
                  : status == VT_ARTIFACT_CHECKING    ? "checking"
                  : status == VT_ARTIFACT_INVALID     ? "invalid"
                  : status == VT_ARTIFACT_UNSUPPORTED ? "unsupported"
                                                      : "missing",
                  a->artifact_bytes);
        jb_string(&jb, a->artifact_sha256);
      }
      jb_append(&jb, ",\"observer\":");
      jb_string(&jb, a->default_observer);
      jb_append(&jb, "}");
    }
  } else {
    size_t n = 0;
    const vt_catalog_entry *entries = vt_session_catalog(env->session, &n);
    for (size_t i = 0; i < n; i++) {
      if (i) {
        jb_append(&jb, ",");
      }
      jb_append(&jb, "{\"id\":");
      jb_string(&jb, entries[i].id);
      jb_printf(&jb, ",\"active\":%s}",
                (active && !strcmp(active, entries[i].id)) ? "true" : "false");
    }
  }
  jb_append(&jb, "],\"observers\":[");
  if (catalog) {
    size_t n = vt_catalog_store_observer_count(catalog);
    for (size_t i = 0; i < n; i++) {
      const vt_observer_def *o = vt_catalog_store_observer_at(catalog, i);
      if (i) {
        jb_append(&jb, ",");
      }
      jb_append(&jb, "{\"id\":");
      jb_string(&jb, o->id);
      jb_printf(&jb, ",\"available\":%s",
                vt_catalog_executable_available(o->executable) ? "true"
                                                               : "false");
      if (owner) {
        jb_append(&jb, ",\"executable\":");
        jb_string(&jb, o->executable);
      }
      jb_append(&jb, ",\"profile\":");
      jb_string(&jb, o->profile);
      jb_append(&jb, "}");
    }
  }
  jb_append(&jb, "]}");
  jb_finish(&jb);
}

/* only send this reply before any mutation; the admin may issue the
 * command again, with the current identity, catalog and owner approval */
static void reply_checking(char *reply, size_t cap) {
  snprintf(
      reply, cap,
      "{\"ok\":false,\"checking\":true,\"error\":\"verifying app artifact\"}");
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
    char worker_error[160] = {0};
    if (vt_catalog_store_artifact_error(env->catalog, def, worker_error,
                                        sizeof(worker_error))) {
      vt_session_selection_rejected(env->session, app_id, VT_SELECT_INVALID,
                                    worker_error);
      reply_error(reply, cap, worker_error);
      return;
    }
    int state = vt_catalog_store_artifact_state(env->catalog, def);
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
        if (env->artifacts &&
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
    json_buf jb = {.buf = reply, .cap = cap};
    jb_printf(&jb, "{\"ok\":true,\"pending\":%s,\"app\":",
              res == VT_SELECT_PENDING ? "true" : "false");
    jb_string(&jb, app_id);
    jb_printf(&jb, ",\"generation\":%" PRIu64 "}",
              vt_session_status(env->session).generation);
    return;
  }
  vt_selection_status sel = vt_session_selection_status(env->session);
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
  json_buf jb = {.buf = reply, .cap = cap};
  jb_printf(&jb,
            "{\"ok\":true,\"removed\":%zu,\"kept\":%zu,\"skipped\":%zu,"
            "\"reclaimed_bytes\":%" PRIu64 "}",
            stats.removed, stats.kept, stats.skipped, stats.reclaimed_bytes);
}

static bool read_approvals(vt_control_env *env, bool owner, char *reply,
                           size_t cap) {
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
      char worker_error[160] = {0};
      if (vt_catalog_store_artifact_error(env->approved, def, worker_error,
                                          sizeof(worker_error))) {
        reply_error(reply, reply_cap, worker_error);
        return;
      }
      int state = vt_catalog_store_artifact_state(env->approved, def);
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
        char detail[160] = {0};
        if (env->artifacts &&
            vt_artifact_last_error(env->artifacts, def->id, fmt,
                                   def->artifact_sha256, def->artifact_bytes,
                                   detail, sizeof(detail)) &&
            detail[0]) {
          reply_error(reply, reply_cap, detail);
        } else {
          reply_error(reply, reply_cap,
                      "invalid artifact, owner repair required");
        }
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
            char detail[160] = {0};
            if (env->artifacts &&
                vt_artifact_last_error(
                    env->artifacts, def->id, fmt, def->artifact_sha256,
                    def->artifact_bytes, detail, sizeof(detail)) &&
                detail[0]) {
              reply_error(reply, reply_cap, detail);
            } else {
              reply_error(reply, reply_cap,
                          "bundle installation failed or not uploaded");
            }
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
      snprintf(reply, reply_cap,
               "{\"ok\":true,\"catalog_revision\":%" PRIu64 "}",
               vt_catalog_store_revision(env->catalog));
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
      snprintf(reply, reply_cap,
               "{\"ok\":true,\"catalog_revision\":%" PRIu64 "}",
               vt_catalog_store_revision(env->catalog));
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
    json_buf jb = {.buf = reply, .cap = reply_cap};
    jb_printf(&jb, "{\"ok\":true,\"catalog_revision\":%" PRIu64 "}",
              vt_catalog_store_revision(env->catalog));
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
  char *argv[32];
  size_t argc = split_tokens(copy, argv, 32);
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
    char cfg[1024] = {0};
    for (size_t i = 1; i < argc; i++) {
      size_t cur = strlen(cfg);
      snprintf(cfg + cur, sizeof(cfg) - cur, "%s%s", i > 1 ? "\n" : "",
               argv[i]);
    }
    if (!vt_session_reconfigure(env->session, cfg)) {
      reply_error(reply, reply_cap,
                  "active app rejected or does not support reconfigure");
    } else {
      reply_ok_msg(reply, reply_cap, "reconfigured");
    }
  } else if (!strcmp(cmd, "app-message")) {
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
    uint8_t resp[VT_APP_MSG_MAX + 1];
    size_t resp_len = VT_APP_MSG_MAX;
    bool ok = vt_session_message(env->session, (const uint8_t *)req, req_len,
                                 resp, &resp_len);
    if (resp_len > VT_APP_MSG_MAX) {
      resp_len = 0;
    }
    resp[resp_len] = '\0';
    json_buf jb = {.buf = reply, .cap = reply_cap};
    if (ok) {
      jb_append(&jb, "{\"ok\":true,\"reply\":");
      jb_string(&jb, (const char *)resp);
      jb_append(&jb, "}");
    } else {
      jb_append(&jb, "{\"ok\":false,\"error\":");
      jb_string(&jb, resp_len ? (const char *)resp
                              : "active app rejected or does not support "
                                "app-message");
      if (resp_len) {
        jb_append(&jb, ",\"reply\":");
        jb_string(&jb, (const char *)resp);
      }
      jb_append(&jb, "}");
    }
    jb_finish(&jb);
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
      return;
    }
    if (!vt_catalog_store_stage_file(env->catalog, argv[1], err, sizeof(err))) {
      reply_error(reply, reply_cap, err);
    } else {
      reply_ok_msg(reply, reply_cap, "staged");
    }
  } else if (!strcmp(cmd, "catalog-discard")) {
    if (!vt_catalog_store_has_staged(env->catalog)) {
      reply_error(reply, reply_cap, "no staged catalog");
      return;
    }
    vt_catalog_store_discard(env->catalog);
    reply_ok_msg(reply, reply_cap, "discarded");
  } else if (!strcmp(cmd, "catalog-activate")) {
    if (!env->catalog) {
      reply_error(reply, reply_cap, "catalog store unavailable");
      return;
    }
    if (!vt_catalog_store_activate(env->catalog, env->session, err,
                                   sizeof(err))) {
      reply_error(reply, reply_cap, err);
    } else {
      json_buf jb = {.buf = reply, .cap = reply_cap};
      jb_printf(&jb, "{\"ok\":true,\"catalog_revision\":%" PRIu64 "}",
                vt_catalog_store_revision(env->catalog));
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
      return;
    }
    if (!vt_catalog_store_reload_file(env->catalog, path, env->session, err,
                                      sizeof(err))) {
      reply_error(reply, reply_cap, err);
    } else {
      json_buf jb = {.buf = reply, .cap = reply_cap};
      jb_printf(&jb, "{\"ok\":true,\"catalog_revision\":%" PRIu64 "}",
                vt_catalog_store_revision(env->catalog));
    }
  } else if (!strcmp(cmd, "catalog-rollback")) {
    if (!env->catalog || !vt_catalog_store_rollback(env->catalog, env->session,
                                                    err, sizeof(err))) {
      reply_error(reply, reply_cap,
                  err[0] ? err : "could not roll back catalog");
    } else {
      json_buf jb = {.buf = reply, .cap = reply_cap};
      jb_printf(&jb, "{\"ok\":true,\"catalog_revision\":%" PRIu64 "}",
                vt_catalog_store_revision(env->catalog));
    }
  } else if (!strcmp(cmd, "deploy-observer")) {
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
    if (!copy_field(def.id, sizeof(def.id), argv[1]) ||
        !copy_field(def.executable, sizeof(def.executable), argv[2])) {
      reply_error(reply, reply_cap, "observer field too long");
      return;
    }
    for (size_t i = 3; i < argc; i++) {
      if (!strncmp(argv[i], "profile=", 8)) {
        if (!copy_field(def.profile, sizeof(def.profile), argv[i] + 8)) {
          reply_error(reply, reply_cap, "observer profile too long");
          return;
        }
      } else if (!strncmp(argv[i], "args=", 5)) {
        if (!copy_field(def.args, sizeof(def.args), argv[i] + 5)) {
          reply_error(reply, reply_cap, "observer args too long");
          return;
        }
      }
    }
    if (!vt_catalog_store_stage_upsert_observer(env->catalog, &def, err,
                                                sizeof(err)) ||
        !vt_catalog_store_activate(env->catalog, env->session, err,
                                   sizeof(err))) {
      vt_catalog_store_discard(env->catalog);
      reply_error(reply, reply_cap, err);
    } else {
      json_buf jb = {.buf = reply, .cap = reply_cap};
      jb_printf(&jb, "{\"ok\":true,\"catalog_revision\":%" PRIu64 "}",
                vt_catalog_store_revision(env->catalog));
    }
  } else if (!strcmp(cmd, "deploy-app")) {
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
      if (!strncmp(argv[i], "observer=", 9)) {
        if (!copy_field(def.default_observer, sizeof(def.default_observer),
                        argv[i] + 9)) {
          reply_error(reply, reply_cap, "observer id too long");
          return;
        }
      } else if (!strncmp(argv[i], "profile=", 8)) {
        if (!copy_field(def.profile, sizeof(def.profile), argv[i] + 8)) {
          reply_error(reply, reply_cap, "app profile too long");
          return;
        }
      } else if (!strncmp(argv[i], "save_dir=", 9)) {
        if (!copy_field(def.save_dir, sizeof(def.save_dir), argv[i] + 9)) {
          reply_error(reply, reply_cap, "save_dir path too long");
          return;
        }
      } else if (!strncmp(argv[i], "config.", 7)) {
        const char *kv = argv[i] + 7;
        const char *eq = strchr(kv, '=');
        if (!eq || eq == kv || strchr(kv, '\n') || strchr(kv, '\r')) {
          reply_error(reply, reply_cap, "invalid config.<key>=<value>");
          return;
        }
        size_t cur = strlen(def.config_text);
        size_t add = strlen(kv);
        if (cur + add + 2 > sizeof(def.config_text)) {
          reply_error(reply, reply_cap, "app config exceeds capacity");
          return;
        }
        memcpy(def.config_text + cur, kv, add);
        def.config_text[cur + add] = '\n';
        def.config_text[cur + add + 1] = '\0';
      }
    }
    if (!vt_catalog_store_stage_upsert_app(env->catalog, &def, err,
                                           sizeof(err)) ||
        !vt_catalog_store_activate(env->catalog, env->session, err,
                                   sizeof(err))) {
      vt_catalog_store_discard(env->catalog);
      reply_error(reply, reply_cap, err);
    } else {
      json_buf jb = {.buf = reply, .cap = reply_cap};
      jb_printf(&jb, "{\"ok\":true,\"catalog_revision\":%" PRIu64 "}",
                vt_catalog_store_revision(env->catalog));
    }
  } else if (!strcmp(cmd, "approve-observer")) {
    if (argc < 3) {
      reply_error(reply, reply_cap,
                  "usage: approve-observer <id> <executable> [profile=...] "
                  "[args=...]");
      return;
    }
    vt_observer_def def = {0};
    if (!copy_field(def.id, sizeof(def.id), argv[1]) ||
        !copy_field(def.executable, sizeof(def.executable), argv[2])) {
      reply_error(reply, reply_cap, "observer field too long");
      return;
    }
    for (size_t i = 3; i < argc; i++) {
      if (!strncmp(argv[i], "profile=", 8)) {
        if (!copy_field(def.profile, sizeof(def.profile), argv[i] + 8)) {
          reply_error(reply, reply_cap, "observer profile too long");
          return;
        }
      } else if (!strncmp(argv[i], "args=", 5)) {
        if (!copy_field(def.args, sizeof(def.args), argv[i] + 5)) {
          reply_error(reply, reply_cap, "observer args too long");
          return;
        }
      } else {
        reply_error(reply, reply_cap, "unknown approve-observer option");
        return;
      }
    }
    if (!save_approval_entry(env, NULL, &def, err, sizeof(err))) {
      reply_error(reply, reply_cap, err);
    } else {
      json_buf jb = {.buf = reply, .cap = reply_cap};
      jb_append(&jb, "{\"ok\":true,\"approved_observer\":");
      jb_string(&jb, def.id);
      jb_append(&jb, "}");
      jb_finish(&jb);
    }
  } else if (!strcmp(cmd, "approve-app")) {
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
      } else if (!strncmp(argv[i], "observer=", 9)) {
        if (!copy_field(def.default_observer, sizeof(def.default_observer),
                        argv[i] + 9)) {
          reply_error(reply, reply_cap, "observer id too long");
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
      } else if (!strncmp(argv[i], "profile=", 8)) {
        if (!copy_field(def.profile, sizeof(def.profile), argv[i] + 8)) {
          reply_error(reply, reply_cap, "app profile too long");
          return;
        }
      } else if (!strncmp(argv[i], "save_dir=", 9)) {
        if (!copy_field(def.save_dir, sizeof(def.save_dir), argv[i] + 9)) {
          reply_error(reply, reply_cap, "save_dir path too long");
          return;
        }
      } else if (!strncmp(argv[i], "config.", 7)) {
        const char *kv = argv[i] + 7;
        const char *eq = strchr(kv, '=');
        if (!eq || eq == kv || strchr(kv, '\n') || strchr(kv, '\r')) {
          reply_error(reply, reply_cap, "invalid config.<key>=<value>");
          return;
        }
        size_t cur = strlen(def.config_text);
        size_t add = strlen(kv);
        if (cur + add + 2 > sizeof(def.config_text)) {
          reply_error(reply, reply_cap, "app config exceeds capacity");
          return;
        }
        memcpy(def.config_text + cur, kv, add);
        def.config_text[cur + add] = '\n';
        def.config_text[cur + add + 1] = '\0';
      } else {
        reply_error(reply, reply_cap, "unknown approve-app option");
        return;
      }
    }
    if (!def.artifact_sha256[0] || !def.artifact_bytes) {
      reply_error(reply, reply_cap, "approve-app requires sha256 and bytes");
      return;
    }
    if (!save_approval_entry(env, &def, NULL, err, sizeof(err))) {
      reply_error(reply, reply_cap, err);
    } else {
      json_buf jb = {.buf = reply, .cap = reply_cap};
      jb_append(&jb, "{\"ok\":true,\"approved\":");
      jb_string(&jb, def.id);
      jb_append(&jb, "}");
      jb_finish(&jb);
    }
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
      json_buf jb = {.buf = reply, .cap = reply_cap};
      jb_printf(&jb, "{\"ok\":true,\"catalog_revision\":%" PRIu64 "}",
                vt_catalog_store_revision(env->catalog));
    }
  } else if (!strcmp(cmd, "default-app")) {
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
      snprintf(conf, sizeof(conf), "%s/host.conf", env->profile->state_dir);
      if (!vt_provision_save_profile(conf, env->profile, err, sizeof(err))) {
        snprintf(env->profile->default_app, sizeof(env->profile->default_app),
                 "%s", prev);
        reply_error(reply, reply_cap, err);
        return;
      }
    }
    reply_ok_msg(reply, reply_cap, clear ? "default app cleared" : argv[1]);
  } else if (!strcmp(cmd, "save-state") || !strcmp(cmd, "load-state")) {
    bool load = !strcmp(cmd, "load-state");
    if (argc < 2 || !env->start_checkpoint) {
      reply_error(reply, reply_cap, "usage: save-state|load-state <path>");
      return;
    }
    if (!env->start_checkpoint(env->context, argv[1], load)) {
      reply_error(reply, reply_cap, "checkpoint failed or unavailable");
    } else {
      reply_ok_msg(reply, reply_cap, load ? "loading state" : "saving state");
    }
  } else if (!strcmp(cmd, "invite")) {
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
    json_buf jb = {.buf = reply, .cap = reply_cap};
    jb_printf(&jb, "{\"ok\":true,\"id\":%" PRIu32 ",\"token\":", inv_id);
    jb_string(&jb, token);
    jb_append(&jb, "}");
    jb_finish(&jb);
    vt_secure_zero(token, sizeof(token));
  } else if (!strcmp(cmd, "invites")) {
    if (!env->invites || !env->invites->profile.port) {
      reply_error(reply, reply_cap, "invites not enabled");
      return;
    }
    uint64_t now = vt_ipc_now();
    json_buf jb = {.buf = reply, .cap = reply_cap};
    jb_append(&jb, "{\"ok\":true,\"invites\":[");
    bool first = true;
    for (size_t i = 0; i < VT_INVITE_CAPACITY; i++) {
      const vt_invite_entry *e = &env->invites->entries[i];
      if (e->expires_ns > now) {
        if (!first) {
          jb_append(&jb, ",");
        }
        first = false;
        jb_printf(&jb,
                  "{\"id\":%" PRIu32 ",\"player\":%s,\"ttl_s\":%" PRIu64
                  ",\"seat_hint\":%u,\"app\":",
                  e->id, e->player ? "true" : "false",
                  (e->expires_ns - now) / UINT64_C(1000000000),
                  (unsigned)e->seat_hint);
        jb_string(&jb, e->app_id);
        jb_append(&jb, ",\"name\":");
        jb_string(&jb, e->nickname);
        jb_append(&jb, "}");
      }
    }
    jb_append(&jb, "]}");
    jb_finish(&jb);
  } else if (!strcmp(cmd, "revoke-invite-id") && argc == 2) {
    uint32_t id = 0;
    if (!env->invites || !parse_u32_arg(argv[1], &id) || !id ||
        !vt_invites_revoke_id(env->invites, id, vt_ipc_now())) {
      reply_error(reply, reply_cap, "invite not active");
    } else {
      reply_ok_msg(reply, reply_cap, "invite revoked");
    }
  } else if (!strcmp(cmd, "members")) {
    if (!env->network) {
      reply_error(reply, reply_cap, "network not active");
      return;
    }
    vt_net_host_info info;
    vt_net_host_get_info(env->network, &info);
    json_buf jb = {reply, 0, reply_cap, false};
    jb_append(&jb, "{\"ok\":true,\"members\":[");
    for (size_t i = 0; i < info.roster.count; i++) {
      const vt_net_participant *p = &info.roster.entries[i];
      if (i) {
        jb_append(&jb, ",");
      }
      jb_printf(&jb,
                "{\"id\":%" PRIu32 ",\"online\":%s,\"player\":%s,\"seat\":%u,"
                "\"name\":",
                p->member_id, p->online ? "true" : "false",
                p->player ? "true" : "false", (unsigned)p->seat);
      jb_string(&jb, p->nickname);
      jb_printf(&jb,
                ",\"rtt_ms\":%" PRId32 ",\"has_quality\":%s,\"fps\":%.1f"
                ",\"max_freeze_ms\":%u,\"freezes\":%u,\"audio_gaps\":%u"
                ",\"video_dropped\":%u,\"quality\":\"%s\"}",
                p->rtt_ms, p->has_quality ? "true" : "false",
                (double)p->fps_tenths / 10.0, (unsigned)p->max_freeze_ms,
                (unsigned)p->freeze_count, (unsigned)p->audio_gaps,
                (unsigned)p->video_dropped, vt_net_quality_label(p));
    }
    jb_append(&jb, "]}");
    jb_finish(&jb);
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
    json_buf jb = {.buf = reply, .cap = reply_cap};
    jb_printf(&jb,
              "{\"ok\":true,\"join_requests\":%s,\"join_port\":%u,\"contact\":",
              join_on ? "true" : "false", (unsigned)join_port);
    jb_string(&jb, token);
    jb_append(&jb, "}");
    jb_finish(&jb);
  } else if (!strcmp(cmd, "join-requests")) {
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
      if (!vt_net_host_set_join_requests(env->network, enable,
                                         (uint16_t)jport)) {
        reply_error(reply, reply_cap,
                    "could not configure join request listener");
        return;
      }
      uint16_t bound = 0;
      bool active = vt_net_host_join_requests_enabled(env->network, &bound);
      json_buf jb = {.buf = reply, .cap = reply_cap};
      jb_printf(&jb, "{\"ok\":true,\"join_requests\":%s,\"join_port\":%u}",
                active ? "true" : "false", (unsigned)bound);
      jb_finish(&jb);
      return;
    }
    uint16_t bound = 0;
    bool active = vt_net_host_join_requests_enabled(env->network, &bound);
    vt_join_request_entry list[VT_JOIN_REQ_CAPACITY];
    size_t count = vt_net_host_list_join_requests(env->network, list,
                                                  VT_JOIN_REQ_CAPACITY);
    uint64_t now = vt_ipc_now();
    json_buf jb = {.buf = reply, .cap = reply_cap};
    jb_printf(&jb,
              "{\"ok\":true,\"join_requests\":%s,\"join_port\":%u,"
              "\"requests\":[",
              active ? "true" : "false", (unsigned)bound);
    for (size_t i = 0; i < count; i++) {
      if (i) {
        jb_append(&jb, ",");
      }
      uint64_t ttl_s = list[i].expires_ns > now
                           ? (list[i].expires_ns - now) / UINT64_C(1000000000)
                           : 0;
      jb_printf(&jb,
                "{\"id\":%" PRIu32 ",\"want_player\":%s,\"code\":", list[i].id,
                list[i].want_player ? "true" : "false");
      jb_string(&jb, list[i].code);
      jb_append(&jb, ",\"name\":");
      jb_string(&jb, list[i].name);
      jb_printf(&jb, ",\"generation\":%" PRIu64 ",\"ttl_s\":%" PRIu64 "}",
                list[i].generation, ttl_s);
    }
    jb_append(&jb, "]}");
    jb_finish(&jb);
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
      json_buf jb = {.buf = reply, .cap = reply_cap};
      jb_printf(&jb, "{\"ok\":true,\"id\":%" PRIu32 ",\"player\":%s}", req_id,
                grant_player ? "true" : "false");
      jb_finish(&jb);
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
    json_buf jb = {.buf = reply, .cap = reply_cap};
    jb_printf(&jb, "{\"ok\":true,\"id\":%" PRIu32 ",\"owner\":%s,\"token\":",
              pair_id, grant_owner ? "true" : "false");
    jb_string(&jb, token);
    jb_append(&jb, "}");
    jb_finish(&jb);
    vt_secure_zero(token, sizeof(token));
  } else if (!strcmp(cmd, "operators")) {
    if (!env->operators) {
      reply_error(reply, reply_cap, "operators unavailable");
      return;
    }
    json_buf jb = {.buf = reply, .cap = reply_cap};
    jb_append(&jb, "{\"ok\":true,\"operators\":[");
    bool first = true;
    for (size_t i = 0; i < VT_OPERATOR_CAPACITY; i++) {
      const vt_operator_entry *e = &env->operators->entries[i];
      if (!e->active) {
        continue;
      }
      if (!first) {
        jb_append(&jb, ",");
      }
      first = false;
      jb_printf(&jb, "{\"id\":%" PRIu32 ",\"online\":%s,\"owner\":%s,\"name\":",
                e->id, e->peer_count ? "true" : "false",
                e->owner ? "true" : "false");
      jb_string(&jb, e->name);
      jb_append(&jb, "}");
    }
    jb_append(&jb, "]}");
    jb_finish(&jb);
  } else if (!strcmp(cmd, "operator-revoke") && argc == 2) {
    uint32_t id = 0;
    if (!env->network || !parse_u32_arg(argv[1], &id) || !id ||
        !vt_net_host_revoke_operator(env->network, id)) {
      reply_error(reply, reply_cap, "operator not found");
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

static void vt_control_execute(vt_control_env *env, const char *command,
                               char *reply, size_t reply_cap) {
  execute(env, command, reply, reply_cap, true);
}

void vt_control_execute_operator(vt_control_env *env, const char *command,
                                 char *reply, size_t reply_cap) {
  execute(env, command, reply, reply_cap, false);
}

void vt_control_execute_owner(vt_control_env *env, const char *command,
                              char *reply, size_t reply_cap) {
  execute(env, command, reply, reply_cap, true);
}

typedef struct {
  int fd;
  char in_buf[CTL_LINE_MAX];
  size_t in_len;
  char out_buf[CTL_REPLY_MAX + 2];
  size_t out_len;
  size_t out_sent;
} ctl_client;

struct vt_control_server {
  int listen_fd;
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
          srv->clients[i].out_sent < srv->clients[i].out_len ? POLLOUT : POLLIN;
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
  if (c->out_sent < c->out_len || !c->in_len) {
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
  char reply[CTL_REPLY_MAX];
  vt_control_execute(env, c->in_buf, reply, sizeof(reply));
  int out_n = snprintf(c->out_buf, sizeof(c->out_buf), "%s\n", reply);
  if (out_n <= 0 || (size_t)out_n >= sizeof(c->out_buf)) {
    out_n = snprintf(c->out_buf, sizeof(c->out_buf),
                     "{\"ok\":false,\"error\":\"reply too large\"}\n");
  }
  c->out_len = (size_t)out_n;
  c->out_sent = 0;
  size_t rest = c->in_len - (line_len + 1);
  if (rest) {
    memmove(c->in_buf, nl + 1, rest);
  }
  c->in_len = rest;
  c->in_buf[c->in_len] = '\0';
  return true;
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
            srv->clients[i] = (ctl_client){.fd = cfd};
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
      if ((fds[f].revents & POLLIN) && c->out_sent == c->out_len) {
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
      while (c->out_sent < c->out_len) {
        ssize_t n = vt_send_nosigpipe(c->fd, c->out_buf + c->out_sent,
                                      c->out_len - c->out_sent);
        if (n > 0) {
          c->out_sent += (size_t)n;
          if (c->out_sent == c->out_len) {
            c->out_len = c->out_sent = 0;
            if (!dispatch_pending_line(c, env)) {
              close_client(c);
              break;
            }
          }
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          break;
        } else if (n < 0 && errno == EINTR) {
          continue;
        } else {
          close_client(c);
          break;
        }
      }
      break;
    }
  }
}
