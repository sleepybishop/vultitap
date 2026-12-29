#ifndef VULTITAP_LAUNCHER_DISPATCH_H
#define VULTITAP_LAUNCHER_DISPATCH_H

#include "client/return_store.h"
#include "fabric/invite_token.h"

#include <stdbool.h>
#include <stddef.h>

enum {
  VT_MAX_HANDLERS = 16,
  VT_HANDLER_NAME_MAX = 64,
};

typedef struct {
  char name[VT_HANDLER_NAME_MAX];
  char profile[VT_INVITE_PROFILE_SIZE];
  char executable[512];
  bool preferred;
} vt_client_handler;

typedef struct {
  vt_client_handler entries[VT_MAX_HANDLERS];
  size_t count;
} vt_handler_registry;

/* load compiled-in defaults (av-v1 -> vultitap-client, dual-screen-v1 ->
 * vultitap-ds) overlaid with optional <store_dir>/handlers.ini */
void vt_handlers_load(const char *store_dir, vt_handler_registry *reg);

/* select an installed executable for profile (or explicit client_override);
 * returns false without connecting when no compatible handler is installed */
bool vt_handlers_select(const vt_handler_registry *reg, const char *profile,
                        const char *client_override, char *exec_out,
                        size_t exec_cap, char *name_out, size_t name_cap,
                        char *err, size_t err_cap);

/* decode invite from VT1-... token, .vti file, or fd (when fd >= 0) without
 * connecting; also returns canonical VT1 text */
bool vt_dispatch_load_invite(const char *token_or_path, int fd,
                             vt_invite *invite,
                             char canonical[VT_INVITE_TEXT_SIZE], char *err,
                             size_t err_cap);

/* spawn the chosen client handler and deliver the VT1 invite privately over
 * an inherited pipe via --invite-fd; never puts token text in argv or files */
bool vt_dispatch_spawn(const char *exec_path, const char *canonical_token,
                       int extra_argc, char *const extra_argv[], bool wait_exit,
                       int *exit_code_out, char *err, size_t err_cap);

/* spawn the chosen client handler and deliver a saved vt_return_record
 * privately over an inherited pipe via --return-fd */
bool vt_dispatch_spawn_return(const char *exec_path,
                              const vt_return_record *record, int extra_argc,
                              char *const extra_argv[], bool wait_exit,
                              int *exit_code_out, char *err, size_t err_cap);

#endif
