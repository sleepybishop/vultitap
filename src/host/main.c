#define _POSIX_C_SOURCE 200809L

#include "host/cli.h"
#include "host/console.h"
#include "host/runtime.h"
#include "ipc/wire.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

bool vt_host_report_select(vt_session *session, const char *id,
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

/* keep the observer from the same revision as the app, including when
 * no observer was selected; an admin may reload the catalog during open */
static void remember_observer(vt_host_runtime *host, const char *app_id,
                              const char *observer_override) {
  if (!host->display) {
    return;
  }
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

static void apply_app_observer(vt_host_runtime *host, const char *app_id) {
  if (!host->display) {
    return;
  }
  if (!host->pending_observer_set) {
    remember_observer(host, app_id, NULL);
  }
  const vt_observer_def *obs =
      host->pending_observer.id[0] ? &host->pending_observer : NULL;
  host->pending_observer_set = false;
  vt_session_view view = vt_session_status(host->session);
  vt_display_on_app_change(host->display, view.app_id, view.generation, obs,
                           &host->invites, host->network);
}

void vt_host_on_select_started(void *context, const char *app_id,
                               const char *observer_override) {
  vt_host_runtime *host = context;
  if (!host->display) {
    return;
  }
  remember_observer(host, app_id, observer_override);
  if (vt_session_status(host->session).switching) {
    vt_display_stop_observer(host->display, host->network);
  } else {
    apply_app_observer(host, app_id);
  }
}

static void on_control_shutdown(void *context) {
  (void)context;
  stop_requested = 1;
}

static void on_admin_request(void *context, uint32_t operator_id,
                             const char *operator_name, const char *command,
                             char *reply, size_t reply_cap) {
  (void)operator_name;
  vt_host_runtime *host = context;
  if (vt_operators_is_owner(&host->operators, operator_id)) {
    vt_control_execute_owner(&host->control_env, command, reply, reply_cap);
  } else {
    vt_control_execute_operator(&host->control_env, command, reply, reply_cap);
  }
}

static bool configure_app_thread(vt_host_runtime *host) {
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

bool vt_host_set_video_fps(vt_net_host *network, const char *value) {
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
  vt_host_runtime *host = context;
  vt_session_view view = vt_session_status(host->session);
  if (view.app_id && !strcmp(view.app_id, app_id) && view.manifest &&
      view.manifest->profile[0]) {
    return view.manifest->profile;
  }
  const vt_app_def *def = vt_catalog_store_find_app(host->catalog, app_id);
  return def ? def->profile : NULL;
}

static void report_checkpoint(vt_host_runtime *host, const char *path,
                              bool load, vt_checkpoint_result result) {
  char msg[256];
  if (result == VT_CHECKPOINT_UNAVAILABLE) {
    snprintf(msg, sizeof(msg),
             "The active app does not support this save-state operation.");
    if (host->tui) {
      vt_host_tui_toast(host->tui, true, msg);
      return;
    }
    fprintf(stderr, "%s\n", msg);
  } else if (result == VT_CHECKPOINT_FAILED) {
    snprintf(msg, sizeof(msg), "Could not %s state: %.180s",
             load ? "load" : "save", path);
    if (host->tui) {
      vt_host_tui_toast(host->tui, true, msg);
      return;
    }
    fprintf(stderr, "%s\n", msg);
  } else {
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
    printf("%s state %s %s\n", load ? "Loaded" : "Saved", load ? "from" : "to",
           path);
  }
}

bool vt_host_begin_checkpoint(vt_host_runtime *host, const char *path,
                              bool load) {
  vt_checkpoint_result result =
      vt_session_checkpoint(host->session, path, load);
  if (result == VT_CHECKPOINT_PENDING) {
    snprintf(host->checkpoint_path, sizeof(host->checkpoint_path), "%s", path);
    host->checkpoint_load = load;
    if (host->tui) {
      vt_host_tui_toast(host->tui, false,
                        load ? "Loading state..." : "Saving state...");
    }
    return true;
  }
  report_checkpoint(host, path, load, result);
  return result == VT_CHECKPOINT_OK;
}

static bool tui_start_checkpoint(void *context, const char *path, bool load) {
  return vt_host_begin_checkpoint(context, path, load);
}

static int run(vt_host_runtime *host) {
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
      } else {
        vt_host_report_select(session, id, selected);
      }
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
      host->control_env.last_notice_level = nlevel;
      snprintf(host->control_env.last_notice,
               sizeof(host->control_env.last_notice), "%s", notice);
      if (host->tui) {
        vt_host_tui_toast(host->tui, nlevel >= VT_NOTICE_WARN, notice);
      } else {
        fprintf(nlevel >= VT_NOTICE_WARN ? stderr : stdout, "notice: %s\n",
                notice);
      }
    }
    while (index < count && !host->checkpoint_path[0] &&
           !vt_session_status(session).switching) {
      char byte = bytes[index++];
      if (byte == '\n') {
        line[length] = '\0';
        if (!bad_line && !vt_host_console_run(host, line)) {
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
    uint64_t now_ns = vt_ipc_now();
    uint64_t input_wake = host->network
                              ? vt_net_host_expire_inputs(host->network, now_ns)
                              : UINT64_MAX;
    uint64_t tui_wake =
        host->tui ? vt_host_tui_draw(host->tui, now_ns) : UINT64_MAX;
    uint64_t disp_wake =
        host->display ? vt_display_poll(host->display, host->network, now_ns)
                      : UINT64_MAX;
    uint64_t wake_ns;
    if (vt_session_step(session, now_ns, &wake_ns) != 0) {
      if (host->display) {
        vt_display_stop_observer(host->display, host->network);
      }
      if (host->tui) {
        vt_host_tui_toast(host->tui, true,
                          "App stopped after an internal error.");
      } else {
        fputs("idle: app step failed\n", stderr);
      }
    }
    if (input_wake < wake_ns) {
      wake_ns = input_wake;
    }
    if (tui_wake < wake_ns) {
      wake_ns = tui_wake;
    }
    if (disp_wake < wake_ns) {
      wake_ns = disp_wake;
    }
    int ready;
    if (host->network) {
      if (vt_net_host_publish(host->network) < 0) {
        snprintf(host->fatal_error, sizeof(host->fatal_error),
                 "QLINQ publish failed");
        return EXIT_FAILURE;
      }
      uint64_t retry = vt_net_host_retry_at(host->network);
      int timeout = vt_ipc_poll_ms(retry < wake_ns ? retry : wake_ns);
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
    } else {
      struct pollfd fds[16];
      size_t nfds = 0;
      if (!host->service_mode && !console_closed) {
        fds[nfds++] = input;
      }
      size_t ctl_start = nfds;
      size_t ctl_count = host->control_server
                             ? vt_control_server_fill_poll(
                                   host->control_server, fds + nfds, 16 - nfds)
                             : 0;
      nfds += ctl_count;
      int polled = poll(fds, nfds, vt_ipc_poll_ms(wake_ns));
      if (polled > 0 && ctl_count) {
        vt_control_server_service(host->control_server, &host->control_env,
                                  fds + ctl_start, ctl_count);
      }
      ready = polled < 0 ? polled : (ctl_start && fds[0].revents ? 1 : 0);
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

    if (host->tui) {
      if (!vt_host_tui_input(host->tui, vt_ipc_now())) {
        return EXIT_SUCCESS;
      }
      continue;
    }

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
        vt_host_console_run(host, line);
        length = 0;
      }
      console_closed = true;
    }
  }
  return EXIT_SUCCESS;
}

static bool open_network(vt_host_runtime *host,
                         const qlinq_endpoint_config_t *config) {
  if (!configure_app_thread(host)) {
    return false;
  }
  host->context = qlinq_context_create(NULL);
  if (host->context) {
    if (host->artifacts.root[0]) {
      host->upload = (vt_app_upload){.store = &host->artifacts,
                                     .approved_path = host->approved_path,
                                     .fd = -1};
      host->network = vt_net_host_open_provisioned(
          host->context, config, host->session, &host->invites,
          vt_app_upload_handle, &host->upload);
    } else {
      host->network = vt_net_host_open_invites(host->context, config,
                                               host->session, &host->invites);
    }
  }
  if (!host->network) {
    fputs("could not open QLINQ listener\n", stderr);
    return false;
  }
  host->invites.app_profile = invite_profile;
  host->invites.profile_context = host;
  vt_net_host_set_operators(host->network, &host->operators, on_admin_request,
                            host);
  const char *trace = getenv("VULTITAP_TRACE_FILE");
  if (trace && *trace) {
    int trace_fd = open(trace, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    host->trace = trace_fd >= 0 ? fdopen(trace_fd, "w") : NULL;
    if (!host->trace) {
      if (trace_fd >= 0) {
        close(trace_fd);
      }
      perror(trace);
      return false;
    }
    vt_net_host_set_trace(host->network, host->trace);
  }
  const char *video_fps = getenv("VULTITAP_VIDEO_FPS");
  if (video_fps && *video_fps &&
      !vt_host_set_video_fps(host->network, video_fps)) {
    return false;
  }
  return true;
}

int main(int argc, char *argv[]) {
  vt_host_cli_options opts;
  int exit_code = EXIT_FAILURE;
  if (!vt_host_cli_parse(argc, argv, &opts, &exit_code)) {
    return exit_code;
  }

  vt_host_runtime host = {.service_mode = opts.service_mode,
                          .app_wake = {-1, -1},
                          .upload = {.fd = -1}};
  char err[256] = {0};
  int state_lock = -1;
  if (opts.state_dir && *opts.state_dir) {
    state_lock = vt_provision_lock_dir(opts.state_dir, err, sizeof(err));
    if (state_lock < 0) {
      fprintf(stderr, "%s\n", err);
      return EXIT_FAILURE;
    }
    char saved[600];
    snprintf(saved, sizeof(saved), "%s/host.conf", opts.state_dir);
    struct stat saved_st;
    if (lstat(saved, &saved_st) == 0) {
      if (!S_ISREG(saved_st.st_mode) ||
          !vt_provision_load_profile(saved, &host.profile, err, sizeof(err))) {
        fprintf(stderr, "%s\n",
                err[0] ? err : "could not read existing host.conf");
        close(state_lock);
        return EXIT_FAILURE;
      }
    } else if (errno != ENOENT) {
      fprintf(stderr, "could not inspect %s: %s\n", saved, strerror(errno));
      close(state_lock);
      return EXIT_FAILURE;
    }
  }

  qlinq_group_delivery_config_t group_delivery = {0};
  const char *bind_address = NULL;
  const char *adv = NULL;
  const char *tls_name = NULL;
  if (!vt_host_cli_apply_profile(&opts, &host.profile, &group_delivery,
                                 &bind_address, &adv, &tls_name)) {
    if (state_lock >= 0) {
      close(state_lock);
    }
    return EXIT_FAILURE;
  }
  if (opts.state_dir && *opts.state_dir &&
      !vt_provision_init_dir(opts.state_dir, &host.profile, err, sizeof(err))) {
    fprintf(stderr, "%s\n", err);
    if (state_lock >= 0) {
      close(state_lock);
    }
    return EXIT_FAILURE;
  }

  const char *catalog_path = host.profile.catalog_path;
  const char *control_socket = host.profile.control_socket;
  bool local_display = host.profile.display_enabled;
  const char *waiting_bin = host.profile.waiting_bin;
  const char *display_driver = host.profile.display_driver;
  const char *startup_app =
      host.profile.default_app[0] ? host.profile.default_app : NULL;

  qlinq_endpoint_config_t config = opts.listen_config;
  const char *trust_arg = opts.trust_arg;
  /* auto-enable invite listener from provisioned identity when port is set */
  if (!config.port && host.profile.port && host.profile.cert_path[0] &&
      host.profile.key_path[0]) {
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

  const char *display_address = NULL;
  if (config.port) {
    config.bind_addresses[0] = bind_address;
    config.group_delivery = group_delivery;
    if (!vt_invites_init(&host.invites, adv, config.port, tls_name,
                         trust_arg)) {
      fputs("could not configure the invite address or public trust "
            "certificate\n",
            stderr);
      if (state_lock >= 0) {
        close(state_lock);
      }
      return EXIT_FAILURE;
    }
    char op_store[600] = {0};
    if (host.profile.state_dir[0]) {
      snprintf(op_store, sizeof(op_store), "%s/operators.conf",
               host.profile.state_dir);
    }
    if (!vt_operators_init(&host.operators, op_store[0] ? op_store : NULL, adv,
                           config.port, tls_name, trust_arg)) {
      fputs("could not initialize operator trust store\n", stderr);
      vt_invites_clear(&host.invites);
      if (state_lock >= 0) {
        close(state_lock);
      }
      return EXIT_FAILURE;
    }
    display_address = host.invites.profile.address;
    if (opts.no_tui && !host.service_mode &&
        vt_net_is_loopback_address(bind_address)) {
      fprintf(stderr,
              "note: invite listener bound to %s; pass --bind <lan-ip> "
              "or set VULTITAP_BIND_ADDRESS for remote guests\n",
              bind_address);
    }
  }
  if (!install_signals()) {
    perror("sigaction");
    vt_operators_clear(&host.operators);
    vt_invites_clear(&host.invites);
    if (state_lock >= 0) {
      close(state_lock);
    }
    return EXIT_FAILURE;
  }
  setvbuf(stdout, NULL, _IOLBF, 0);

  vt_catalog_entry builtins[16];
  size_t builtin_count = vt_builtin_catalog_count;
  if (builtin_count >= 16) {
    vt_operators_clear(&host.operators);
    vt_invites_clear(&host.invites);
    if (state_lock >= 0) {
      close(state_lock);
    }
    return EXIT_FAILURE;
  }
  memcpy(builtins, vt_builtin_catalog, builtin_count * sizeof(*builtins));
  bool initial_catalog = opts.state_dir && *opts.state_dir && catalog_path &&
                         *catalog_path && access(catalog_path, F_OK) != 0 &&
                         errno == ENOENT;
  bool seed = !opts.empty_catalog &&
              (initial_catalog || !catalog_path || !*catalog_path);
  host.catalog = vt_catalog_store_create(builtins, builtin_count, seed);
  if (!host.catalog) {
    fputs("could not initialize catalog store\n", stderr);
    vt_operators_clear(&host.operators);
    vt_invites_clear(&host.invites);
    if (state_lock >= 0) {
      close(state_lock);
    }
    return EXIT_FAILURE;
  }
  vt_catalog_store_set_storage_root(host.catalog, host.profile.storage_root);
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
        vt_operators_clear(&host.operators);
        vt_invites_clear(&host.invites);
        if (state_lock >= 0) {
          close(state_lock);
        }
        return EXIT_FAILURE;
      }
    }
  }
  vt_catalog_store_allow_missing_observers(host.catalog, false);
  vt_catalog_store_set_path(host.catalog, catalog_path);

  vt_session *session = vt_session_create(NULL, 0);
  if (!session) {
    vt_catalog_store_destroy(host.catalog);
    vt_operators_clear(&host.operators);
    vt_invites_clear(&host.invites);
    if (state_lock >= 0) {
      close(state_lock);
    }
    fputs("could not allocate session\n", stderr);
    return EXIT_FAILURE;
  }
  host.session = session;
  int status = EXIT_FAILURE;
  if (host.artifacts.root[0]) {
    host.artifact_checker = vt_artifact_checker_open(&host.artifacts);
    if (!host.artifact_checker) {
      fputs("Could not start artifact verifier.\n", stderr);
      goto done;
    }
    vt_catalog_store_set_checker(host.catalog, host.artifact_checker);
  }
  vt_catalog_store_bind_session(host.catalog, session);
  if (config.port && !open_network(&host, &config)) {
    goto done;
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
      .invites = config.port ? &host.invites : NULL,
      .operators = config.port ? &host.operators : NULL,
      .display = host.display,
      .start_checkpoint = tui_start_checkpoint,
      .on_select_started = vt_host_on_select_started,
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
  bool startup_ok = true;
  if (startup_app) {
    vt_select_result sel = vt_session_select(session, startup_app);
    startup_ok = vt_host_report_select(session, startup_app, sel);
    if (startup_ok && sel == VT_SELECT_OK) {
      apply_app_observer(&host, startup_app);
    }
    if (!startup_ok && host.service_mode) {
      /* in service mode a failed default app leaves management available */
      startup_ok = true;
    }
  }
  if (startup_ok) {
    if (host.network && !opts.no_tui) {
      vt_host_tui_config tui_cfg = {
          .session = session,
          .catalog = host.catalog,
          .network = host.network,
          .invites = &host.invites,
          .address = display_address,
          .bind_address = config.bind_addresses[0],
          .port = config.port,
          .start_checkpoint = tui_start_checkpoint,
          .on_select_started = vt_host_on_select_started,
          .context = &host,
      };
      host.tui = vt_host_tui_open(&tui_cfg);
    }
    if (host.service_mode) {
      printf("ready (port=%u)\n", (unsigned)config.port);
      fflush(stdout);
    }
    status = run(&host);
  }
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
  vt_session_destroy(session);
  vt_catalog_store_destroy(host.catalog);
  vt_wake_close(&host.app_wake);
  if (state_lock >= 0) {
    close(state_lock);
  }
  return status;
}
