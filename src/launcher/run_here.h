#ifndef VULTITAP_LAUNCHER_RUN_HERE_H
#define VULTITAP_LAUNCHER_RUN_HERE_H

#include "fabric/invite_token.h"
#include "host/provision.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  VT_RUN_HERE_MAX_CONFIGS = 16,
  VT_RUN_HERE_CONFIG_MAX = 256,
};

typedef struct {
  char app_id[VT_INVITE_APP_SIZE];
  char helper_path[512];
  char profile[VT_INVITE_PROFILE_SIZE];
  char app_observer[VT_INVITE_APP_SIZE];
  char configs[VT_RUN_HERE_MAX_CONFIGS][VT_RUN_HERE_CONFIG_MAX];
  size_t config_count;

  bool has_observer;
  char observer_id[VT_INVITE_APP_SIZE];
  char observer_exec[512];
  char observer_profile[VT_INVITE_PROFILE_SIZE];
  char observer_args[256];
} vt_run_here_spec;

typedef bool (*vt_run_here_confirm_fn)(void *ctx, const char *running_app,
                                       const char *next_app);

typedef struct {
  const char *state_dir;
  const char *host_bin;
  const char *observer_override; /* NULL to use spec default; "none" to clear */
  const char *bind_address;
  const char *advertise_address;
  const char *tls_name;
  const char *display_driver;
  uint16_t port; /* 0 keeps local-only default */
  bool display;
  bool replace;
  bool set_default;
  vt_run_here_confirm_fn confirm_replace;
  void *confirm_ctx;
} vt_run_here_options;

typedef struct {
  char state_dir[512];
  char control_socket[600];
  char device_id[VT_DEVICE_ID_SIZE];
  char app_id[VT_INVITE_APP_SIZE];
  char observer[VT_INVITE_APP_SIZE];
  char display_state[32];
  uint64_t generation;
  bool reused_host;
  bool reused_app;
  bool displaced_declined;
} vt_run_here_result;

/* load an app shortcut INI file and resolve relative helper/observer paths
 * against the directory containing the shortcut file */
bool vt_run_here_load_shortcut(const char *path, vt_run_here_spec *spec,
                               char *err, size_t err_cap);

/* ensure a private local vultitap-host is running for state_dir, register
 * the trusted app (and optional observer), preserve live revisions, prompt
 * before displacing a different running app, and wait for actual startup */
bool vt_run_here_exec(const vt_run_here_spec *spec,
                      const vt_run_here_options *opts,
                      vt_run_here_result *result, char *err, size_t err_cap);

/* poll a host's status endpoint until selection of app_id at >= expected_gen
 * finishes; writes the final status JSON reply into final_reply */
typedef bool (*vt_status_query_fn)(void *ctx, char *reply, size_t reply_cap,
                                   char *err, size_t err_cap);
bool vt_launcher_wait_selection(vt_status_query_fn query_status, void *ctx,
                                const char *app_id, uint64_t expected_gen,
                                char *final_reply, size_t final_reply_cap,
                                char *err, size_t err_cap);

#endif
