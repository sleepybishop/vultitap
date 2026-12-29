#ifndef VULTITAP_INTENT_CLI_H
#define VULTITAP_INTENT_CLI_H

#include "apps/app.h"
#include "client/runtime.h"
#include "fabric/discovery.h"

bool vt_cli_parse_intent(const char *spec, vt_stream_intent *out);
bool vt_cli_parse_data_schema(const char *spec, vt_data_schema *out);
bool vt_cli_parse_input_data(const char *spec, char name_out[64],
                             uint8_t *bytes_out, size_t bytes_cap,
                             size_t *len_out);
bool vt_cli_discovery(vt_discovery_status status,
                      const vt_stream_catalog *catalog,
                      const vt_stream_selection *selections, size_t count);
bool vt_cli_record(uint64_t generation, const vt_stream_offer *offer,
                   uint64_t sequence, uint64_t pts_ns, const uint8_t *data,
                   size_t size);
bool vt_cli_stream_gap(uint64_t generation, const vt_stream_offer *offer,
                       vt_stream_gap_reason reason, uint64_t expected_sequence,
                       uint64_t received_sequence);
bool vt_cli_frame(uint64_t generation, const vt_stream_offer *offer,
                  uint64_t sequence, const vt_video *frame, const char *app,
                  const char *image);
bool vt_cli_message_reply(uint64_t generation, uint64_t request_id, bool ok,
                          const uint8_t *reply, size_t size);
bool vt_cli_input_grant(uint64_t generation, uint64_t request_id,
                        vt_input_grant_status status,
                        const vt_binding_grant *grant);

#endif
