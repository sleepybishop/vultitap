#define _XOPEN_SOURCE 700

#include "admin/client.h"
#include "apps/app.h"
#include "client/return_store.h"
#include "fabric/invite.h"
#include "launcher/dispatch.h"
#include "launcher/hosts.h"
#include "launcher/join_client.h"
#include "launcher/manage.h"
#include "launcher/run_here.h"
#include "platform/mp_json.h"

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
        "  message <host> <payload>\n"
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
  cmsgpack_arena_t *arena = cmsgpack_arena_create(1024);
  cmsgpack_use_arena(arena);
  cmsgpack *obj = cmsgpack_create_map();
  if (obj) {
    vt_mp_add_bool(obj, "ok", false);
    vt_mp_add_str(obj, "error", err ? err : "failed");
    if (displaced_declined) {
      vt_mp_add_bool(obj, "displaced_declined", true);
    }
    (void)vt_mp_print_json_line(stdout, obj);
  }
  cmsgpack_arena_destroy(arena);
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
  if (cli_app && strlen(cli_app) >= sizeof(spec.app_id)) {
    return report_err(json_out, "app ID too long", false);
  }
  if (cli_profile && strlen(cli_profile) >= sizeof(spec.profile)) {
    return report_err(json_out, "profile too long", false);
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
    size_t prefix_len = strncmp(kv, "config.", 7) ? 7 : 0;
    if (strlen(kv) >= sizeof(spec.configs[0]) - prefix_len) {
      return report_err(json_out, "config entry too long", false);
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
    cmsgpack_arena_t *arena = cmsgpack_arena_create(2048);
    cmsgpack_use_arena(arena);
    cmsgpack *obj = cmsgpack_create_map();
    if (obj) {
      vt_mp_add_bool(obj, "ok", true);
      vt_mp_add_str(obj, "device_id", result.device_id);
      vt_mp_add_str(obj, "app", result.app_id);
      vt_mp_add_u64(obj, "generation", result.generation);
      vt_mp_add_bool(obj, "reused_host", result.reused_host);
      vt_mp_add_bool(obj, "reused_app", result.reused_app);
      vt_mp_add_str(obj, "observer", result.observer);
      vt_mp_add_str(obj, "display_state", result.display_state);
      vt_mp_add_str(obj, "state_dir", result.state_dir);
      vt_mp_add_str(obj, "control_socket", result.control_socket);
      (void)vt_mp_print_json_line(stdout, obj);
    }
    cmsgpack_arena_destroy(arena);
  } else {
    printf("%s %s (generation %" PRIu64 ", device %s, state %s)\n",
           result.reused_app ? "Already running" : "Running", result.app_id,
           result.generation, result.device_id, result.state_dir);
  }
  return EXIT_SUCCESS;
}

static int dispatch_invite_and_remember(vt_host_store *store,
                                        const vt_invite *invite,
                                        const char *canonical,
                                        const char *client_override,
                                        const char *remember_label, bool detach,
                                        int extra_argc, char *extra_argv[]) {
  char err[512] = {0};
  vt_handler_registry reg;
  vt_handlers_load(store->store_dir, &reg);

  char exec_path[512];
  char handler_name[VT_HANDLER_NAME_MAX];
  if (!vt_handlers_select(&reg, invite->app_profile, client_override, exec_path,
                          sizeof(exec_path), handler_name, sizeof(handler_name),
                          err, sizeof(err))) {
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }

  char rem_slug[VT_HOST_SLUG_MAX] = {0};
  char rem_path[640] = {0};
  uint8_t rem_placeholder[VT_RETURN_PLACEHOLDER_SIZE] = {0};
  bool rem_placeholder_created = false;
  if (remember_label && *remember_label) {
    if (!vt_hosts_prepare_return_path(store, remember_label, rem_slug, rem_path,
                                      rem_placeholder, &rem_placeholder_created,
                                      err, sizeof(err))) {
      fprintf(stderr, "%s\n", err);
      return EXIT_FAILURE;
    }
    extra_argv[extra_argc++] = "--remember";
    extra_argv[extra_argc++] = rem_path;
  }

  int exit_code = 0;
  bool ok = vt_dispatch_spawn(exec_path, canonical, extra_argc, extra_argv,
                              !detach, &exit_code, err, sizeof(err));
  if (!ok) {
    if (rem_placeholder_created) {
      vt_return_record_release_placeholder(rem_path, rem_placeholder);
    }
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }
  /* Detached clients are discovered on the next host store read. */
  if (rem_slug[0] && !detach) {
    bool saved = vt_hosts_record_return(store, rem_slug, remember_label, err,
                                        sizeof(err));
    if (!saved) {
      if (rem_placeholder_created) {
        vt_return_record_release_placeholder(rem_path, rem_placeholder);
      }
      if (exit_code == 0) {
        fprintf(stderr, "Could not remember host: %s.\n", err);
      }
    }
  }
  return exit_code;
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
  int rc = dispatch_invite_and_remember(&store, &invite, canonical,
                                        client_override, remember_name, detach,
                                        extra_argc, extra_argv);
  OPENSSL_cleanse(&invite, sizeof(invite));
  OPENSSL_cleanse(canonical, sizeof(canonical));
  return rc;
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
  if (!ok) {
    vt_return_record_cleanse(&rec);
    fprintf(stderr, "%s\n", err);
    return EXIT_FAILURE;
  }
  /* exit code 3 means the host explicitly rejected or removed the membership */
  if (!detach && exit_code == 3) {
    bool removed = false;
    if (!vt_hosts_forget_return_if_match(&store, host_query, &rec, &removed,
                                         err, sizeof(err))) {
      fprintf(stderr, "Could not clear saved return record: %s.\n", err);
    } else if (removed) {
      fputs("Session ended or access removed; cleared saved return record.\n",
            stderr);
    }
  }
  vt_return_record_cleanse(&rec);
  return exit_code;
}

typedef bool (*forget_host_fn)(vt_host_store *, const char *, char *, size_t);

static int cmd_forget_entry(const char *config_dir, int argc, char *argv[],
                            const char *usage_msg, const char *ok_prefix,
                            forget_host_fn fn) {
  const char *host = NULL;
  bool json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--json")) {
      json_out = true;
    } else if (argv[i][0] != '-' && !host) {
      host = argv[i];
    } else {
      return report_err(json_out, usage_msg, false);
    }
  }
  if (!host) {
    return report_err(json_out, usage_msg, false);
  }
  vt_host_store store;
  char err[512] = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !fn(&store, host, err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (json_out) {
    puts("{\"ok\":true}");
  } else {
    printf("%s '%s'\n", ok_prefix, host);
  }
  return EXIT_SUCCESS;
}

static int cmd_forget_return(const char *config_dir, int argc, char *argv[]) {
  return cmd_forget_entry(
      config_dir, argc, argv, "usage: vultitap forget-return <host> [--json]",
      "Forgot saved guest return for", vt_hosts_forget_return);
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
  char recovery[600] = {0};
  if (!vt_hosts_pair(&store, token_or_path, name, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                     &host, NULL, recovery, sizeof(recovery), err,
                     sizeof(err))) {
    if (recovery[0] && !strstr(err, recovery)) {
      char detail[sizeof(err) + sizeof(recovery) + 32];
      snprintf(detail, sizeof(detail), "%s; recovery profile at %s", err,
               recovery);
      return report_err(json_out, detail, false);
    }
    return report_err(json_out, err, false);
  }
  if (json_out) {
    cmsgpack_arena_t *arena = cmsgpack_arena_create(1024);
    cmsgpack_use_arena(arena);
    cmsgpack *obj = cmsgpack_create_map();
    if (obj) {
      vt_mp_add_bool(obj, "ok", true);
      vt_mp_add_str(obj, "slug", host.slug);
      vt_mp_add_str(obj, "name", host.name);
      vt_mp_add_str(obj, "device_id", host.device_id);
      vt_mp_add_str(obj, "role", host.role);
      vt_mp_add_str(obj, "address", host.address);
      vt_mp_add_u64(obj, "port", host.port);
      (void)vt_mp_print_json_line(stdout, obj);
    }
    cmsgpack_arena_destroy(arena);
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
  cmsgpack_arena_t *arena = NULL;
  cmsgpack *root = NULL;
  cmsgpack *hosts_arr = NULL;
  if (json_out) {
    arena = cmsgpack_arena_create(4096);
    cmsgpack_use_arena(arena);
    root = cmsgpack_create_map();
    if (root) {
      vt_mp_add_bool(root, "ok", true);
      hosts_arr = vt_mp_add_array(root, "hosts");
    }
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
      vt_admin_reply reply = {0};
      char tmp_err[256];
      if (vt_manage_exec(&store, h->slug, "status", 2000, &reply, tmp_err,
                         sizeof(tmp_err))) {
        cmsgpack_arena_t *prev = arena;
        cmsgpack_arena_t *sub = cmsgpack_arena_create(2048);
        if (sub) {
          cmsgpack_use_arena(sub);
          cmsgpack *m = vt_mp_parse_map(reply.bytes, reply.len);
          bool rok = false;
          if (vt_mp_get_bool(m, "ok", &rok) && rok) {
            online = true;
            (void)vt_mp_get_bool(m, "idle", &idle);
            (void)vt_mp_get_str(m, "app", app, sizeof(app));
            (void)vt_mp_get_str(m, "role", role, sizeof(role));
            (void)vt_mp_get_u64(m, "online_count", &online_count);
          }
          cmsgpack_use_arena(prev);
          cmsgpack_arena_destroy(sub);
        }
      }
    }
    if (json_out) {
      cmsgpack *entry = hosts_arr ? cmsgpack_create_map() : NULL;
      if (entry) {
        vt_mp_add_str(entry, "slug", h->slug);
        vt_mp_add_str(entry, "name", h->name);
        vt_mp_add_str(entry, "device_id", h->device_id);
        vt_mp_add_str(entry, "address", h->address);
        vt_mp_add_u64(entry, "port", h->port);
        vt_mp_add_bool(entry, "has_profile", h->has_profile);
        vt_mp_add_bool(entry, "has_return", h->has_return);
        vt_mp_add_bool(entry, "has_contact", h->has_contact);
        vt_mp_add_str(entry, "role", role);
        vt_mp_add_str(entry, "last_app", h->last_app);
        vt_mp_add_str(entry, "last_profile", h->last_profile);
        vt_mp_add_bool(entry, "online", online);
        vt_mp_add_bool(entry, "idle", idle);
        vt_mp_add_str(entry, "app", app);
        vt_mp_add_u64(entry, "online_count", online_count);
        (void)cmsgpack_add_item_to_array(hosts_arr, entry);
      }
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
    if (root) {
      (void)vt_mp_print_json_line(stdout, root);
    }
    cmsgpack_arena_destroy(arena);
  } else if (!store.count) {
    puts("No known hosts. Use 'vultitap pair <VTA1|file.vtp>' to pair one.");
  }
  return EXIT_SUCCESS;
}

static int cmd_forget(const char *config_dir, int argc, char *argv[]) {
  return cmd_forget_entry(config_dir, argc, argv,
                          "usage: vultitap forget <host> [--json]",
                          "Forgot host", vt_hosts_forget_profile);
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
  vt_admin_reply reply = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, remote_cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS,
                      &reply, err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  bool ok = vt_admin_reply_ok(&reply);
  if (json_out) {
    (void)vt_admin_reply_print_json(&reply, stdout);
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
  }
  if (!ok) {
    char msg[256];
    if (vt_admin_reply_get_str(&reply, "error", msg, sizeof(msg)) && msg[0]) {
      fprintf(stderr, "%s\n", msg);
    } else {
      (void)vt_admin_reply_print_json(&reply, stderr);
    }
    return EXIT_FAILURE;
  }
  (void)vt_admin_reply_print_json(&reply, stdout);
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
  vt_admin_reply list_reply = {0};
  vt_admin_reply appr_reply = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, "list", VT_ADMIN_DEFAULT_TIMEOUT_MS,
                      &list_reply, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, "list-approved",
                      VT_ADMIN_DEFAULT_TIMEOUT_MS, &appr_reply, err,
                      sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (!vt_admin_reply_ok(&list_reply) || !vt_admin_reply_ok(&appr_reply)) {
    return report_err(json_out, "could not query host app lists", false);
  }
  cmsgpack_arena_t *arena = cmsgpack_arena_create(8192);
  if (!arena) {
    return report_err(json_out, "out of memory", false);
  }
  cmsgpack_use_arena(arena);
  cmsgpack *root = cmsgpack_create_map();
  cmsgpack *inst = vt_mp_parse_map(list_reply.bytes, list_reply.len);
  cmsgpack *appr = vt_mp_parse_map(appr_reply.bytes, appr_reply.len);
  bool wrote = false;
  if (root && inst && appr) {
    vt_mp_add_bool(root, "ok", true);
    (void)cmsgpack_add_item_to_map(root, "installed", inst);
    (void)cmsgpack_add_item_to_map(root, "approved", appr);
    wrote = vt_mp_print_json_line(stdout, root);
  }
  cmsgpack_use_arena(NULL);
  cmsgpack_arena_destroy(arena);
  return wrote ? EXIT_SUCCESS : EXIT_FAILURE;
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
    cmsgpack_arena_t *arena = cmsgpack_arena_create(2048);
    cmsgpack_use_arena(arena);
    cmsgpack *obj = cmsgpack_create_map();
    if (obj) {
      vt_mp_add_bool(obj, "ok", true);
      vt_mp_add_str(obj, "device_id", res.device_id);
      vt_mp_add_str(obj, "role", res.role);
      vt_mp_add_str(obj, "app", res.app_id);
      vt_mp_add_str(obj, "profile", res.profile);
      vt_mp_add_u64(obj, "generation", res.generation);
      vt_mp_add_bool(obj, "deployed", res.deployed);
      vt_mp_add_bool(obj, "reused_app", res.reused_app);
      vt_mp_add_str(obj, "observer", res.observer);
      vt_mp_add_str(obj, "display_state", res.display_state);
      (void)vt_mp_print_json_line(stdout, obj);
    }
    cmsgpack_arena_destroy(arena);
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
  vt_admin_reply reply = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply,
                      err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (!vt_admin_reply_ok(&reply)) {
    if (json_out) {
      (void)vt_admin_reply_print_json(&reply, stdout);
      return EXIT_FAILURE;
    }
    char msg[256] = {0};
    (void)vt_admin_reply_get_str(&reply, "error", msg, sizeof(msg));
    return report_err(false, msg[0] ? msg : "invite failed", false);
  }
  if (out_file) {
    char token[VT_INVITE_TEXT_SIZE];
    if (!vt_admin_reply_get_str(&reply, "token", token, sizeof(token)) ||
        !vt_invite_write_file(out_file, token)) {
      OPENSSL_cleanse(token, sizeof(token));
      OPENSSL_cleanse(&reply, sizeof(reply));
      return report_err(json_out, "could not write invite file", false);
    }
    OPENSSL_cleanse(token, sizeof(token));
  }
  if (json_out) {
    (void)vt_admin_reply_print_json(&reply, stdout);
  } else {
    char token[VT_INVITE_TEXT_SIZE];
    uint64_t inv_id = 0;
    (void)vt_admin_reply_get_u64(&reply, "id", &inv_id);
    if (out_file) {
      printf("Saved invite #%" PRIu64 " to %s\n", inv_id, out_file);
    } else if (vt_admin_reply_get_str(&reply, "token", token, sizeof(token))) {
      printf("%s\n", token);
      OPENSSL_cleanse(token, sizeof(token));
    }
  }
  OPENSSL_cleanse(&reply, sizeof(reply));
  return EXIT_SUCCESS;
}

static bool parse_pos_json_args(int argc, char *argv[], const char **pos,
                                int max_pos, int *pos_count, bool *json_out) {
  int count = 0;
  *json_out = false;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--json")) {
      *json_out = true;
    } else if (argv[i][0] != '-' && count < max_pos) {
      pos[count++] = argv[i];
    } else {
      return false;
    }
  }
  *pos_count = count;
  return true;
}

static int exec_host_cmd_print(const char *config_dir, const char *host,
                               int cmd_argc, char *cmd_argv[], bool json_out) {
  char cmd[256];
  if (!vt_admin_join_args(cmd_argc, cmd_argv, 0, cmd, sizeof(cmd))) {
    return report_err(json_out, "command too long", false);
  }
  vt_host_store store;
  char err[512] = {0};
  vt_admin_reply reply = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply,
                      err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  (void)vt_admin_reply_print_json(&reply, stdout);
  return vt_admin_reply_ok(&reply) ? EXIT_SUCCESS : EXIT_FAILURE;
}

static int cmd_host_id_action(const char *config_dir, const char *remote_verb,
                              int argc, char *argv[]) {
  const char *pos[2] = {0};
  int npos = 0;
  bool json_out = false;
  if (!parse_pos_json_args(argc, argv, pos, 2, &npos, &json_out)) {
    return report_err(json_out, "unexpected argument", false);
  }
  if (npos < 2) {
    return report_err(json_out, "missing host or id", false);
  }
  char *a[2] = {(char *)remote_verb, (char *)pos[1]};
  return exec_host_cmd_print(config_dir, pos[0], 2, a, json_out);
}

static int cmd_observer(const char *config_dir, int argc, char *argv[]) {
  static const char *const use =
      "usage: vultitap observer <host> <attach <id>|stop> [--json]";
  const char *pos[3] = {0};
  int npos = 0;
  bool json_out = false;
  if (!parse_pos_json_args(argc, argv, pos, 3, &npos, &json_out) || npos < 2) {
    return report_err(json_out, use, false);
  }
  if (!strcmp(pos[1], "stop")) {
    char *a[1] = {"observer-stop"};
    return exec_host_cmd_print(config_dir, pos[0], 1, a, json_out);
  }
  if (!strcmp(pos[1], "attach") && npos >= 3) {
    char *a[2] = {"observer-attach", (char *)pos[2]};
    return exec_host_cmd_print(config_dir, pos[0], 2, a, json_out);
  }
  return report_err(json_out, use, false);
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
  vt_admin_reply reply = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, "contact", VT_ADMIN_DEFAULT_TIMEOUT_MS,
                      &reply, err, sizeof(err))) {
    return report_err(json_out, err, false);
  }
  if (!vt_admin_reply_ok(&reply)) {
    if (json_out) {
      (void)vt_admin_reply_print_json(&reply, stdout);
      return EXIT_FAILURE;
    }
    char msg[256] = {0};
    (void)vt_admin_reply_get_str(&reply, "error", msg, sizeof(msg));
    return report_err(false, msg[0] ? msg : "contact failed", false);
  }
  if (out_file) {
    char tok[VT_INVITE_TEXT_SIZE];
    if (!vt_admin_reply_get_str(&reply, "contact", tok, sizeof(tok)) ||
        !vt_contact_write_file(out_file, tok)) {
      return report_err(json_out, "could not write contact file", false);
    }
  }
  if (json_out) {
    (void)vt_admin_reply_print_json(&reply, stdout);
  } else if (out_file) {
    printf("Saved host contact to %s\n", out_file);
  } else {
    char tok[VT_INVITE_TEXT_SIZE];
    if (vt_admin_reply_get_str(&reply, "contact", tok, sizeof(tok))) {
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
    cmsgpack_arena_t *arena = cmsgpack_arena_create(1024);
    cmsgpack_use_arena(arena);
    cmsgpack *obj = cmsgpack_create_map();
    if (obj) {
      vt_mp_add_bool(obj, "ok", true);
      vt_mp_add_str(obj, "slug", h.slug);
      vt_mp_add_str(obj, "name", h.name);
      vt_mp_add_str(obj, "address", h.address);
      vt_mp_add_u64(obj, "port", h.port);
      (void)vt_mp_print_json_line(stdout, obj);
    }
    cmsgpack_arena_destroy(arena);
  } else {
    printf("Saved contact %s (%s)\n", h.name, h.slug);
  }
  return EXIT_SUCCESS;
}

static int cmd_forget_contact(const char *config_dir, int argc, char *argv[]) {
  return cmd_forget_entry(config_dir, argc, argv,
                          "usage: vultitap forget-contact <host> [--json]",
                          "Forgot contact for", vt_hosts_forget_contact);
}

static int cmd_join_requests(const char *config_dir, int argc, char *argv[]) {
  static const char *const use =
      "usage: vultitap join-requests <host> [on [port] | off] [--json]";
  const char *pos[3] = {0};
  int npos = 0;
  bool json_out = false;
  if (!parse_pos_json_args(argc, argv, pos, 3, &npos, &json_out) || npos < 1) {
    return report_err(json_out, use, false);
  }
  char *a[3] = {"join-requests", (char *)pos[1], (char *)pos[2]};
  return exec_host_cmd_print(config_dir, pos[0], npos, a, json_out);
}

static int cmd_approve(const char *config_dir, int argc, char *argv[]) {
  static const char *const use =
      "usage: vultitap approve <host> <req-id> [watch|player] [--json]";
  const char *pos[3] = {0};
  int npos = 0;
  bool json_out = false;
  if (!parse_pos_json_args(argc, argv, pos, 3, &npos, &json_out) || npos < 2) {
    return report_err(json_out, use, false);
  }
  char *a[3] = {"join-approve", (char *)pos[1],
                (char *)(npos >= 3 ? pos[2] : "watch")};
  return exec_host_cmd_print(config_dir, pos[0], 3, a, json_out);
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
  char label_buf[VT_INVITE_NAME_SIZE] = {0};
  const vt_known_host *known = vt_hosts_find_const(&store, target);
  if (known && known->has_contact) {
    if (!vt_hosts_load_contact(&store, known, &contact, err, sizeof(err))) {
      fprintf(stderr, "%s\n", err);
      return EXIT_FAILURE;
    }
    snprintf(label_buf, sizeof(label_buf), "%s",
             known->name[0] ? known->name : known->slug);
  } else if (strncmp(target, "VTC1-", 5) == 0) {
    if (!vt_contact_decode(target, &contact)) {
      fputs("invalid VTC1 host contact\n", stderr);
      return EXIT_FAILURE;
    }
    snprintf(label_buf, sizeof(label_buf), "%s",
             contact.tls_name[0] ? contact.tls_name : contact.address);
  } else if (!vt_contact_read(target, &contact)) {
    fprintf(stderr, "no saved host contact or readable .vtc file for '%s'\n",
            target);
    return EXIT_FAILURE;
  } else {
    snprintf(label_buf, sizeof(label_buf), "%s",
             contact.tls_name[0] ? contact.tls_name : contact.address);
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
  int rc = dispatch_invite_and_remember(
      &store, &invite, res.token, client_override, remember ? label_buf : NULL,
      detach, extra_argc, extra_argv);
  OPENSSL_cleanse(&invite, sizeof(invite));
  OPENSSL_cleanse(&res, sizeof(res));
  return rc;
}

static int cmd_message(const char *config_dir, int argc, char **argv) {
  if (argc != 2) {
    return report_err(false, "usage: vultitap message <host> <payload>", false);
  }
  const char *host = argv[0];
  const char *payload = argv[1];
  char cmd[VT_APP_MSG_MAX + 64];
  char *a[2] = {"app-message", (char *)payload};
  if (!vt_admin_join_args(2, a, 0, cmd, sizeof(cmd))) {
    return report_err(false, "message too long", false);
  }
  vt_host_store store;
  char err[512] = {0};
  vt_admin_reply reply = {0};
  if (!vt_hosts_load(config_dir, &store, err, sizeof(err)) ||
      !vt_manage_exec(&store, host, cmd, VT_ADMIN_DEFAULT_TIMEOUT_MS, &reply,
                      err, sizeof(err))) {
    return report_err(false, err, false);
  }
  bool ok = vt_admin_reply_ok(&reply);
  if (ok) {
    char text[VT_APP_MSG_MAX + 1] = {0};
    if (vt_admin_reply_get_str(&reply, "reply", text, sizeof(text)) &&
        text[0]) {
      puts(text);
    } else {
      puts("ok");
    }
  } else {
    char msg[512] = {0};
    if (vt_admin_reply_get_str(&reply, "error", msg, sizeof(msg)) && msg[0]) {
      fprintf(stderr, "%s\n", msg);
    } else {
      (void)vt_admin_reply_print_json(&reply, stderr);
    }
  }
  return ok ? EXIT_SUCCESS : EXIT_FAILURE;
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
