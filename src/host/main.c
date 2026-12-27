#define _POSIX_C_SOURCE 200809L

#include "host/catalog_store.h"
#include "host/session.h"

#ifdef VT_WITH_QLINQ
#include "fabric/invite.h"
#include "fabric/qlinq_provisioned.h"
#include "host/app_upload.h"
#include "host/control.h"
#include "host/display.h"
#include "host/provision.h"
#include "host/tui.h"
#include "platform/platform.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop_requested;

static void handle_signal(int signal_number) {
  (void)signal_number;
  stop_requested = 1;
}

static bool install_signals(void) {
  struct sigaction action = {.sa_handler = handle_signal};
  struct sigaction ignore = {.sa_handler = SIG_IGN};
  return sigemptyset(&action.sa_mask) == 0 &&
         sigemptyset(&ignore.sa_mask) == 0 &&
         sigaction(SIGINT, &action, NULL) == 0 &&
         sigaction(SIGTERM, &action, NULL) == 0 &&
         sigaction(SIGHUP, &action, NULL) == 0 &&
         sigaction(SIGPIPE, &ignore, NULL) == 0;
}

static bool report_select(vt_session *session, const char *id,
                          vt_select_result result) {
  switch (result) {
  case VT_SELECT_PENDING:
    return true;
  case VT_SELECT_OK:
    printf("running %s (generation %" PRIu64 ")\n", id,
           vt_session_status(session).generation);
    return true;
  case VT_SELECT_UNKNOWN:
    fprintf(stderr, "unknown app: %s\n", id);
    break;
  case VT_SELECT_INVALID:
    fprintf(stderr, "invalid catalog entry: %s\n", id);
    break;
  case VT_SELECT_VERIFYING:
    fprintf(stderr, "Verifying %s. Retry select shortly.\n", id);
    break;
  case VT_SELECT_BUSY:
    fputs("A checkpoint or app switch is in progress.\n", stderr);
    break;
  case VT_SELECT_FAILED:
    fprintf(stderr, "%scould not start %s\n",
            vt_session_status(session).app_id ? "" : "idle: ", id);
    break;
  }
  return false;
}

typedef struct {
  vt_session *session;
  vt_catalog_store *catalog;
  char checkpoint_path[256];
  char fatal_error[160];
  bool checkpoint_load;
  bool service_mode;
  bool pending_observer_set;
  vt_observer_def pending_observer;
#ifdef VT_WITH_QLINQ
  vt_host_profile profile;
  qlinq_context_t *context;
  vt_net_host *network;
  vt_invites invites;
  vt_operators operators;
  vt_display_supervisor *display;
  vt_control_server *control_server;
  vt_control_env control_env;
  vt_catalog_store *approved;
  vt_artifact_store artifacts;
  vt_artifact_checker *artifact_checker;
  vt_app_upload upload;
  char approved_path[VT_CATALOG_PATH_MAX + 32];
  vt_host_tui *tui;
  vt_wake app_wake;
  FILE *trace;
#endif
} runtime;

#ifdef VT_WITH_QLINQ
static void print_json_string(const char *text) {
  putchar('"');
  for (const unsigned char *p = (const unsigned char *)(text ? text : ""); *p;
       p++) {
    if (*p == '"' || *p == '\\') {
      putchar('\\');
    }
    if (*p < 32 || *p > 126) {
      printf("\\u%04x", *p);
    } else {
      putchar(*p);
    }
  }
  putchar('"');
}

static bool parse_port_arg(const char *text, uint16_t *out) {
  if (!text || text[0] < '0' || text[0] > '9') {
    return false;
  }
  char *end;
  unsigned long parsed = strtoul(text, &end, 10);
  if (*end || !parsed || parsed > UINT16_MAX) {
    return false;
  }
  *out = (uint16_t)parsed;
  return true;
}
#endif

static uint64_t monotonic_ns(void);

#ifdef VT_WITH_QLINQ
/* keep the observer from the same revision as the app, including when
 * no observer was selected; an admin may reload the catalog during open */
static void remember_observer(runtime *host, const char *app_id,
                              const char *observer_override) {
  if (!host->display)
    return;
  const vt_app_def *def = vt_catalog_store_find_app(host->catalog, app_id);
  const char *id = observer_override ? observer_override
                                     : (def ? def->default_observer : "");
  const vt_observer_def *observer =
      *id && strcmp(id, "none")
          ? vt_catalog_store_find_observer(host->catalog, id)
          : NULL;
  host->pending_observer = observer ? *observer : (vt_observer_def){0};
  host->pending_observer_set = true;
}

static void apply_app_observer(runtime *host, const char *app_id) {
  if (!host->display)
    return;
  if (!host->pending_observer_set)
    remember_observer(host, app_id, NULL);
  const vt_observer_def *obs =
      host->pending_observer.id[0] ? &host->pending_observer : NULL;
  host->pending_observer_set = false;
  vt_session_view view = vt_session_status(host->session);
  vt_display_on_app_change(host->display, view.app_id, view.generation, obs,
                           &host->invites, host->network);
}

static void on_control_select(void *context, const char *app_id,
                              const char *observer_override) {
  runtime *host = context;
  if (!host->display)
    return;
  remember_observer(host, app_id, observer_override);
  if (vt_session_status(host->session).switching)
    vt_display_stop_observer(host->display, host->network);
  else
    apply_app_observer(host, app_id);
}

static void on_control_shutdown(void *context) {
  (void)context;
  stop_requested = 1;
}

static void on_admin_request(void *context, uint32_t operator_id,
                             const char *operator_name, const char *command,
                             char *reply, size_t reply_cap) {
  (void)operator_id;
  (void)operator_name;
  runtime *host = context;
  vt_control_execute_operator(&host->control_env, command, reply, reply_cap);
}

static bool configure_app_thread(runtime *host) {
  const char *setting = getenv("VULTITAP_APP_THREAD");
  if (setting && *setting) {
    if (strcmp(setting, "0") == 0) {
      return true;
    }
    if (strcmp(setting, "1") != 0) {
      fputs(
          "Use VULTITAP_APP_THREAD=0 for inline execution or 1 for a worker.\n",
          stderr);
      return false;
    }
  }
  if (!vt_wake_open(&host->app_wake)) {
    perror("app wake notification");
    return false;
  }
  vt_session_use_app_thread(host->session, host->app_wake.write_fd);
  return true;
}

static bool set_video_fps(vt_net_host *network, const char *value) {
  char *end;
  unsigned long fps = value ? strtoul(value, &end, 10) : 0;
  if (!value || value[0] < '0' || value[0] > '9' || *end || fps > 120) {
    fputs("Use video-fps followed by 0 for native video or a cap from 1 to "
          "120.\n",
          stderr);
    return false;
  }
  vt_net_host_set_video_fps(network, (unsigned)fps);
  printf("Video rate cap: %lu FPS (0 uses the app rate)\n", fps);
  return true;
}

static const char *invite_profile(void *context, const char *app_id) {
  runtime *host = context;
  vt_session_view view = vt_session_status(host->session);
  if (view.app_id && !strcmp(view.app_id, app_id) && view.manifest &&
      view.manifest->profile[0])
    return view.manifest->profile;
  const vt_app_def *def = vt_catalog_store_find_app(host->catalog, app_id);
  return def ? def->profile : NULL;
}

static void issue_invite(runtime *host, const char *role, const char *space) {
  const char *app = strtok(NULL, space);
  const char *path = strtok(NULL, space);
  const char *hint = strtok(NULL, space);
  bool player = role && !strcmp(role, "player");
  uint8_t seat = 0;
  if (hint && hint[0] >= '1' && hint[0] <= '0' + VT_MAX_ENDPOINTS &&
      hint[1] == '\0') {
    seat = (uint8_t)(hint[0] - '0');
  }
  if (!role || (!player && strcmp(role, "watch")) || !app || !path ||
      (hint && (!player || !seat || strtok(NULL, space)))) {
    fputs("usage: invite watch|player <app-or-> <new-file.vti> [player-seat]\n",
          stderr);
    return;
  }
  bool known = !strcmp(app, "-");
  size_t count;
  const vt_catalog_entry *entries = vt_session_catalog(host->session, &count);
  for (size_t i = 0; i < count && !known; i++) {
    known = entries[i].id && !strcmp(entries[i].id, app);
  }
  if (!known || !vt_invites_issue(&host->invites, !strcmp(app, "-") ? "" : app,
                                  player, seat, path, monotonic_ns())) {
    fputs("could not issue invite for the requested app or write a new file\n",
          stderr);
    return;
  }
  printf("wrote %s invite to %s\n", role, path);
}
#endif

static void report_checkpoint(runtime *host, const char *path, bool load,
                              vt_checkpoint_result result) {
  char msg[256];
  if (result == VT_CHECKPOINT_UNAVAILABLE) {
    snprintf(msg, sizeof(msg),
             "The active app does not support this save-state operation.");
#ifdef VT_WITH_QLINQ
    if (host->tui) {
      vt_host_tui_toast(host->tui, true, msg);
      return;
    }
#endif
    fprintf(stderr, "%s\n", msg);
  } else if (result == VT_CHECKPOINT_FAILED) {
    snprintf(msg, sizeof(msg), "Could not %s state: %.180s",
             load ? "load" : "save", path);
#ifdef VT_WITH_QLINQ
    if (host->tui) {
      vt_host_tui_toast(host->tui, true, msg);
      return;
    }
#endif
    fprintf(stderr, "%s\n", msg);
  } else {
#ifdef VT_WITH_QLINQ
    if (load && host->network) {
      vt_net_host_checkpoint_loaded(host->network,
                                    vt_session_checkpoint_floor(host->session));
    }
    if (host->tui) {
      snprintf(msg, sizeof(msg), "%s state %s %.180s",
               load ? "Loaded" : "Saved", load ? "from" : "to", path);
      vt_host_tui_toast(host->tui, false, msg);
      return;
    }
#else
    (void)host;
#endif
    printf("%s state %s %s\n", load ? "Loaded" : "Saved", load ? "from" : "to",
           path);
  }
}

static bool begin_checkpoint(runtime *host, const char *path, bool load) {
  vt_checkpoint_result result =
      vt_session_checkpoint(host->session, path, load);
  if (result == VT_CHECKPOINT_PENDING) {
    snprintf(host->checkpoint_path, sizeof(host->checkpoint_path), "%s", path);
    host->checkpoint_load = load;
#ifdef VT_WITH_QLINQ
    if (host->tui) {
      vt_host_tui_toast(host->tui, false,
                        load ? "Loading state..." : "Saving state...");
    }
#endif
    return true;
  }
  report_checkpoint(host, path, load, result);
  return result == VT_CHECKPOINT_OK;
}

#ifdef VT_WITH_QLINQ
static bool tui_start_checkpoint(void *context, const char *path, bool load) {
  return begin_checkpoint(context, path, load);
}
#endif

static void checkpoint_app(runtime *host, char *path, bool load) {
  if (path) {
    path += strspn(path, " \t");
    size_t length = strlen(path);
    while (length && (path[length - 1] == ' ' || path[length - 1] == '\t')) {
      path[--length] = '\0';
    }
  }
  if (!path || !*path) {
    fprintf(stderr, "usage: %s-state <path>\n", load ? "load" : "save");
    return;
  }
  begin_checkpoint(host, path, load);
}

static bool run_command(runtime *host, char *line) {
  vt_session *session = host->session;
  const char *space = " \t\r\n";
  const char *command = strtok(line, space);
  if (!command) {
    return true;
  }
  bool load = strcmp(command, "load-state") == 0;
  if (load || strcmp(command, "save-state") == 0) {
    checkpoint_app(host, strtok(NULL, "\r\n"), load);
    return true;
  }
  const char *argument = strtok(NULL, space);
  if (strcmp(command, "list") == 0 && !argument) {
    vt_session_view view = vt_session_status(session);
    size_t count;
    const vt_catalog_entry *catalog = vt_session_catalog(session, &count);
    for (size_t index = 0; index < count; index++) {
      const char *id = catalog[index].id;
      printf("%s%s\n", id,
             vt_catalog_store_app_active(host->catalog, &view, id) ? " (active)"
                                                                   : "");
    }
  } else if (strcmp(command, "select") == 0 && argument &&
             !strtok(NULL, space)) {
    vt_select_result res = vt_session_select_begin(session, argument);
#ifdef VT_WITH_QLINQ
    if (res == VT_SELECT_OK || res == VT_SELECT_PENDING)
      on_control_select(host, argument, NULL);
#endif
    report_select(session, argument, res);
  } else if ((strcmp(command, "stop-app") == 0 ||
              strcmp(command, "unload") == 0) &&
             !argument) {
    if (vt_session_unload(session)) {
#ifdef VT_WITH_QLINQ
      if (host->display)
        vt_display_stop_observer(host->display, host->network);
#endif
      puts("idle");
    } else {
      fputs("cannot unload while a checkpoint or switch is in progress\n",
            stderr);
    }
  } else if (strcmp(command, "reconfigure") == 0 && argument) {
    char cfg[512] = {0};
    size_t pos = 0;
    const char *tok = argument;
    while (tok) {
      int n =
          snprintf(cfg + pos, sizeof(cfg) - pos, "%s%s", pos ? "\n" : "", tok);
      if (n < 0 || pos + (size_t)n >= sizeof(cfg)) {
        fputs("reconfigure arguments too long\n", stderr);
        return true;
      }
      pos += (size_t)n;
      tok = strtok(NULL, space);
    }
    if (vt_session_reconfigure(session, cfg)) {
      printf("reconfigured %s\n", argument);
    } else {
      fputs("active app rejected or does not support reconfigure\n", stderr);
    }
#ifdef VT_WITH_QLINQ
  } else if (host->network && strcmp(command, "stats") == 0 && !argument) {
    vt_net_host_info info;
    vt_net_host_get_info(host->network, &info);
    const vt_net_delivery_stats *stats = &info.delivery;
    printf("{\"multicast\":%s,\"group\":",
           stats->multicast_enabled ? "true" : "false");
    print_json_string(stats->group_address);
    printf(",\"port\":%u,\"interface\":", (unsigned)stats->group_port);
    print_json_string(stats->interface_address);
    printf(
        ",\"group_packets_sent\":%" PRIu64
        ",\"group_native_packets_sent\":%" PRIu64
        ",\"group_fallbacks\":%" PRIu64 ",\"group_rekeys\":%" PRIu64
        ",\"active_group_flows\":%zu,\"active_group_members\":%zu"
        ",\"active_connections\":%zu,\"udp_packets_sent\":%" PRIu64
        ",\"udp_bytes_sent\":%" PRIu64
        ",\"proactive_source_bytes_sent\":%" PRIu64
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
        ",\"video_fps_cap\":%u}\n",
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
  } else if (host->network && strcmp(command, "participants") == 0 &&
             !argument) {
    vt_net_host_info info;
    vt_net_host_get_info(host->network, &info);
    for (size_t i = 0; i < info.roster.count; i++) {
      const vt_net_participant *p = &info.roster.entries[i];
      printf("{\"member_id\":%" PRIu32 ",\"online\":%s,\"seat\":%u,\"name\":",
             p->member_id, p->online ? "true" : "false", (unsigned)p->seat);
      print_json_string(p->nickname);
      printf(",\"rtt_ms\":%" PRId32 ",\"has_quality\":%s,\"fps\":%.1f"
             ",\"max_freeze_ms\":%u,\"freezes\":%u,\"audio_gaps\":%u"
             ",\"video_dropped\":%u,\"quality\":\"%s\"}\n",
             p->rtt_ms, p->has_quality ? "true" : "false",
             (double)p->fps_tenths / 10.0, (unsigned)p->max_freeze_ms,
             (unsigned)p->freeze_count, (unsigned)p->audio_gaps,
             (unsigned)p->video_dropped, vt_net_quality_label(p));
    }
    puts("end participants");
  } else if (host->network && strcmp(command, "video-fps") == 0 && argument &&
             !strtok(NULL, space)) {
    set_video_fps(host->network, argument);
  } else if (host->network && strcmp(command, "release-seat") == 0 &&
             argument && !strtok(NULL, space)) {
    char *end;
    unsigned long seat = strtoul(argument, &end, 10);
    if (argument[0] < '0' || argument[0] > '9' || *end || !seat ||
        seat > VT_MAX_ENDPOINTS ||
        !vt_net_host_release_seat(host->network, (uint32_t)seat)) {
      fputs("seat is not currently occupied\n", stderr);
    } else {
      printf("released seat %lu\n", seat);
    }
  } else if (host->network && strcmp(command, "nickname") == 0 && argument) {
    char *end;
    unsigned long id = strtoul(argument, &end, 10);
    char *name = strtok(NULL, "\r\n");
    if (argument[0] < '0' || argument[0] > '9' || *end || !id ||
        id > UINT32_MAX ||
        !vt_net_host_set_nickname(host->network, (uint32_t)id,
                                  name ? name : "")) {
      fputs("could not update nickname\n", stderr);
    } else {
      printf("updated nickname for member %lu\n", id);
    }
  } else if (host->invites.profile.port && strcmp(command, "invites") == 0 &&
             !argument) {
    uint64_t now_ns = monotonic_ns();
    for (size_t i = 0; i < VT_INVITE_CAPACITY; i++) {
      const vt_invite_entry *entry = &host->invites.entries[i];
      if (entry->expires_ns > now_ns) {
        uint64_t rem = (entry->expires_ns - now_ns) / UINT64_C(1000000000);
        printf("invite #%" PRIu32 " %s %" PRIu64 "s\n", entry->id,
               entry->player ? "player" : "watch", rem);
      }
    }
    puts("end invites");
  } else if (host->invites.profile.port &&
             strcmp(command, "revoke-invite-id") == 0 && argument &&
             !strtok(NULL, space)) {
    char *end;
    unsigned long id = strtoul(argument, &end, 10);
    if (argument[0] < '0' || argument[0] > '9' || *end || !id ||
        id > UINT32_MAX ||
        !vt_invites_revoke_id(&host->invites, (uint32_t)id, monotonic_ns())) {
      fputs("invite is unavailable or no longer active\n", stderr);
    } else {
      puts("invite revoked");
    }
  } else if (host->invites.profile.port && strcmp(command, "invite") == 0) {
    issue_invite(host, argument, space);
  } else if (host->invites.profile.port &&
             strcmp(command, "revoke-invite") == 0 && argument &&
             !strtok(NULL, space)) {
    if (vt_invites_revoke(&host->invites, argument, monotonic_ns())) {
      puts("invite revoked");
    } else {
      fputs("invite is unavailable or no longer active\n", stderr);
    }
  } else if (host->invites.profile.port && !strcmp(command, "members") &&
             !argument) {
    for (size_t i = 0; i < VT_MEMBERSHIP_CAPACITY; i++) {
      const vt_membership *member = &host->invites.members[i];
      if (member->id) {
        printf("member %" PRIu32 " %s %s\n", member->id,
               member->player ? "player" : "watch",
               member->peer_id ? "online" : "offline");
      }
    }
    puts("end members");
  } else if (host->invites.profile.port && !strcmp(command, "remove-member") &&
             argument && !strtok(NULL, space)) {
    char *end;
    unsigned long id = strtoul(argument, &end, 10);
    if (argument[0] < '0' || argument[0] > '9' || *end || !id ||
        id > UINT32_MAX ||
        !vt_net_host_remove_member(host->network, (uint32_t)id)) {
      fputs("member not found\n", stderr);
    } else {
      printf("removed member %lu\n", id);
    }
#endif
  } else if ((strcmp(command, "stop") == 0 ||
              strcmp(command, "shutdown") == 0) &&
             !argument) {
    return false;
  } else {
#ifdef VT_WITH_QLINQ
    if (host->invites.profile.port) {
      fputs("commands: list, select <id>, stop-app, reconfigure <kv>, "
            "save-state <path>, load-state <path>, video-fps <0-120>, stats, "
            "participants, release-seat <seat>, nickname <id> <name>, invites, "
            "invite watch|player <app-or-> <file> [seat], revoke-invite "
            "<file>, revoke-invite-id <id>, members, remove-member <id>, "
            "stop\n",
            stderr);
      return true;
    }
    if (host->network) {
      fputs("commands: list, select <id>, stop-app, reconfigure <kv>, "
            "save-state <path>, load-state <path>, video-fps <0-120>, stats, "
            "participants, release-seat <seat>, nickname <id> <name>, stop\n",
            stderr);
      return true;
    }
#endif
    fputs("commands: list, select <id>, stop-app, save-state <path>, "
          "load-state <path>, stop\n",
          stderr);
  }
  return true;
}

static int poll_timeout(uint64_t now_ns, uint64_t wake_ns) {
  if (wake_ns == UINT64_MAX) {
    return -1;
  }
  if (wake_ns <= now_ns) {
    return 0;
  }
  uint64_t remaining = wake_ns - now_ns;
  uint64_t ms = remaining / 1000000 + (remaining % 1000000 != 0);
  return ms > INT_MAX ? INT_MAX : (int)ms;
}

static uint64_t monotonic_ns(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
    perror("clock_gettime");
    exit(EXIT_FAILURE);
  }
  return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
}

static int run(runtime *host) {
  vt_session *session = host->session;
  char line[512];
  size_t length = 0;
  bool bad_line = false;
  struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};

  char bytes[512];
  ssize_t index = 0, count = 0;
  bool console_closed = host->service_mode;
  while (!stop_requested) {
    const char *id;
    vt_select_result selected;
    if (vt_session_select_take(session, &id, &selected)) {
#ifdef VT_WITH_QLINQ
      if (selected == VT_SELECT_OK) {
        apply_app_observer(host, id);
      } else {
        host->pending_observer_set = false;
        if (host->display) {
          vt_display_stop_observer(host->display, host->network);
        }
      }
      if (host->tui) {
        char message[128];
        snprintf(message, sizeof(message),
                 selected == VT_SELECT_OK ? "Now playing %s"
                                          : "Could not start %s",
                 id);
        vt_host_tui_toast(host->tui, selected != VT_SELECT_OK, message);
      } else
#endif
        report_select(session, id, selected);
    }
    vt_checkpoint_result result;
    if (vt_session_checkpoint_take(session, &result)) {
      report_checkpoint(host, host->checkpoint_path, host->checkpoint_load,
                        result);
      host->checkpoint_path[0] = '\0';
    }
    vt_notice_level nlevel;
    char notice[VT_NOTICE_MAX + 1];
    while (vt_session_take_notice(session, &nlevel, notice, sizeof(notice))) {
#ifdef VT_WITH_QLINQ
      host->control_env.last_notice_level = nlevel;
      snprintf(host->control_env.last_notice,
               sizeof(host->control_env.last_notice), "%s", notice);
      if (host->tui) {
        vt_host_tui_toast(host->tui, nlevel >= VT_NOTICE_WARN, notice);
      } else
#endif
        fprintf(nlevel >= VT_NOTICE_WARN ? stderr : stdout, "notice: %s\n",
                notice);
    }
    while (index < count && !host->checkpoint_path[0] &&
           !vt_session_status(session).switching) {
      char byte = bytes[index++];
      if (byte == '\n') {
        line[length] = '\0';
        if (!bad_line && !run_command(host, line)) {
          return EXIT_SUCCESS;
        }
        length = 0;
        bad_line = false;
      } else if (!bad_line) {
        if (length == sizeof(line) - 1 || byte == '\0') {
          fputs("invalid command line\n", stderr);
          bad_line = true;
        } else {
          line[length++] = byte;
        }
      }
    }
    bool console_pending =
        host->checkpoint_path[0] || vt_session_status(session).switching;
    if (!host->service_mode && console_closed && !console_pending) {
      return EXIT_SUCCESS;
    }
    uint64_t now_ns = monotonic_ns();
#ifdef VT_WITH_QLINQ
    uint64_t input_wake = host->network
                              ? vt_net_host_expire_inputs(host->network, now_ns)
                              : UINT64_MAX;
    uint64_t tui_wake =
        host->tui ? vt_host_tui_draw(host->tui, now_ns) : UINT64_MAX;
    uint64_t disp_wake =
        host->display ? vt_display_poll(host->display, host->network, now_ns)
                      : UINT64_MAX;
#endif
    uint64_t wake_ns;
    if (vt_session_step(session, now_ns, &wake_ns) != 0) {
#ifdef VT_WITH_QLINQ
      if (host->display) {
        vt_display_stop_observer(host->display, host->network);
      }
      if (host->tui) {
        vt_host_tui_toast(host->tui, true,
                          "App stopped after an internal error.");
      } else
#endif
        fputs("idle: app step failed\n", stderr);
    }
#ifdef VT_WITH_QLINQ
    if (input_wake < wake_ns) {
      wake_ns = input_wake;
    }
    if (tui_wake < wake_ns) {
      wake_ns = tui_wake;
    }
    if (disp_wake < wake_ns) {
      wake_ns = disp_wake;
    }
#endif
    int ready;
#ifdef VT_WITH_QLINQ
    if (host->network) {
      if (vt_net_host_publish(host->network) < 0) {
        snprintf(host->fatal_error, sizeof(host->fatal_error),
                 "QLINQ publish failed");
        return EXIT_FAILURE;
      }
      uint64_t retry = vt_net_host_retry_at(host->network);
      int timeout =
          poll_timeout(monotonic_ns(), retry < wake_ns ? retry : wake_ns);
      if (vt_session_audio_pending(session)) {
        timeout = 0;
      } else if (vt_net_host_video_pending(host->network) &&
                 (timeout < 0 || timeout > 2)) {
        timeout = 2;
      }
      bool pause_console = console_pending && !host->tui;
      struct pollfd fds[16];
      size_t nfds = 0;
      int app_idx = -1, xfer_idx = -1, in_idx = -1;
      int xfer_fd = vt_net_host_transfer_wake_fd(host->network);
      if (host->app_wake.read_fd >= 0) {
        app_idx = (int)nfds;
        fds[nfds++] =
            (struct pollfd){.fd = host->app_wake.read_fd, .events = POLLIN};
      }
      if (xfer_fd >= 0) {
        xfer_idx = (int)nfds;
        fds[nfds++] = (struct pollfd){.fd = xfer_fd, .events = POLLIN};
      }
      if (!host->service_mode && !pause_console && !console_closed) {
        in_idx = (int)nfds;
        fds[nfds++] = (struct pollfd){.fd = STDIN_FILENO, .events = POLLIN};
      }
      int disp_fds[2];
      size_t ndisp =
          host->display ? vt_display_poll_fds(host->display, disp_fds) : 0;
      for (size_t i = 0; i < ndisp && nfds < 16; i++) {
        fds[nfds++] = (struct pollfd){.fd = disp_fds[i], .events = POLLIN};
      }
      size_t ctl_start = nfds;
      size_t ctl_count =
          host->control_server
              ? vt_control_server_fill_poll(host->control_server,
                                            fds + ctl_start, 16 - ctl_start)
              : 0;
      nfds += ctl_count;
      qlinq_status_t service_status =
          qlinq_service_fds(host->context, timeout, fds, nfds);
      if (stop_requested) {
        return EXIT_SUCCESS;
      }
      if (service_status < QLINQ_STATUS_OK) {
        snprintf(host->fatal_error, sizeof(host->fatal_error),
                 "QLINQ service failed");
        return EXIT_FAILURE;
      }
      qlinq_event_t event;
      while (qlinq_next_event(host->context, &event)) {
        vt_net_host_event(host->network, &event);
        qlinq_event_release(&event);
      }
      if (app_idx >= 0 && (fds[app_idx].revents & POLLIN)) {
        vt_wake_drain(host->app_wake.read_fd);
      }
      if (xfer_idx >= 0 && (fds[xfer_idx].revents & POLLIN)) {
        vt_wake_drain(xfer_fd);
      }
      if (host->control_server && ctl_count) {
        vt_control_server_service(host->control_server, &host->control_env,
                                  fds + ctl_start, ctl_count);
      }
      ready = in_idx >= 0 && fds[in_idx].revents != 0 ? 1 : 0;
    } else
#endif
    {
#ifdef VT_WITH_QLINQ
      struct pollfd fds[16];
      size_t count = 0;
      if (!host->service_mode && !console_closed)
        fds[count++] = input;
      size_t ctl_start = count;
      size_t ctl_count =
          host->control_server
              ? vt_control_server_fill_poll(host->control_server, fds + count,
                                            16 - count)
              : 0;
      count += ctl_count;
      int polled = poll(fds, count, poll_timeout(monotonic_ns(), wake_ns));
      if (polled > 0 && ctl_count)
        vt_control_server_service(host->control_server, &host->control_env,
                                  fds + ctl_start, ctl_count);
      ready = polled < 0 ? polled : (ctl_start && fds[0].revents ? 1 : 0);
#else
      ready = host->service_mode
                  ? poll(NULL, 0, poll_timeout(monotonic_ns(), wake_ns))
                  : poll(&input, 1, poll_timeout(monotonic_ns(), wake_ns));
#endif
    }
    if (stop_requested) {
      return EXIT_SUCCESS;
    }
    if (ready == 0 || (ready < 0 && errno == EINTR)) {
      continue;
    }
    if (ready < 0) {
      perror("poll");
      return EXIT_FAILURE;
    }

#ifdef VT_WITH_QLINQ
    if (host->tui) {
      if (!vt_host_tui_input(host->tui, monotonic_ns())) {
        return EXIT_SUCCESS;
      }
      continue;
    }
#endif

    index = 0;
    count = read(STDIN_FILENO, bytes, sizeof(bytes));
    if (count < 0 && (errno == EINTR || errno == EAGAIN)) {
      continue;
    }
    if (count < 0) {
      perror("read");
      return EXIT_FAILURE;
    }
    if (count == 0) {
      if (!bad_line && length != 0) {
        line[length] = '\0';
        run_command(host, line);
        length = 0;
      }
      console_closed = true;
    }
  }
  return EXIT_SUCCESS;
}

int main(int argc, char *argv[]) {
  int argument = 1;
  runtime host = {0};
#ifdef VT_WITH_QLINQ
  host.app_wake = (vt_wake){-1, -1};
  qlinq_endpoint_config_t config = {0};
  bool invite_mode =
      argc >= 6 && strcmp(argv[argument], "--listen-invites") == 0;
  const char *trust_arg = NULL;
  const char *bind_address = getenv("VULTITAP_BIND_ADDRESS");
  const char *advertise = getenv("VULTITAP_INVITE_ADDRESS");
  const char *tls_name = getenv("VULTITAP_TLS_SERVER_NAME");
  const char *state_dir = getenv("VULTITAP_STATE_DIR");
  const char *catalog_path = NULL;
  const char *control_socket = NULL;
  const char *waiting_bin = NULL;
  const char *display_driver = NULL;
  uint16_t service_port = 0;
  bool empty_catalog = false;
  bool local_display = false;
  bool local_display_set = false;
  if (invite_mode || (argc >= 6 && strcmp(argv[argument], "--listen") == 0)) {
    uint16_t port = 0;
    const char *secret = getenv("VULTITAP_SESSION_SECRET");
    if (!parse_port_arg(argv[2], &port) ||
        (!invite_mode && (!secret || !*secret))) {
      fputs("use a port from 1 to 65535 and set VULTITAP_SESSION_SECRET for "
            "--listen\n",
            stderr);
      return EXIT_FAILURE;
    }
    config = (qlinq_endpoint_config_t){
        .bind_address_count = 1,
        .port = port,
        .security = {.certificate_file = argv[3], .private_key_file = argv[4]},
    };
    trust_arg = argv[5];
    if (invite_mode) {
      /* guests verify the server; private admission authenticates guests */
      config.security.allow_insecure_peer = true;
      config.idle_timeout_ms = 5000;
    } else {
      config.security.trust_store_file = argv[5];
      config.security.verify_peer = true;
      config.security.shared_secret = secret;
      config.security.shared_secret_size = strlen(secret);
    }
    argument = 6;
  }
  bool no_tui = false;
  const char *display_address = NULL;
  const char *multicast_group = getenv("VULTITAP_MULTICAST_GROUP");
  const char *multicast_port_env = getenv("VULTITAP_MULTICAST_PORT");
  const char *multicast_iface = getenv("VULTITAP_MULTICAST_INTERFACE");
  if (multicast_group && !*multicast_group) {
    multicast_group = NULL;
  }
  if (multicast_port_env && !*multicast_port_env) {
    multicast_port_env = NULL;
  }
  if (multicast_iface && !*multicast_iface) {
    multicast_iface = NULL;
  }
  const char *multicast_port_str = multicast_port_env;
  if (argument < argc && strcmp(argv[argument], "--no-tui") == 0) {
    no_tui = true;
    argument++;
  }
#else
  const char *catalog_path = NULL;
  bool empty_catalog = false;
#endif
  bool help = argc - argument == 1 && strcmp(argv[argument], "--help") == 0;
  const char *startup_app = NULL;
  if (!help) {
    while (argument < argc) {
      if (strcmp(argv[argument], "--select") == 0 && argument + 1 < argc &&
          !startup_app) {
        startup_app = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--catalog") == 0 &&
                 argument + 1 < argc) {
        catalog_path = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--empty-catalog") == 0) {
        empty_catalog = true;
        argument++;
      } else if (strcmp(argv[argument], "--service") == 0) {
        host.service_mode = true;
        argument++;
#ifdef VT_WITH_QLINQ
      } else if (strcmp(argv[argument], "--no-tui") == 0 && !no_tui) {
        no_tui = true;
        argument++;
      } else if (strcmp(argv[argument], "--state-dir") == 0 &&
                 argument + 1 < argc) {
        state_dir = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--port") == 0 && argument + 1 < argc) {
        if (!parse_port_arg(argv[argument + 1], &service_port)) {
          fputs("invalid --port value\n", stderr);
          return EXIT_FAILURE;
        }
        argument += 2;
      } else if (strcmp(argv[argument], "--control-socket") == 0 &&
                 argument + 1 < argc) {
        control_socket = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--local-display") == 0) {
        local_display = true;
        local_display_set = true;
        argument++;
      } else if (strcmp(argv[argument], "--no-local-display") == 0) {
        local_display = false;
        local_display_set = true;
        argument++;
      } else if (strcmp(argv[argument], "--waiting-bin") == 0 &&
                 argument + 1 < argc) {
        waiting_bin = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--display-driver") == 0 &&
                 argument + 1 < argc) {
        display_driver = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--bind") == 0 && argument + 1 < argc) {
        bind_address = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--advertise") == 0 &&
                 argument + 1 < argc) {
        advertise = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--tls-name") == 0 &&
                 argument + 1 < argc) {
        tls_name = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--multicast-group") == 0 &&
                 argument + 1 < argc) {
        multicast_group = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--multicast-port") == 0 &&
                 argument + 1 < argc) {
        multicast_port_str = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--multicast-interface") == 0 &&
                 argument + 1 < argc) {
        multicast_iface = argv[argument + 1];
        argument += 2;
#endif
      } else {
        break;
      }
    }
  }
  if (help || argument != argc) {
#ifdef VT_WITH_QLINQ
    fputs("usage: vultitap-host-qlinq [--listen|--listen-invites <port> <cert> "
          "<key> <trust>] [--state-dir <dir>] [--catalog <file>] "
          "[--empty-catalog] [--service] [--port <port>] "
          "[--control-socket <path>] [--local-display|--no-local-display] "
          "[--waiting-bin <path>] [--display-driver <name>] "
          "[--bind <ip>] [--advertise <ip>] [--tls-name <name>] "
          "[--multicast-group <ip>] [--multicast-port <port>] "
          "[--multicast-interface <ip>] [--no-tui] [--select <id>]\n",
          help ? stdout : stderr);
#else
    fputs("usage: vultitap-host [--catalog <file>] [--empty-catalog] "
          "[--service] [--select <id>]\n",
          help ? stdout : stderr);
#endif
    return help ? EXIT_SUCCESS : EXIT_FAILURE;
  }

#ifdef VT_WITH_QLINQ
  if (host.service_mode) {
    no_tui = true;
  }
  char err[256] = {0};
  int state_lock = -1;
  if (state_dir && *state_dir) {
    state_lock = vt_provision_lock_dir(state_dir, err, sizeof(err));
    if (state_lock < 0) {
      fprintf(stderr, "%s\n", err);
      return EXIT_FAILURE;
    }
    char saved[600];
    snprintf(saved, sizeof(saved), "%s/host.conf", state_dir);
    if (access(saved, R_OK) == 0 &&
        !vt_provision_load_profile(saved, &host.profile, err, sizeof(err))) {
      fprintf(stderr, "%s\n", err);
      return EXIT_FAILURE;
    }
  }
#define PROFILE_OVERRIDE(field, value)                                         \
  do {                                                                         \
    if ((value) && *(value))                                                   \
      snprintf(host.profile.field, sizeof(host.profile.field), "%s", (value)); \
  } while (0)
  PROFILE_OVERRIDE(bind_address, bind_address);
  PROFILE_OVERRIDE(advertise_address, advertise);
  PROFILE_OVERRIDE(tls_name, tls_name);
  PROFILE_OVERRIDE(catalog_path, catalog_path);
  PROFILE_OVERRIDE(control_socket, control_socket);
  PROFILE_OVERRIDE(waiting_bin, waiting_bin);
  PROFILE_OVERRIDE(display_driver, display_driver);
  PROFILE_OVERRIDE(default_app, startup_app);
#undef PROFILE_OVERRIDE
  if (service_port || config.port)
    host.profile.port = service_port ? service_port : config.port;
  if (local_display_set)
    host.profile.display_enabled = local_display;
  if (state_dir && *state_dir &&
      !vt_provision_init_dir(state_dir, &host.profile, err, sizeof(err))) {
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }
  bind_address =
      host.profile.bind_address[0] ? host.profile.bind_address : "127.0.0.1";
  advertise = host.profile.advertise_address;
  tls_name = host.profile.tls_name;
  catalog_path = host.profile.catalog_path;
  control_socket = host.profile.control_socket;
  local_display = host.profile.display_enabled;
  waiting_bin = host.profile.waiting_bin;
  display_driver = host.profile.display_driver;
  startup_app = host.profile.default_app[0] ? host.profile.default_app : NULL;

  /* auto-enable invite listener from provisioned identity when port is set */
  if (!config.port && host.profile.port && host.profile.cert_path[0] &&
      host.profile.key_path[0]) {
    invite_mode = true;
    config = (qlinq_endpoint_config_t){
        .bind_address_count = 1,
        .port = host.profile.port,
        .idle_timeout_ms = 5000,
        .security = {.certificate_file = host.profile.cert_path,
                     .private_key_file = host.profile.key_path,
                     .allow_insecure_peer = true},
    };
    trust_arg = host.profile.trust_path[0] ? host.profile.trust_path
                                           : host.profile.cert_path;
  }

  if (config.port) {
    if (!vt_net_valid_ip_address(bind_address)) {
      fprintf(stderr, "invalid bind address: %s\n", bind_address);
      return EXIT_FAILURE;
    }
    config.bind_addresses[0] = bind_address;
    if (invite_mode) {
      const char *adv = advertise && *advertise ? advertise : bind_address;
      if (!vt_invites_init(&host.invites, adv, config.port,
                           tls_name && *tls_name ? tls_name : adv, trust_arg)) {
        fputs("could not configure the invite address or public trust "
              "certificate\n",
              stderr);
        return EXIT_FAILURE;
      }
      char op_store[600] = {0};
      if (host.profile.state_dir[0]) {
        snprintf(op_store, sizeof(op_store), "%s/operators.conf",
                 host.profile.state_dir);
      }
      if (!vt_operators_init(
              &host.operators, op_store[0] ? op_store : NULL, adv, config.port,
              tls_name && *tls_name ? tls_name : adv, trust_arg)) {
        fputs("could not initialize operator trust store\n", stderr);
        return EXIT_FAILURE;
      }
      display_address = host.invites.profile.address;
      if (no_tui && !host.service_mode &&
          vt_net_is_loopback_address(bind_address)) {
        fprintf(stderr,
                "note: invite listener bound to %s; pass --bind <lan-ip> "
                "or set VULTITAP_BIND_ADDRESS for remote guests\n",
                bind_address);
      }
    } else {
      display_address = config.bind_addresses[0];
    }
  }
  if (multicast_group) {
    if (!config.port) {
      fputs("--multicast-group requires --listen or --listen-invites\n",
            stderr);
      return EXIT_FAILURE;
    }
    if (!*multicast_group || !vt_net_valid_multicast_address(multicast_group)) {
      fprintf(stderr, "invalid SSM multicast group address: %s\n",
              multicast_group);
      return EXIT_FAILURE;
    }
    uint16_t mport = 0;
    if (multicast_port_str) {
      if (!parse_port_arg(multicast_port_str, &mport)) {
        fprintf(stderr, "invalid multicast port: %s\n", multicast_port_str);
        return EXIT_FAILURE;
      }
    } else if (config.port < UINT16_MAX) {
      mport = (uint16_t)(config.port + 1);
    } else {
      fputs("specify --multicast-port when listener port is 65535\n", stderr);
      return EXIT_FAILURE;
    }
    if (mport == config.port) {
      fputs("multicast port must differ from the listener port\n", stderr);
      return EXIT_FAILURE;
    }
    const char *miface =
        multicast_iface ? multicast_iface : config.bind_addresses[0];
    if (!*miface || !vt_net_valid_interface_address(miface)) {
      fprintf(stderr, "invalid multicast interface address: %s\n", miface);
      return EXIT_FAILURE;
    }
    if (!vt_net_same_address_family(multicast_group, miface) ||
        !vt_net_same_address_family(multicast_group,
                                    config.bind_addresses[0])) {
      fputs("multicast group, interface, and bind address must use the same "
            "IP version\n",
            stderr);
      return EXIT_FAILURE;
    }
    config.group_delivery = (qlinq_group_delivery_config_t){
        .enabled = true,
        .group_address = multicast_group,
        .port = mport,
        .interface_address = miface,
    };
  } else if (multicast_port_str || multicast_iface) {
    fputs("--multicast-port and --multicast-interface require "
          "--multicast-group\n",
          stderr);
    return EXIT_FAILURE;
  }
#endif
  if (!install_signals()) {
    perror("sigaction");
    return EXIT_FAILURE;
  }
  setvbuf(stdout, NULL, _IOLBF, 0);

  vt_catalog_entry builtins[16];
  size_t builtin_count = vt_builtin_catalog_count;
  if (builtin_count >= 16) {
    return EXIT_FAILURE;
  }
  memcpy(builtins, vt_builtin_catalog, builtin_count * sizeof(*builtins));
  bool initial_catalog = false;
#ifdef VT_WITH_QLINQ
  initial_catalog = state_dir && *state_dir && catalog_path && *catalog_path &&
                    access(catalog_path, F_OK) != 0 && errno == ENOENT;
#endif
  bool seed =
      !empty_catalog && (initial_catalog || !catalog_path || !*catalog_path);
  host.catalog = vt_catalog_store_create(builtins, builtin_count, seed);
  if (!host.catalog) {
    fputs("could not initialize catalog store\n", stderr);
    return EXIT_FAILURE;
  }
#ifdef VT_WITH_QLINQ
  vt_catalog_store_set_storage_root(host.catalog, host.profile.storage_root);
  host.upload.fd = -1;
  if (host.profile.state_dir[0]) {
    snprintf(host.approved_path, sizeof(host.approved_path), "%s/approved.ini",
             host.profile.state_dir);
    char error[160] = {0};
    if (!vt_artifact_init(&host.artifacts, host.profile.state_dir, error,
                          sizeof(error))) {
      fprintf(stderr, "Helper uploads unavailable: %s\n", error);
      host.artifacts.root[0] = '\0';
    }
    vt_catalog_store_set_artifacts(host.catalog, &host.artifacts);
  }
#endif
  vt_catalog_store_allow_missing_observers(host.catalog, host.service_mode);
  if (catalog_path && *catalog_path) {
    char cerr[256] = {0};
    bool loaded =
        initial_catalog
            ? vt_catalog_store_save_file(host.catalog, catalog_path, cerr,
                                         sizeof(cerr))
            : vt_catalog_store_load_initial_file(host.catalog, catalog_path,
                                                 NULL, cerr, sizeof(cerr));
    if (!loaded) {
      fprintf(stderr, "catalog error: %s\n", cerr);
      if (!host.service_mode) {
        vt_catalog_store_destroy(host.catalog);
        return EXIT_FAILURE;
      }
    }
  }
  vt_catalog_store_allow_missing_observers(host.catalog, false);
  vt_catalog_store_set_path(host.catalog, catalog_path);
  vt_session *session = vt_session_create(NULL, 0);
  if (!session) {
    vt_catalog_store_destroy(host.catalog);
    fputs("could not allocate session\n", stderr);
    return EXIT_FAILURE;
  }
  host.session = session;
  int status = EXIT_FAILURE;
#ifdef VT_WITH_QLINQ
  if (host.artifacts.root[0]) {
    host.artifact_checker = vt_artifact_checker_open(&host.artifacts);
    if (!host.artifact_checker) {
      fputs("Could not start artifact verifier.\n", stderr);
      goto done;
    }
    vt_catalog_store_set_checker(host.catalog, host.artifact_checker);
  }
#endif
  vt_catalog_store_bind_session(host.catalog, session);
#ifdef VT_WITH_QLINQ
  if (config.port) {
    if (!configure_app_thread(&host)) {
      goto done;
    }
    host.context = qlinq_context_create(NULL);
    if (host.context) {
      if (invite_mode && host.artifacts.root[0]) {
        host.upload = (vt_app_upload){.store = &host.artifacts,
                                      .approved_path = host.approved_path,
                                      .fd = -1};
        host.network = vt_net_host_open_provisioned(
            host.context, &config, session, &host.invites, vt_app_upload_handle,
            &host.upload);
      } else if (invite_mode)
        host.network = vt_net_host_open_invites(host.context, &config, session,
                                                &host.invites);
      else
        host.network = vt_net_host_open(host.context, &config, session);
    }
    if (!host.network) {
      fputs("could not open QLINQ listener\n", stderr);
      goto done;
    }
    if (invite_mode) {
      host.invites.app_profile = invite_profile;
      host.invites.profile_context = &host;
      vt_net_host_set_operators(host.network, &host.operators, on_admin_request,
                                &host);
    }
    const char *trace = getenv("VULTITAP_TRACE_FILE");
    if (trace && *trace) {
      int trace_fd =
          open(trace, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
      host.trace = trace_fd >= 0 ? fdopen(trace_fd, "w") : NULL;
      if (!host.trace) {
        if (trace_fd >= 0) {
          close(trace_fd);
        }
        perror(trace);
        goto done;
      }
      vt_net_host_set_trace(host.network, host.trace);
    }
    const char *video_fps = getenv("VULTITAP_VIDEO_FPS");
    if (video_fps && *video_fps && !set_video_fps(host.network, video_fps)) {
      goto done;
    }
  }
  if (local_display) {
    vt_display_config dcfg = {.enabled = true};
    if (waiting_bin) {
      snprintf(dcfg.waiting_bin, sizeof(dcfg.waiting_bin), "%s", waiting_bin);
    }
    if (display_driver) {
      snprintf(dcfg.display_driver, sizeof(dcfg.display_driver), "%s",
               display_driver);
    }
    if (host.profile.state_dir[0]) {
      snprintf(dcfg.state_dir, sizeof(dcfg.state_dir), "%s",
               host.profile.state_dir);
    }
    host.display = vt_display_create(&dcfg);
  }
  host.approved = vt_catalog_store_create(builtins, builtin_count, false);
  if (!host.approved) {
    fputs("could not initialize approved definitions store\n", stderr);
    goto done;
  }
  vt_catalog_store_allow_missing_observers(host.approved, true);
  if (host.profile.state_dir[0]) {
    vt_catalog_store_set_artifacts(host.approved, &host.artifacts);
    vt_catalog_store_set_checker(host.approved, host.artifact_checker);
  }
  host.control_env = (vt_control_env){
      .session = session,
      .catalog = host.catalog,
      .approved = host.approved,
      .artifacts = host.artifacts.root[0] ? &host.artifacts : NULL,
      .approved_path = host.approved_path,
      .profile = &host.profile,
      .network = host.network,
      .invites = invite_mode ? &host.invites : NULL,
      .operators = invite_mode ? &host.operators : NULL,
      .display = host.display,
      .start_checkpoint = tui_start_checkpoint,
      .on_select_started = on_control_select,
      .on_shutdown = on_control_shutdown,
      .context = &host,
  };
  if (control_socket && *control_socket) {
    host.control_server = vt_control_server_open(control_socket);
    if (!host.control_server) {
      fprintf(stderr, "could not open control socket: %s\n", control_socket);
      goto done;
    }
  }
#endif
  bool startup_ok = true;
  if (startup_app) {
    vt_select_result sel = vt_session_select(session, startup_app);
    startup_ok = report_select(session, startup_app, sel);
#ifdef VT_WITH_QLINQ
    if (startup_ok && sel == VT_SELECT_OK) {
      apply_app_observer(&host, startup_app);
    }
#endif
    if (!startup_ok && host.service_mode) {
      /* in service mode a failed default app leaves management available */
      startup_ok = true;
    }
  }
  if (startup_ok) {
#ifdef VT_WITH_QLINQ
    if (host.network && !no_tui) {
      vt_host_tui_config tui_cfg = {
          .session = session,
          .catalog = host.catalog,
          .network = host.network,
          .invites = invite_mode ? &host.invites : NULL,
          .address = display_address,
          .bind_address = config.bind_addresses[0],
          .port = config.port,
          .invite_mode = invite_mode,
          .start_checkpoint = tui_start_checkpoint,
          .on_select_started = on_control_select,
          .context = &host,
      };
      host.tui = vt_host_tui_open(&tui_cfg);
    }
    if (host.service_mode) {
      printf("ready (port=%u)\n", (unsigned)config.port);
      fflush(stdout);
    }
#endif
    status = run(&host);
  }
#ifdef VT_WITH_QLINQ
done:
  vt_host_tui_close(host.tui);
  vt_control_server_close(host.control_server);
  vt_display_destroy(host.display, host.network);
  if (host.fatal_error[0]) {
    fprintf(stderr, "%s\n", host.fatal_error);
  }
  vt_net_host_close(host.network);
  vt_app_upload_reset(&host.upload);
  vt_artifact_checker_close(host.artifact_checker);
  if (host.trace) {
    fclose(host.trace);
  }
  if (host.context) {
    qlinq_context_destroy(host.context);
  }
  vt_catalog_store_destroy(host.approved);
  vt_operators_clear(&host.operators);
  vt_invites_clear(&host.invites);
#endif
  vt_session_destroy(session);
  vt_catalog_store_destroy(host.catalog);
#ifdef VT_WITH_QLINQ
  vt_wake_close(&host.app_wake);
  if (state_lock >= 0)
    close(state_lock);
#endif
  return status;
}
