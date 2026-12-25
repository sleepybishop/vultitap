#define __STDC_WANT_LIB_EXT1__ 1
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif

#include "platform/platform.h"

#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <pthread/qos.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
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

bool vt_random_bytes(void *buf, size_t size) {
  if (!buf && size) {
    return false;
  }
  if (size) {
    arc4random_buf(buf, size);
  }
  return true;
}

void vt_secure_zero(void *buf, size_t size) {
  if (buf && size) {
    (void)memset_s(buf, size, 0, size);
  }
}

bool vt_config_path(char *buf, size_t cap, const char *filename) {
  if (!buf || !cap || !filename || !*filename) {
    return false;
  }
  const char *xdg = getenv("XDG_CONFIG_HOME");
  int written;
  if (xdg && xdg[0] == '/') {
    written = snprintf(buf, cap, "%s/vultitap/%s", xdg, filename);
  } else {
    const char *home = getenv("HOME");
    if (!home || !*home) {
      return false;
    }
    written = snprintf(buf, cap, "%s/Library/Application Support/Vultitap/%s",
                       home, filename);
  }
  return written > 0 && (size_t)written < cap;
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
