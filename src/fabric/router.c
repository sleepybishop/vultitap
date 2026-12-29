#include "fabric/router.h"

#include <string.h>

static vt_seat *find_seat(vt_router *router, uint32_t seat) {
  if (!router || !seat || router->manifest.endpoint_count > VT_MAX_ENDPOINTS) {
    return NULL;
  }
  for (size_t index = 0; index < router->manifest.endpoint_count; index++) {
    if (router->manifest.endpoints[index].seat == seat) {
      return &router->seats[index];
    }
  }
  return NULL;
}

static vt_seat *authorized_seat(vt_router *router, uint64_t owner,
                                const vt_grant *grant) {
  if (owner == 0 || router->generation == 0 ||
      grant->generation != router->generation || grant->lease == 0) {
    return NULL;
  }
  vt_seat *seat = find_seat(router, grant->seat);
  return seat && seat->owner == owner && seat->lease == grant->lease ? seat
                                                                     : NULL;
}

bool vt_router_claim(vt_router *router, uint64_t owner, uint32_t id,
                     vt_grant *grant) {
  vt_seat *seat = find_seat(router, id);
  if (!seat || !grant || owner == 0 || router->generation == 0 ||
      seat->owner != 0 || router->next_lease == UINT64_MAX) {
    return false;
  }
  /* enforce at most one occupied seat per owner */
  for (size_t index = 0; index < router->manifest.endpoint_count; index++) {
    if (router->seats[index].owner == owner) {
      return false;
    }
  }
  *seat = (vt_seat){owner, ++router->next_lease};
  *grant = (vt_grant){router->generation, seat->lease, id};
  return true;
}

bool vt_router_owns_seat(vt_router *router, uint64_t owner,
                         const vt_grant *grant) {
  return authorized_seat(router, owner, grant) != NULL;
}

bool vt_router_release(vt_router *router, uint64_t owner,
                       const vt_grant *grant) {
  vt_seat *seat = authorized_seat(router, owner, grant);
  if (!seat) {
    return false;
  }
  *seat = (vt_seat){0};
  for (size_t index = 0; index < router->manifest.endpoint_count; index++) {
    if (router->manifest.endpoints[index].seat == grant->seat) {
      router->sequences[index] = 0;
      router->datagram_sequences[index] = 0;
    }
  }
  return true;
}

bool vt_router_input(vt_router *router, uint64_t owner, const vt_grant *grant,
                     const vt_input *input) {
  if (input->seat != grant->seat || !authorized_seat(router, owner, grant)) {
    return false;
  }
  for (size_t index = 0; index < router->manifest.endpoint_count; index++) {
    const vt_endpoint *endpoint = &router->manifest.endpoints[index];
    if (endpoint->endpoint == input->endpoint &&
        endpoint->seat == input->seat && endpoint->device == input->device &&
        input->sequence > router->sequences[index]) {
      router->sequences[index] = input->sequence;
      return true;
    }
  }
  return false;
}

bool vt_router_input_datagram(vt_router *router, uint64_t owner,
                              const vt_grant *grant, const vt_input *input) {
  if (input->seat != grant->seat || !authorized_seat(router, owner, grant)) {
    return false;
  }
  for (size_t index = 0; index < router->manifest.endpoint_count; index++) {
    const vt_endpoint *endpoint = &router->manifest.endpoints[index];
    if (endpoint->endpoint == input->endpoint &&
        endpoint->seat == input->seat && endpoint->device == input->device &&
        input->sequence > router->sequences[index] &&
        input->sequence > router->datagram_sequences[index]) {
      /* track datagram refreshes separately so they cannot shadow delayed
       * reliable edges in router->sequences[index] */
      router->datagram_sequences[index] = input->sequence;
      return true;
    }
  }
  return false;
}

static vt_seat *find_media(vt_router *router, vt_media_endpoint endpoint) {
  if (endpoint == VT_MEDIA_CAMERA && router->manifest.camera) {
    return &router->media[0];
  }
  if (endpoint == VT_MEDIA_MICROPHONE && router->manifest.microphone) {
    return &router->media[1];
  }
  return NULL;
}

static vt_seat *authorized_media(vt_router *router, uint64_t owner,
                                 const vt_media_grant *grant) {
  if (!owner || !router->generation || !grant->lease ||
      grant->generation != router->generation) {
    return NULL;
  }
  vt_seat *media = find_media(router, grant->endpoint);
  return media && media->owner == owner && media->lease == grant->lease ? media
                                                                        : NULL;
}

bool vt_router_claim_media(vt_router *router, uint64_t owner,
                           vt_media_endpoint endpoint, vt_media_grant *grant) {
  vt_seat *media = find_media(router, endpoint);
  if (!media || !owner || !router->generation || media->owner ||
      router->next_lease == UINT64_MAX) {
    return false;
  }
  *media = (vt_seat){owner, ++router->next_lease};
  *grant = (vt_media_grant){router->generation, media->lease, endpoint};
  return true;
}

bool vt_router_release_media(vt_router *router, uint64_t owner,
                             const vt_media_grant *grant) {
  vt_seat *media = authorized_media(router, owner, grant);
  if (!media) {
    return false;
  }
  *media = (vt_seat){0};
  return true;
}

bool vt_router_media(vt_router *router, uint64_t owner,
                     const vt_media_grant *grant, const vt_media_input *input) {
  if (input->endpoint != grant->endpoint ||
      !authorized_media(router, owner, grant)) {
    return false;
  }
  if (input->endpoint == VT_MEDIA_CAMERA) {
    const vt_video *video = &input->data.video;
    return video->pixels && video->width == router->manifest.width &&
           video->height == router->manifest.height &&
           video->pitch_bytes == 2 * (size_t)video->width &&
           video->echo_count == 0;
  }
  const vt_audio *audio = &input->data.audio;
  return audio->samples && audio->frame_count &&
         audio->frame_count <= VT_AUDIO_FRAMES;
}

static vt_input_slot *find_input_slot(vt_router *router, uint64_t binding) {
  if (!router || !binding || router->input_slot_count > VT_CATALOG_INPUTS) {
    return NULL;
  }
  for (size_t i = 0; i < router->input_slot_count; i++) {
    if (router->input_slots[i].offer.binding == binding) {
      return &router->input_slots[i];
    }
  }
  return NULL;
}

static bool same_input_binding(const vt_input_offer *a,
                               const vt_input_offer *b) {
  return a->contract == b->contract && a->expiry_ms == b->expiry_ms &&
         a->max_bytes == b->max_bytes && !strcmp(a->name, b->name) &&
         !strcmp(a->purpose, b->purpose) && !strcmp(a->schema, b->schema);
}

void vt_router_sync_inputs(vt_router *router, const vt_input_offer *inputs,
                           size_t count, vt_input_revoked_fn on_removed,
                           void *context) {
  if (!router || count > VT_CATALOG_INPUTS || (count && !inputs)) {
    return;
  }
  vt_input_slot next[VT_CATALOG_INPUTS];
  memset(next, 0, sizeof(next));
  bool retained[VT_CATALOG_INPUTS] = {0};
  for (size_t i = 0; i < count; i++) {
    next[i].offer = inputs[i];
    for (size_t j = 0; j < router->input_slot_count; j++) {
      if (router->input_slots[j].offer.binding == inputs[i].binding &&
          same_input_binding(&router->input_slots[j].offer, &inputs[i])) {
        next[i] = router->input_slots[j];
        next[i].offer = inputs[i];
        retained[j] = true;
        break;
      }
    }
  }
  vt_input_slot removed[VT_CATALOG_INPUTS];
  size_t removed_count = 0;
  for (size_t j = 0; j < router->input_slot_count; j++) {
    if (!retained[j] && router->input_slots[j].owner) {
      removed[removed_count++] = router->input_slots[j];
    }
  }
  memcpy(router->input_slots, next, count * sizeof(next[0]));
  if (count < VT_CATALOG_INPUTS) {
    memset(router->input_slots + count, 0,
           (VT_CATALOG_INPUTS - count) * sizeof(next[0]));
  }
  router->input_slot_count = count;
  if (on_removed) {
    for (size_t i = 0; i < removed_count; i++) {
      vt_binding_grant grant = {
          .generation = router->generation,
          .binding = removed[i].offer.binding,
          .lease = removed[i].lease,
      };
      on_removed(context, removed[i].owner, &grant, removed[i].offer.name);
    }
  }
}

bool vt_router_claim_input(vt_router *router, uint64_t owner, uint64_t binding,
                           uint64_t now_ns, vt_binding_grant *grant) {
  vt_input_slot *slot = find_input_slot(router, binding);
  if (!slot || !grant || !owner || !router->generation || slot->owner ||
      router->next_lease == UINT64_MAX) {
    return false;
  }
  slot->owner = owner;
  slot->lease = ++router->next_lease;
  slot->sequence = 0;
  slot->updated_ns = now_ns;
  slot->has_data = false;
  *grant = (vt_binding_grant){
      .generation = router->generation,
      .binding = binding,
      .lease = slot->lease,
  };
  return true;
}

bool vt_router_release_input(vt_router *router, uint64_t owner,
                             const vt_binding_grant *grant, char name_out[64]) {
  if (!router || !owner || !grant || !router->generation || !grant->lease ||
      grant->generation != router->generation) {
    return false;
  }
  vt_input_slot *slot = find_input_slot(router, grant->binding);
  if (!slot || slot->owner != owner || slot->lease != grant->lease) {
    return false;
  }
  if (name_out) {
    memcpy(name_out, slot->offer.name, sizeof(slot->offer.name));
  }
  slot->owner = 0;
  slot->lease = 0;
  slot->sequence = 0;
  slot->updated_ns = 0;
  slot->has_data = false;
  return true;
}

bool vt_router_revoke_input(vt_router *router, uint64_t binding,
                            uint64_t *prev_owner, vt_binding_grant *prev_grant,
                            char name_out[64]) {
  vt_input_slot *slot = find_input_slot(router, binding);
  if (!slot || !slot->owner) {
    return false;
  }
  if (prev_owner) {
    *prev_owner = slot->owner;
  }
  if (prev_grant) {
    *prev_grant = (vt_binding_grant){
        .generation = router->generation,
        .binding = slot->offer.binding,
        .lease = slot->lease,
    };
  }
  if (name_out) {
    memcpy(name_out, slot->offer.name, sizeof(slot->offer.name));
  }
  slot->owner = 0;
  slot->lease = 0;
  slot->sequence = 0;
  slot->updated_ns = 0;
  slot->has_data = false;
  return true;
}

bool vt_router_validate_input_data(const vt_router *router, uint64_t owner,
                                   const vt_binding_grant *grant,
                                   uint64_t sequence, size_t size,
                                   vt_input_offer *offer_out) {
  if (!router || !owner || !grant || !router->generation || !grant->lease ||
      grant->generation != router->generation || !sequence || !size ||
      router->input_slot_count > VT_CATALOG_INPUTS) {
    return false;
  }
  const vt_input_slot *slot = NULL;
  for (size_t i = 0; i < router->input_slot_count; i++) {
    if (router->input_slots[i].offer.binding == grant->binding) {
      slot = &router->input_slots[i];
      break;
    }
  }
  if (!slot || slot->owner != owner || slot->lease != grant->lease ||
      sequence <= slot->sequence) {
    return false;
  }
  uint32_t max_bytes =
      slot->offer.max_bytes ? slot->offer.max_bytes : VT_INPUT_DATA_MAX;
  if (size > max_bytes) {
    return false;
  }
  if (offer_out) {
    *offer_out = slot->offer;
  }
  return true;
}

void vt_router_commit_input_data(vt_router *router, uint64_t owner,
                                 const vt_binding_grant *grant,
                                 uint64_t sequence, uint64_t now_ns,
                                 bool accepted) {
  if (!router || !owner || !grant || !router->generation || !grant->lease ||
      grant->generation != router->generation || !sequence) {
    return;
  }
  vt_input_slot *slot = find_input_slot(router, grant->binding);
  if (!slot || slot->owner != owner || slot->lease != grant->lease ||
      sequence <= slot->sequence) {
    return;
  }
  slot->sequence = sequence;
  if (accepted) {
    slot->updated_ns = now_ns;
    slot->has_data = true;
  }
}

bool vt_router_input_data(vt_router *router, uint64_t owner,
                          const vt_binding_grant *grant, uint64_t sequence,
                          size_t size, uint64_t now_ns,
                          vt_input_offer *offer_out) {
  if (!vt_router_validate_input_data(router, owner, grant, sequence, size,
                                     offer_out)) {
    return false;
  }
  vt_router_commit_input_data(router, owner, grant, sequence, now_ns, true);
  return true;
}

bool vt_router_find_input(const vt_router *router, uint64_t binding,
                          vt_input_offer *offer_out) {
  if (!router || !binding || router->input_slot_count > VT_CATALOG_INPUTS) {
    return false;
  }
  for (size_t i = 0; i < router->input_slot_count; i++) {
    if (router->input_slots[i].offer.binding == binding) {
      if (offer_out) {
        *offer_out = router->input_slots[i].offer;
      }
      return true;
    }
  }
  return false;
}

uint64_t vt_router_expire_inputs(vt_router *router, uint64_t now_ns,
                                 vt_input_revoked_fn on_expired,
                                 void *context) {
  uint64_t wake = UINT64_MAX;
  if (!router || router->input_slot_count > VT_CATALOG_INPUTS) {
    return wake;
  }
  for (size_t i = 0; i < router->input_slot_count; i++) {
    vt_input_slot *slot = &router->input_slots[i];
    if (!slot->owner || slot->offer.contract != VT_INPUT_CONTRACT_HELD ||
        !slot->offer.expiry_ms) {
      continue;
    }
    /* before the first held write, give slow links a 5s window to start */
    uint64_t timeout_ms =
        slot->has_data
            ? slot->offer.expiry_ms
            : (slot->offer.expiry_ms > 5000u ? slot->offer.expiry_ms : 5000u);
    uint64_t deadline = slot->updated_ns + timeout_ms * UINT64_C(1000000);
    if (now_ns >= deadline) {
      uint64_t owner = slot->owner;
      vt_binding_grant grant = {
          .generation = router->generation,
          .binding = slot->offer.binding,
          .lease = slot->lease,
      };
      char name[64];
      memcpy(name, slot->offer.name, sizeof(name));
      slot->owner = 0;
      slot->lease = 0;
      slot->sequence = 0;
      slot->updated_ns = 0;
      slot->has_data = false;
      if (on_expired) {
        on_expired(context, owner, &grant, name);
      }
    } else if (deadline < wake) {
      wake = deadline;
    }
  }
  return wake;
}
