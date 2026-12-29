#define _XOPEN_SOURCE 700

#include "admin/client.h"
#include "apps/app.h"
#include "fabric/invite.h"
#include "launcher/dispatch.h"
#include "launcher/hosts.h"
#include "launcher/join_client.h"
#include "launcher/json_read.h"
#include "launcher/manage.h"
#include "launcher/run_here.h"
#include "platform/json.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <openssl/crypto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(FILE *out) {
  fputs("usage:\n"
        "  vultitap [--config-dir <dir>] <command> [options]\n"
        "\n"
        "local device:\n"
        "  run <shortcut.ini> [options]        run a trusted local app on this "
        "device\n"
        "  open <VT1|file.vti|--invite-fd N> [--remember <host>] [--client "
        "<name|path>] [--detach] [-- args...]\n"
        "  return <host> [--client <name|path>] [--detach] [-- args...]\n"
        "  forget-return <host> [--json]\n"
        "  contact-add <VTC1|file.vtc> [--name <name>] [--json]\n"
        "  forget-contact <host> [--json]\n"
        "  request-join <host|VTC1|file.vtc> [--play|--watch] [--name <nick>] "
        "[--timeout <sec>] [--remember] [--client <name|path>] [-- args...]\n"
        "\n"
        "paired hosts:\n"
        "  pair <VTA1|file.vtp> [--name <name>] [--json]\n"
        "  hosts [--offline] [--json]\n"
        "  forget <host> [--json]\n"
        "  status <host> [--json]\n"
        "  apps <host> [--json]\n"
        "  run-on <host> <app-id> [--observer <id|none>] [--replace] [--json]\n"
        "  play <host> [app-id] [--seat 1..4] [--client <name|path>] "
        "[--replace] [--detach] [-- args...]\n"
        "  watch <host> [app-id] [--client <name|path>] [--replace] [--detach] "
        "[-- args...]\n"
        "  stop <host> [--json]\n"
        "  message <host> <payload> [--json]\n"
        "  shutdown <host> [--json]\n"
        "  observer <host> <attach <id>|stop> [--json]\n"
        "  invite <host> [watch|player] [app-or--] [--seat 1..4] [--nick <n>] "
        "[--ttl <sec>] [--out <file.vti>] [--json]\n"
        "  invites <host> [--json]\n"
        "  revoke-invite <host> <id> [--json]\n"
        "  members <host> [--json]\n"
        "  release-seat <host> <member-id> [--json]\n"
        "  remove-member <host> <member-id> [--json]\n"
        "  contact <host> [--out <file.vtc>] [--json]\n"
        "  join-requests <host> [on [port] | off] [--json]\n"
        "  approve <host> <req-id> [watch|player] [--json]\n"
        "  decline <host> <req-id> [--json]\n",
        out);
}

static bool parse_u32_range(const char *s, uint32_t min_v, uint32_t max_v,
                            uint32_t *out) {
  if (!s || !*s) {
    return false;
  }
  for (const char *p = s; *p; p++) {
    if (*p < '0' || *p > '9') {
      return false;
    }
  }
  errno = 0;
  char *end = NULL;
  unsigned long val = strtoul(s, &end, 10);
  if (errno != 0 || !end || *end != '\0' || val < min_v || val > max_v) {
    return false;
  }
  *out = (uint32_t)val;
  return true;
}

static bool prompt_replace(void *ctx, const char *running_app,
                           const char *next_app) {
  (void)ctx;
  if (!isatty(STDIN_FILENO)) {
    return false;
  }
  fprintf(stderr,
          "Another app '%s' is currently running. Replace it with '%s'? "
          "[y/N]: ",
          running_app, next_app);
  fflush(stderr);
  char buf[32];
  if (!fgets(buf, sizeof(buf), stdin)) {
    return false;
  }
  return buf[0] == 'y' || buf[0] == 'Y';
}

static void print_json_err(const char *err, bool displaced_declined) {
  fputs("{\"ok\":false,\"error\":", stdout);
  vt_json_fputs(stdout, err ? err : "failed");
  if (displaced_declined) {
    fputs(",\"displaced_declined\":true", stdout);
  }
  fputs("}\n", stdout);
}

static int report_err(bool json_out, const char *err, bool displaced_declined) {
  if (json_out) {
    print_json_err(err, displaced_declined);
  } else {
    fprintf(stderr, "%s\n", err && *err ? err : "command failed");
  }
  return EXIT_FAILURE;
}

static int cmd_run(int argc, char *argv[]) {
  vt_run_here_spec spec = {0};
  vt_run_here_options opts = {.confirm_replace = prompt_replace};
  const char *shortcut_path = NULL;
  const char *cli_app = NULL;
  const char *cli_helper = NULL;
  const char *cli_profile = NULL;
  const char *cli_configs[VT_RUN_HERE_MAX_CONFIGS];
  size_t cli_config_count = 0;
  bool json_out = false;

  for (int i = 0; i < argc; i++) {
    const char *a = argv[i];
    if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
      usage(stdout);
      return EXIT_SUCCESS;
    } else if (!strcmp(a, "--state-dir") && i + 1 < argc) {
      opts.state_dir = argv[++i];
    } else if (!strcmp(a, "--host-bin") && i + 1 < argc) {
      opts.host_bin = argv[++i];
    } else if (!strcmp(a, "--app") && i + 1 < argc) {
      cli_app = argv[++i];
    } else if (!strcmp(a, "--helper") && i + 1 < argc) {
      cli_helper = argv[++i];
    } else if (!strcmp(a, "--profile") && i + 1 < argc) {
      cli_profile = argv[++i];
    } else if (!strcmp(a, "--observer") && i + 1 < argc) {
      opts.observer_override = argv[++i];
    } else if (!strcmp(a, "--config") && i + 1 < argc) {
      if (cli_config_count >= VT_RUN_HERE_MAX_CONFIGS) {
        return report_err(json_out, "too many --config entries", false);
      }
      cli_configs[cli_config_count++] = argv[++i];
    } else if (!strcmp(a, "--port") && i + 1 < argc) {
      uint32_t port = 0;
      if (!parse_u32_range(argv[++i], 1, 65535, &port)) {
        return report_err(json_out, "invalid --port (expected 1..65535)",
                          false);
      }
      opts.port = (uint16_t)port;
    } else if (!strcmp(a, "--bind") && i + 1 < argc) {
      opts.bind_address = argv[++i];
    } else if (!strcmp(a, "--advertise") && i + 1 < argc) {
      opts.advertise_address = argv[++i];
    } else if (!strcmp(a, "--tls-name") && i + 1 < argc) {
      opts.tls_name = argv[++i];
    } else if (!strcmp(a, "--display")) {
      opts.display = true;
    } else if (!strcmp(a, "--display-driver") && i + 1 < argc) {
      opts.display_driver = argv[++i];
    } else if (!strcmp(a, "--replace") || !strcmp(a, "--yes")) {
      opts.replace = true;
    } else if (!strcmp(a, "--set-default")) {
      opts.set_default = true;
    } else if (!strcmp(a, "--json")) {
      json_out = true;
    } else if (a[0] != '-' && !shortcut_path) {
      shortcut_path = a;
    } else {
      fprintf(stderr, "unknown or incomplete option: %s\n", a);
      usage(stderr);
      return EXIT_FAILURE;
    }
  }

  char err[512] = {0};
  if (shortcut_path &&
      !vt_run_here_load_shortcut(shortcut_path, &spec, err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (cli_app) {
    snprintf(spec.app_id, sizeof(spec.app_id), "%s", cli_app);
  }
  if (cli_helper) {
    char resolved[PATH_MAX];
    const char *src = realpath(cli_helper, resolved) ? resolved : cli_helper;
    size_t slen = strlen(src);
    if (slen >= sizeof(spec.helper_path)) {
      return report_err(json_out, "helper path too long", false);
    }
    memcpy(spec.helper_path, src, slen + 1);
  }
  if (cli_profile) {
    snprintf(spec.profile, sizeof(spec.profile), "%s", cli_profile);
  }
  for (size_t i = 0; i < cli_config_count; i++) {
    if (spec.config_count >= VT_RUN_HERE_MAX_CONFIGS) {
      return report_err(json_out, "too many config entries", false);
    }
    const char *kv = cli_configs[i];
    if (!strchr(kv, '=')) {
      return report_err(json_out, "--config requires key=value", false);
    }
    if (!strncmp(kv, "config.", 7)) {
      snprintf(spec.configs[spec.config_count++], sizeof(spec.configs[0]), "%s",
               kv);
    } else {
      snprintf(spec.configs[spec.config_count++], sizeof(spec.configs[0]),
               "config.%s", kv);
    }
  }
  if (!spec.app_id[0] || !spec.helper_path[0]) {
    usage(stderr);
    return EXIT_FAILURE;
  }
  if (json_out) {
    opts.confirm_replace = NULL;
  }

  vt_run_here_result result = {0};
  if (!vt_run_here_exec(&spec, &opts, &result, err, sizeof(err))) {
    return report_err(json_out, err, result.displaced_declined);
  }
  if (json_out) {
    fputs("{\"ok\":true,\"device_id\":", stdout);
    vt_json_fputs(stdout, result.device_id);
    fputs(",\"app\":", stdout);
    vt_json_fputs(stdout, result.app_id);
    fprintf(stdout,
            ",\"generation\":%" PRIu64
            ",\"reused_host\":%s,\"reused_app\":%s,\"observer\":",
            result.generation, result.reused_host ? "true" : "false",
            result.reused_app ? "true" : "false");
    vt_json_fputs(stdout, result.observer);
    fputs(",\"display_state\":", stdout);
    vt_json_fputs(stdout, result.display_state);
    fputs(",\"state_dir\":", stdout);
    vt_json_fputs(stdout, result.state_dir);
    fputs(",\"control_socket\":", stdout);
    vt_json_fputs(stdout, result.control_socket);
    fputs("}\n", stdout);
  } else {
    printf("%s %s (generation %" PRIu64 ", device %s, state %s)\n",
           result.reused_app ? "Already running" : "Running", result.app_id,
           result.generation, result.device_id, result.state_dir);
  }
  return EXIT_SUCCESS;
}

static int cmd_open(const char *config_dir, int argc, char *argv[]) {
  const char *source = NULL;
  int invite_fd = -1;
  const char *client_override = NULL;
  const char *remember_name = NULL;
  bool detach = false;
  char *extra_argv[66];
  int extra_argc = 0;

  for (int i = 0; i < argc; i++) {
    const char *a = argv[i];
    if (!strcmp(a, "--")) {
      for (int j = i + 1; j < argc && extra_argc < 64; j++) {
        extra_argv[extra_argc++] = argv[j];
      }
      break;
    } else if (!strcmp(a, "--invite-fd") && i + 1 < argc) {
      uint32_t fd = 0;
      if (!parse_u32_range(argv[++i], 0, 65535, &fd)) {
        fputs("invalid --invite-fd\n", stderr);
        return EXIT_FAILURE;
      }
      invite_fd = (int)fd;
    } else if (!strcmp(a, "--invite-file") && i + 1 < argc) {
      source = argv[++i];
    } else if (!strcmp(a, "--remember") && i + 1 < argc) {
      remember_name = argv[++i];
    } else if (!strcmp(a, "--client") && i + 1 < argc) {
      client_override = argv[++i];
    } else if (!strcmp(a, "--detach")) {
      detach = true;
    } else if (!source && invite_fd < 0 && a[0] != '-') {
      source = a;
    } else if (extra_argc < 64) {
      extra_argv[extra_argc++] = argv[i];
    }
  }
  if (!source && invite_fd < 0) {
    usage(stderr);
    return EXIT_FAILURE;
  }

  vt_host_store store;
  char err[512] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err))) {
    if (invite_fd > 2) {
      close(invite_fd);
    }
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }
  vt_handler_registry reg;
  vt_handlers_load(store.store_dir, &reg);

  vt_invite invite = {0};
  char canonical[VT_INVITE_TEXT_SIZE] = {0};
  bool loaded = vt_dispatch_load_invite(source, invite_fd, &invite, canonical,
                                        err, sizeof(err));
  if (invite_fd > 2) {
    close(invite_fd);
  }
  if (!loaded) {
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }

  char exec_path[512];
  char handler_name[VT_HANDLER_NAME_MAX];
  if (!vt_handlers_select(&reg, invite.app_profile, client_override, exec_path,
                          sizeof(exec_path), handler_name, sizeof(handler_name),
                          err, sizeof(err))) {
    OPENSSL_cleanse(&invite, sizeof(invite));
    OPENSSL_cleanse(canonical, sizeof(canonical));
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }

  char rem_slug[VT_HOST_SLUG_MAX] = {0};
  char rem_path[640] = {0};
  char rem_file[128] = {0};
  char rem_addr[sizeof(invite.address)] = {0};
  char rem_tls[sizeof(invite.tls_name)] = {0};
  char rem_app[sizeof(invite.app_id)] = {0};
  char rem_profile[sizeof(invite.app_profile)] = {0};
  uint16_t rem_port = 0;
  if (remember_name && *remember_name) {
    if (!vt_hosts_prepare_return_path(&store, remember_name, rem_slug, rem_path,
                                      err, sizeof(err))) {
      OPENSSL_cleanse(&invite, sizeof(invite));
      OPENSSL_cleanse(canonical, sizeof(canonical));
      fprintf(stderr, "%s\n", err);
      return EXIT_FAILURE;
    }
    snprintf(rem_file, sizeof(rem_file), "%s.vtr", rem_slug);
    snprintf(rem_addr, sizeof(rem_addr), "%s", invite.address);
    snprintf(rem_tls, sizeof(rem_tls), "%s", invite.tls_name);
    snprintf(rem_app, sizeof(rem_app), "%s", invite.app_id);
    snprintf(rem_profile, sizeof(rem_profile), "%s", invite.app_profile);
    rem_port = invite.port;
    extra_argv[extra_argc++] = "--remember";
    extra_argv[extra_argc++] = rem_path;
  }
  OPENSSL_cleanse(&invite, sizeof(invite));

  int exit_code = 0;
  bool ok = vt_dispatch_spawn(exec_path, canonical, extra_argc, extra_argv,
                              !detach, &exit_code, err, sizeof(err));
  OPENSSL_cleanse(canonical, sizeof(canonical));
  if (!ok) {
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }
  if (remember_name && *remember_name) {
    if (detach) {
      /* index detached return record immediately; return validates .vtr */
      (void)vt_hosts_record_return(&store, rem_slug, remember_name, rem_addr,
                                   rem_port, rem_tls, rem_app, rem_profile,
                                   rem_file, err, sizeof(err));
    } else {
      vt_return_record saved;
      if (vt_return_record_load(rem_path, &saved)) {
        (void)vt_hosts_record_return(&store, rem_slug, remember_name,
                                     saved.address, saved.port, saved.tls_name,
                                     saved.app_id, saved.app_profile, rem_file,
                                     err, sizeof(err));
        vt_return_record_cleanse(&saved);
      }
    }
  }
  return exit_code;
}

static int cmd_return(const char *config_dir, int argc, char *argv[]) {
  const char *host_query = NULL;
  const char *client_override = NULL;
  bool detach = false;
  char *extra_argv[64];
  int extra_argc = 0;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--")) {
      for (int j = i + 1; j < argc && extra_argc < 64; j++) {
        extra_argv[extra_argc++] = argv[j];
      }
      break;
    } else if (!strcmp(argv[i], "--client") && i + 1 < argc) {
      client_override = argv[++i];
    } else if (!strcmp(argv[i], "--detach")) {
      detach = true;
    } else if (!host_query && argv[i][0] != '-') {
      host_query = argv[i];
    } else if (extra_argc < 64) {
      extra_argv[extra_argc++] = argv[i];
    }
  }
  if (!host_query) {
    usage(stderr);
    return EXIT_FAILURE;
  }
  vt_host_store store;
  char err[512] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err))) {
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }
  const vt_known_host *host = vt_hosts_find_const(&store, host_query);
  char ret_path[700];
  if (!host || !host->has_return ||
      !vt_hosts_return_path(&store, host, ret_path, sizeof(ret_path))) {
    fprintf(stderr, "No saved guest return record for '%s'.\n", host_query);
    return EXIT_FAILURE;
  }
  vt_return_record rec;
  if (!vt_return_record_load(ret_path, &rec)) {
    fprintf(stderr, "Saved return record for '%s' is unreadable.\n",
            host_query);
    return EXIT_FAILURE;
  }

  /* verify compatible client BEFORE connecting; if missing, keep saved return
   */
  vt_handler_registry reg;
  vt_handlers_load(store.store_dir, &reg);
  const char *profile =
      rec.app_profile[0] ? rec.app_profile : host->last_profile;
  char exec_path[512];
  char handler_name[VT_HANDLER_NAME_MAX];
  if (!vt_handlers_select(&reg, profile, client_override, exec_path,
                          sizeof(exec_path), handler_name, sizeof(handler_name),
                          err, sizeof(err))) {
    vt_return_record_cleanse(&rec);
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }

  int exit_code = 0;
  bool ok = vt_dispatch_spawn_return(exec_path, &rec, extra_argc, extra_argv,
                                     !detach, &exit_code, err, sizeof(err));
  vt_return_record_cleanse(&rec);
  if (!ok) {
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }
  /* exit code 3 means the host explicitly rejected or removed the membership */
  if (!detach && exit_code == 3) {
    (void)vt_hosts_forget_return(&store, host_query, err, sizeof(err));
    fputs("Session ended or access removed; cleared saved return record.\n",
          stderr);
  }
  return exit_code;
}

static int cmd_forget_return(const char *config_dir, int argc, char *argv[]) {
  const char *host = NULL;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-' && !host) {
      host = argv[i];
    } else {
      return report_err(json_out,
                        "usage: vultitap forget-return <host> [--json]", false);
    }
  }
  if (!host) {
    return report_err(json_out, "usage: vultitap forget-return <host> [--json]",
                      false);
  }
  vt_host_store store;
  char err[512] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_hosts_forget_return(&store, host, err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (json_out) {
    puts("{\"ok\":true}");
  } else {
    printf("Forgot saved guest return for '%s'\n", host);
  }
  return EXIT_SUCCESS;
}

static int cmd_pair(const char *config_dir, int argc, char *argv[]) {
  const char *token_or_path = NULL;
  const char *name = NULL;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--name") && i + 1 < argc) {
      name = argv[++i];
    } else if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-' && !token_or_path) {
      token_or_path = argv[i];
    } else {
      return report_err(
          json_out,
          "usage: vultitap pair <VTA1|file.vtp> [--name <name>] [--json]",
          false);
    }
  }
  if (!token_or_path) {
    return report_err(
        json_out,
        "usage: vultitap pair <VTA1|file.vtp> [--name <name>] [--json]", false);
  }
  vt_host_store store;
  char err[512] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  vt_known_host host = {0};
  char status_reply[VT_ADMIN_REPLY_MAX] = {0};
  char recovery[600] = {0};
  if (!vt_hosts_pair(&store, token_or_path, name, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                     &host, status_reply, sizeof(status_reply), recovery,
                     sizeof(recovery), err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (json_out) {
    fputs("{\"ok\":true,\"slug\":", stdout);
    vt_json_fputs(stdout, host.slug);
    fputs(",\"name\":", stdout);
    vt_json_fputs(stdout, host.name);
    fputs(",\"device_id\":", stdout);
    vt_json_fputs(stdout, host.device_id);
    fputs(",\"role\":", stdout);
    vt_json_fputs(stdout, host.role);
    fputs(",\"address\":", stdout);
    vt_json_fputs(stdout, host.address);
    fprintf(stdout, ",\"port\":%u}\n", (unsigned)host.port);
  } else {
    printf("Paired %s (%s, role=%s, device=%s)\n", host.name, host.slug,
           host.role, host.device_id);
  }
  return EXIT_SUCCESS;
}

static int cmd_hosts(const char *config_dir, int argc, char *argv[]) {
  bool offline = false;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--offline")) {
      offline = true;
    } else if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else {
      return report_err(json_out, "usage: vultitap hosts [--offline] [--json]",
                        false);
    }
  }
  vt_host_store store;
  char err[512] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (json_out) {
    fputs("{\"ok\":true,\"hosts\":[", stdout);
  }
  for (size_t i = 0; i < store.count; i++) {
    const vt_known_host *h = &store.entries[i];
    bool online = false;
    bool idle = true;
    char app[VT_INVITE_APP_SIZE] = {0};
    char role[16] = {0};
    uint64_t online_count = 0;
    snprintf(role, sizeof(role), "%s", h->role);
    if (!offline && h->has_profile) {
      char reply[VT_ADMIN_REPLY_MAX];
      char tmp_err[256];
      if (vt_manage_exec(&store, h->slug, "status", 2000, reply, sizeof(reply),
                         tmp_err, sizeof(tmp_err)) &&
          vt_admin_reply_ok(reply)) {
        online = true;
        (void)vt_json_get_bool(reply, "idle", &idle);
        (void)vt_json_get_string(reply, "app", app, sizeof(app));
        (void)vt_json_get_string(reply, "role", role, sizeof(role));
        (void)vt_json_get_u64(reply, "online_count", &online_count);
      }
    }
    if (json_out) {
      if (i) {
        fputc(',', stdout);
      }
      fputs("{\"slug\":", stdout);
      vt_json_fputs(stdout, h->slug);
      fputs(",\"name\":", stdout);
      vt_json_fputs(stdout, h->name);
      fputs(",\"device_id\":", stdout);
      vt_json_fputs(stdout, h->device_id);
      fputs(",\"address\":", stdout);
      vt_json_fputs(stdout, h->address);
      fprintf(stdout,
              ",\"port\":%u,\"has_profile\":%s,\"has_return\":%s,"
              "\"has_contact\":%s,\"role\":",
              (unsigned)h->port, h->has_profile ? "true" : "false",
              h->has_return ? "true" : "false",
              h->has_contact ? "true" : "false");
      vt_json_fputs(stdout, role);
      fputs(",\"last_app\":", stdout);
      vt_json_fputs(stdout, h->last_app);
      fputs(",\"last_profile\":", stdout);
      vt_json_fputs(stdout, h->last_profile);
      fprintf(stdout,
              ",\"online\":%s,\"idle\":%s,\"app\":", online ? "true" : "false",
              idle ? "true" : "false");
      vt_json_fputs(stdout, app);
      fprintf(stdout, ",\"online_count\":%" PRIu64 "}", online_count);
    } else {
      if (offline) {
        printf("%s (%s) %s:%u [%s]\n", h->name, h->slug, h->address,
               (unsigned)h->port, role[0] ? role : "unpaired");
      } else if (!online) {
        printf("%s (%s) · Offline [%s]\n", h->name, h->slug,
               role[0] ? role : "unpaired");
      } else if (idle || !app[0]) {
        printf("%s (%s) · Ready [%s]\n", h->name, h->slug, role);
      } else {
        printf("%s (%s) · %s · %" PRIu64 " online [%s]\n", h->name, h->slug,
               app, online_count, role);
      }
    }
  }
  if (json_out) {
    fputs("]}\n", stdout);
  } else if (!store.count) {
    puts("No known hosts. Use 'vultitap pair <VTA1|file.vtp>' to pair one.");
  }
  return EXIT_SUCCESS;
}

static int cmd_forget(const char *config_dir, int argc, char *argv[]) {
  const char *host = NULL;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-' && !host) {
      host = argv[i];
    } else {
      return report_err(json_out, "usage: vultitap forget <host> [--json]",
                        false);
    }
  }
  if (!host) {
    return report_err(json_out, "usage: vultitap forget <host> [--json]",
                      false);
  }
  vt_host_store store;
  char err[512] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_hosts_forget_profile(&store, host, err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (json_out) {
    puts("{\"ok\":true}");
  } else {
    printf("Forgot host '%s'\n", host);
  }
  return EXIT_SUCCESS;
}

static int cmd_simple_host(const char *config_dir, const char *remote_cmd,
                           int argc, char *argv[]) {
  const char *host = NULL;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-' && !host) {
      host = argv[i];
    } else {
      return report_err(json_out, "unexpected argument", false);
    }
  }
  if (!host) {
    return report_err(json_out, "missing host name", false);
  }
  vt_host_store store;
  char err[512] = {0};
  char reply[VT_ADMIN_REPLY_MAX] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, remote_cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                      reply, sizeof(reply), err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (json_out) {
    printf("%s\n", reply);
    return vt_admin_reply_ok(reply) ? EXIT_SUCCESS : EXIT_FAILURE;
  }
  if (!vt_admin_reply_ok(reply)) {
    char msg[256];
    if (vt_json_get_string(reply, "error", msg, sizeof(msg)) && msg[0]) {
      fprintf(stderr, "%s\n", msg);
    } else {
      fprintf(stderr, "%s\n", reply);
    }
    return EXIT_FAILURE;
  }
  printf("%s\n", reply);
  return EXIT_SUCCESS;
}

static int cmd_apps(const char *config_dir, int argc, char *argv[]) {
  const char *host = NULL;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-' && !host) {
      host = argv[i];
    } else {
      return report_err(json_out, "usage: vultitap apps <host> [--json]",
                        false);
    }
  }
  if (!host) {
    return report_err(json_out, "usage: vultitap apps <host> [--json]", false);
  }
  vt_host_store store;
  char err[512] = {0};
  char list_reply[VT_ADMIN_REPLY_MAX] = {0};
  char appr_reply[VT_ADMIN_REPLY_MAX] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, "list", VT_ADMIN_DEFAULT_TIMEOUT_MS,
                      list_reply, sizeof(list_reply), err, sizeof(err)) ||
      !vt_manage_exec(&store, host, "list-approved",
                      VT_ADMIN_DEFAULT_TIMEOUT_MS, appr_reply,
                      sizeof(appr_reply), err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (!vt_admin_reply_ok(list_reply) || !vt_admin_reply_ok(appr_reply)) {
    return report_err(json_out, "could not query host app lists", false);
  }
  printf("{\"ok\":true,\"installed\":%s,\"approved\":%s}\n", list_reply,
         appr_reply);
  return EXIT_SUCCESS;
}

static int cmd_run_on(const char *config_dir, int argc, char *argv[]) {
  const char *host = NULL;
  const char *app_id = NULL;
  const char *observer = NULL;
  bool replace = false;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--observer") && i + 1 < argc) {
      observer = argv[++i];
    } else if (!strcmp(argv[i], "--replace") || !strcmp(argv[i], "--yes")) {
      replace = true;
    } else if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-' && !host) {
      host = argv[i];
    } else if (argv[i][0] != '-' && !app_id) {
      app_id = argv[i];
    } else {
      return report_err(
          json_out,
          "usage: vultitap run-on <host> <app-id> [--observer <id|none>] "
          "[--replace] [--json]",
          false);
    }
  }
  if (!host || !app_id) {
    return report_err(
        json_out,
        "usage: vultitap run-on <host> <app-id> [--observer <id|none>] "
        "[--replace] [--json]",
        false);
  }
  vt_host_store store;
  char err[512] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  vt_run_on_result res = {0};
  if (!vt_manage_run_on(&store, host, app_id, observer, replace,
                        json_out ? NULL : prompt_replace, NULL, &res, err,
                        sizeof(err))) {
    return report_err(json_out, err, res.displaced_declined);
  }
  if (json_out) {
    fputs("{\"ok\":true,\"device_id\":", stdout);
    vt_json_fputs(stdout, res.device_id);
    fputs(",\"role\":", stdout);
    vt_json_fputs(stdout, res.role);
    fputs(",\"app\":", stdout);
    vt_json_fputs(stdout, res.app_id);
    fputs(",\"profile\":", stdout);
    vt_json_fputs(stdout, res.profile);
    fprintf(stdout,
            ",\"generation\":%" PRIu64
            ",\"deployed\":%s,\"reused_app\":%s,\"observer\":",
            res.generation, res.deployed ? "true" : "false",
            res.reused_app ? "true" : "false");
    vt_json_fputs(stdout, res.observer);
    fputs(",\"display_state\":", stdout);
    vt_json_fputs(stdout, res.display_state);
    fputs("}\n", stdout);
  } else {
    printf("%s %s on %s (generation %" PRIu64 ")\n",
           res.reused_app ? "Already running" : "Running", res.app_id, host,
           res.generation);
  }
  return EXIT_SUCCESS;
}

static int cmd_join(const char *config_dir, bool player, int argc,
                    char *argv[]) {
  const char *host = NULL;
  const char *app_id = NULL;
  const char *client_override = NULL;
  uint32_t seat = 0;
  bool replace = false;
  bool detach = false;
  char *extra_argv[64];
  int extra_argc = 0;

  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--")) {
      for (int j = i + 1; j < argc && extra_argc < 64; j++) {
        extra_argv[extra_argc++] = argv[j];
      }
      break;
    } else if (player && !strcmp(argv[i], "--seat") && i + 1 < argc) {
      if (!parse_u32_range(argv[++i], 1, VT_MAX_ENDPOINTS, &seat)) {
        fputs("invalid --seat (expected 1..4)\n", stderr);
        return EXIT_FAILURE;
      }
    } else if (!strcmp(argv[i], "--client") && i + 1 < argc) {
      client_override = argv[++i];
    } else if (!strcmp(argv[i], "--replace") || !strcmp(argv[i], "--yes")) {
      replace = true;
    } else if (!strcmp(argv[i], "--detach")) {
      detach = true;
    } else if (argv[i][0] != '-' && !host) {
      host = argv[i];
    } else if (argv[i][0] != '-' && !app_id) {
      app_id = argv[i];
    } else if (extra_argc < 64) {
      extra_argv[extra_argc++] = argv[i];
    }
  }
  if (!host) {
    usage(stderr);
    return EXIT_FAILURE;
  }
  vt_host_store store;
  char err[512] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err))) {
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }
  vt_handler_registry reg;
  vt_handlers_load(store.store_dir, &reg);

  int exit_code = 0;
  if (!vt_manage_join(&store, &reg, host, app_id, player, seat, client_override,
                      replace, prompt_replace, NULL, extra_argc, extra_argv,
                      !detach, &exit_code, err, sizeof(err))) {
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }
  return exit_code;
}

static int cmd_invite(const char *config_dir, int argc, char *argv[]) {
  const char *host = NULL;
  const char *role = "watch";
  const char *app = "-";
  const char *nick = NULL;
  const char *out_file = NULL;
  uint32_t seat = 0;
  uint32_t ttl = 0;
  bool json_out = false;
  int pos = 0;

  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--seat") && i + 1 < argc) {
      if (!parse_u32_range(argv[++i], 1, VT_MAX_ENDPOINTS, &seat)) {
        return report_err(json_out, "invalid --seat", false);
      }
    } else if (!strcmp(argv[i], "--nick") && i + 1 < argc) {
      nick = argv[++i];
    } else if (!strcmp(argv[i], "--ttl") && i + 1 < argc) {
      if (!parse_u32_range(argv[++i], 1, 3600, &ttl)) {
        return report_err(json_out, "invalid --ttl (expected 1..3600)", false);
      }
    } else if (!strcmp(argv[i], "--out") && i + 1 < argc) {
      out_file = argv[++i];
    } else if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-' || !strcmp(argv[i], "-")) {
      if (pos == 0) {
        host = argv[i];
      } else if (pos == 1) {
        role = argv[i];
      } else if (pos == 2) {
        app = argv[i];
      } else {
        return report_err(json_out, "too many arguments to invite", false);
      }
      pos++;
    } else {
      return report_err(json_out, "unknown invite option", false);
    }
  }
  if (!host) {
    return report_err(json_out, "missing host for invite", false);
  }
  char seat_arg[16], nick_arg[64], ttl_arg[32];
  char *iargv[8];
  int iargc = 0;
  iargv[iargc++] = "invite";
  iargv[iargc++] = (char *)role;
  iargv[iargc++] = (char *)app;
  if (seat) {
    snprintf(seat_arg, sizeof(seat_arg), "%u", (unsigned)seat);
    iargv[iargc++] = seat_arg;
  }
  if (nick) {
    snprintf(nick_arg, sizeof(nick_arg), "nick=%s", nick);
    iargv[iargc++] = nick_arg;
  }
  if (ttl) {
    snprintf(ttl_arg, sizeof(ttl_arg), "ttl_s=%u", (unsigned)ttl);
    iargv[iargc++] = ttl_arg;
  }
  char cmd[512];
  if (!vt_admin_join_args(iargc, iargv, 0, cmd, sizeof(cmd))) {
    return report_err(json_out, "invite command too long", false);
  }
  vt_host_store store;
  char err[512] = {0};
  char reply[VT_ADMIN_REPLY_MAX] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, reply,
                      sizeof(reply), err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (!vt_admin_reply_ok(reply)) {
    if (json_out) {
      printf("%s\n", reply);
      return EXIT_FAILURE;
    }
    char msg[256];
    (void)vt_json_get_string(reply, "error", msg, sizeof(msg));
    return report_err(false, msg[0] ? msg : reply, false);
  }
  if (out_file) {
    char token[VT_INVITE_TEXT_SIZE];
    if (!vt_json_get_string(reply, "token", token, sizeof(token)) ||
        !vt_invite_write_file(out_file, token)) {
      OPENSSL_cleanse(token, sizeof(token));
      return report_err(json_out, "could not write invite file", false);
    }
    OPENSSL_cleanse(token, sizeof(token));
  }
  if (json_out) {
    printf("%s\n", reply);
  } else {
    char token[VT_INVITE_TEXT_SIZE];
    uint64_t inv_id = 0;
    (void)vt_json_get_u64(reply, "id", &inv_id);
    if (out_file) {
      printf("Saved invite #%" PRIu64 " to %s\n", inv_id, out_file);
    } else if (vt_json_get_string(reply, "token", token, sizeof(token))) {
      printf("%s\n", token);
      OPENSSL_cleanse(token, sizeof(token));
    }
  }
  OPENSSL_cleanse(reply, sizeof(reply));
  return EXIT_SUCCESS;
}

static int cmd_host_id_action(const char *config_dir, const char *remote_verb,
                              int argc, char *argv[]) {
  const char *host = NULL;
  const char *target_id = NULL;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-' && !host) {
      host = argv[i];
    } else if (argv[i][0] != '-' && !target_id) {
      target_id = argv[i];
    } else {
      return report_err(json_out, "unexpected argument", false);
    }
  }
  if (!host || !target_id) {
    return report_err(json_out, "missing host or id", false);
  }
  char cmd[256];
  char *a[2] = {(char *)remote_verb, (char *)target_id};
  if (!vt_admin_join_args(2, a, 0, cmd, sizeof(cmd))) {
    return report_err(json_out, "command too long", false);
  }
  vt_host_store store;
  char err[512] = {0};
  char reply[VT_ADMIN_REPLY_MAX] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, reply,
                      sizeof(reply), err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  printf("%s\n", reply);
  return vt_admin_reply_ok(reply) ? EXIT_SUCCESS : EXIT_FAILURE;
}

static int cmd_observer(const char *config_dir, int argc, char *argv[]) {
  const char *host = NULL;
  const char *action = NULL;
  const char *obs_id = NULL;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-' && !host) {
      host = argv[i];
    } else if (argv[i][0] != '-' && !action) {
      action = argv[i];
    } else if (argv[i][0] != '-' && !obs_id) {
      obs_id = argv[i];
    } else {
      return report_err(
          json_out,
          "usage: vultitap observer <host> <attach <id>|stop> [--json]", false);
    }
  }
  if (!host || !action) {
    return report_err(
        json_out, "usage: vultitap observer <host> <attach <id>|stop> [--json]",
        false);
  }
  char cmd[256];
  if (!strcmp(action, "stop")) {
    snprintf(cmd, sizeof(cmd), "observer-stop");
  } else if (!strcmp(action, "attach") && obs_id) {
    char *a[2] = {"observer-attach", (char *)obs_id};
    if (!vt_admin_join_args(2, a, 0, cmd, sizeof(cmd))) {
      return report_err(json_out, "command too long", false);
    }
  } else {
    return report_err(
        json_out, "usage: vultitap observer <host> <attach <id>|stop> [--json]",
        false);
  }
  vt_host_store store;
  char err[512] = {0};
  char reply[VT_ADMIN_REPLY_MAX] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, reply,
                      sizeof(reply), err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  printf("%s\n", reply);
  return vt_admin_reply_ok(reply) ? EXIT_SUCCESS : EXIT_FAILURE;
}

static int cmd_contact(const char *config_dir, int argc, char *argv[]) {
  const char *host = NULL;
  const char *out_file = NULL;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--out") && i + 1 < argc) {
      out_file = argv[++i];
    } else if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-' && !host) {
      host = argv[i];
    } else {
      return report_err(
          json_out,
          "usage: vultitap contact <host> [--out <file.vtc>] [--json]", false);
    }
  }
  if (!host) {
    return report_err(
        json_out, "usage: vultitap contact <host> [--out <file.vtc>] [--json]",
        false);
  }
  vt_host_store store;
  char err[512] = {0};
  char reply[VT_ADMIN_REPLY_MAX] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, "contact", VT_ADMIN_DEFAULT_TIMEOUT_MS,
                      reply, sizeof(reply), err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (!vt_admin_reply_ok(reply)) {
    if (json_out) {
      printf("%s\n", reply);
      return EXIT_FAILURE;
    }
    char msg[256];
    (void)vt_json_get_string(reply, "error", msg, sizeof(msg));
    return report_err(false, msg[0] ? msg : reply, false);
  }
  if (out_file) {
    char tok[VT_INVITE_TEXT_SIZE];
    if (!vt_json_get_string(reply, "contact", tok, sizeof(tok)) ||
        !vt_contact_write_file(out_file, tok)) {
      return report_err(json_out, "could not write contact file", false);
    }
  }
  if (json_out) {
    printf("%s\n", reply);
  } else if (out_file) {
    printf("Saved host contact to %s\n", out_file);
  } else {
    char tok[VT_INVITE_TEXT_SIZE];
    if (vt_json_get_string(reply, "contact", tok, sizeof(tok))) {
      printf("%s\n", tok);
    }
  }
  return EXIT_SUCCESS;
}

static int cmd_contact_add(const char *config_dir, int argc, char *argv[]) {
  const char *source = NULL;
  const char *name = NULL;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--name") && i + 1 < argc) {
      name = argv[++i];
    } else if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-' && !source) {
      source = argv[i];
    } else {
      return report_err(json_out,
                        "usage: vultitap contact-add <VTC1|file.vtc> [--name "
                        "<name>] [--json]",
                        false);
    }
  }
  if (!source) {
    return report_err(
        json_out,
        "usage: vultitap contact-add <VTC1|file.vtc> [--name <name>] [--json]",
        false);
  }
  vt_host_store store;
  char err[512] = {0};
  vt_known_host h = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_hosts_save_contact(&store, source, name, &h, err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (json_out) {
    fputs("{\"ok\":true,\"slug\":", stdout);
    vt_json_fputs(stdout, h.slug);
    fputs(",\"name\":", stdout);
    vt_json_fputs(stdout, h.name);
    fputs(",\"address\":", stdout);
    vt_json_fputs(stdout, h.address);
    fprintf(stdout, ",\"port\":%u}\n", (unsigned)h.port);
  } else {
    printf("Saved contact %s (%s)\n", h.name, h.slug);
  }
  return EXIT_SUCCESS;
}

static int cmd_forget_contact(const char *config_dir, int argc, char *argv[]) {
  const char *host = NULL;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-' && !host) {
      host = argv[i];
    } else {
      return report_err(
          json_out, "usage: vultitap forget-contact <host> [--json]", false);
    }
  }
  if (!host) {
    return report_err(json_out,
                      "usage: vultitap forget-contact <host> [--json]", false);
  }
  vt_host_store store;
  char err[512] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_hosts_forget_contact(&store, host, err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (json_out) {
    puts("{\"ok\":true}");
  } else {
    printf("Forgot contact for '%s'\n", host);
  }
  return EXIT_SUCCESS;
}

static int cmd_join_requests(const char *config_dir, int argc, char *argv[]) {
  const char *host = NULL;
  const char *toggle = NULL;
  const char *port_str = NULL;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-') {
      if (!host) {
        host = argv[i];
      } else if (!toggle) {
        toggle = argv[i];
      } else if (!port_str) {
        port_str = argv[i];
      } else {
        return report_err(
            json_out,
            "usage: vultitap join-requests <host> [on [port] | off] [--json]",
            false);
      }
    } else {
      return report_err(
          json_out,
          "usage: vultitap join-requests <host> [on [port] | off] [--json]",
          false);
    }
  }
  if (!host) {
    return report_err(
        json_out,
        "usage: vultitap join-requests <host> [on [port] | off] [--json]",
        false);
  }
  char cmd[256];
  char *a[3] = {"join-requests", (char *)toggle, (char *)port_str};
  int ac = toggle ? (port_str ? 3 : 2) : 1;
  if (!vt_admin_join_args(ac, a, 0, cmd, sizeof(cmd))) {
    return report_err(json_out, "command too long", false);
  }
  vt_host_store store;
  char err[512] = {0};
  char reply[VT_ADMIN_REPLY_MAX] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, reply,
                      sizeof(reply), err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  printf("%s\n", reply);
  return vt_admin_reply_ok(reply) ? EXIT_SUCCESS : EXIT_FAILURE;
}

static int cmd_approve(const char *config_dir, int argc, char *argv[]) {
  const char *host = NULL;
  const char *req_id = NULL;
  const char *role = "watch";
  bool json_out = false;
  int pos = 0;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-') {
      if (pos == 0) {
        host = argv[i];
      } else if (pos == 1) {
        req_id = argv[i];
      } else if (pos == 2) {
        role = argv[i];
      } else {
        return report_err(
            json_out,
            "usage: vultitap approve <host> <req-id> [watch|player] [--json]",
            false);
      }
      pos++;
    } else {
      return report_err(
          json_out,
          "usage: vultitap approve <host> <req-id> [watch|player] [--json]",
          false);
    }
  }
  if (!host || !req_id) {
    return report_err(
        json_out,
        "usage: vultitap approve <host> <req-id> [watch|player] [--json]",
        false);
  }
  char cmd[256];
  char *a[3] = {"join-approve", (char *)req_id, (char *)role};
  if (!vt_admin_join_args(3, a, 0, cmd, sizeof(cmd))) {
    return report_err(json_out, "command too long", false);
  }
  vt_host_store store;
  char err[512] = {0};
  char reply[VT_ADMIN_REPLY_MAX] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, reply,
                      sizeof(reply), err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  printf("%s\n", reply);
  return vt_admin_reply_ok(reply) ? EXIT_SUCCESS : EXIT_FAILURE;
}

static void on_join_pending(void *ctx, uint32_t req_id,
                            const char code[VT_JOIN_CODE_SIZE]) {
  (void)ctx;
  fprintf(stderr, "Waiting for approval (request #%" PRIu32 ", code %s)...\n",
          req_id, code);
  fflush(stderr);
}

static int cmd_request_join(const char *config_dir, int argc, char *argv[]) {
  const char *target = NULL;
  const char *nick = "Guest";
  const char *client_override = NULL;
  bool want_player = false;
  bool remember = false;
  bool detach = false;
  uint32_t timeout_s = 60;
  char *extra_argv[66];
  int extra_argc = 0;

  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--")) {
      for (int j = i + 1; j < argc && extra_argc < 64; j++) {
        extra_argv[extra_argc++] = argv[j];
      }
      break;
    } else if (!strcmp(argv[i], "--play")) {
      want_player = true;
    } else if (!strcmp(argv[i], "--watch")) {
      want_player = false;
    } else if (!strcmp(argv[i], "--name") && i + 1 < argc) {
      nick = argv[++i];
    } else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) {
      if (!parse_u32_range(argv[++i], 1, 300, &timeout_s)) {
        fputs("invalid --timeout (expected 1..300)\n", stderr);
        return EXIT_FAILURE;
      }
    } else if (!strcmp(argv[i], "--client") && i + 1 < argc) {
      client_override = argv[++i];
    } else if (!strcmp(argv[i], "--remember")) {
      remember = true;
    } else if (!strcmp(argv[i], "--detach")) {
      detach = true;
    } else if (!target && argv[i][0] != '-') {
      target = argv[i];
    } else if (extra_argc < 64) {
      extra_argv[extra_argc++] = argv[i];
    }
  }
  if (!target) {
    usage(stderr);
    return EXIT_FAILURE;
  }

  vt_host_store store;
  char err[512] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err))) {
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }
  vt_host_contact contact = {0};
  const char *label = target;
  const vt_known_host *known = vt_hosts_find_const(&store, target);
  if (known && known->has_contact) {
    if (!vt_hosts_load_contact(&store, known, &contact, err, sizeof(err))) {
      fprintf(stderr, "%s\n", err);
      return EXIT_FAILURE;
    }
    label = known->name[0] ? known->name : known->slug;
  } else if (strncmp(target, "VTC1-", 5) == 0) {
    if (!vt_contact_decode(target, &contact)) {
      fputs("invalid VTC1 host contact\n", stderr);
      return EXIT_FAILURE;
    }
    label = contact.tls_name[0] ? contact.tls_name : contact.address;
  } else if (!vt_contact_read(target, &contact)) {
    fprintf(stderr, "no saved host contact or readable .vtc file for '%s'\n",
            target);
    return EXIT_FAILURE;
  } else {
    label = contact.tls_name[0] ? contact.tls_name : contact.address;
  }

  vt_join_client_result res = {0};
  if (!vt_join_client_request(&contact, nick, want_player,
                              (uint64_t)timeout_s * 1000ULL, on_join_pending,
                              NULL, &res, err, sizeof(err))) {
    OPENSSL_cleanse(&res, sizeof(res));
    fprintf(stderr, "%s\n", err[0] ? err : "join request failed");
    return EXIT_FAILURE;
  }

  vt_invite invite = {0};
  if (!vt_invite_decode(res.token, &invite)) {
    OPENSSL_cleanse(&res, sizeof(res));
    fputs("host returned an invalid approval token\n", stderr);
    return EXIT_FAILURE;
  }
  vt_handler_registry reg;
  vt_handlers_load(store.store_dir, &reg);
  char exec_path[512];
  char handler_name[VT_HANDLER_NAME_MAX];
  if (!vt_handlers_select(&reg, invite.app_profile, client_override, exec_path,
                          sizeof(exec_path), handler_name, sizeof(handler_name),
                          err, sizeof(err))) {
    OPENSSL_cleanse(&invite, sizeof(invite));
    OPENSSL_cleanse(&res, sizeof(res));
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }
  char rem_slug[VT_HOST_SLUG_MAX] = {0};
  char rem_path[640] = {0};
  char rem_file[128] = {0};
  char rem_addr[sizeof(invite.address)] = {0};
  char rem_tls[sizeof(invite.tls_name)] = {0};
  char rem_app[sizeof(invite.app_id)] = {0};
  char rem_profile[sizeof(invite.app_profile)] = {0};
  uint16_t rem_port = 0;
  if (remember) {
    if (!vt_hosts_prepare_return_path(&store, label, rem_slug, rem_path, err,
                                      sizeof(err))) {
      OPENSSL_cleanse(&invite, sizeof(invite));
      OPENSSL_cleanse(&res, sizeof(res));
      fprintf(stderr, "%s\n", err);
      return EXIT_FAILURE;
    }
    snprintf(rem_file, sizeof(rem_file), "%s.vtr", rem_slug);
    snprintf(rem_addr, sizeof(rem_addr), "%s", invite.address);
    snprintf(rem_tls, sizeof(rem_tls), "%s", invite.tls_name);
    snprintf(rem_app, sizeof(rem_app), "%s", invite.app_id);
    snprintf(rem_profile, sizeof(rem_profile), "%s", invite.app_profile);
    rem_port = invite.port;
    extra_argv[extra_argc++] = "--remember";
    extra_argv[extra_argc++] = rem_path;
  }
  OPENSSL_cleanse(&invite, sizeof(invite));

  int exit_code = 0;
  bool ok = vt_dispatch_spawn(exec_path, res.token, extra_argc, extra_argv,
                              !detach, &exit_code, err, sizeof(err));
  OPENSSL_cleanse(&res, sizeof(res));
  if (!ok) {
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }
  if (remember) {
    if (detach) {
      (void)vt_hosts_record_return(&store, rem_slug, label, rem_addr, rem_port,
                                   rem_tls, rem_app, rem_profile, rem_file, err,
                                   sizeof(err));
    } else {
      vt_return_record saved;
      if (vt_return_record_load(rem_path, &saved)) {
        (void)vt_hosts_record_return(
            &store, rem_slug, label, saved.address, saved.port, saved.tls_name,
            saved.app_id, saved.app_profile, rem_file, err, sizeof(err));
        vt_return_record_cleanse(&saved);
      }
    }
  }
  return exit_code;
}

static int cmd_message(const char *config_dir, int argc, char **argv) {
  bool as_json = false;
  const char *host = NULL;
  const char *payload = NULL;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--json")) {
      as_json = true;
    } else if (!host) {
      host = argv[i];
    } else if (!payload) {
      payload = argv[i];
    } else {
      return report_err(
          as_json, "usage: vultitap message <host> <payload> [--json]", false);
    }
  }
  if (!host || !payload) {
    return report_err(
        as_json, "usage: vultitap message <host> <payload> [--json]", false);
  }
  char cmd[VT_APP_MSG_MAX + 64];
  char *a[2] = {"app-message", (char *)payload};
  if (!vt_admin_join_args(2, a, 0, cmd, sizeof(cmd))) {
    return report_err(as_json, "message too long", false);
  }
  vt_host_store store;
  char err[512] = {0};
  char reply[VT_ADMIN_REPLY_MAX] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, reply,
                      sizeof(reply), err, sizeof(err))) {
    return report_err(as_json, err, false);
  }
  if (as_json) {
    puts(reply);
  } else if (vt_admin_reply_ok(reply)) {
    char text[VT_APP_MSG_MAX + 1] = {0};
    if (vt_json_get_string(reply, "reply", text, sizeof(text)) && text[0]) {
      puts(text);
    } else {
      puts("ok");
    }
  } else {
    char msg[512] = {0};
    if (vt_json_get_string(reply, "error", msg, sizeof(msg)) && msg[0]) {
      fprintf(stderr, "%s\n", msg);
    } else {
      fprintf(stderr, "%s\n", reply);
    }
  }
  return vt_admin_reply_ok(reply) ? EXIT_SUCCESS : EXIT_FAILURE;
}

int main(int argc, char *argv[]) {
  const char *config_dir = NULL;
  int idx = 1;
  while (idx < argc && !strcmp(argv[idx], "--config-dir") && idx + 1 < argc) {
    config_dir = argv[idx + 1];
    idx += 2;
  }
  if (idx >= argc || !strcmp(argv[idx], "--help") || !strcmp(argv[idx], "-h")) {
    usage(stdout);
    return idx >= argc ? EXIT_FAILURE : EXIT_SUCCESS;
  }
  const char *cmd = argv[idx];
  int sub_argc = argc - (idx + 1);
  char **sub_argv = argv + (idx + 1);

  if (!strcmp(cmd, "run")) {
    return cmd_run(sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "open")) {
    return cmd_open(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "return")) {
    return cmd_return(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "forget-return")) {
    return cmd_forget_return(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "contact")) {
    return cmd_contact(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "contact-add")) {
    return cmd_contact_add(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "forget-contact")) {
    return cmd_forget_contact(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "join-requests")) {
    return cmd_join_requests(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "approve")) {
    return cmd_approve(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "decline")) {
    return cmd_host_id_action(config_dir, "join-decline", sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "request-join")) {
    return cmd_request_join(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "pair")) {
    return cmd_pair(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "hosts")) {
    return cmd_hosts(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "forget")) {
    return cmd_forget(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "status")) {
    return cmd_simple_host(config_dir, "status", sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "apps")) {
    return cmd_apps(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "run-on")) {
    return cmd_run_on(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "play")) {
    return cmd_join(config_dir, true, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "watch")) {
    return cmd_join(config_dir, false, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "stop")) {
    return cmd_simple_host(config_dir, "stop-app", sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "message")) {
    return cmd_message(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "shutdown")) {
    return cmd_simple_host(config_dir, "shutdown", sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "observer")) {
    return cmd_observer(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "invite")) {
    return cmd_invite(config_dir, sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "invites")) {
    return cmd_simple_host(config_dir, "invites", sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "revoke-invite")) {
    return cmd_host_id_action(config_dir, "revoke-invite-id", sub_argc,
                              sub_argv);
  }
  if (!strcmp(cmd, "members")) {
    return cmd_simple_host(config_dir, "members", sub_argc, sub_argv);
  }
  if (!strcmp(cmd, "release-seat")) {
    return cmd_host_id_action(config_dir, "release-member-seat", sub_argc,
                              sub_argv);
  }
  if (!strcmp(cmd, "remove-member")) {
    return cmd_host_id_action(config_dir, "remove-member", sub_argc, sub_argv);
  }
  fprintf(stderr, "unknown command: %s\n", cmd);
  usage(stderr);
  return EXIT_FAILURE;
}
