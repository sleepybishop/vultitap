#ifndef VULTITAP_ROUTER_H
#define VULTITAP_ROUTER_H

#include "apps/app.h"
#include "fabric/grant.h"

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
  vt_input_offer offer;
  uint64_t owner;
  uint64_t lease;
  uint64_t sequence;
  uint64_t updated_ns;
  bool has_data;
} vt_input_slot;

typedef void (*vt_input_revoked_fn)(void *context, uint64_t owner,
                                    const vt_binding_grant *grant,
                                    const char *name);

typedef struct {
  vt_manifest manifest;
  uint64_t generation;
  uint64_t next_lease;
  /* each seat uses the slot of its first endpoint */
  vt_seat seats[VT_MAX_ENDPOINTS];
  uint64_t sequences[VT_MAX_ENDPOINTS];
  uint64_t datagram_sequences[VT_MAX_ENDPOINTS];
  vt_seat media[2]; /* camera and microphone grants are independent of seats */
  vt_input_slot input_slots[VT_CATALOG_INPUTS];
  size_t input_slot_count;
} vt_router;

bool vt_router_claim(vt_router *, uint64_t owner, uint32_t seat, vt_grant *);
bool vt_router_owns_seat(vt_router *, uint64_t owner, const vt_grant *);
bool vt_router_release(vt_router *, uint64_t owner, const vt_grant *);
bool vt_router_input(vt_router *, uint64_t owner, const vt_grant *,
                     const vt_input *);
bool vt_router_input_datagram(vt_router *, uint64_t owner, const vt_grant *,
                              const vt_input *);

bool vt_router_claim_media(vt_router *, uint64_t owner, vt_media_endpoint,
                           vt_media_grant *);
bool vt_router_release_media(vt_router *, uint64_t owner,
                             const vt_media_grant *);
bool vt_router_media(vt_router *, uint64_t owner, const vt_media_grant *,
                     const vt_media_input *);

void vt_router_sync_inputs(vt_router *, const vt_input_offer *inputs,
                           size_t count, vt_input_revoked_fn on_removed,
                           void *context);
bool vt_router_claim_input(vt_router *, uint64_t owner, uint64_t binding,
                           uint64_t now_ns, vt_binding_grant *);
bool vt_router_release_input(vt_router *, uint64_t owner,
                             const vt_binding_grant *, char name_out[64]);
bool vt_router_revoke_input(vt_router *, uint64_t binding, uint64_t *prev_owner,
                            vt_binding_grant *prev_grant, char name_out[64]);
bool vt_router_validate_input_data(const vt_router *, uint64_t owner,
                                   const vt_binding_grant *, uint64_t sequence,
                                   size_t size, vt_input_offer *offer_out);
void vt_router_commit_input_data(vt_router *, uint64_t owner,
                                 const vt_binding_grant *, uint64_t sequence,
                                 uint64_t now_ns, bool accepted);
bool vt_router_input_data(vt_router *, uint64_t owner, const vt_binding_grant *,
                          uint64_t sequence, size_t size, uint64_t now_ns,
                          vt_input_offer *offer_out);
bool vt_router_find_input(const vt_router *, uint64_t binding,
                          vt_input_offer *offer_out);
uint64_t vt_router_expire_inputs(vt_router *, uint64_t now_ns,
                                 vt_input_revoked_fn on_expired, void *context);

#endif
