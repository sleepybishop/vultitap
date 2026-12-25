#ifndef VULTITAP_CHECKPOINT_H
#define VULTITAP_CHECKPOINT_H

#include <stdbool.h>
#include <stddef.h>

enum { VT_STATE_MAX_BYTES = 16 * 1024 * 1024 };
void *vt_state_read(const char *path, size_t max_size, size_t *length);
bool vt_state_write(const char *path, const void *data, size_t length);

/* on a failed rename, return caller-owned path to the fully written copy;
 * incomplete writes are always removed */
bool vt_state_write_recoverable(const char *path, const void *data,
                                size_t length, char **recovery);
#endif
