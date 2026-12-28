#ifndef VULTITAP_PLATFORM_BASE_H
#define VULTITAP_PLATFORM_BASE_H

#include <stdbool.h>
#include <stddef.h>

bool vt_random_bytes(void *buf, size_t size);
void vt_secure_zero(void *buf, size_t size);
bool vt_config_path(char *buf, size_t cap, const char *filename);

#endif
