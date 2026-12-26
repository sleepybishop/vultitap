#define _POSIX_C_SOURCE 200809L

#include "host/session.h"

#ifdef VT_WITH_QLINQ
#include "apps/nds/nds_test.h"
#ifdef VT_WITH_NDS
#include "apps/nds/nds.h"
#endif
#include "apps/rover.h"
#include "fabric/invite.h"
#include "fabric/qlinq_session.h"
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
  char checkpoint_path[256];
  char fatal_error[160];
  bool checkpoint_load;
#ifdef VT_WITH_QLINQ
  qlinq_context_t *context;
  vt_net_host *network;
  vt_rover_config rover;
  vt_stream_source *rover_streams;
  vt_stream_source *nds_streams;
#ifdef VT_WITH_NDS
  vt_nds_status nds_status;
  bool save_failed;
#endif
  vt_invites invites;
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
    const char *active = vt_session_status(session).app_id;
    size_t count;
    const vt_catalog_entry *catalog = vt_session_catalog(session, &count);
    for (size_t index = 0; index < count; index++) {
      const char *id = catalog[index].id;
      printf("%s%s\n", id,
             active && strcmp(id, active) == 0 ? " (active)" : "");
    }
  } else if (strcmp(command, "select") == 0 && argument &&
             !strtok(NULL, space)) {
    report_select(session, argument,
                  vt_session_select_begin(session, argument));
#ifdef VT_WITH_QLINQ
  } else if (host->network && strcmp(command, "rover") == 0) {
    if (!argument || strtok(NULL, space) ||
        !vt_rover_set_mode(&host->rover, argument)) {
      fputs("usage: rover both|raw|front|renamed|empty\n", stderr);
    } else {
      printf("rover mode %s\n", argument);
    }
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
  } else if (strcmp(command, "stop") == 0 && !argument) {
    return false;
  } else {
#ifdef VT_WITH_QLINQ
    if (host->invites.profile.port) {
      fputs("commands: list, select <id>, save-state <path>, load-state "
            "<path>, video-fps <0-120>, rover <mode>, stats, participants, "
            "release-seat <seat>, nickname <id> <name>, invites, invite "
            "watch|player <app-or-> <file> [seat], "
            "revoke-invite <file>, revoke-invite-id <id>, members, "
            "remove-member <id>, stop\n",
            stderr);
      return true;
    }
    if (host->network) {
      fputs("commands: list, select <id>, save-state <path>, load-state "
            "<path>, video-fps <0-120>, rover <mode>, stats, participants, "
            "release-seat <seat>, nickname <id> <name>, stop\n",
            stderr);
      return true;
    }
#endif
    fputs("commands: list, select <id>, save-state <path>, load-state <path>, "
          "stop\n",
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
  char line[256];
  size_t length = 0;
  bool bad_line = false;
  struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};

  char bytes[256];
  ssize_t index = 0, count = 0;
  bool console_closed = false;
  while (!stop_requested) {
    const char *id;
    vt_select_result selected;
    if (vt_session_select_take(session, &id, &selected)) {
#ifdef VT_WITH_QLINQ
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
#if defined(VT_WITH_QLINQ) && defined(VT_WITH_NDS)
    if (host->tui && !vt_session_status(session).switching) {
      unsigned notices = atomic_exchange(&host->nds_status.notices, 0);
      host->save_failed |=
          (notices & (VT_NDS_SAVE_FAILED | VT_NDS_SAVE_RECOVERED)) != 0;
      if (notices & VT_NDS_SAVE_FAILED)
        vt_host_tui_toast(host->tui, true,
                          "DS save failed. Progress could not be written.");
      else if (notices & VT_NDS_SAVE_RECOVERED)
        vt_host_tui_toast(host->tui, true,
                          "DS save failed. See the .srm.recovery file in the "
                          "save directory.");
      else if (notices & VT_NDS_SAVE_UNAVAILABLE)
        vt_host_tui_toast(host->tui, true,
                          "DS saves unavailable. Check the save directory and "
                          "existing file.");
    }
#endif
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
    if (console_closed && !console_pending) {
      return EXIT_SUCCESS;
    }
    uint64_t now_ns = monotonic_ns();
#ifdef VT_WITH_QLINQ
    uint64_t input_wake = host->network
                              ? vt_net_host_expire_inputs(host->network, now_ns)
                              : UINT64_MAX;
    uint64_t tui_wake =
        host->tui ? vt_host_tui_draw(host->tui, now_ns) : UINT64_MAX;
#endif
    uint64_t wake_ns;
    if (vt_session_step(session, now_ns, &wake_ns) != 0) {
#ifdef VT_WITH_QLINQ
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
      struct pollfd fds[2];
      size_t nfds = 0;
      int app_idx = -1, in_idx = -1;
      if (host->app_wake.read_fd >= 0) {
        app_idx = (int)nfds;
        fds[nfds++] =
            (struct pollfd){.fd = host->app_wake.read_fd, .events = POLLIN};
      }
      if (!pause_console && !console_closed) {
        in_idx = (int)nfds;
        fds[nfds++] = (struct pollfd){.fd = STDIN_FILENO, .events = POLLIN};
      }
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
      ready = in_idx >= 0 && fds[in_idx].revents != 0 ? 1 : 0;
    } else
#endif
    {
      ready = poll(&input, 1, poll_timeout(monotonic_ns(), wake_ns));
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
#if defined(VT_WITH_QLINQ) && defined(VT_WITH_NDS)
  atomic_init(&host.nds_status.notices, 0);
#endif
#ifdef VT_WITH_QLINQ
  host.app_wake = (vt_wake){-1, -1};
  qlinq_endpoint_config_t config = {0};
  bool invite_mode =
      argc >= 6 && strcmp(argv[argument], "--listen-invites") == 0;
  const char *trust_arg = NULL;
  const char *bind_address = getenv("VULTITAP_BIND_ADDRESS");
  const char *advertise = getenv("VULTITAP_INVITE_ADDRESS");
  const char *tls_name = getenv("VULTITAP_TLS_SERVER_NAME");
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
#endif
#ifdef VT_WITH_QLINQ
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
#endif
  bool help = argc - argument == 1 && strcmp(argv[argument], "--help") == 0;
  const char *startup_app = NULL;
  if (!help) {
    while (argument < argc) {
      if (strcmp(argv[argument], "--select") == 0 && argument + 1 < argc &&
          !startup_app) {
        startup_app = argv[argument + 1];
        argument += 2;
#ifdef VT_WITH_QLINQ
      } else if (strcmp(argv[argument], "--no-tui") == 0 && !no_tui) {
        no_tui = true;
        argument++;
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
          "<key> <trust>] [--bind <ip>] [--advertise <ip>] [--tls-name <name>] "
          "[--multicast-group <ip>] [--multicast-port <port>] "
          "[--multicast-interface <ip>] [--no-tui] [--select <id>]\n",
          help ? stdout : stderr);
#else
    fputs("usage: vultitap-host [--select <id>]\n", help ? stdout : stderr);
#endif
    return help ? EXIT_SUCCESS : EXIT_FAILURE;
  }
#ifdef VT_WITH_QLINQ
  if (config.port) {
    if (!bind_address || !*bind_address) {
      bind_address = "127.0.0.1";
    }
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
      display_address = host.invites.profile.address;
      if (no_tui && vt_net_is_loopback_address(bind_address)) {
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
  const vt_catalog_entry *entries = vt_builtin_catalog;
  size_t count = vt_builtin_catalog_count;
#ifdef VT_WITH_QLINQ
  vt_catalog_entry catalog[16];
  if (count >= sizeof(catalog) / sizeof(*catalog))
    return EXIT_FAILURE;
  memcpy(catalog, entries, count * sizeof(*entries));
  entries = catalog;
#ifdef VT_WITH_SNES
  extern const vt_app_ops_v1 vt_snes_ops;
  const char *ids[] = {"snes", "snes-2", "snes-3"};
  if (count + sizeof(ids) / sizeof(*ids) > sizeof(catalog) / sizeof(*catalog)) {
    return EXIT_FAILURE;
  }
  const char *core = getenv("VULTITAP_SNES_CORE");
  const char *roms[] = {
      getenv("VULTITAP_SNES_ROM"),
      getenv("VULTITAP_SNES_ROM_2"),
      getenv("VULTITAP_SNES_ROM_3"),
  };
  const char *states[] = {
      getenv("VULTITAP_SNES_STATE"),
      getenv("VULTITAP_SNES_STATE_2"),
      getenv("VULTITAP_SNES_STATE_3"),
  };
  const char *multitap_names[] = {
      "VULTITAP_SNES_MULTITAP",
      "VULTITAP_SNES_MULTITAP_2",
      "VULTITAP_SNES_MULTITAP_3",
  };
  for (size_t i = 0; i < sizeof(roms) / sizeof(*roms); i++) {
    bool multitap = false;
    const char *mt = getenv(multitap_names[i]);
    if (mt && *mt) {
      if (strcmp(mt, "1") == 0) {
        multitap = true;
      } else if (strcmp(mt, "0") != 0) {
        fprintf(stderr, "%s must be 0 or 1\n", multitap_names[i]);
        return EXIT_FAILURE;
      }
    }
    if (core && *core && roms[i] && *roms[i]) {
      catalog[count++] = (vt_catalog_entry){
          .id = ids[i],
          .ops = &vt_snes_ops,
          .config = {.width = 256,
                     .height = 224,
                     .core_path = core,
                     .rom_path = roms[i],
                     .state_path = states[i],
                     .multitap = multitap},
      };
    }
  }
#endif
  if (config.port) {
    atomic_init(&host.rover.mode, 0);
    host.rover_streams = vt_stream_source_create();
    host.nds_streams = vt_stream_source_create();
    if (!host.rover_streams || !host.nds_streams ||
        count + 2 > sizeof(catalog) / sizeof(*catalog)) {
      vt_stream_source_destroy(host.rover_streams);
      vt_stream_source_destroy(host.nds_streams);
      return EXIT_FAILURE;
    }
    catalog[count++] = (vt_catalog_entry){
        .id = "rover",
        .ops = &vt_rover_ops,
        .config = {.streams = host.rover_streams, .options = &host.rover}};
    catalog[count++] =
        (vt_catalog_entry){.id = "nds-test",
                           .ops = &vt_nds_test_ops,
                           .config = {.streams = host.nds_streams}};
#ifdef VT_WITH_NDS
    const char *nds_core = getenv("VULTITAP_NDS_CORE");
    const char *nds_rom = getenv("VULTITAP_NDS_ROM");
    const char *nds_state = getenv("VULTITAP_NDS_STATE");
    if (nds_core && *nds_core && nds_rom && *nds_rom &&
        count < sizeof(catalog) / sizeof(*catalog)) {
      catalog[count++] = (vt_catalog_entry){
          .id = "nds",
          .ops = &vt_nds_ops,
          .config = {.core_path = nds_core,
                     .rom_path = nds_rom,
                     .state_path = nds_state,
                     .streams = host.nds_streams,
                     .options = &host.nds_status},
      };
    }
#endif
  }
#endif
  vt_session *session = vt_session_create(entries, count);
  if (!session) {
#ifdef VT_WITH_QLINQ
    vt_stream_source_destroy(host.rover_streams);
    vt_stream_source_destroy(host.nds_streams);
#endif
    fputs("could not allocate session\n", stderr);
    return EXIT_FAILURE;
  }
  host.session = session;
  int status = EXIT_FAILURE;
#ifdef VT_WITH_QLINQ
  if (config.port) {
    if (!configure_app_thread(&host)) {
      goto done;
    }
    host.context = qlinq_context_create(NULL);
    if (host.context) {
      host.network = invite_mode
                         ? vt_net_host_open_invites(host.context, &config,
                                                    session, &host.invites)
                         : vt_net_host_open(host.context, &config, session);
    }
    if (!host.network) {
      fputs("could not open QLINQ listener\n", stderr);
      goto done;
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
#endif
  if (!startup_app || report_select(session, startup_app,
                                    vt_session_select(session, startup_app))) {
#ifdef VT_WITH_QLINQ
    if (host.network && !no_tui) {
      vt_host_tui_config tui_cfg = {
          .session = session,
          .network = host.network,
          .invites = invite_mode ? &host.invites : NULL,
          .address = display_address,
          .bind_address = config.bind_addresses[0],
          .port = config.port,
          .invite_mode = invite_mode,
          .start_checkpoint = tui_start_checkpoint,
          .context = &host,
      };
      host.tui = vt_host_tui_open(&tui_cfg);
    }
#endif
    status = run(&host);
  }
#ifdef VT_WITH_QLINQ
done:
  vt_host_tui_close(host.tui);
  if (host.fatal_error[0]) {
    fprintf(stderr, "%s\n", host.fatal_error);
  }
  vt_net_host_close(host.network);
  if (host.trace) {
    fclose(host.trace);
  }
  if (host.context) {
    qlinq_context_destroy(host.context);
  }
  vt_invites_clear(&host.invites);
#endif
  vt_session_destroy(session);
#if defined(VT_WITH_QLINQ) && defined(VT_WITH_NDS)
  if (host.save_failed || (atomic_load(&host.nds_status.notices) &
                           (VT_NDS_SAVE_FAILED | VT_NDS_SAVE_RECOVERED)))
    status = EXIT_FAILURE;
#endif
#ifdef VT_WITH_QLINQ
  vt_stream_source_destroy(host.rover_streams);
  vt_stream_source_destroy(host.nds_streams);
  vt_wake_close(&host.app_wake);
#endif
  return status;
}
