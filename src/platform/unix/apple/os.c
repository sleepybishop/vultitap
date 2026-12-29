#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif

#include "platform/platform.h"

#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static bool set_cloexec(int fd) {
  int flags = fcntl(fd, F_GETFD);
  return flags >= 0 && fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

static bool set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL);
  return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool vt_executable_path(char *buf, size_t cap) {
  if (!buf || cap < 2 || cap > UINT32_MAX) {
    return false;
  }
  uint32_t size = (uint32_t)cap;
  return _NSGetExecutablePath(buf, &size) == 0 && buf[0] != '\0';
}

bool vt_wake_open(vt_wake *wake) {
  if (!wake) {
    return false;
  }
  int fds[2] = {-1, -1};
  if (pipe(fds) != 0) {
    wake->read_fd = wake->write_fd = -1;
    return false;
  }
  if (!set_cloexec(fds[0]) || !set_cloexec(fds[1]) || !set_nonblock(fds[0]) ||
      !set_nonblock(fds[1])) {
    close(fds[0]);
    close(fds[1]);
    wake->read_fd = wake->write_fd = -1;
    return false;
  }
  wake->read_fd = fds[0];
  wake->write_fd = fds[1];
  return true;
}

void vt_wake_close(vt_wake *wake) {
  if (!wake) {
    return;
  }
  if (wake->read_fd >= 0) {
    close(wake->read_fd);
  }
  if (wake->write_fd >= 0 && wake->write_fd != wake->read_fd) {
    close(wake->write_fd);
  }
  wake->read_fd = wake->write_fd = -1;
}

void vt_wake_signal(int write_fd) {
  if (write_fd < 0) {
    return;
  }
  uint8_t byte = 1;
  ssize_t result;
  do {
    result = write(write_fd, &byte, sizeof(byte));
  } while (result < 0 && errno == EINTR);
}

void vt_wake_drain(int read_fd) {
  if (read_fd < 0) {
    return;
  }
  uint8_t scratch[64];
  for (;;) {
    ssize_t count = read(read_fd, scratch, sizeof(scratch));
    if (count <= 0 && (count == 0 || errno != EINTR)) {
      break;
    }
  }
}

bool vt_pipe_cloexec(int fds[2]) {
  if (pipe(fds) != 0) {
    return false;
  }
  if (!set_cloexec(fds[0]) || !set_cloexec(fds[1])) {
    close(fds[0]);
    close(fds[1]);
    fds[0] = fds[1] = -1;
    return false;
  }
  return true;
}

bool vt_socketpair_nonblock(int fds[2]) {
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
    return false;
  }
  int one = 1;
  for (int i = 0; i < 2; i++) {
    if (!set_cloexec(fds[i]) || !set_nonblock(fds[i]) ||
        setsockopt(fds[i], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) != 0) {
      close(fds[0]);
      close(fds[1]);
      fds[0] = fds[1] = -1;
      return false;
    }
  }
  return true;
}

ssize_t vt_send_nosigpipe(int fd, const void *buf, size_t len) {
  return send(fd, buf, len, 0);
}

int vt_shm_create(size_t size) {
  if (!size) {
    return -1;
  }
  static _Atomic uint32_t seq = 0;
  unsigned pid = (unsigned)getpid();
  for (unsigned attempt = 0; attempt < 16; attempt++) {
    uint32_t id = atomic_fetch_add_explicit(&seq, 1u, memory_order_relaxed);
    char name[32];
    snprintf(name, sizeof(name), "/vt-%u-%u", pid, (unsigned)id);
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) {
      if (errno == EEXIST) {
        continue;
      }
      return -1;
    }
    (void)shm_unlink(name);
    if (!set_cloexec(fd) || ftruncate(fd, (off_t)size) != 0) {
      close(fd);
      return -1;
    }
    return fd;
  }
  return -1;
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
    ssize_t n = sendmsg(sock, &msg, 0);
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
    n = recvmsg(sock, &msg, 0);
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
        if (set_cloexec(fd)) {
          received = fd;
        } else {
          close(fd);
          valid = false;
        }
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
  (void)actions;
  (void)min_fd;
  short flags = 0;
  return posix_spawnattr_getflags(attr, &flags) == 0 &&
         posix_spawnattr_setflags(
             attr, (short)(flags | POSIX_SPAWN_CLOEXEC_DEFAULT)) == 0;
}

struct vt_cond {
  pthread_cond_t cond;
  int kq;
};

vt_cond *vt_cond_create(void) {
  vt_cond *c = malloc(sizeof(*c));
  if (!c) {
    return NULL;
  }
  if (pthread_cond_init(&c->cond, NULL) != 0) {
    free(c);
    return NULL;
  }
  c->kq = kqueue();
  if (c->kq < 0 || !set_cloexec(c->kq)) {
    if (c->kq >= 0) {
      close(c->kq);
    }
    pthread_cond_destroy(&c->cond);
    free(c);
    return NULL;
  }
  struct kevent user;
  EV_SET(&user, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
  if (kevent(c->kq, &user, 1, NULL, 0, NULL) != 0) {
    close(c->kq);
    pthread_cond_destroy(&c->cond);
    free(c);
    return NULL;
  }
  return c;
}

void vt_cond_destroy(vt_cond *cond) {
  if (!cond) {
    return;
  }
  close(cond->kq);
  pthread_cond_destroy(&cond->cond);
  free(cond);
}

void vt_cond_wait(vt_cond *cond, pthread_mutex_t *mutex) {
  pthread_cond_wait(&cond->cond, mutex);
}

void vt_cond_timedwait_monotonic(vt_cond *cond, pthread_mutex_t *mutex,
                                 uint64_t deadline_ns, uint64_t now_ns) {
  if (deadline_ns <= now_ns) {
    return;
  }
  /* drain any stale user wake while holding mutex */
  struct kevent ev;
  struct timespec zero = {0, 0};
  while (kevent(cond->kq, NULL, 0, &ev, 1, &zero) > 0) {
  }
  uint64_t delta = deadline_ns - now_ns;
  if (delta > (uint64_t)INTPTR_MAX) {
    delta = (uint64_t)INTPTR_MAX;
  }
  struct kevent timer;
  EV_SET(&timer, 2, EVFILT_TIMER, EV_ADD | EV_ONESHOT,
         NOTE_CRITICAL | NOTE_NSECONDS, (intptr_t)delta, NULL);
  pthread_mutex_unlock(mutex);
  int ready = kevent(cond->kq, &timer, 1, &ev, 1, NULL);
  pthread_mutex_lock(mutex);
  if (ready <= 0 || ev.filter != EVFILT_TIMER) {
    struct kevent cancel;
    EV_SET(&cancel, 2, EVFILT_TIMER, EV_DELETE, 0, 0, NULL);
    (void)kevent(cond->kq, &cancel, 1, NULL, 0, NULL);
  }
}

void vt_cond_broadcast(vt_cond *cond) {
  pthread_cond_broadcast(&cond->cond);
  struct kevent trigger;
  EV_SET(&trigger, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
  (void)kevent(cond->kq, &trigger, 1, NULL, 0, NULL);
}

void vt_thread_set_interactive(void) {
  (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
}
