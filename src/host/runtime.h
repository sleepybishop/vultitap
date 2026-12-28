#ifndef VULTITAP_HOST_RUNTIME_H
#define VULTITAP_HOST_RUNTIME_H

#include "fabric/invite.h"
#include "fabric/qlinq_provisioned.h"
#include "host/app_upload.h"
#include "host/catalog_store.h"
#include "host/control.h"
#include "host/display.h"
#include "host/provision.h"
#include "host/session.h"
#include "host/tui.h"
#include "platform/platform.h"

#include <stdbool.h>
#include <stdio.h>

typedef struct vt_host_runtime {
  vt_session *session;
  vt_catalog_store *catalog;
  char checkpoint_path[256];
  char fatal_error[160];
  bool checkpoint_load;
  bool service_mode;
  bool pending_observer_set;
  vt_observer_def pending_observer;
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
} vt_host_runtime;

bool vt_host_report_select(vt_session *session, const char *id,
                           vt_select_result result);
bool vt_host_begin_checkpoint(vt_host_runtime *host, const char *path,
                              bool load);
void vt_host_on_select_started(void *context, const char *app_id,
                               const char *observer_override);
bool vt_host_set_video_fps(vt_net_host *network, const char *value);

#endif
