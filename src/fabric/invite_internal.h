#ifndef VULTITAP_INVITE_INTERNAL_H
#define VULTITAP_INVITE_INTERNAL_H

#include "apps/app.h"
#include "fabric/invite_token.h"

#include <string.h>

static inline bool vt_invite_valid_label(const char *text, size_t length) {
  for (size_t i = 0; i < length; i++) {
    unsigned char c = (unsigned char)text[i];
    if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
        !(c >= '0' && c <= '9') && c != '-' && c != '_' && c != '.') {
      return false;
    }
  }
  return true;
}

static inline bool vt_invite_valid_profile(const vt_invite *invite) {
  return vt_invite_valid_endpoint(invite->address, invite->tls_name) &&
         invite->port &&
         vt_invite_valid_label(invite->app_id, strlen(invite->app_id)) &&
         vt_invite_valid_label(invite->app_profile,
                               strlen(invite->app_profile)) &&
         invite->seat_hint <= VT_MAX_ENDPOINTS && invite->trust_size &&
         invite->trust_size <= sizeof(invite->trust);
}

#endif
