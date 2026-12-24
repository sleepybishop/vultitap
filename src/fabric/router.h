#ifndef VULTITAP_ROUTER_H
#define VULTITAP_ROUTER_H

#include "apps/app.h"

typedef struct {
  uint64_t generation;
  uint64_t lease;
  uint32_t seat;
} vt_grant;

typedef struct {
  uint64_t generation;
  uint64_t lease;
  vt_media_endpoint endpoint;
} vt_media_grant;

typedef struct {
  uint64_t owner;
  uint64_t lease;
} vt_seat;

typedef struct {
  vt_manifest manifest;
  uint64_t generation;
  uint64_t next_lease;
  /* each seat uses the slot of its first endpoint */
  vt_seat seats[VT_MAX_ENDPOINTS];
  uint64_t sequences[VT_MAX_ENDPOINTS];
  vt_seat media[2]; /* camera and microphone grants are independent of seats */
} vt_router;

bool vt_router_claim(vt_router *, uint64_t owner, uint32_t seat, vt_grant *);
bool vt_router_owns_seat(vt_router *, uint64_t owner, const vt_grant *);
bool vt_router_release(vt_router *, uint64_t owner, const vt_grant *);
bool vt_router_input(vt_router *, uint64_t owner, const vt_grant *,
                     const vt_input *);

bool vt_router_claim_media(vt_router *, uint64_t owner, vt_media_endpoint,
                           vt_media_grant *);
bool vt_router_release_media(vt_router *, uint64_t owner,
                             const vt_media_grant *);
bool vt_router_media(vt_router *, uint64_t owner, const vt_media_grant *,
                     const vt_media_input *);

#endif
