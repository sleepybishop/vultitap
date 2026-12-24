#include "fabric/router.h"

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
