#ifndef VULTITAP_GRANT_H
#define VULTITAP_GRANT_H

#include <stdint.h>

typedef struct {
  uint64_t generation;
  uint64_t lease;
  uint32_t seat;
} vt_grant;

#endif
