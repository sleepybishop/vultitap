#include "apps/checkpoint.h"
#include "platform/file.h"

void *vt_state_read(const char *path, size_t max_size, size_t *length) {
  return vt_file_read(path, max_size, length);
}

bool vt_state_write(const char *path, const void *state, size_t size) {
  return vt_file_write(path, state, size);
}

bool vt_state_write_recoverable(const char *path, const void *state,
                                size_t size, char **recovery) {
  return vt_file_write_atomic(path, state, size, NULL, true, recovery);
}
