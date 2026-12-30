#define _POSIX_C_SOURCE 200809L

#include "admin/push_app.h"
#include "fabric/transfer.h"
#include "host/artifact.h"
#include "ipc/wire.h"
#include "platform/platform.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static volatile sig_atomic_t transfer_interrupted;
static void transfer_signal(int signal_number) {
  (void)signal_number;
  transfer_interrupted = 1;
}

static int transfer_failure(const char *reason) {
  printf("{\"ok\":false,\"error\":\"%s\"}\n", reason);
  return EXIT_FAILURE;
}

static bool source_unchanged(const struct stat *a, const struct stat *b) {
#ifdef __APPLE__
  struct timespec am = a->st_mtimespec, bm = b->st_mtimespec,
                  ac = a->st_ctimespec, bc = b->st_ctimespec;
#else
  struct timespec am = a->st_mtim, bm = b->st_mtim, ac = a->st_ctim,
                  bc = b->st_ctim;
#endif
  return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
         a->st_size == b->st_size && am.tv_sec == bm.tv_sec &&
         am.tv_nsec == bm.tv_nsec && ac.tv_sec == bc.tv_sec &&
         ac.tv_nsec == bc.tv_nsec;
}

/* at most one pread or final stat may be in flight; the service loop retains
 * its current record until QLINQ accepts it, including across retries */
typedef struct {
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  pthread_t thread;
  vt_wake wake;
  int fd;
  bool stop, job, done;
  uint64_t offset;
  size_t amount;
  ssize_t result;
  uint8_t bytes[VT_XFER_CHUNK];
  struct stat st;
} source_worker;

static ssize_t read_exact_at(int fd, uint8_t *dst, size_t n, uint64_t offset) {
  size_t got = 0;
  while (got < n) {
    ssize_t r = pread(fd, dst + got, n - got, (off_t)(offset + got));
    if (r < 0 && errno == EINTR)
      continue;
    if (r <= 0)
      return -1;
    got += (size_t)r;
  }
  return (ssize_t)got;
}

static void *source_run(void *v) {
  source_worker *w = v;
  pthread_mutex_lock(&w->mutex);
  for (;;) {
    while (!w->job && !w->stop)
      pthread_cond_wait(&w->cond, &w->mutex);
    if (w->stop)
      break;
    uint64_t offset = w->offset;
    size_t n = w->amount;
    pthread_mutex_unlock(&w->mutex);
    ssize_t r =
        n ? read_exact_at(w->fd, w->bytes, n, offset) : fstat(w->fd, &w->st);
    pthread_mutex_lock(&w->mutex);
    w->result = r;
    w->job = false;
    w->done = true;
    vt_wake_signal(w->wake.write_fd);
  }
  pthread_mutex_unlock(&w->mutex);
  return NULL;
}

static int source_request(source_worker *w, uint64_t offset, size_t amount,
                          uint8_t *out, struct stat *st) {
  pthread_mutex_lock(&w->mutex);
  int result = 0;
  if (w->done) {
    if (w->result == (ssize_t)amount) {
      if (amount)
        memcpy(out, w->bytes, amount);
      else
        *st = w->st;
      result = 1;
    } else
      result = -1;
    w->done = false;
  } else if (!w->job) {
    w->offset = offset;
    w->amount = amount;
    w->job = true;
    pthread_cond_signal(&w->cond);
  }
  pthread_mutex_unlock(&w->mutex);
  return result;
}

static int push_app(const qlinq_endpoint_config_t *cfg, const char *app,
                    const char *path, vt_upload_approval approve,
                    void *context) {
  if (!*app || strlen(app) > 63)
    return transfer_failure("invalid app ID");
  for (const unsigned char *c = (const unsigned char *)app; *c; c++)
    if (!isalnum(*c) && *c != '-' && *c != '_' && *c != '.')
      return transfer_failure("invalid app ID");
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  struct stat before, after;
  uint8_t buf[VT_XFER_CHUNK + 32], digest[32];
  unsigned dn = 0;
  ssize_t n = 0;
  if (fd < 0 || fstat(fd, &before) || !S_ISREG(before.st_mode) ||
      before.st_size < 0) {
    if (fd >= 0)
      close(fd);
    return transfer_failure("could not read regular source file");
  }
  if (!before.st_size || (uint64_t)before.st_size > VT_ARTIFACT_MAX_BYTES) {
    close(fd);
    return transfer_failure("source must contain 1 byte to 512 MiB");
  }
  EVP_MD_CTX *md = EVP_MD_CTX_new();
  bool ok = md && EVP_DigestInit_ex(md, EVP_sha256(), NULL) == 1;
  while (ok && !transfer_interrupted) {
    n = read(fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      break;
    ok = EVP_DigestUpdate(md, buf, (size_t)n) == 1;
  }
  ok = ok && !transfer_interrupted && n == 0 &&
       EVP_DigestFinal_ex(md, digest, &dn) == 1 && dn == 32;
  EVP_MD_CTX_free(md);
  if (!ok || fstat(fd, &after) || !source_unchanged(&before, &after)) {
    close(fd);
    return transfer_failure(transfer_interrupted
                                ? "transfer cancelled"
                                : "could not hash stable source file");
  }
  char sha[65];
  for (unsigned i = 0; i < 32; i++)
    snprintf(sha + 2 * i, 3, "%02x", digest[i]);
  if (approve && !approve(context, sha, (uint64_t)before.st_size)) {
    close(fd);
    return EXIT_FAILURE;
  }
  qlinq_context_t *ctx = qlinq_context_create(NULL);
  if (!ctx) {
    close(fd);
    return transfer_failure("could not create transfer connection");
  }
  source_worker source = {.fd = fd, .wake = {.read_fd = -1, .write_fd = -1}};
  if (!vt_wake_open(&source.wake)) {
    close(fd);
    qlinq_context_destroy(ctx);
    return transfer_failure("could not start source worker");
  }
  pthread_mutex_init(&source.mutex, NULL);
  pthread_cond_init(&source.cond, NULL);
  if (pthread_create(&source.thread, NULL, source_run, &source)) {
    vt_wake_close(&source.wake);
    close(fd);
    qlinq_context_destroy(ctx);
    pthread_mutex_destroy(&source.mutex);
    pthread_cond_destroy(&source.cond);
    return transfer_failure("could not start source worker");
  }
  qlinq_endpoint_t *ep = qlinq_connect(ctx, cfg);
  qlinq_stream_t *control = NULL, *data = NULL, *reply = NULL;
  if (ep) {
    control = qlinq_publish(ep, &vt_transfer_control);
    data = qlinq_publish(ep, &vt_transfer_data);
    reply = qlinq_subscribe(ep, &vt_transfer_control);
  }
  int rc = EXIT_FAILURE;
  bool ready = false, offered = false, finished = false;
  const char *failure = "transfer timed out";
  unsigned completed = 0;
  uint64_t completed_state = 0, last_reply = 0, last_progress = 0;
  uint32_t host_peer = 0;
  uint64_t id = 0, offset = 0, window = 0, written = 0, credit = 0, seq = 0,
           total = (uint64_t)before.st_size,
           deadline = vt_ipc_now() + VT_XFER_IDLE_NS;
  size_t pending = 0, chunk_limit = VT_XFER_CHUNK;
  if (!control || !data || !reply) {
    failure = "could not open transfer streams";
    goto end;
  }
  while (!transfer_interrupted && vt_ipc_now() < deadline) {
    short wake_revents = 0;
    if (qlinq_service_fd(ctx, 5, source.wake.read_fd, POLLIN, &wake_revents) <
        QLINQ_STATUS_OK) {
      failure = "transfer connection failed";
      break;
    }
    if (wake_revents & POLLIN)
      vt_wake_drain(source.wake.read_fd);
    qlinq_event_t ev;
    while (qlinq_next_event(ctx, &ev)) {
      bool disconnected = ev.type == QLINQ_EVENT_PEER_DISCONNECTED;
      if (ev.type == QLINQ_EVENT_PEER_READY) {
        host_peer = ev.peer_id;
        qlinq_peer_info_t info;
        if (!qlinq_endpoint_get_peer(ep, ev.peer_id, &info) ||
            info.max_reliable_record_bytes < VT_XFER_OFFER_BYTES ||
            info.max_subscriptions_per_peer < VT_XFER_SUBSCRIPTIONS) {
          failure = "host transfer limits unavailable";
          qlinq_event_release(&ev);
          goto end;
        }
        chunk_limit = info.max_reliable_record_bytes - VT_XFER_HEADER;
        if (chunk_limit > VT_XFER_CHUNK)
          chunk_limit = VT_XFER_CHUNK;
        ready = true;
      }
      if (ev.type == QLINQ_EVENT_RECORD && ev.stream == reply) {
        unsigned op;
        uint64_t rid, value, size;
        if (ev.peer_id != host_peer || !offered ||
            ev.record.size != VT_XFER_HEADER || !ev.record.sequence ||
            ev.record.sequence <= last_reply ||
            !vt_transfer_decode(ev.record.data, ev.record.size, &op, &rid,
                                &value, &size)) {
          failure = "invalid transfer response";
          qlinq_event_release(&ev);
          goto end;
        }
        last_reply = ev.record.sequence;
        /* while the host verifies an existing copy it has not granted an
         * attempt ID; keepalive traffic carries no credit or progress */
        if (op == VT_XFER_HEARTBEAT && !completed && size == total &&
            rid == id && !value) {
          qlinq_event_release(&ev);
          continue;
        }
        if (op == VT_XFER_ERROR) {
          if ((id && rid != id && !(rid == 0 && value == VT_XFER_BUSY)) ||
              (size != total && size != 0) || value < VT_XFER_REJECTED ||
              value > VT_XFER_VERIFY)
            failure = "invalid transfer refusal";
          else {
            static const char *const reasons[] = {
                "",
                "host rejected unapproved artifact",
                "host transfer busy",
                "host artifact storage failed",
                "host rejected invalid transfer",
                "host artifact verification failed"};
            failure = reasons[value];
          }
          qlinq_event_release(&ev);
          goto end;
        }
        if (size != total || !rid || (id && rid != id)) {
          failure = "mismatched transfer response";
          qlinq_event_release(&ev);
          goto end;
        }
        if (op == VT_XFER_ACCEPT && !id && !completed && value <= total &&
            value > 0 && value <= chunk_limit * VT_XFER_RECORDS) {
          id = rid;
          window = credit = value;
        } else if (op == VT_XFER_CREDIT && id && !completed &&
                   value >= written && value <= offset) {
          if (value == written) {
            qlinq_event_release(&ev);
            continue;
          }
          written = value;
          credit = vt_transfer_limit(total, written, window);
          uint64_t now = vt_ipc_now();
          if (now - last_progress >= UINT64_C(500000000)) {
            fprintf(stderr, "transferred %llu/%llu bytes\n",
                    (unsigned long long)written, (unsigned long long)total);
            last_progress = now;
          }
        } else if (op == VT_XFER_HAVE && !id && !completed &&
                   (value == VT_XFER_STAGED || value == VT_XFER_INSTALLED)) {
          completed = op;
          completed_state = value;
        } else if (op == VT_XFER_COMMITTED && id && finished && !completed &&
                   value == total) {
          completed = op;
        } else {
          failure = "unexpected transfer response";
          qlinq_event_release(&ev);
          goto end;
        }
        deadline = vt_ipc_now() + VT_XFER_IDLE_NS;
      }
      qlinq_event_release(&ev);
      if (disconnected) {
        failure = "host disconnected during transfer";
        goto end;
      }
    }
    if (completed) {
      int checked = source_request(&source, offset, 0, NULL, &after);
      if (checked < 0) {
        failure = "could not verify source file";
        goto end;
      }
      if (!checked)
        continue;
      if (!source_unchanged(&before, &after)) {
        failure = "source file changed during transfer";
        goto end;
      }
      printf(
          "{\"ok\":true,\"app_id\":\"%s\",\"artifact_bytes\":%llu,\"artifact_"
          "sha256\":\"%s\",\"state\":\"%s\",\"transfer\":\"%s\"}\n",
          app, (unsigned long long)total, sha,
          completed == VT_XFER_HAVE && completed_state == VT_XFER_INSTALLED
              ? "installed"
              : "staged",
          completed == VT_XFER_HAVE ? "have" : "committed");
      rc = EXIT_SUCCESS;
      goto end;
    }
    if (!ready)
      continue;
    qlinq_record_t r = {
        .sequence = seq + 1, .group_id = id, .data = buf, .priority = 32};
    qlinq_stream_t *stream = control;
    if (!offered) {
      memset(buf, 0, VT_XFER_OFFER_BYTES);
      vt_transfer_encode(buf, VT_XFER_OFFER, 0, 0, total);
      memcpy(buf + 32, app, strlen(app));
      memcpy(buf + 96, sha, 64);
      r.size = VT_XFER_OFFER_BYTES;
    } else if (id && offset < total && offset < credit) {
      if (!pending) {
        size_t amount = (size_t)(total - offset);
        if (amount > chunk_limit)
          amount = chunk_limit;
        if (amount > credit - offset)
          amount = (size_t)(credit - offset);
        int loaded = source_request(&source, offset, amount, buf + 32, &after);
        if (loaded < 0) {
          failure = "source file read failed";
          goto end;
        }
        if (!loaded)
          continue;
        pending = amount;
        vt_transfer_encode(buf, VT_XFER_DATA, id, offset, total);
      }
      r.size = 32 + pending;
      stream = data;
    } else if (id && offset == total && !finished) {
      int checked = source_request(&source, offset, 0, NULL, &after);
      if (checked < 0) {
        failure = "could not verify source file";
        goto end;
      }
      if (!checked)
        continue;
      if (!source_unchanged(&before, &after)) {
        failure = "source file changed during transfer";
        goto end;
      }
      vt_transfer_encode(buf, VT_XFER_FINISH, id, offset, total);
      r.size = 32;
    } else
      continue;
    qlinq_send_result_t sent = qlinq_stream_send(stream, &r);
    if (sent == QLINQ_SEND_SENT || sent == QLINQ_SEND_BUFFERED) {
      ++seq;
      if (!offered) {
        offered = true;
        deadline = vt_ipc_now() + VT_XFER_IDLE_NS;
      } else if (stream == data) {
        offset += pending;
        pending = 0;
      } else
        finished = true;
    } else if (sent != QLINQ_SEND_WOULD_BLOCK &&
               sent != QLINQ_SEND_NO_SUBSCRIBERS) {
      failure = "transfer send failed";
      goto end;
    }
  }
end:
  if (rc != EXIT_SUCCESS) {
    transfer_failure(transfer_interrupted ? "transfer cancelled" : failure);
    if (control && id) {
      vt_transfer_encode(buf, VT_XFER_CANCEL, id, offset, total);
      qlinq_record_t r = {
          .sequence = ++seq, .group_id = id, .data = buf, .size = 32};
      uint64_t cancel_deadline = vt_ipc_now() + UINT64_C(100000000);
      bool enqueued = false;
      while (vt_ipc_now() < cancel_deadline) {
        if (!enqueued) {
          qlinq_send_result_t sent = qlinq_stream_send(control, &r);
          enqueued = sent == QLINQ_SEND_SENT || sent == QLINQ_SEND_BUFFERED;
          if (sent == QLINQ_SEND_INVALID || sent == QLINQ_SEND_FAILED)
            break;
        }
        if (qlinq_service(ctx, 5) < QLINQ_STATUS_OK)
          break;
      }
    }
  }
  if (ep)
    qlinq_endpoint_close(ep);
  qlinq_context_destroy(ctx);
  pthread_mutex_lock(&source.mutex);
  source.stop = true;
  pthread_cond_signal(&source.cond);
  pthread_mutex_unlock(&source.mutex);
  pthread_join(source.thread, NULL);
  vt_wake_close(&source.wake);
  pthread_mutex_destroy(&source.mutex);
  pthread_cond_destroy(&source.cond);
  close(fd);
  return rc;
}

int vt_admin_push_app(const qlinq_endpoint_config_t *cfg, const char *app,
                      const char *path, vt_upload_approval approve,
                      void *context) {
  struct sigaction action = {0}, old_int, old_term;
  action.sa_handler = transfer_signal;
  sigemptyset(&action.sa_mask);
  transfer_interrupted = 0;
  if (sigaction(SIGINT, &action, &old_int))
    return transfer_failure("could not install cancellation handler");
  if (sigaction(SIGTERM, &action, &old_term)) {
    sigaction(SIGINT, &old_int, NULL);
    return transfer_failure("could not install cancellation handler");
  }
  int rc = push_app(cfg, app, path, approve, context);
  sigaction(SIGINT, &old_int, NULL);
  sigaction(SIGTERM, &old_term, NULL);
  return rc;
}
