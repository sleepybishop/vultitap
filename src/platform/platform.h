#ifndef VULTITAP_PLATFORM_H
#define VULTITAP_PLATFORM_H

#include <pthread.h>
#include <spawn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct {
  int read_fd;
  int write_fd;
} vt_wake;

bool vt_random_bytes(void *buf, size_t size);
void vt_secure_zero(void *buf, size_t size);
bool vt_config_path(char *buf, size_t cap, const char *filename);
bool vt_executable_path(char *buf, size_t cap);

bool vt_wake_open(vt_wake *wake);
void vt_wake_close(vt_wake *wake);
void vt_wake_signal(int write_fd);
void vt_wake_drain(int read_fd);

bool vt_pipe_cloexec(int fds[2]);
bool vt_socketpair_nonblock(int fds[2]);
ssize_t vt_send_nosigpipe(int fd, const void *buf, size_t len);
bool vt_spawn_configure_close(posix_spawnattr_t *attr,
                              posix_spawn_file_actions_t *actions, int min_fd);

typedef struct vt_cond vt_cond;

vt_cond *vt_cond_create(void);
void vt_cond_destroy(vt_cond *cond);
void vt_cond_wait(vt_cond *cond, pthread_mutex_t *mutex);
void vt_cond_timedwait_monotonic(vt_cond *cond, pthread_mutex_t *mutex,
                                 uint64_t deadline_ns, uint64_t now_ns);
void vt_cond_broadcast(vt_cond *cond);
void vt_thread_set_interactive(void);

#endif
