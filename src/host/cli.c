#define _POSIX_C_SOURCE 200809L

#include "host/cli.h"
#include "fabric/invite.h"
#include "fabric/qlinq_session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

bool vt_host_cli_parse(int argc, char *argv[], vt_host_cli_options *opts,
                       int *exit_code) {
  *opts = (vt_host_cli_options){
      .bind_address = getenv("VULTITAP_BIND_ADDRESS"),
      .advertise = getenv("VULTITAP_INVITE_ADDRESS"),
      .tls_name = getenv("VULTITAP_TLS_SERVER_NAME"),
      .state_dir = getenv("VULTITAP_STATE_DIR"),
      .multicast_group = getenv("VULTITAP_MULTICAST_GROUP"),
      .multicast_port_str = getenv("VULTITAP_MULTICAST_PORT"),
      .multicast_iface = getenv("VULTITAP_MULTICAST_INTERFACE"),
  };
  if (opts->multicast_group && !*opts->multicast_group) {
    opts->multicast_group = NULL;
  }
  if (opts->multicast_port_str && !*opts->multicast_port_str) {
    opts->multicast_port_str = NULL;
  }
  if (opts->multicast_iface && !*opts->multicast_iface) {
    opts->multicast_iface = NULL;
  }

  int argument = 1;
  if (argc >= 6 && strcmp(argv[argument], "--listen-invites") == 0) {
    uint16_t port = 0;
    if (!parse_port_arg(argv[2], &port)) {
      fputs("use a port from 1 to 65535 for --listen-invites\n", stderr);
      *exit_code = EXIT_FAILURE;
      return false;
    }
    /* guests verify the server; private admission authenticates guests */
    opts->listen_config = (qlinq_endpoint_config_t){
        .bind_address_count = 1,
        .port = port,
        .idle_timeout_ms = 5000,
        .security = {.certificate_file = argv[3],
                     .private_key_file = argv[4],
                     .allow_insecure_peer = true},
    };
    opts->trust_arg = argv[5];
    argument = 6;
  }
  if (argument < argc && strcmp(argv[argument], "--no-tui") == 0) {
    opts->no_tui = true;
    argument++;
  }
  bool help = argc - argument == 1 && strcmp(argv[argument], "--help") == 0;
  if (!help) {
    while (argument < argc) {
      if (strcmp(argv[argument], "--select") == 0 && argument + 1 < argc &&
          !opts->startup_app) {
        opts->startup_app = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--catalog") == 0 &&
                 argument + 1 < argc) {
        opts->catalog_path = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--empty-catalog") == 0) {
        opts->empty_catalog = true;
        argument++;
      } else if (strcmp(argv[argument], "--service") == 0) {
        opts->service_mode = true;
        argument++;
      } else if (strcmp(argv[argument], "--no-tui") == 0 && !opts->no_tui) {
        opts->no_tui = true;
        argument++;
      } else if (strcmp(argv[argument], "--state-dir") == 0 &&
                 argument + 1 < argc) {
        opts->state_dir = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--port") == 0 && argument + 1 < argc) {
        if (!parse_port_arg(argv[argument + 1], &opts->service_port)) {
          fputs("invalid --port value\n", stderr);
          *exit_code = EXIT_FAILURE;
          return false;
        }
        argument += 2;
      } else if (strcmp(argv[argument], "--control-socket") == 0 &&
                 argument + 1 < argc) {
        opts->control_socket = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--local-display") == 0) {
        opts->local_display = true;
        opts->local_display_set = true;
        argument++;
      } else if (strcmp(argv[argument], "--no-local-display") == 0) {
        opts->local_display = false;
        opts->local_display_set = true;
        argument++;
      } else if (strcmp(argv[argument], "--waiting-bin") == 0 &&
                 argument + 1 < argc) {
        opts->waiting_bin = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--display-driver") == 0 &&
                 argument + 1 < argc) {
        opts->display_driver = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--bind") == 0 && argument + 1 < argc) {
        opts->bind_address = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--advertise") == 0 &&
                 argument + 1 < argc) {
        opts->advertise = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--tls-name") == 0 &&
                 argument + 1 < argc) {
        opts->tls_name = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--multicast-group") == 0 &&
                 argument + 1 < argc) {
        opts->multicast_group = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--multicast-port") == 0 &&
                 argument + 1 < argc) {
        opts->multicast_port_str = argv[argument + 1];
        argument += 2;
      } else if (strcmp(argv[argument], "--multicast-interface") == 0 &&
                 argument + 1 < argc) {
        opts->multicast_iface = argv[argument + 1];
        argument += 2;
      } else {
        break;
      }
    }
  }
  if (help || argument != argc) {
    fputs("usage: vultitap-host-qlinq [--listen-invites <port> <cert> <key> "
          "<trust>] [--state-dir <dir>] [--catalog <file>] [--empty-catalog] "
          "[--service] [--port <port>] [--control-socket <path>] "
          "[--local-display|--no-local-display] [--waiting-bin <path>] "
          "[--display-driver <name>] [--bind <ip>] [--advertise <ip>] "
          "[--tls-name <name>] [--multicast-group <ip>] "
          "[--multicast-port <port>] [--multicast-interface <ip>] [--no-tui] "
          "[--select <id>]\n",
          help ? stdout : stderr);
    *exit_code = help ? EXIT_SUCCESS : EXIT_FAILURE;
    return false;
  }

  /* explicit certificate listeners and provisioned devices have separate
   * identities; accepting both would save a profile that cannot restart */
  if (opts->listen_config.port &&
      ((opts->state_dir && *opts->state_dir) || opts->service_port)) {
    fputs("--listen-invites cannot be combined with --state-dir or --port\n",
          stderr);
    *exit_code = EXIT_FAILURE;
    return false;
  }
  if (opts->service_port && (!opts->state_dir || !*opts->state_dir)) {
    fputs("--port requires --state-dir\n", stderr);
    *exit_code = EXIT_FAILURE;
    return false;
  }
  if (opts->service_mode) {
    opts->no_tui = true;
  }
  return true;
}

bool vt_host_cli_apply_profile(const vt_host_cli_options *opts,
                               vt_host_profile *profile,
                               qlinq_group_delivery_config_t *group_delivery,
                               const char **out_bind, const char **out_adv,
                               const char **out_tls_name) {
#define PROFILE_OVERRIDE(field, value)                                         \
  do {                                                                         \
    if ((value) && strlen(value) >= sizeof(profile->field)) {                  \
      fputs(#field " is too long\n", stderr);                                  \
      return false;                                                            \
    }                                                                          \
    if ((value) && *(value))                                                   \
      snprintf(profile->field, sizeof(profile->field), "%s", (value));         \
  } while (0)
  PROFILE_OVERRIDE(bind_address, opts->bind_address);
  PROFILE_OVERRIDE(advertise_address, opts->advertise);
  PROFILE_OVERRIDE(tls_name, opts->tls_name);
  PROFILE_OVERRIDE(catalog_path, opts->catalog_path);
  PROFILE_OVERRIDE(control_socket, opts->control_socket);
  PROFILE_OVERRIDE(waiting_bin, opts->waiting_bin);
  PROFILE_OVERRIDE(display_driver, opts->display_driver);
  PROFILE_OVERRIDE(default_app, opts->startup_app);
#undef PROFILE_OVERRIDE
  if (opts->service_port || opts->listen_config.port) {
    profile->port =
        opts->service_port ? opts->service_port : opts->listen_config.port;
  }
  if (opts->local_display_set) {
    profile->display_enabled = opts->local_display;
  }

  /* check the effective listener before creating the device certificate or
   * saving the profile; VT1 has narrower address rules than the transport */
  const char *bind_address =
      profile->bind_address[0] ? profile->bind_address : "127.0.0.1";
  const char *advertise = profile->advertise_address;
  const char *adv = *advertise ? advertise : bind_address;
  const char *name = profile->tls_name[0] ? profile->tls_name : adv;
  if (profile->port || (opts->state_dir && *opts->state_dir)) {
    if (!vt_net_valid_ip_address(bind_address)) {
      fprintf(stderr, "invalid bind address: %s\n", bind_address);
      return false;
    }
    if (!vt_invite_valid_endpoint(adv, name)) {
      fputs("listener requires a unicast IPv4 address and valid TLS name; "
            "use --advertise with a wildcard bind\n",
            stderr);
      return false;
    }
  }
  *group_delivery = (qlinq_group_delivery_config_t){0};
  if (opts->multicast_group) {
    if (!profile->port) {
      fputs("--multicast-group requires --listen-invites or --port\n", stderr);
      return false;
    }
    if (!*opts->multicast_group ||
        !vt_net_valid_multicast_address(opts->multicast_group)) {
      fprintf(stderr, "invalid SSM multicast group address: %s\n",
              opts->multicast_group);
      return false;
    }
    uint16_t mport = 0;
    if (opts->multicast_port_str) {
      if (!parse_port_arg(opts->multicast_port_str, &mport)) {
        fprintf(stderr, "invalid multicast port: %s\n",
                opts->multicast_port_str);
        return false;
      }
    } else if (profile->port < UINT16_MAX) {
      mport = (uint16_t)(profile->port + 1);
    } else {
      fputs("specify --multicast-port when listener port is 65535\n", stderr);
      return false;
    }
    if (mport == profile->port) {
      fputs("multicast port must differ from the listener port\n", stderr);
      return false;
    }
    const char *miface =
        opts->multicast_iface ? opts->multicast_iface : bind_address;
    if (!*miface || !vt_net_valid_interface_address(miface)) {
      fprintf(stderr, "invalid multicast interface address: %s\n", miface);
      return false;
    }
    if (!vt_net_same_address_family(opts->multicast_group, miface) ||
        !vt_net_same_address_family(opts->multicast_group, bind_address)) {
      fputs("multicast group, interface, and bind address must use the same "
            "IP version\n",
            stderr);
      return false;
    }
    *group_delivery = (qlinq_group_delivery_config_t){
        .enabled = true,
        .group_address = opts->multicast_group,
        .port = mport,
        .interface_address = miface,
    };
  } else if (opts->multicast_port_str || opts->multicast_iface) {
    fputs("--multicast-port and --multicast-interface require "
          "--multicast-group\n",
          stderr);
    return false;
  }
  *out_bind = bind_address;
  *out_adv = adv;
  *out_tls_name = name;
  return true;
}
