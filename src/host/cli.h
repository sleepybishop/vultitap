#ifndef VULTITAP_HOST_CLI_H
#define VULTITAP_HOST_CLI_H

#include "host/provision.h"

#include <qlinq.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct vt_host_cli_options {
  qlinq_endpoint_config_t listen_config;
  const char *trust_arg;
  const char *bind_address;
  const char *advertise;
  const char *tls_name;
  const char *state_dir;
  const char *catalog_path;
  const char *control_socket;
  const char *waiting_bin;
  const char *display_driver;
  const char *startup_app;
  const char *multicast_group;
  const char *multicast_port_str;
  const char *multicast_iface;
  uint16_t service_port;
  bool empty_catalog;
  bool service_mode;
  bool no_tui;
  bool local_display;
  bool local_display_set;
} vt_host_cli_options;

/* parse host CLI arguments and environment defaults; on false return,
 * exit_code is set to EXIT_SUCCESS (--help) or EXIT_FAILURE */
bool vt_host_cli_parse(int argc, char *argv[], vt_host_cli_options *opts,
                       int *exit_code);

/* apply CLI overrides to profile and validate listener and SSM settings */
bool vt_host_cli_apply_profile(const vt_host_cli_options *opts,
                               vt_host_profile *profile,
                               qlinq_group_delivery_config_t *group_delivery,
                               const char **out_bind, const char **out_adv,
                               const char **out_tls_name);

#endif
