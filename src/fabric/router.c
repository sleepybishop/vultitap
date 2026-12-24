#include "fabric/router.h"

static vt_seat *find_seat(vt_router *router, uint32_t seat)
{
    for (size_t index = 0; index < router->manifest.endpoint_count; index++) {
        if (router->manifest.endpoints[index].seat == seat) {
            return &router->seats[index];
        }
    }
    return NULL;
}

static vt_seat *authorized_seat(vt_router *router, uint64_t owner, const vt_grant *grant)
{
    if (owner == 0 || router->generation == 0 || grant->generation != router->generation ||
        grant->lease == 0) {
        return NULL;
    }
    vt_seat *seat = find_seat(router, grant->seat);
    return seat && seat->owner == owner && seat->lease == grant->lease ? seat : NULL;
}

bool vt_router_claim(vt_router *router, uint64_t owner, uint32_t id, vt_grant *grant)
{
    vt_seat *seat = find_seat(router, id);
    if (!seat || owner == 0 || router->generation == 0 || seat->owner != 0 ||
        router->next_lease == UINT64_MAX) {
        return false;
    }
    *seat = (vt_seat){owner, ++router->next_lease};
    *grant = (vt_grant){router->generation, seat->lease, id};
    return true;
}

bool vt_router_release(vt_router *router, uint64_t owner, const vt_grant *grant)
{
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
                     const vt_input *input)
{
    if (input->seat != grant->seat || !authorized_seat(router, owner, grant)) {
        return false;
    }
    for (size_t index = 0; index < router->manifest.endpoint_count; index++) {
        const vt_endpoint *endpoint = &router->manifest.endpoints[index];
        if (endpoint->endpoint == input->endpoint && endpoint->seat == input->seat &&
            endpoint->device == input->device && input->sequence > router->sequences[index]) {
            router->sequences[index] = input->sequence;
            return true;
        }
    }
    return false;
}
