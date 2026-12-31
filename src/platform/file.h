#ifndef VULTITAP_PLATFORM_FILE_H
#define VULTITAP_PLATFORM_FILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

/* open an existing regular file with O_NONBLOCK and O_CLOEXEC */
FILE *vt_file_open_read(const char *path, size_t max_size, bool allow_empty,
                        size_t *out_size);

/* read a non-empty regular file into a caller-owned buffer */
void *vt_file_read(const char *path, size_t max_size, size_t *length);

/* open the parent directory of path with O_CLOEXEC */
int vt_file_open_parent(const char *path);

/* fsync the parent directory of path */
bool vt_file_sync_parent(const char *path);

typedef enum {
  VT_WRITE_FAILED, /* destination unchanged */
  VT_WRITE_OK,
  VT_WRITE_UNCONFIRMED /* rename succeeded, directory sync failed */
} vt_write_result;

vt_write_result vt_file_replace(const char *path, const void *data, size_t size,
                                const char *suffix, bool durable,
                                char **recovery);

/* write data to a sibling temp file and atomically rename into place;
 * when recovery is non-NULL and rename fails, return the caller-owned path
 * to the written copy */
bool vt_file_write_atomic(const char *path, const void *data, size_t size,
                          const char *suffix, bool durable, char **recovery);

bool vt_file_write(const char *path, const void *data, size_t size);

/* create directory (or parent directories of path) with mode 0700 */
bool vt_file_mkdir_p(const char *dir);
bool vt_file_ensure_parent_dirs(const char *path);

/* read all remaining bytes from fd up to cap; fails on I/O error or overflow */
bool vt_file_read_fd_bounded(int fd, void *buf, size_t cap, size_t *out_len);

/* open an existing regular file read-only with O_NONBLOCK and O_CLOEXEC */
int vt_file_open_regular_ro(const char *path);

#endif
