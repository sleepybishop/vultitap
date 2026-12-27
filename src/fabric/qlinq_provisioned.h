#ifndef VULTITAP_QLINQ_PROVISIONED_H
#define VULTITAP_QLINQ_PROVISIONED_H

#include "fabric/qlinq_session.h"
#include "fabric/transfer.h"

/* host-only entry points; the transfer worker API stays out of the client SDK
 */
vt_net_host *vt_net_host_open_provisioned(qlinq_context_t *,
                                          const qlinq_endpoint_config_t *,
                                          vt_session *, vt_invites *,
                                          vt_transfer_handler, void *);
int vt_net_host_transfer_wake_fd(const vt_net_host *);

#endif
