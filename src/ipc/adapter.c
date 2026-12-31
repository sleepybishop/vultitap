#define _GNU_SOURCE

#include "ipc/adapter.h"
#include "fabric/stream_source.h"
#include "ipc/codec.h"
#include "ipc/wire.h"
#include "platform/platform.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
  _Atomic uint32_t slot_busy[VT_IPC_SHM_SLOTS];
} shm_header;

extern char **environ;

enum {
  INPUT_RECORD = VT_IPC_HEADER + VT_IPC_INPUT_MAX,
  MAX_QUEUED_INPUTS = 64
};

typedef struct {
  int control;
  int media;
  int err_fd;
  pid_t child;
  uint64_t next_request;
  vt_outputs outputs;
  vt_stream_source *streams;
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
  size_t pixels_cap;
  uint8_t *yuv;
  size_t yuv_cap;
  uint8_t *shm_base;
  size_t shm_size;
  size_t shm_slot_bytes;
  uint32_t shm_slots;
  int16_t samples[VT_AUDIO_FRAMES * 2];
  uint64_t seat_last_lease[VT_MAX_ENDPOINTS];
  char start_err[128];
} uds_app;

static size_t manifest_seat_slot(const vt_manifest *manifest, uint32_t seat) {
  for (size_t i = 0; i < manifest->endpoint_count && i < VT_MAX_ENDPOINTS;
       i++) {
    if (manifest->endpoints[i].seat == seat) {
      return i;
    }
  }
  return VT_MAX_ENDPOINTS;
}

static void close_fd(int fd) {
  if (fd >= 0) {
    close(fd);
  }
}

static bool is_ape_executable(const char *path) {
  if (!path || !*path) {
    return false;
  }
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  uint8_t magic[8];
  ssize_t n = read(fd, magic, sizeof(magic));
  close(fd);
  return n == (ssize_t)sizeof(magic) && (memcmp(magic, "MZqFpD='", 8) == 0 ||
                                         memcmp(magic, "jartsr='", 8) == 0);
}

static const char *find_ape_loader(bool explicit_only) {
  const char *env = getenv("VULTITAP_APE_LOADER");
  if (env && *env) {
    return access(env, X_OK) == 0 ? env : NULL;
  }
  if (explicit_only) {
    return NULL;
  }
  static const char *const loaders[] = {"/usr/bin/ape", "/usr/local/bin/ape"};
  for (size_t i = 0; i < sizeof(loaders) / sizeof(*loaders); i++) {
    if (access(loaders[i], X_OK) == 0) {
      return loaders[i];
    }
  }
  return NULL;
}

static void build_child_env(char *out[], size_t cap, bool ape) {
  /* keep child environment minimal while preserving sanitizer/loader hints */
  static const char *const keep[] = {
      "ASAN_OPTIONS=",    "UBSAN_OPTIONS=",     "LSAN_OPTIONS=",
      "LD_LIBRARY_PATH=", "DYLD_LIBRARY_PATH=", "TMPDIR=",
  };
  static const char *const keep_ape[] = {
      "PATH=",
      "HOME=",
  };
  size_t count = 0;
  bool have_path = false;
  bool have_tmpdir = false;
  if (environ) {
    for (char **p = environ; *p && count + 1 < cap; p++) {
      bool match = false;
      for (size_t i = 0; i < sizeof(keep) / sizeof(*keep); i++) {
        if (!strncmp(*p, keep[i], strlen(keep[i]))) {
          match = true;
          break;
        }
      }
      if (!match && ape) {
        for (size_t i = 0; i < sizeof(keep_ape) / sizeof(*keep_ape); i++) {
          if (!strncmp(*p, keep_ape[i], strlen(keep_ape[i]))) {
            match = true;
            break;
          }
        }
      }
      if (match) {
        if (!strncmp(*p, "PATH=", 5)) {
          have_path = true;
        } else if (!strncmp(*p, "TMPDIR=", 7)) {
          have_tmpdir = true;
        }
        out[count++] = *p;
      }
    }
  }
  /* APE shell bootstrap needs PATH and a writable TMPDIR to unpack its loader
   */
  if (ape && !have_path && count + 1 < cap) {
    out[count++] = "PATH=/usr/local/bin:/usr/bin:/bin";
  }
  if (ape && !have_tmpdir && count + 1 < cap) {
    out[count++] = "TMPDIR=/tmp";
  }
  out[count] = NULL;
}

static void drain_stderr(uds_app *app) {
  if (!app || app->err_fd < 0) {
    return;
  }
  char buf[256];
  for (;;) {
    ssize_t n = read(app->err_fd, buf, sizeof(buf));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
        close_fd(app->err_fd);
        app->err_fd = -1;
      }
      break;
    }
    if (n == 0) {
      close_fd(app->err_fd);
      app->err_fd = -1;
      break;
    }
    if (!app->start_err[0]) {
      size_t out = 0;
      for (ssize_t i = 0; i < n && out + 1 < sizeof(app->start_err); i++) {
        unsigned char c = (unsigned char)buf[i];
        if (c == '\r' || c == '\n') {
          if (out > 0) {
            break;
          }
          continue;
        }
        if (c >= 32 && c <= 126) {
          app->start_err[out++] = (char)c;
        }
      }
      while (out > 0 && app->start_err[out - 1] == ' ') {
        out--;
      }
      app->start_err[out] = '\0';
    }
  }
}

static pid_t launch(const char *path, int fd[2], int *err_fd) {
  int control[2] = {-1, -1};
  int media[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  int child_control = -1;
  int child_media = -1;
  int child_err = -1;
  pid_t pid = -1;
  *err_fd = -1;
  if (!vt_socketpair_nonblock(control) || !vt_socketpair_nonblock(media) ||
      !vt_pipe_cloexec(err_pipe)) {
    goto done;
  }
  /* macos defaults AF_UNIX buffers to 8 KiB; grow media buffers best-effort */
  int media_buf = 256 * 1024;
  for (int i = 0; i < 2; i++) {
    (void)setsockopt(media[i], SOL_SOCKET, SO_SNDBUF, &media_buf,
                     sizeof(media_buf));
    (void)setsockopt(media[i], SOL_SOCKET, SO_RCVBUF, &media_buf,
                     sizeof(media_buf));
  }
  int fl = fcntl(err_pipe[0], F_GETFL);
  if (fl < 0 || fcntl(err_pipe[0], F_SETFL, fl | O_NONBLOCK) != 0) {
    goto done;
  }

  /* keep source descriptors separate from exec destinations */
  child_control = fcntl(control[1], F_DUPFD_CLOEXEC, VT_IPC_MEDIA_FD + 1);
  child_media = fcntl(media[1], F_DUPFD_CLOEXEC, VT_IPC_MEDIA_FD + 1);
  child_err = fcntl(err_pipe[1], F_DUPFD_CLOEXEC, VT_IPC_MEDIA_FD + 1);
  if (child_control < 0 || child_media < 0 || child_err < 0) {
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
  bool ape = is_ape_executable(path);
  char *const argv[] = {(char *)path, NULL};
  char *environment[20];
  build_child_env(environment, sizeof(environment) / sizeof(*environment), ape);
  bool prepared =
      posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP |
                                          POSIX_SPAWN_SETSIGMASK |
                                          POSIX_SPAWN_SETSIGDEF) == 0 &&
      posix_spawnattr_setpgroup(&attr, 0) == 0 &&
      posix_spawnattr_setsigmask(&attr, &empty_mask) == 0 &&
      posix_spawnattr_setsigdefault(&attr, &default_sigs) == 0 &&
      posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                       O_RDWR, 0) == 0 &&
      posix_spawn_file_actions_adddup2(&actions, STDIN_FILENO, STDOUT_FILENO) ==
          0 &&
      posix_spawn_file_actions_adddup2(&actions, child_err, STDERR_FILENO) ==
          0 &&
      posix_spawn_file_actions_adddup2(&actions, child_control,
                                       VT_IPC_CONTROL_FD) == 0 &&
      posix_spawn_file_actions_adddup2(&actions, child_media,
                                       VT_IPC_MEDIA_FD) == 0 &&
      vt_spawn_configure_close(&attr, &actions, VT_IPC_MEDIA_FD + 1);
  int spawn_rc = ENOEXEC;
  if (prepared) {
    const char *explicit_loader = ape ? find_ape_loader(true) : NULL;
    if (explicit_loader) {
      char *const ape_argv[] = {(char *)explicit_loader, (char *)path, NULL};
      spawn_rc = posix_spawn(&pid, explicit_loader, &actions, &attr, ape_argv,
                             environment);
    } else {
      spawn_rc = posix_spawn(&pid, path, &actions, &attr, argv, environment);
      /* fall back to system APE loader or POSIX shell when binfmt_misc is
       * absent */
      if (spawn_rc == ENOEXEC && ape) {
        const char *loader = find_ape_loader(false);
        const char *interp = loader ? loader : "/bin/sh";
        char *const fallback_argv[] = {(char *)interp, (char *)path, NULL};
        spawn_rc = posix_spawn(&pid, interp, &actions, &attr, fallback_argv,
                               environment);
      }
    }
  }
  if (prepared && spawn_rc == 0) {
    fd[0] = control[0];
    fd[1] = media[0];
    *err_fd = err_pipe[0];
    control[0] = media[0] = err_pipe[0] = -1;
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
  close_fd(err_pipe[0]);
  close_fd(err_pipe[1]);
  close_fd(child_control);
  close_fd(child_media);
  close_fd(child_err);
  return pid;
}

static bool read_video_dims(const vt_ipc_rx *rx, bool require_even,
                            uint32_t *out_w, uint32_t *out_h) {
  if (rx->header.length < 28U) {
    return false;
  }
  uint32_t w = vt_get32(rx->payload);
  uint32_t h = vt_get32(rx->payload + 4);
  if (!w || !h || w > VT_VIDEO_MAX_WIDTH || h > VT_VIDEO_MAX_HEIGHT ||
      w > VT_VIDEO_MAX_PIXELS / h ||
      (require_even && ((w & 1u) != 0 || (h & 1u) != 0))) {
    return false;
  }
  *out_w = w;
  *out_h = h;
  return true;
}

static int receive_media(uds_app *app, bool allow_eof, unsigned limit) {
  for (unsigned budget = 0; budget < limit; budget++) {
    vt_ipc_rx *rx = &app->media_rx;
    int ready = vt_ipc_read(app->media, rx, VT_IPC_VIDEO, VT_IPC_VIDEO_HEVC);
    if (ready < 0) {
      return allow_eof ? 0 : -1;
    }
    if (ready == 0) {
      return 0;
    }
    if (rx->header.generation != app->outputs.generation ||
        rx->header.request != 0) {
      return -1;
    }
    if (rx->header.kind == VT_IPC_VIDEO ||
        rx->header.kind == VT_IPC_VIDEO_YUV) {
      bool yuv = rx->header.kind == VT_IPC_VIDEO_YUV;
      uint32_t w = 0, h = 0;
      if (!read_video_dims(rx, yuv, &w, &h)) {
        return -1;
      }
      vt_video video;
      if (yuv) {
        size_t need = (size_t)w * h + 2 * (size_t)(w / 2) * (h / 2);
        if (need > app->yuv_cap) {
          uint8_t *grown = realloc(app->yuv, need);
          if (!grown) {
            return -1;
          }
          app->yuv = grown;
          app->yuv_cap = need;
        }
        if (!vt_ipc_decode_video_yuv(rx, &app->manifest, app->yuv, app->yuv_cap,
                                     &video)) {
          return -1;
        }
      } else {
        size_t need = (size_t)w * h;
        if (need > app->pixels_cap) {
          uint16_t *grown = realloc(app->pixels, need * sizeof(*grown));
          if (!grown) {
            return -1;
          }
          app->pixels = grown;
          app->pixels_cap = need;
        }
        if (!vt_ipc_decode_video(rx, &app->manifest, app->pixels,
                                 app->pixels_cap, &video)) {
          return -1;
        }
      }
      if (app->outputs.video) {
        app->outputs.video(app->outputs.context, app->outputs.generation,
                           &video);
      }
    } else if (rx->header.kind == VT_IPC_VIDEO_SHM) {
      vt_video video;
      uint32_t slot = 0;
      if (!app->shm_base ||
          !vt_ipc_decode_video_shm(rx, &app->manifest, app->shm_slots, &slot,
                                   &video)) {
        return -1;
      }
      size_t need =
          video.format == VT_PIXFMT_RGB565
              ? 2 * (size_t)video.width * video.height
              : (size_t)video.width * video.height +
                    2 * (size_t)(video.width / 2) * (video.height / 2);
      if (need > app->shm_slot_bytes) {
        return -1;
      }
      shm_header *hdr = (shm_header *)app->shm_base;
      (void)atomic_load_explicit(&hdr->slot_busy[slot], memory_order_acquire);
      const uint8_t *src = app->shm_base + VT_IPC_SHM_HEADER_BYTES +
                           (size_t)slot * app->shm_slot_bytes;
      if (video.format == VT_PIXFMT_RGB565) {
        video.pixels = (const uint16_t *)src;
        video.pitch_bytes = 2 * (size_t)video.width;
      } else {
        vt_video_bind_yuv420p(&video, src);
      }
      if (app->outputs.video) {
        app->outputs.video(app->outputs.context, app->outputs.generation,
                           &video);
      }
      atomic_store_explicit(&hdr->slot_busy[slot], 0u, memory_order_release);
    } else if (rx->header.kind == VT_IPC_VIDEO_H264 ||
               rx->header.kind == VT_IPC_VIDEO_HEVC) {
      vt_video video;
      if (!vt_ipc_decode_video_h264(rx, &app->manifest, &video)) {
        return -1;
      }
      if (app->outputs.video) {
        app->outputs.video(app->outputs.context, app->outputs.generation,
                           &video);
      }
    } else if (rx->header.kind == VT_IPC_AUDIO) {
      vt_audio audio;
      if (!app->manifest.audio_rate ||
          !vt_ipc_decode_audio(rx, app->samples, &audio)) {
        return -1;
      }
      if (app->outputs.audio) {
        app->outputs.audio(app->outputs.context, app->outputs.generation,
                           &audio);
      }
    } else if (rx->header.kind == VT_IPC_STREAMS_DECLARE) {
      if (app->streams &&
          !vt_stream_source_declare_vtc1(app->streams, app->outputs.generation,
                                         rx->payload, rx->header.length)) {
        return -1;
      }
    } else if (rx->header.kind == VT_IPC_STREAM_SAMPLE) {
      uint32_t slot;
      uint64_t seq, pts_ns;
      bool keyframe;
      const uint8_t *data;
      size_t size;
      if (!vt_ipc_decode_stream_sample(rx, &slot, &seq, &pts_ns, &keyframe,
                                       &data, &size)) {
        return -1;
      }
      if (app->streams) {
        vt_stream_post_result posted =
            vt_stream_source_post_ex(app->streams, app->outputs.generation,
                                     slot, seq, pts_ns, keyframe, data, size);
        if (posted == VT_STREAM_POST_FULL) {
          /* leave record unconsumed for retry while keeping control open */
          return 0;
        }
      }
    } else if (rx->header.kind == VT_IPC_NOTICE) {
      vt_notice_level level;
      char message[VT_NOTICE_MAX + 1];
      if (!vt_ipc_decode_notice(rx, &level, message, sizeof(message))) {
        return -1;
      }
      if (app->outputs.notice) {
        app->outputs.notice(app->outputs.context, app->outputs.generation,
                            level, message);
      }
    } else {
      return -1;
    }
    vt_ipc_consume(rx);
  }
  return 0;
}

static bool media_backlogged(const uds_app *app) {
  const vt_ipc_rx *rx = &app->media_rx;
  return rx->received >= VT_IPC_HEADER &&
         rx->received == VT_IPC_HEADER + rx->header.length;
}

static int wait_control(uds_app *app, vt_ipc_kind kind, uint64_t deadline,
                        bool drain_media, bool allow_media_eof) {
  for (;;) {
    drain_stderr(app);
    int result = vt_ipc_read(app->control, &app->control_rx, kind, kind);
    if (drain_media &&
        receive_media(app, allow_media_eof && result == 1,
                      allow_media_eof && result == 1 ? 256 : 32) < 0) {
      return -1;
    }
    if (result != 0) {
      return result == 1 ? 0 : -1;
    }
    int timeout = vt_ipc_poll_ms(deadline);
    if (timeout == 0) {
      break;
    }
    struct pollfd events[3];
    nfds_t nfds = 0;
    events[nfds++] = (struct pollfd){app->control, POLLIN, 0};
    if (drain_media && !media_backlogged(app)) {
      events[nfds++] = (struct pollfd){app->media, POLLIN, 0};
    }
    if (app->err_fd >= 0) {
      events[nfds++] = (struct pollfd){app->err_fd, POLLIN, 0};
    }
    int ready = poll(events, nfds, timeout);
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
static int request_ex(uds_app *app, vt_ipc_kind kind, const uint8_t *data,
                      uint32_t length, uint32_t reply_length,
                      uint64_t timeout_ms, bool soft_error) {
  if (app->failed || app->next_request == UINT64_MAX) {
    return -1;
  }
  if (finish_input(app) < 0) {
    app->failed = true;
    return -1;
  }
  uint64_t id = ++app->next_request;
  uint64_t generation = app->outputs.generation;
  uint64_t deadline = vt_ipc_deadline_ms(timeout_ms);
  vt_ipc_header outgoing = {kind, length, generation, id};
  /* control and media use independent sockets; the first frame may be
   * readable before we install the DESCRIBE reply, so leave it queued
   * until the first step; OPEN may still need to flush stream declarations */
  bool drain_media = kind != VT_IPC_DESCRIBE;
  if (vt_ipc_send(app->control, outgoing, data, deadline) != 0 ||
      wait_control(app, VT_IPC_REPLY, deadline, drain_media,
                   kind == VT_IPC_CLOSE) != 0) {
    app->failed = true;
    return -1;
  }
  vt_ipc_rx *rx = &app->control_rx;
  vt_ipc_consume(rx);
  if (rx->header.request != id || rx->header.generation != generation) {
    app->failed = true;
    return -1;
  }
  if (vt_get32(rx->payload) != 0) {
    if (!soft_error) {
      app->failed = true;
    }
    return -1;
  }
  if (reply_length && rx->header.length != reply_length) {
    app->failed = true;
    return -1;
  }
  return 0;
}

static int request(uds_app *app, vt_ipc_kind kind, const uint8_t *data,
                   uint32_t length, uint32_t reply_length) {
  return request_ex(app, kind, data, length, reply_length, VT_IPC_TIMEOUT_MS,
                    false);
}

static void reap_child(pid_t child, bool acknowledged) {
  uint64_t deadline = vt_ipc_now() + 20000000;
  do {
    /* Keep the leader waitable until its group has been signalled. */
    siginfo_t info = {0};
    if (waitid(P_PID, (id_t)child, &info, WEXITED | WNOHANG | WNOWAIT) < 0) {
      if (errno == EINTR)
        continue;
      if (errno == ECHILD)
        return;
      break;
    }
    if (info.si_pid == child || !acknowledged ||
        vt_ipc_poll_ms(deadline) == 0) {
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
    drain_stderr(app);
  }
  close_fd(app->err_fd);
  app->err_fd = -1;
  vt_ipc_rx_free(&app->control_rx);
  vt_ipc_rx_free(&app->media_rx);
  vt_ipc_queue_free(&app->media_tx);
  if (app->shm_base) {
    munmap(app->shm_base, app->shm_size);
  }
  free(app->pixels);
  free(app->yuv);
  free(app);
}

static int uds_open(const vt_config *config, const vt_outputs *outputs,
                    vt_app **result) {
  *result = NULL;
  const char *path = config ? config->helper_path : NULL;
  if (!path || !*path) {
    return -1;
  }
  uds_app *app = calloc(1, sizeof(*app));
  if (!app) {
    return -1;
  }
  app->err_fd = -1;
  app->outputs = *outputs;
  app->streams = config->streams;
  app->manual_clock = config->manual_clock;
  app->input_tx = (vt_ipc_tx){.bytes = app->input_bytes,
                              .capacity = sizeof(app->input_bytes)};
  const char *reason = "helper launch failed";
  int fd[2] = {-1, -1};
  app->child = launch(path, fd, &app->err_fd);
  if (app->child < 0) {
    goto fail;
  }
  app->control = fd[0];
  app->media = fd[1];
  vt_ipc_rx *rx = &app->control_rx;
  uint64_t deadline = vt_ipc_deadline();
  reason = "helper exited before register";
  if (wait_control(app, VT_IPC_REGISTER, deadline, false, false) != 0 ||
      rx->header.generation != 0 || rx->header.request == 0) {
    goto fail;
  }
  if (vt_get32(rx->payload) == 0) {
    goto fail;
  }
  vt_ipc_header reply = {VT_IPC_REPLY, 4, outputs->generation,
                         rx->header.request};
  uint8_t status_ok[4] = {0};
  if (vt_ipc_send(app->control, reply, status_ok, deadline) != 0) {
    goto fail;
  }
  vt_ipc_consume(rx);
  uint8_t *open_buf = malloc(VT_IPC_CONTROL_MAX);
  if (!open_buf) {
    goto fail;
  }
  reason = "helper rejected open";
  size_t open_len = vt_ipc_encode_open(open_buf, VT_IPC_CONTROL_MAX, config);
  int rc = open_len ? request_ex(app, VT_IPC_OPEN, open_buf, (uint32_t)open_len,
                                 4, VT_IPC_OPEN_TIMEOUT_MS, false)
                    : -1;
  free(open_buf);
  if (rc != 0) {
    goto fail;
  }
  *result = (vt_app *)app;
  return 0;

fail:
  app->failed = true;
  if (app->child > 0) {
    close(app->control);
    close(app->media);
    reap_child(app->child, false);
    app->child = 0;
  }
  drain_stderr(app);
  if (outputs && outputs->notice) {
    outputs->notice(outputs->context, outputs->generation, VT_NOTICE_ERROR,
                    app->start_err[0] ? app->start_err : reason);
  }
  close_app(app);
  return -1;
}

static int send_fd_until(int sock, int fd, uint64_t deadline) {
  for (;;) {
    int ready = vt_send_fd(sock, fd);
    if (ready != 0) {
      return ready == 1 ? 0 : -1;
    }
    int timeout = vt_ipc_poll_ms(deadline);
    if (timeout == 0) {
      return -1;
    }
    struct pollfd event = {sock, POLLOUT, 0};
    int polled = poll(&event, 1, timeout);
    if (polled == 0 || (polled < 0 && errno != EINTR)) {
      return -1;
    }
  }
}

static bool setup_video_shm(uds_app *app) {
  size_t raw_bytes = 2 * (size_t)app->manifest.width * app->manifest.height;
  size_t slot_bytes = (raw_bytes + 63u) & ~(size_t)63u;
  if (!slot_bytes || slot_bytes > UINT32_MAX ||
      slot_bytes > (SIZE_MAX - VT_IPC_SHM_HEADER_BYTES) / VT_IPC_SHM_SLOTS) {
    return false;
  }
  size_t total = VT_IPC_SHM_HEADER_BYTES + VT_IPC_SHM_SLOTS * slot_bytes;
  int fd = vt_shm_create(total);
  if (fd < 0) {
    return false;
  }
  void *mapped = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (mapped == MAP_FAILED) {
    close(fd);
    return false;
  }
  memset(mapped, 0, VT_IPC_SHM_HEADER_BYTES);
  if (finish_input(app) < 0 || app->next_request == UINT64_MAX) {
    munmap(mapped, total);
    close(fd);
    return false;
  }
  uint8_t payload[8];
  vt_put32(payload, VT_IPC_SHM_SLOTS);
  vt_put32(payload + 4, (uint32_t)slot_bytes);
  uint64_t id = ++app->next_request;
  uint64_t generation = app->outputs.generation;
  uint64_t deadline = vt_ipc_deadline();
  vt_ipc_header outgoing = {VT_IPC_VIDEO_SHM_INIT, sizeof(payload), generation,
                            id};
  int rc = vt_ipc_send(app->control, outgoing, payload, deadline);
  if (rc == 0) {
    rc = send_fd_until(app->control, fd, deadline);
  }
  close(fd);
  if (rc != 0 || wait_control(app, VT_IPC_REPLY, deadline, false, false) != 0) {
    munmap(mapped, total);
    app->failed = true;
    return false;
  }
  vt_ipc_rx *rx = &app->control_rx;
  vt_ipc_consume(rx);
  if (rx->header.request != id || rx->header.generation != generation ||
      rx->header.length != 4 || vt_get32(rx->payload) != 0) {
    munmap(mapped, total);
    return false;
  }
  app->shm_base = mapped;
  app->shm_size = total;
  app->shm_slot_bytes = slot_bytes;
  app->shm_slots = VT_IPC_SHM_SLOTS;
  return true;
}

static int uds_describe(vt_app *opaque, vt_manifest *manifest) {
  uds_app *app = (uds_app *)opaque;
  const char *reason = "helper describe failed";
  if (request(app, VT_IPC_DESCRIBE, NULL, 0, 0) != 0) {
    goto fail;
  }
  bool helper_shm = false;
  reason = "helper returned invalid manifest";
  if (!vt_ipc_decode_manifest(app->control_rx.payload + 4,
                              app->control_rx.header.length - 4, &app->manifest,
                              &helper_shm)) {
    goto fail;
  }
  free(app->pixels);
  app->pixels = NULL;
  app->pixels_cap = 0;
  if (app->shm_base) {
    munmap(app->shm_base, app->shm_size);
    app->shm_base = NULL;
    app->shm_size = 0;
  }
  if (app->manifest.width && app->manifest.height &&
      !app->manifest.encoded_video) {
    if (helper_shm) {
      reason = "video shm setup failed";
      (void)setup_video_shm(app);
      if (app->failed) {
        goto fail;
      }
    }
    if (!app->shm_base) {
      reason = "out of memory for video buffer";
      size_t need = (size_t)app->manifest.width * app->manifest.height;
      app->pixels = malloc(need * sizeof(*app->pixels));
      if (!app->pixels) {
        goto fail;
      }
      app->pixels_cap = need;
    }
  }
  *manifest = app->manifest;
  return 0;

fail:
  app->failed = true;
  drain_stderr(app);
  if (app->outputs.notice) {
    app->outputs.notice(app->outputs.context, app->outputs.generation,
                        VT_NOTICE_ERROR,
                        app->start_err[0] ? app->start_err : reason);
  }
  return -1;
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
  uint8_t encoded[VT_IPC_INPUT_MAX];
  size_t payload_len = vt_ipc_encode_input(encoded, input);
  vt_ipc_tx record = {.bytes = queue->bytes + queue->length,
                      .capacity = INPUT_RECORD};
  vt_ipc_header header = {VT_IPC_INPUT, (uint32_t)payload_len,
                          app->outputs.generation, 0};
  uint8_t *data = vt_ipc_record(&record, header);
  if (!data) {
    app->failed = true;
    return false;
  }
  memcpy(data, encoded, payload_len);
  queue->length += record.length;
  app->failed = flush_input(app) < 0;
  return !app->failed;
}

static int uds_reset_seat(vt_app *opaque, uint32_t seat) {
  uds_app *app = (uds_app *)opaque;
  if (app->manifest.multi_media) {
    vt_ipc_drop_stream_ordered_seat(&app->media_tx, seat);
    size_t slot = manifest_seat_slot(&app->manifest, seat);
    uint64_t revoked = slot < VT_MAX_ENDPOINTS ? app->seat_last_lease[slot] : 0;
    uint8_t data[12];
    vt_put32(data, seat);
    vt_put64(data + 4, revoked);
    return request(app, VT_IPC_RESET_SEAT, data, sizeof(data), 4);
  }
  uint8_t data[4];
  vt_put32(data, seat);
  return request(app, VT_IPC_RESET_SEAT, data, sizeof(data), 4);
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

static vt_ipc_tx *enqueue_media_ordered(uds_app *app, size_t rec_len) {
  vt_ipc_tx *tx = vt_ipc_enqueue_stream_ordered(&app->media_tx, rec_len);
  if (!tx && !app->manual_clock) {
    if (vt_ipc_flush(app->media, &app->media_tx) < 0) {
      app->failed = true;
      return NULL;
    }
    tx = vt_ipc_enqueue_stream_ordered(&app->media_tx, rec_len);
  }
  return tx;
}

static bool uds_media(vt_app *opaque, uint64_t lease,
                      const vt_media_input *input) {
  uds_app *app = (uds_app *)opaque;
  if (app->failed) {
    return false;
  }
  bool encoded;
  if (input->endpoint == VT_MEDIA_CAMERA &&
      input->data.video.format == VT_PIXFMT_H264) {
    size_t rec_len = VT_IPC_HEADER + 29u + input->data.video.encoded_size;
    vt_ipc_tx *tx = enqueue_media_ordered(app, rec_len);
    if (!tx) {
      return false;
    }
    encoded = vt_ipc_encode_camera_h264(tx, app->outputs.generation, lease,
                                        input->seat, &input->data.video);
    if (encoded) {
      vt_ipc_commit_stream_ordered(&app->media_tx, tx->length);
    } else {
      vt_ipc_abort_stream_ordered(&app->media_tx);
    }
  } else if (input->endpoint == VT_MEDIA_CAMERA) {
    encoded =
        vt_ipc_encode_video(vt_ipc_latest(&app->media_tx, 0),
                            app->outputs.generation, lease, &input->data.video);
  } else if (app->manifest.multi_media) {
    size_t rec_len = VT_IPC_HEADER + 32u + 4u * input->data.audio.frame_count;
    vt_ipc_tx *tx = enqueue_media_ordered(app, rec_len);
    if (!tx) {
      return false;
    }
    encoded = vt_ipc_encode_mic_seat(tx, app->outputs.generation, lease,
                                     input->seat, &input->data.audio);
    if (encoded) {
      vt_ipc_commit_stream_ordered(&app->media_tx, tx->length);
    } else {
      vt_ipc_abort_stream_ordered(&app->media_tx);
    }
  } else {
    encoded =
        vt_ipc_encode_audio(vt_ipc_latest(&app->media_tx, 1),
                            app->outputs.generation, lease, &input->data.audio);
  }
  if (!encoded) {
    return false;
  }
  if (app->manifest.multi_media && input->seat) {
    size_t slot = manifest_seat_slot(&app->manifest, input->seat);
    if (slot < VT_MAX_ENDPOINTS && lease > app->seat_last_lease[slot]) {
      app->seat_last_lease[slot] = lease;
    }
  }
  if (!app->manual_clock && vt_ipc_flush(app->media, &app->media_tx) < 0) {
    app->failed = true;
    return false;
  }
  return true;
}

static int uds_step(vt_app *opaque, uint64_t now_ns, uint64_t *next_wake_ns) {
  uds_app *app = (uds_app *)opaque;
  drain_stderr(app);
  if (!app->failed) {
    app->failed = flush_input(app) < 0 ||
                  vt_ipc_flush(app->media, &app->media_tx) < 0 ||
                  receive_media(app, false, 32) < 0;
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
  } else if (app->input_tx.length || vt_ipc_pending(&app->media_tx) ||
             media_backlogged(app)) {
    *next_wake_ns = now_ns + 2000000;
  } else {
    *next_wake_ns = now_ns + 250000000;
  }
  return 0;
}

static int uds_wait_fd(vt_app *opaque) {
  uds_app *app = (uds_app *)opaque;
  /* A complete record blocked on the consumer needs the timed retry.
   * Polling for more bytes would wake immediately on every iteration. */
  if (!app || app->failed || app->manual_clock || media_backlogged(app)) {
    return -1;
  }
  return app->media;
}

static void *uds_snapshot(vt_app *opaque, size_t *length) {
  uds_app *app = (uds_app *)opaque;
  *length = 0;
  if (!app->manifest.checkpoints) {
    return NULL;
  }
  if (request_ex(app, VT_IPC_SNAPSHOT, NULL, 0, 0, VT_IPC_SLOW_TIMEOUT_MS,
                 true) != 0 ||
      app->control_rx.header.length <= 4) {
    return NULL;
  }
  size_t size = app->control_rx.header.length - 4;
  void *copy = malloc(size);
  if (!copy) {
    return NULL;
  }
  memcpy(copy, app->control_rx.payload + 4, size);
  *length = size;
  return copy;
}

static bool uds_restore(vt_app *opaque, const void *data, size_t length) {
  uds_app *app = (uds_app *)opaque;
  if (!app->manifest.checkpoints || !data || !length ||
      length > VT_IPC_CHECKPOINT_MAX) {
    return false;
  }
  return request_ex(app, VT_IPC_RESTORE, data, (uint32_t)length, 4,
                    VT_IPC_SLOW_TIMEOUT_MS, true) == 0;
}

static bool uds_reconfigure(vt_app *opaque, const char *config_text) {
  uds_app *app = (uds_app *)opaque;
  if (!app->manifest.reconfigure || !config_text) {
    return false;
  }
  size_t len = strlen(config_text);
  if (len > VT_IPC_CONTROL_MAX) {
    return false;
  }
  return request_ex(app, VT_IPC_CONFIGURE, (const uint8_t *)config_text,
                    (uint32_t)len, 4, VT_IPC_SLOW_TIMEOUT_MS, true) == 0;
}

static bool uds_message(vt_app *opaque, const uint8_t *request,
                        size_t request_len, uint8_t *reply, size_t *reply_len) {
  uds_app *app = (uds_app *)opaque;
  size_t cap = reply_len ? *reply_len : 0;
  if (reply_len) {
    *reply_len = 0;
  }
  if (!app->manifest.app_messages || request_len > VT_APP_MSG_MAX ||
      (request_len && !request) || (cap && !reply)) {
    return false;
  }
  app->control_rx.header.length = 0;
  int rc = request_ex(app, VT_IPC_MESSAGE, request, (uint32_t)request_len, 0,
                      VT_IPC_SLOW_TIMEOUT_MS, true);
  if (app->failed || app->control_rx.header.length < 4) {
    return false;
  }
  size_t got = app->control_rx.header.length - 4;
  if (got > VT_APP_MSG_MAX) {
    return false;
  }
  if (got && reply && cap) {
    size_t copy = got > cap ? cap : got;
    memcpy(reply, app->control_rx.payload + 4, copy);
    if (reply_len) {
      *reply_len = copy;
    }
  }
  return rc == 0;
}

static bool uds_input_data(vt_app *opaque, const char *name, uint64_t binding,
                           uint64_t sequence, const uint8_t *data,
                           size_t size) {
  uds_app *app = (uds_app *)opaque;
  if (!app || !name || !*name || !binding || !sequence ||
      size > VT_INPUT_DATA_MAX || (size && !data)) {
    return false;
  }
  size_t name_len = strlen(name);
  if (name_len >= 64) {
    return false;
  }
  uint8_t buf[20 + 63 + VT_INPUT_DATA_MAX];
  vt_put64(buf, binding);
  vt_put64(buf + 8, sequence);
  vt_put16(buf + 16, (uint16_t)name_len);
  vt_put16(buf + 18, (uint16_t)size);
  memcpy(buf + 20, name, name_len);
  if (size) {
    memcpy(buf + 20 + name_len, data, size);
  }
  return request_ex(app, VT_IPC_INPUT_DATA, buf,
                    (uint32_t)(20 + name_len + size), 4, VT_IPC_TIMEOUT_MS,
                    true) == 0;
}

static void uds_input_reset(vt_app *opaque, const char *name,
                            uint64_t binding) {
  uds_app *app = (uds_app *)opaque;
  if (!app || app->failed || !name || !*name || !binding) {
    return;
  }
  size_t name_len = strlen(name);
  if (name_len >= 64) {
    return;
  }
  uint8_t buf[10 + 63];
  vt_put64(buf, binding);
  vt_put16(buf + 8, (uint16_t)name_len);
  memcpy(buf + 10, name, name_len);
  (void)request_ex(app, VT_IPC_INPUT_RESET, buf, (uint32_t)(10 + name_len), 4,
                   VT_IPC_TIMEOUT_MS, true);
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
    .snapshot = uds_snapshot,
    .restore = uds_restore,
    .reconfigure = uds_reconfigure,
    .wait_fd = uds_wait_fd,
    .message = uds_message,
    .input_data = uds_input_data,
    .input_reset = uds_input_reset,
};
