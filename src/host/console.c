#define _POSIX_C_SOURCE 200809L

#include "host/console.h"
#include "ipc/wire.h"
#include "platform/json.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *next_token(char **cursor, const char *delim) {
  if (!cursor || !*cursor) {
    return NULL;
  }
  char *p = *cursor;
  p += strspn(p, delim);
  if (!*p) {
    *cursor = p;
    return NULL;
  }
  size_t len = strcspn(p, delim);
  char *next = p + len;
  if (*next) {
    *next++ = '\0';
  }
  *cursor = next;
  return p;
}

static char *rest_trimmed(char **cursor) {
  if (!cursor || !*cursor) {
    return NULL;
  }
  char *p = *cursor;
  p += strspn(p, " \t\r\n");
  size_t len = strcspn(p, "\r\n");
  while (len && (p[len - 1] == ' ' || p[len - 1] == '\t')) {
    len--;
  }
  p[len] = '\0';
  *cursor = p + len;
  return len ? p : NULL;
}

static void issue_invite(vt_host_runtime *host, const char *role, char **cursor,
                         const char *space) {
  const char *app = next_token(cursor, space);
  const char *path = next_token(cursor, space);
  const char *hint = next_token(cursor, space);
  bool player = role && !strcmp(role, "player");
  uint8_t seat = 0;
  if (hint && hint[0] >= '1' && hint[0] <= '0' + VT_MAX_ENDPOINTS &&
      hint[1] == '\0') {
    seat = (uint8_t)(hint[0] - '0');
  }
  if (!role || (!player && strcmp(role, "watch")) || !app || !path ||
      (hint && (!player || !seat || next_token(cursor, space)))) {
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
                                  player, seat, path, vt_ipc_now())) {
    fputs("could not issue invite for the requested app or write a new file\n",
          stderr);
    return;
  }
  printf("wrote %s invite to %s\n", role, path);
}

static void checkpoint_app(vt_host_runtime *host, char *path, bool load) {
  if (!path || !*path) {
    fprintf(stderr, "usage: %s-state <path>\n", load ? "load" : "save");
    return;
  }
  vt_host_begin_checkpoint(host, path, load);
}

static void print_stats(const vt_host_runtime *host) {
  vt_net_host_info info;
  vt_net_host_get_info(host->network, &info);
  const vt_net_delivery_stats *stats = &info.delivery;
  printf("{\"multicast\":%s,\"group\":",
         stats->multicast_enabled ? "true" : "false");
  (void)vt_json_fputs(stdout, stats->group_address);
  printf(",\"port\":%u,\"interface\":", (unsigned)stats->group_port);
  (void)vt_json_fputs(stdout, stats->interface_address);
  printf(",\"group_packets_sent\":%" PRIu64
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
         stats->publish_blocked_quic_datagram_queue,
         stats->publish_blocked_cwnd, stats->publish_blocked_sent_cache,
         stats->publish_expired_before_wire, stats->obsolete_repairs_dropped,
         info.adapt_enabled ? "true" : "false", info.adapt_level,
         info.adapt_step_downs, info.adapt_recoveries, info.video_fps_cap);
}

static void print_participants(const vt_host_runtime *host) {
  vt_net_host_info info;
  vt_net_host_get_info(host->network, &info);
  for (size_t i = 0; i < info.roster.count; i++) {
    const vt_net_participant *p = &info.roster.entries[i];
    printf("{\"member_id\":%" PRIu32 ",\"online\":%s,\"seat\":%u,\"name\":",
           p->member_id, p->online ? "true" : "false", (unsigned)p->seat);
    (void)vt_json_fputs(stdout, p->nickname);
    printf(",\"rtt_ms\":%" PRId32 ",\"has_quality\":%s,\"fps\":%.1f"
           ",\"max_freeze_ms\":%u,\"freezes\":%u,\"audio_gaps\":%u"
           ",\"video_dropped\":%u,\"quality\":\"%s\"}\n",
           p->rtt_ms, p->has_quality ? "true" : "false",
           (double)p->fps_tenths / 10.0, (unsigned)p->max_freeze_ms,
           (unsigned)p->freeze_count, (unsigned)p->audio_gaps,
           (unsigned)p->video_dropped, vt_net_quality_label(p));
  }
  puts("end participants");
}

bool vt_host_console_run(vt_host_runtime *host, char *line) {
  vt_session *session = host->session;
  const char *space = " \t\r\n";
  char *cursor = line;
  const char *command = next_token(&cursor, space);
  if (!command) {
    return true;
  }
  bool load = strcmp(command, "load-state") == 0;
  if (load || strcmp(command, "save-state") == 0) {
    checkpoint_app(host, rest_trimmed(&cursor), load);
    return true;
  }
  const char *argument = next_token(&cursor, space);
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
             !next_token(&cursor, space)) {
    vt_select_result res = vt_session_select_begin(session, argument);
    if (res == VT_SELECT_OK || res == VT_SELECT_PENDING) {
      vt_host_on_select_started(host, argument, NULL);
    }
    vt_host_report_select(session, argument, res);
  } else if ((strcmp(command, "stop-app") == 0 ||
              strcmp(command, "unload") == 0) &&
             !argument) {
    if (vt_session_unload(session)) {
      if (host->display) {
        vt_display_stop_observer(host->display, host->network);
      }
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
      tok = next_token(&cursor, space);
    }
    if (vt_session_reconfigure(session, cfg)) {
      printf("reconfigured %s\n", argument);
    } else {
      fputs("active app rejected or does not support reconfigure\n", stderr);
    }
  } else if (host->network && strcmp(command, "stats") == 0 && !argument) {
    print_stats(host);
  } else if (host->network && strcmp(command, "participants") == 0 &&
             !argument) {
    print_participants(host);
  } else if (host->network && strcmp(command, "video-fps") == 0 && argument &&
             !next_token(&cursor, space)) {
    vt_host_set_video_fps(host->network, argument);
  } else if (host->network && strcmp(command, "release-seat") == 0 &&
             argument && !next_token(&cursor, space)) {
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
    char *name = rest_trimmed(&cursor);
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
    uint64_t now_ns = vt_ipc_now();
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
             !next_token(&cursor, space)) {
    char *end;
    unsigned long id = strtoul(argument, &end, 10);
    if (argument[0] < '0' || argument[0] > '9' || *end || !id ||
        id > UINT32_MAX ||
        !vt_invites_revoke_id(&host->invites, (uint32_t)id, vt_ipc_now())) {
      fputs("invite is unavailable or no longer active\n", stderr);
    } else {
      puts("invite revoked");
    }
  } else if (host->invites.profile.port && strcmp(command, "invite") == 0) {
    issue_invite(host, argument, &cursor, space);
  } else if (host->invites.profile.port &&
             strcmp(command, "revoke-invite") == 0 && argument &&
             !next_token(&cursor, space)) {
    if (vt_invites_revoke(&host->invites, argument, vt_ipc_now())) {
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
             argument && !next_token(&cursor, space)) {
    char *end;
    unsigned long id = strtoul(argument, &end, 10);
    if (argument[0] < '0' || argument[0] > '9' || *end || !id ||
        id > UINT32_MAX ||
        !vt_net_host_remove_member(host->network, (uint32_t)id)) {
      fputs("member not found\n", stderr);
    } else {
      printf("removed member %lu\n", id);
    }
  } else if ((strcmp(command, "stop") == 0 ||
              strcmp(command, "shutdown") == 0) &&
             !argument) {
    return false;
  } else {
    if (host->network) {
      fputs("commands: list, select <id>, stop-app, reconfigure <kv>, "
            "save-state <path>, load-state <path>, video-fps <0-120>, stats, "
            "participants, release-seat <seat>, nickname <id> <name>, invites, "
            "invite watch|player <app-or-> <file> [seat], revoke-invite "
            "<file>, revoke-invite-id <id>, members, remove-member <id>, "
            "stop\n",
            stderr);
      return true;
    }
    fputs("commands: list, select <id>, stop-app, save-state <path>, "
          "load-state <path>, stop\n",
          stderr);
  }
  return true;
}
