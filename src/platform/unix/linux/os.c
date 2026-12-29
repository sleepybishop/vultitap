#define _GNU_SOURCE

#include "platform/platform.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __COSMOPOLITAN__
#include <cosmo.h>
#endif

bool vt_executable_path(char *buf, size_t cap) {
  if (!buf || cap < 2) {
    return false;
  }
#ifdef __COSMOPOLITAN__
  const char *exe = GetProgramExecutableName();
  if (!exe || !*exe) {
    return false;
  }
  size_t length = strlen(exe);
  if (length >= cap) {
    return false;
  }
  memcpy(buf, exe, length + 1);
  return true;
#else
  ssize_t length = readlink("/proc/self/exe", buf, cap - 1);
  if (length <= 0 || (size_t)length >= cap) {
    return false;
  }
  buf[length] = '\0';
  return true;
#endif
}

bool vt_wake_open(vt_wake *wake) {
  if (!wake) {
    return false;
  }
  int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (fd < 0) {
    wake->read_fd = wake->write_fd = -1;
    return false;
  }
  wake->read_fd = wake->write_fd = fd;
  return true;
}

void vt_wake_close(vt_wake *wake) {
  if (!wake) {
    return;
  }
  if (wake->read_fd >= 0) {
    close(wake->read_fd);
  }
  wake->read_fd = wake->write_fd = -1;
}

void vt_wake_signal(int write_fd) {
  if (write_fd < 0) {
    return;
  }
  int result;
  do {
    result = eventfd_write(write_fd, 1);
  } while (result < 0 && errno == EINTR);
}

void vt_wake_drain(int read_fd) {
  if (read_fd < 0) {
    return;
  }
  eventfd_t notifications;
  (void)eventfd_read(read_fd, &notifications);
}

bool vt_pipe_cloexec(int fds[2]) { return pipe2(fds, O_CLOEXEC) == 0; }

bool vt_socketpair_nonblock(int fds[2]) {
  return socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                    fds) == 0;
}

ssize_t vt_send_nosigpipe(int fd, const void *buf, size_t len) {
  return send(fd, buf, len, MSG_NOSIGNAL);
}

int vt_shm_create(size_t size) {
  if (!size) {
    return -1;
  }
  int fd = memfd_create("vultitap-video", MFD_CLOEXEC);
  if (fd < 0) {
    return -1;
  }
  if (ftruncate(fd, (off_t)size) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

int vt_send_fd(int sock, int fd) {
  uint8_t marker = 0x53;
  struct iovec iov = {.iov_base = &marker, .iov_len = 1};
  union {
    char buf[CMSG_SPACE(sizeof(int))];
    struct cmsghdr align;
  } ctrl;
  memset(&ctrl, 0, sizeof(ctrl));
  struct msghdr msg = {
      .msg_iov = &iov,
      .msg_iovlen = 1,
      .msg_control = ctrl.buf,
      .msg_controllen = sizeof(ctrl.buf),
  };
  struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
  for (;;) {
    ssize_t n = sendmsg(sock, &msg, MSG_NOSIGNAL);
    if (n == 1) {
      return 1;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
  }
}

int vt_recv_fd(int sock, int *out_fd) {
  if (!out_fd) {
    return -1;
  }
  *out_fd = -1;
  uint8_t marker = 0;
  struct iovec iov = {.iov_base = &marker, .iov_len = 1};
  union {
    char buf[CMSG_SPACE(sizeof(int) * 4)];
    struct cmsghdr align;
  } ctrl;
  memset(&ctrl, 0, sizeof(ctrl));
  struct msghdr msg = {
      .msg_iov = &iov,
      .msg_iovlen = 1,
      .msg_control = ctrl.buf,
      .msg_controllen = sizeof(ctrl.buf),
  };
  ssize_t n;
  for (;;) {
    n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  if (n < 0) {
    return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
  }
  int received = -1;
  bool valid = n == 1 && marker == 0x53 && !(msg.msg_flags & MSG_CTRUNC);
  for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg;
       cmsg = CMSG_NXTHDR(&msg, cmsg)) {
    if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
      continue;
    }
    size_t data_len = cmsg->cmsg_len >= CMSG_LEN(0)
                          ? (size_t)(cmsg->cmsg_len - CMSG_LEN(0))
                          : 0;
    size_t count = data_len / sizeof(int);
    for (size_t i = 0; i < count; i++) {
      int fd = -1;
      memcpy(&fd, (const uint8_t *)CMSG_DATA(cmsg) + i * sizeof(int),
             sizeof(int));
      if (valid && received < 0) {
        received = fd;
      } else if (fd >= 0) {
        close(fd);
        valid = false;
      }
    }
  }
  if (!valid || received < 0) {
    if (received >= 0) {
      close(received);
    }
    return -1;
  }
  *out_fd = received;
  return 1;
}

bool vt_spawn_configure_close(posix_spawnattr_t *attr,
                              posix_spawn_file_actions_t *actions, int min_fd) {
  (void)attr;
#if defined(__GLIBC__) &&                                                      \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
  return posix_spawn_file_actions_addclosefrom_np(actions, min_fd) == 0;
#else
  DIR *dir = opendir("/proc/self/fd");
  if (dir) {
    int dfd = dirfd(dir);
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
      if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
        continue;
      }
      char *end = NULL;
      long fd = strtol(ent->d_name, &end, 10);
      if (!end || *end != '\0' || fd < min_fd || fd > INT_MAX ||
          (int)fd == dfd) {
        continue;
      }
      int flags = fcntl((int)fd, F_GETFD);
      if (flags >= 0 && !(flags & FD_CLOEXEC) &&
          posix_spawn_file_actions_addclose(actions, (int)fd) != 0) {
        closedir(dir);
        return false;
      }
    }
    closedir(dir);
    return true;
  }
  long limit = sysconf(_SC_OPEN_MAX);
  if (limit < 0 || limit > 1024) {
    limit = 1024;
  }
  for (int fd = min_fd; fd < (int)limit; fd++) {
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0 && !(flags & FD_CLOEXEC) &&
        posix_spawn_file_actions_addclose(actions, fd) != 0) {
      return false;
    }
  }
  return true;
#endif
}

struct vt_cond {
  pthread_cond_t cond;
};

vt_cond *vt_cond_create(void) {
  vt_cond *c = malloc(sizeof(*c));
  if (!c) {
    return NULL;
  }
  pthread_condattr_t attr;
  if (pthread_condattr_init(&attr) != 0) {
    free(c);
    return NULL;
  }
  bool ok = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
            pthread_cond_init(&c->cond, &attr) == 0;
  pthread_condattr_destroy(&attr);
  if (!ok) {
    free(c);
    return NULL;
  }
  return c;
}

void vt_cond_destroy(vt_cond *cond) {
  if (!cond) {
    return;
  }
  pthread_cond_destroy(&cond->cond);
  free(cond);
}

void vt_cond_wait(vt_cond *cond, pthread_mutex_t *mutex) {
  pthread_cond_wait(&cond->cond, mutex);
}

void vt_cond_timedwait_monotonic(vt_cond *cond, pthread_mutex_t *mutex,
                                 uint64_t deadline_ns, uint64_t now_ns) {
  (void)now_ns;
  struct timespec at = {.tv_sec = (time_t)(deadline_ns / 1000000000),
                        .tv_nsec = (long)(deadline_ns % 1000000000)};
  pthread_cond_timedwait(&cond->cond, mutex, &at);
}

void vt_cond_broadcast(vt_cond *cond) { pthread_cond_broadcast(&cond->cond); }

void vt_thread_set_interactive(void) {}
