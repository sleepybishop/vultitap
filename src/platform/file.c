#define _POSIX_C_SOURCE 200809L

#include "platform/file.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

FILE *vt_file_open_read(const char *path, size_t max_size, bool allow_empty,
                        size_t *out_size) {
  if (!path || !*path || !max_size) {
    return NULL;
  }
  int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    return NULL;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      (!allow_empty && st.st_size == 0) || (uintmax_t)st.st_size > max_size) {
    close(fd);
    return NULL;
  }
  FILE *file = fdopen(fd, "rb");
  if (!file) {
    close(fd);
    return NULL;
  }
  if (out_size) {
    *out_size = (size_t)st.st_size;
  }
  return file;
}

void *vt_file_read(const char *path, size_t max_size, size_t *length) {
  if (!length) {
    return NULL;
  }
  size_t size = 0;
  FILE *file = vt_file_open_read(path, max_size, false, &size);
  if (!file) {
    return NULL;
  }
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

int vt_file_open_parent(const char *path) {
  if (!path || !*path) {
    errno = EINVAL;
    return -1;
  }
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
  return dir_fd;
}

bool vt_file_sync_parent(const char *path) {
  int dir_fd = vt_file_open_parent(path);
  if (dir_fd < 0)
    return false;
  int rc;
  do {
    rc = fsync(dir_fd);
  } while (rc < 0 && errno == EINTR);
  int sync_error = errno;
  if (close(dir_fd) != 0 && rc == 0)
    return false;
  if (rc != 0)
    errno = sync_error;
  return rc == 0;
}

vt_write_result vt_file_replace(const char *path, const void *data, size_t size,
                                const char *suffix, bool durable,
                                char **recovery) {
  if (recovery) {
    *recovery = NULL;
  }
  if (!path || !*path || (size && !data)) {
    return VT_WRITE_FAILED;
  }
  if (!suffix) {
    suffix = recovery ? ".recovery.XXXXXX" : ".tmp.XXXXXX";
  }
  size_t suffix_size = strlen(suffix) + 1;
  size_t length = strlen(path);
  char *temp = malloc(length + suffix_size);
  if (!temp) {
    return VT_WRITE_FAILED;
  }
  memcpy(temp, path, length);
  memcpy(temp + length, suffix, suffix_size);
  int fd = mkstemp(temp);
  if (fd < 0) {
    free(temp);
    return VT_WRITE_FAILED;
  }
  (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
  FILE *file = fdopen(fd, "wb");
  bool saved = false;
  if (file) {
    saved = (!size || fwrite(data, 1, size, file) == size) &&
            fflush(file) == 0 && (!durable || fsync(fd) == 0);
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
        if (durable) {
          vt_file_sync_parent(temp);
        }
        errno = error;
        return VT_WRITE_FAILED;
      }
      if (saved) {
        if (durable && !vt_file_sync_parent(path)) {
          free(temp);
          return VT_WRITE_UNCONFIRMED;
        }
      } else {
        error = errno;
      }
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
  return saved ? VT_WRITE_OK : VT_WRITE_FAILED;
}

bool vt_file_write_atomic(const char *path, const void *data, size_t size,
                          const char *suffix, bool durable, char **recovery) {
  return vt_file_replace(path, data, size, suffix, durable, recovery) ==
         VT_WRITE_OK;
}

bool vt_file_write(const char *path, const void *data, size_t size) {
  return vt_file_write_atomic(path, data, size, NULL, true, NULL);
}

static bool ensure_directory(const char *path) {
  if (mkdir(path, 0700) == 0) {
    return true;
  }
  struct stat st;
  return errno == EEXIST && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool vt_file_mkdir_p(const char *dir) {
  if (!dir || !*dir) {
    return false;
  }
  char *copy = strdup(dir);
  if (!copy) {
    return false;
  }
  for (char *slash = strchr(copy + 1, '/'); slash;
       slash = strchr(slash + 1, '/')) {
    *slash = '\0';
    if (!ensure_directory(copy)) {
      free(copy);
      return false;
    }
    *slash = '/';
  }
  free(copy);
  return ensure_directory(dir);
}

bool vt_file_ensure_parent_dirs(const char *path) {
  if (!path || !*path) {
    return false;
  }
  const char *slash = strrchr(path, '/');
  if (!slash || slash == path) {
    return true;
  }
  size_t len = (size_t)(slash - path);
  char *dir = malloc(len + 1);
  if (!dir) {
    return false;
  }
  memcpy(dir, path, len);
  dir[len] = '\0';
  bool ok = vt_file_mkdir_p(dir);
  free(dir);
  return ok;
}

bool vt_file_read_fd_bounded(int fd, void *buf, size_t cap, size_t *out_len) {
  if (fd < 0 || !buf || !cap || !out_len) {
    return false;
  }
  uint8_t *dst = buf;
  size_t len = 0;
  for (;;) {
    size_t space = cap - len;
    if (!space) {
      uint8_t extra = 0;
      ssize_t r = read(fd, &extra, 1);
      if (r < 0 && errno == EINTR) {
        continue;
      }
      if (r != 0) {
        return false;
      }
      break;
    }
    ssize_t r = read(fd, dst + len, space);
    if (r < 0 && errno == EINTR) {
      continue;
    }
    if (r < 0) {
      return false;
    }
    if (r == 0) {
      break;
    }
    len += (size_t)r;
  }
  *out_len = len;
  return true;
}

int vt_file_open_regular_ro(const char *path) {
  if (!path || !*path) {
    return -1;
  }
  int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    return -1;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    close(fd);
    return -1;
  }
  return fd;
}
