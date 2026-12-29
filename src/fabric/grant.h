#ifndef VULTITAP_GRANT_H
#define VULTITAP_GRANT_H

#include "apps/app.h"

#include <stdint.h>

enum {
  VT_CATALOG_INPUTS = 16,
  VT_INPUT_EXPIRY_MAX_MS = 60000,
};

typedef struct {
  uint64_t generation;
  uint64_t lease;
  uint32_t seat;
} vt_grant;

typedef struct {
  uint64_t generation;
  uint64_t binding;
  uint64_t lease;
} vt_binding_grant;

typedef enum {
  VT_INPUT_GRANT_REJECTED = 0,
  VT_INPUT_GRANT_GRANTED = 1,
  VT_INPUT_GRANT_RELEASED = 2,
  VT_INPUT_GRANT_REVOKED = 3,
} vt_input_grant_status;

typedef enum {
  VT_INPUT_CONTRACT_LATEST = 0,
  VT_INPUT_CONTRACT_ORDERED = 1,
  VT_INPUT_CONTRACT_HELD = 2,
} vt_input_contract;

typedef struct {
  char name[64], label[128], purpose[64], schema[64];
  vt_input_contract contract;
  uint32_t expiry_ms;
  uint32_t max_bytes;
  uint64_t binding;
} vt_input_offer;

#endif
