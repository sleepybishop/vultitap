#define _XOPEN_SOURCE 700

#include "launcher/run_here.h"
#include "platform/json.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(FILE *out) {
  fputs("usage:\n"
        "  vultitap run <shortcut.ini> [options]\n"
        "  vultitap run --app <id> --helper <path> [options]\n"
        "\n"
        "options:\n"
        "  --state-dir <dir>       device state directory (default: per-user "
        "state dir)\n"
        "  --host-bin <path>       path to vultitap-host binary\n"
        "  --profile <name>        presentation profile (e.g. av-v1, "
        "dual-screen-v1)\n"
        "  --observer <id|none>    local observer override\n"
        "  --config <key=value>    app config entry (repeatable)\n"
        "  --port <1..65535>       enable listener port when starting a new "
        "host\n"
        "  --bind <ip>             listener bind address\n"
        "  --advertise <ip>        listener advertised address\n"
        "  --tls-name <name>       listener TLS name\n"
        "  --display               enable local display when starting a new "
        "host\n"
        "  --display-driver <drv>  local display driver override\n"
        "  --replace, --yes        displace a different running app without "
        "prompting\n"
        "  --set-default           save this app as boot default after "
        "startup succeeds\n"
        "  --json                  print machine-readable JSON result\n",
        out);
}

static bool parse_port(const char *s, uint16_t *out) {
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
  if (errno != 0 || !end || *end != '\0' || val == 0 || val > 65535) {
    return false;
  }
  *out = (uint16_t)val;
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

static void print_json_ok(const vt_run_here_result *r) {
  fputs("{\"ok\":true,\"device_id\":", stdout);
  vt_json_fputs(stdout, r->device_id);
  fputs(",\"app\":", stdout);
  vt_json_fputs(stdout, r->app_id);
  fprintf(stdout,
          ",\"generation\":%" PRIu64
          ",\"reused_host\":%s,\"reused_app\":%s,\"observer\":",
          r->generation, r->reused_host ? "true" : "false",
          r->reused_app ? "true" : "false");
  vt_json_fputs(stdout, r->observer);
  fputs(",\"display_state\":", stdout);
  vt_json_fputs(stdout, r->display_state);
  fputs(",\"state_dir\":", stdout);
  vt_json_fputs(stdout, r->state_dir);
  fputs(",\"control_socket\":", stdout);
  vt_json_fputs(stdout, r->control_socket);
  fputs("}\n", stdout);
}

static void print_json_err(const char *err, bool displaced_declined) {
  fputs("{\"ok\":false,\"error\":", stdout);
  vt_json_fputs(stdout, err ? err : "failed");
  if (displaced_declined) {
    fputs(",\"displaced_declined\":true", stdout);
  }
  fputs("}\n", stdout);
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
        fputs("too many --config entries\n", stderr);
        return EXIT_FAILURE;
      }
      cli_configs[cli_config_count++] = argv[++i];
    } else if (!strcmp(a, "--port") && i + 1 < argc) {
      if (!parse_port(argv[++i], &opts.port)) {
        fputs("invalid --port (expected 1..65535)\n", stderr);
        return EXIT_FAILURE;
      }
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
  if (shortcut_path) {
    if (!vt_run_here_load_shortcut(shortcut_path, &spec, err, sizeof(err))) {
      if (json_out) {
        print_json_err(err, false);
      } else {
        fprintf(stderr, "%s\n", err);
      }
      return EXIT_FAILURE;
    }
  }
  if (cli_app) {
    snprintf(spec.app_id, sizeof(spec.app_id), "%s", cli_app);
  }
  if (cli_helper) {
    char resolved[PATH_MAX];
    const char *src = realpath(cli_helper, resolved) ? resolved : cli_helper;
    size_t slen = strlen(src);
    if (slen >= sizeof(spec.helper_path)) {
      const char *msg = "helper path too long";
      if (json_out) {
        print_json_err(msg, false);
      } else {
        fprintf(stderr, "%s\n", msg);
      }
      return EXIT_FAILURE;
    }
    memcpy(spec.helper_path, src, slen + 1);
  }
  if (cli_profile) {
    snprintf(spec.profile, sizeof(spec.profile), "%s", cli_profile);
  }
  for (size_t i = 0; i < cli_config_count; i++) {
    if (spec.config_count >= VT_RUN_HERE_MAX_CONFIGS) {
      const char *msg = "too many config entries";
      if (json_out) {
        print_json_err(msg, false);
      } else {
        fprintf(stderr, "%s\n", msg);
      }
      return EXIT_FAILURE;
    }
    const char *kv = cli_configs[i];
    if (!strchr(kv, '=')) {
      const char *msg = "--config requires key=value";
      if (json_out) {
        print_json_err(msg, false);
      } else {
        fprintf(stderr, "%s\n", msg);
      }
      return EXIT_FAILURE;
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
    if (json_out) {
      print_json_err(err, result.displaced_declined);
    } else {
      fprintf(stderr, "%s\n", err[0] ? err : "could not run app");
    }
    return EXIT_FAILURE;
  }

  if (json_out) {
    print_json_ok(&result);
  } else {
    printf("%s %s (generation %" PRIu64 ", device %s, state %s)\n",
           result.reused_app ? "Already running" : "Running", result.app_id,
           result.generation, result.device_id, result.state_dir);
  }
  return EXIT_SUCCESS;
}

int main(int argc, char *argv[]) {
  if (argc < 2 || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) {
    usage(stdout);
    return argc < 2 ? EXIT_FAILURE : EXIT_SUCCESS;
  }
  if (!strcmp(argv[1], "run")) {
    return cmd_run(argc - 2, argv + 2);
  }
  fprintf(stderr, "unknown command: %s\n", argv[1]);
  usage(stderr);
  return EXIT_FAILURE;
}
