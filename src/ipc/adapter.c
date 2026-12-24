#define _GNU_SOURCE

#include "ipc/adapter.h"
#include "ipc/codec.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

enum { INPUT_RECORD = VT_IPC_HEADER + 32, MAX_QUEUED_INPUTS = 64 };

typedef struct {
  int control;
  int media;
  pid_t child;
  uint64_t next_request;
  vt_outputs outputs;
  vt_manifest manifest;
  vt_ipc_rx control_rx;
  vt_ipc_tx input_tx;
  uint64_t input_deadline;
  uint8_t input_bytes[INPUT_RECORD * MAX_QUEUED_INPUTS];
  vt_ipc_rx media_rx;
  vt_ipc_queue media_tx;
  bool failed;
  bool manual_clock;
  uint16_t *pixels;
  int16_t samples[VT_AUDIO_FRAMES * 2];
} uds_app;

static void close_fd(int fd) {
  if (fd >= 0) {
    close(fd);
  }
}

static pid_t launch(const char *path, int fd[2]) {
  int control[2] = {-1, -1};
  int media[2] = {-1, -1};
  int child_control = -1;
  int child_media = -1;
  pid_t pid = -1;
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                 control) ||
      socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                 media)) {
    goto done;
  }

  /* keep source descriptors separate from exec destinations */
  child_control = fcntl(control[1], F_DUPFD_CLOEXEC, VT_IPC_MEDIA_FD + 1);
  child_media = fcntl(media[1], F_DUPFD_CLOEXEC, VT_IPC_MEDIA_FD + 1);
  if (child_control < 0 || child_media < 0) {
    goto done;
  }
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0) {
    goto done;
  }
  posix_spawnattr_t attr;
  if (posix_spawnattr_init(&attr) != 0) {
    posix_spawn_file_actions_destroy(&actions);
    goto done;
  }
  sigset_t empty_mask, default_sigs;
  sigemptyset(&empty_mask);
  sigfillset(&default_sigs);
  char *const argv[] = {(char *)path, NULL};
  char *const environment[] = {NULL};
  if (posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP |
                                          POSIX_SPAWN_SETSIGMASK |
                                          POSIX_SPAWN_SETSIGDEF) == 0 &&
      posix_spawnattr_setpgroup(&attr, 0) == 0 &&
      posix_spawnattr_setsigmask(&attr, &empty_mask) == 0 &&
      posix_spawnattr_setsigdefault(&attr, &default_sigs) == 0 &&
      posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                       O_RDWR, 0) == 0 &&
      posix_spawn_file_actions_adddup2(&actions, STDIN_FILENO, STDOUT_FILENO) ==
          0 &&
      posix_spawn_file_actions_adddup2(&actions, STDIN_FILENO, STDERR_FILENO) ==
          0 &&
      posix_spawn_file_actions_adddup2(&actions, child_control,
                                       VT_IPC_CONTROL_FD) == 0 &&
      posix_spawn_file_actions_adddup2(&actions, child_media,
                                       VT_IPC_MEDIA_FD) == 0 &&
      posix_spawn_file_actions_addclosefrom_np(&actions, VT_IPC_MEDIA_FD + 1) ==
          0 &&
      posix_spawn(&pid, path, &actions, &attr, argv, environment) == 0) {
    fd[0] = control[0];
    fd[1] = media[0];
    control[0] = media[0] = -1;
  } else {
    pid = -1;
  }
  posix_spawnattr_destroy(&attr);
  posix_spawn_file_actions_destroy(&actions);

done:
  close_fd(control[0]);
  close_fd(control[1]);
  close_fd(media[0]);
  close_fd(media[1]);
  close_fd(child_control);
  close_fd(child_media);
  return pid;
}

static int receive_media(uds_app *app) {
  for (unsigned budget = 0; budget < 8; budget++) {
    vt_ipc_rx *rx = &app->media_rx;
    int ready = vt_ipc_read(app->media, rx, VT_IPC_VIDEO, VT_IPC_AUDIO);
    if (ready <= 0) {
      return ready;
    }
    if (rx->header.generation != app->outputs.generation ||
        rx->header.request != 0) {
      return -1;
    }
    if (rx->header.kind == VT_IPC_VIDEO) {
      vt_video video;
      if (!vt_ipc_decode_video(rx, &app->manifest, app->pixels, &video)) {
        return -1;
      }
      if (app->outputs.video) {
        app->outputs.video(app->outputs.context, app->outputs.generation,
                           &video);
      }
    } else {
      vt_audio audio;
      if (!app->manifest.audio_rate ||
          !vt_ipc_decode_audio(rx, app->samples, &audio)) {
        return -1;
      }
      if (app->outputs.audio) {
        app->outputs.audio(app->outputs.context, app->outputs.generation,
                           &audio);
      }
    }
    vt_ipc_consume(rx);
  }
  return 0;
}

static int wait_control(uds_app *app, vt_ipc_kind kind, uint64_t deadline,
                        bool drain_media) {
  struct pollfd events[] = {{app->control, POLLIN, 0}, {app->media, POLLIN, 0}};
  for (;;) {
    int result = vt_ipc_read(app->control, &app->control_rx, kind, kind);
    if (drain_media && receive_media(app) < 0) {
      return -1;
    }
    if (result != 0) {
      return result == 1 ? 0 : -1;
    }
    int timeout = vt_ipc_poll_ms(deadline);
    if (timeout == 0) {
      break;
    }
    int ready = poll(events, drain_media ? 2 : 1, timeout);
    if (ready == 0 || (ready < 0 && errno != EINTR)) {
      break;
    }
  }
  return -1;
}

static int flush_input(uds_app *app) {
  if (app->input_tx.length && vt_ipc_poll_ms(app->input_deadline) == 0) {
    return -1;
  }
  size_t before_sent = app->input_tx.sent;
  int result = vt_ipc_write(app->control, &app->input_tx);
  if (result == 1 || (result == 0 && app->input_tx.sent > before_sent)) {
    app->input_deadline = vt_ipc_deadline();
  }
  return result;
}

static int finish_input(uds_app *app) {
  int result;
  while ((result = flush_input(app)) == 0) {
    struct pollfd event = {app->control, POLLOUT, 0};
    int ready = poll(&event, 1, vt_ipc_poll_ms(app->input_deadline));
    if (ready == 0 || (ready < 0 && errno != EINTR)) {
      return -1;
    }
  }
  return result;
}

/* nonzero status is an app error; payload stays borrowed until next control
 * read */
static int request(uds_app *app, vt_ipc_kind kind, const uint8_t *data,
                   uint32_t length, uint32_t reply_length) {
  if (app->failed || app->next_request == UINT64_MAX) {
    return -1;
  }
  if (finish_input(app) < 0) {
    app->failed = true;
    return -1;
  }
  uint64_t id = ++app->next_request;
  uint64_t generation = app->outputs.generation;
  uint64_t deadline = vt_ipc_deadline();
  vt_ipc_header outgoing = {kind, length, generation, id};
  if (vt_ipc_send(app->control, outgoing, data, deadline) != 0 ||
      wait_control(app, VT_IPC_REPLY, deadline, kind == VT_IPC_TICK) != 0) {
    app->failed = true;
    return -1;
  }
  vt_ipc_rx *rx = &app->control_rx;
  vt_ipc_consume(rx);
  if (rx->header.request != id || rx->header.generation != generation ||
      vt_get32(rx->payload) != 0 ||
      (reply_length && rx->header.length != reply_length)) {
    app->failed = true;
    return -1;
  }
  return 0;
}

static void reap_child(pid_t child, bool acknowledged) {
  uint64_t deadline = vt_ipc_now() + 20000000;
  pid_t result;
  do {
    result = waitpid(child, NULL, WNOHANG);
    if (result > 0 || (result < 0 && errno == ECHILD)) {
      return;
    }
    if (!acknowledged || vt_ipc_poll_ms(deadline) == 0) {
      break;
    }
    poll(NULL, 0, 1);
  } while (true);

  kill(-child, SIGKILL);
  kill(child, SIGKILL);
  while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {
  }
}

static void close_app(uds_app *app) {
  if (app->child > 0) {
    bool acknowledged =
        !app->failed && request(app, VT_IPC_CLOSE, NULL, 0, 4) == 0;
    close(app->control);
    close(app->media);
    reap_child(app->child, acknowledged);
  }
  vt_ipc_rx_free(&app->control_rx);
  vt_ipc_rx_free(&app->media_rx);
  vt_ipc_queue_free(&app->media_tx);
  free(app->pixels);
  free(app);
}

static int uds_open(const vt_config *config, const vt_outputs *outputs,
                    vt_app **result) {
  *result = NULL;
  char sibling[PATH_MAX];
  const char *path = config->helper_path;
  if (!path) {
    static const char name[] = "vultitap-pattern";
    ssize_t length = readlink("/proc/self/exe", sibling, sizeof(sibling) - 1);
    if (length < 0 || (size_t)length == sizeof(sibling) - 1) {
      return -1;
    }
    sibling[length] = '\0';
    char *base = strrchr(sibling, '/');
    if (!base ||
        (size_t)(base + 1 - sibling) + sizeof(name) > sizeof(sibling)) {
      return -1;
    }
    memcpy(base + 1, name, sizeof(name));
    path = sibling;
  }
  uds_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  app->outputs = *outputs;
  app->manual_clock = config->manual_clock;
  app->input_tx = (vt_ipc_tx){.bytes = app->input_bytes,
                              .capacity = sizeof(app->input_bytes)};
  int fd[2] = {-1, -1};
  app->child = launch(path, fd);
  if (app->child < 0) {
    close_app(app);
    return -1;
  }
  app->control = fd[0];
  app->media = fd[1];
  vt_ipc_rx *rx = &app->control_rx;
  uint64_t deadline = vt_ipc_deadline();
  if (wait_control(app, VT_IPC_REGISTER, deadline, false) != 0 ||
      rx->header.generation != 0 || rx->header.request == 0 ||
      vt_get32(rx->payload) != 1) {
    goto fail;
  }
  vt_ipc_header reply = {VT_IPC_REPLY, 4, outputs->generation,
                         rx->header.request};
  uint8_t data[16] = {0};
  if (vt_ipc_send(app->control, reply, data, deadline) != 0) {
    goto fail;
  }
  vt_ipc_consume(rx);
  vt_put32(data, config->width);
  vt_put32(data + 4, config->height);
  vt_put32(data + 8, (uint32_t)config->layout);
  vt_put32(data + 12, (uint32_t)config->manual_clock);
  if (request(app, VT_IPC_OPEN, data, sizeof(data), 4) != 0) {
    goto fail;
  }
  *result = (vt_app *)app;
  return 0;

fail:
  app->failed = true;
  close_app(app);
  return -1;
}

static int uds_describe(vt_app *opaque, vt_manifest *manifest) {
  uds_app *app = (uds_app *)opaque;
  if (request(app, VT_IPC_DESCRIBE, NULL, 0, 0) != 0 ||
      !vt_ipc_decode_manifest(app->control_rx.payload + 4,
                              app->control_rx.header.length - 4,
                              &app->manifest)) {
    app->failed = true;
    return -1;
  }
  free(app->pixels);
  app->pixels = NULL;
  if (app->manifest.width && app->manifest.height) {
    app->pixels = malloc((size_t)app->manifest.width * app->manifest.height *
                         sizeof(*app->pixels));
    if (!app->pixels) {
      app->failed = true;
      return -1;
    }
  }
  *manifest = app->manifest;
  return 0;
}

static bool uds_input(vt_app *opaque, const vt_input *input) {
  uds_app *app = (uds_app *)opaque;
  if (app->failed || flush_input(app) < 0) {
    app->failed = true;
    return false;
  }
  vt_ipc_tx *queue = &app->input_tx;
  if (queue->capacity - queue->length < INPUT_RECORD && queue->sent) {
    queue->length -= queue->sent;
    memmove(queue->bytes, queue->bytes + queue->sent, queue->length);
    queue->sent = 0;
  }
  if (queue->capacity - queue->length < INPUT_RECORD) {
    app->failed = true;
    return false;
  }
  if (!queue->length) {
    app->input_deadline = vt_ipc_deadline();
  }
  vt_ipc_tx record = {.bytes = queue->bytes + queue->length,
                      .capacity = INPUT_RECORD};
  vt_ipc_header header = {VT_IPC_INPUT, 32, app->outputs.generation, 0};
  uint8_t *data = vt_ipc_record(&record, header);
  if (!data) {
    app->failed = true;
    return false;
  }
  vt_ipc_encode_input(data, input);
  queue->length += record.length;
  app->failed = flush_input(app) < 0;
  return !app->failed;
}

static int uds_reset_seat(vt_app *opaque, uint32_t seat) {
  uint8_t data[4];
  vt_put32(data, seat);
  return request((uds_app *)opaque, VT_IPC_RESET_SEAT, data, sizeof(data), 4);
}

static int uds_bind_media(vt_app *opaque, vt_media_endpoint endpoint,
                          uint64_t lease) {
  uds_app *app = (uds_app *)opaque;
  unsigned slot = endpoint == VT_MEDIA_CAMERA ? 0 : 1;
  vt_ipc_drop(&app->media_tx, slot);
  uint8_t data[12];
  vt_put32(data, (uint32_t)endpoint);
  vt_put64(data + 4, lease);
  return request(app, VT_IPC_BIND_MEDIA, data, sizeof(data), 4);
}

static bool uds_media(vt_app *opaque, uint64_t lease,
                      const vt_media_input *input) {
  uds_app *app = (uds_app *)opaque;
  if (app->failed) {
    return false;
  }
  if (input->endpoint == VT_MEDIA_CAMERA) {
    return vt_ipc_encode_video(vt_ipc_latest(&app->media_tx, 0),
                               app->outputs.generation, lease,
                               &input->data.video);
  }
  return vt_ipc_encode_audio(vt_ipc_latest(&app->media_tx, 1),
                             app->outputs.generation, lease,
                             &input->data.audio);
}

static int uds_step(vt_app *opaque, uint64_t now_ns, uint64_t *next_wake_ns) {
  uds_app *app = (uds_app *)opaque;
  if (!app->failed) {
    app->failed = flush_input(app) < 0 ||
                  vt_ipc_flush(app->media, &app->media_tx) < 0 ||
                  receive_media(app) < 0;
  }
  if (!app->failed) {
    uint8_t unexpected;
    ssize_t count = recv(app->control, &unexpected, 1, MSG_PEEK);
    app->failed = count >= 0 ||
                  (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
  }
  if (app->failed) {
    return -1;
  }
  if (app->manual_clock) {
    /* replay waits for app-bound media before advancing its clock */
    uint64_t deadline = vt_ipc_deadline();
    while (vt_ipc_pending(&app->media_tx)) {
      int timeout = vt_ipc_poll_ms(deadline);
      if (timeout == 0) {
        app->failed = true;
        return -1;
      }
      struct pollfd event = {app->media, POLLOUT, 0};
      int ready = poll(&event, 1, timeout);
      if (ready == 0 || (ready < 0 && errno != EINTR)) {
        app->failed = true;
        return -1;
      }
      if (ready > 0 && vt_ipc_flush(app->media, &app->media_tx) < 0) {
        app->failed = true;
        return -1;
      }
    }
    uint8_t data[8];
    vt_put64(data, now_ns);
    if (request(app, VT_IPC_TICK, data, sizeof(data), 12) != 0) {
      return -1;
    }
    *next_wake_ns = vt_get64(app->control_rx.payload + 4);
  } else {
    *next_wake_ns = now_ns + 2000000;
  }
  return 0;
}

static void uds_close(vt_app *opaque) { close_app((uds_app *)opaque); }

const vt_app_ops_v1 vt_uds_ops = {
    .version = VT_APP_VERSION,
    .open = uds_open,
    .describe = uds_describe,
    .input = uds_input,
    .reset_seat = uds_reset_seat,
    .bind_media = uds_bind_media,
    .media = uds_media,
    .step = uds_step,
    .close = uds_close,
};
