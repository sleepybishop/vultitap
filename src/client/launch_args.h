#ifndef VULTITAP_CLIENT_LAUNCH_ARGS_H
#define VULTITAP_CLIENT_LAUNCH_ARGS_H

#include "client/return_store.h"
#include "client/runtime.h"
#include "fabric/invite_token.h"

#include <stdbool.h>
#include <stddef.h>

typedef enum {
  VT_LAUNCH_NONE = 0,
  VT_LAUNCH_INVITE = 1,
  VT_LAUNCH_RETURN = 2,
} vt_launch_kind;

typedef struct {
  vt_launch_kind kind;
  vt_invite invite;
  vt_return_record return_rec;
  const char *return_file;
  const char *remember_path;
} vt_launch_target;

/* parse --invite-fd, --invite-file, --return-fd, --return-file, or --remember;
 * returns 1 if consumed, 0 if argv[*index] is another option, or -1 on error */
int vt_launch_parse_option(int argc, char *const argv[], int *index,
                           vt_launch_target *target, char *err, size_t err_cap);

/* load a bare VT1-... token or .vti path into an unset launch target */
bool vt_launch_load_positional(const char *arg, vt_launch_target *target,
                               char *err, size_t err_cap);

/* connect runtime using the parsed invite or saved return record */
bool vt_launch_connect(vt_client_runtime *rt, const vt_launch_target *target,
                       char *err, size_t err_cap);

/* export and save return material once welcome is received; idempotent */
bool vt_launch_maybe_remember(const vt_client_runtime *rt,
                              const vt_launch_target *target, bool *saved);

/* scrub invite and return credentials from memory */
void vt_launch_target_cleanse(vt_launch_target *target);

#endif
