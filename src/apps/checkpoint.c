#define _POSIX_C_SOURCE 200809L

#include "apps/checkpoint.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void *vt_state_read(const char *path, size_t max_size, size_t *length) {
  if (!path || !*path || !max_size || !length) {
    return NULL;
  }
  int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    return NULL;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      (uintmax_t)st.st_size > max_size) {
    close(fd);
    return NULL;
  }
  FILE *file = fdopen(fd, "rb");
  if (!file) {
    close(fd);
    return NULL;
  }
  size_t size = (size_t)st.st_size;
  void *bytes = malloc(size);
  if (bytes) {
    unsigned char extra;
    if (fread(bytes, 1, size, file) != size || fread(&extra, 1, 1, file) != 0 ||
        ferror(file)) {
      free(bytes);
      bytes = NULL;
    }
  }
  fclose(file);
  if (bytes) {
    *length = size;
  }
  return bytes;
}

static void sync_parent_dir(const char *path) {
  const char *slash = strrchr(path, '/');
  int dir_fd = -1;
  if (!slash) {
    dir_fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  } else if (slash == path) {
    dir_fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  } else {
    size_t dlen = (size_t)(slash - path);
    char *dir = malloc(dlen + 1);
    if (dir) {
      memcpy(dir, path, dlen);
      dir[dlen] = '\0';
      dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
      free(dir);
    }
  }
  if (dir_fd >= 0) {
    (void)fsync(dir_fd);
    close(dir_fd);
  }
}

bool vt_state_write(const char *path, const void *state, size_t size) {
  return vt_state_write_recoverable(path, state, size, NULL);
}

bool vt_state_write_recoverable(const char *path, const void *state,
                                size_t size, char **recovery) {
  if (recovery)
    *recovery = NULL;
  if (!path || !*path || (size && !state)) {
    return false;
  }
  const char *suffix = recovery ? ".recovery.XXXXXX" : ".tmp.XXXXXX";
  size_t suffix_size = strlen(suffix) + 1;
  size_t length = strlen(path);
  char *temp = malloc(length + suffix_size);
  if (!temp) {
    return false;
  }
  memcpy(temp, path, length);
  memcpy(temp + length, suffix, suffix_size);
  int fd = mkstemp(temp);
  if (fd < 0) {
    free(temp);
    return false;
  }
  (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
  FILE *file = fdopen(fd, "wb");
  bool saved = false;
  if (file) {
    saved = (!size || fwrite(state, 1, size, file) == size) &&
            fflush(file) == 0 && fsync(fd) == 0;
    int error = saved ? 0 : errno;
    if (fclose(file) != 0 && saved) {
      saved = false;
      error = errno;
    }
    if (saved) {
      saved = rename(temp, path) == 0;
      if (!saved && recovery) {
        error = errno;
        *recovery = temp;
        sync_parent_dir(temp);
        errno = error;
        return false;
      }
      if (saved)
        sync_parent_dir(path);
      else
        error = errno;
    }
    if (!saved) {
      unlink(temp);
      errno = error;
    }
  } else {
    int error = errno;
    close(fd);
    unlink(temp);
    errno = error;
  }
  free(temp);
  return saved;
}
