#define _POSIX_C_SOURCE 200809L

#include "launcher/join_client.h"
#include "ipc/wire.h"

#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

static volatile sig_atomic_t join_cancel_requested;

static void on_join_sigint(int sig) {
  (void)sig;
  join_cancel_requested = 1;
}

static void set_err(char *err, size_t cap, const char *msg) {
  if (err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "join request failed");
  }
}

bool vt_join_client_request(const vt_host_contact *contact, const char *name,
                            bool want_player, uint64_t timeout_ms,
                            vt_join_pending_cb on_pending, void *pending_ctx,
                            vt_join_client_result *result, char *err,
                            size_t err_cap) {
  if (err && err_cap) {
    err[0] = '\0';
  }
  if (!contact || !result) {
    set_err(err, err_cap, "invalid join request arguments");
    return false;
  }
  memset(result, 0, sizeof(*result));
  if (!contact->join_port) {
    set_err(err, err_cap, "host contact has no join-request port enabled");
    return false;
  }
  if (!timeout_ms) {
    timeout_ms = 60000;
  }

  uint8_t nonce[VT_JOIN_NONCE_SIZE];
  if (RAND_bytes(nonce, sizeof(nonce)) != 1) {
    set_err(err, err_cap, "could not generate request nonce");
    return false;
  }

  qlinq_context_t *ctx = qlinq_context_create(NULL);
  if (!ctx) {
    set_err(err, err_cap, "could not create QLINQ context");
    return false;
  }
  qlinq_endpoint_config_t cfg = {
      .bind_addresses = {strchr(contact->address, ':') ? "::" : "0.0.0.0"},
      .bind_address_count = 1,
      .remote_addresses = {contact->address},
      .remote_address_count = 1,
      .port = contact->join_port,
      .idle_timeout_ms = VT_JOIN_IDLE_MS,
      .security =
          {
              .trust_store_pem = {.data = contact->trust,
                                  .size = contact->trust_size},
              .tls_server_name = contact->tls_name,
              .verify_peer = true,
              .shared_secret = "VTJR",
              .shared_secret_size = VT_JOIN_AUTH_SIZE,
          },
  };
  qlinq_endpoint_t *ep = qlinq_connect(ctx, &cfg);
  if (!ep) {
    set_err(err, err_cap, "could not connect to host join-request listener");
    qlinq_context_destroy(ctx);
    return false;
  }
  qlinq_stream_t *req_stream = qlinq_publish(ep, &vt_net_join_request_stream);
  qlinq_stream_t *resp_stream =
      qlinq_subscribe(ep, &vt_net_join_response_stream);
  if (!req_stream || !resp_stream) {
    set_err(err, err_cap, "could not open join-request streams");
    qlinq_endpoint_close(ep);
    qlinq_context_destroy(ctx);
    return false;
  }

  join_cancel_requested = 0;
  struct sigaction sa = {.sa_handler = on_join_sigint};
  struct sigaction old_int, old_term;
  sigemptyset(&sa.sa_mask);
  (void)sigaction(SIGINT, &sa, &old_int);
  (void)sigaction(SIGTERM, &sa, &old_term);

  uint64_t deadline = vt_ipc_now() + timeout_ms * UINT64_C(1000000);
  uint64_t seq = 0;
  bool ready = false;
  bool submitted = false;
  bool pending_shown = false;
  bool cancel_sent = false;
  bool ok = false;

  while (vt_ipc_now() < deadline) {
    int timeout = vt_ipc_poll_ms(deadline);
    if (timeout > 25) {
      timeout = 25;
    }
    if (qlinq_service(ctx, timeout) < QLINQ_STATUS_OK) {
      break;
    }
    qlinq_event_t ev;
    while (qlinq_next_event(ctx, &ev)) {
      if (ev.type == QLINQ_EVENT_PEER_READY) {
        ready = true;
      } else if (ev.type == QLINQ_EVENT_PEER_REJECTED ||
                 ev.type == QLINQ_EVENT_PEER_DISCONNECTED ||
                 ev.type == QLINQ_EVENT_ERROR) {
        if (!result->status) {
          if (ev.type == QLINQ_EVENT_PEER_REJECTED) {
            set_err(err, err_cap,
                    "join requests are disabled or full on this host");
          } else if (ev.message && ev.message[0]) {
            if (err && err_cap) {
              snprintf(err, err_cap, "host closed join-request connection: %s",
                       ev.message);
            }
          } else {
            set_err(err, err_cap, "host closed join-request connection");
          }
        }
        qlinq_event_release(&ev);
        goto done;
      } else if (ev.type == QLINQ_EVENT_RECORD && ev.stream == resp_stream &&
                 ev.record.data) {
        vt_join_status st = VT_JOIN_STATUS_NONE;
        bool granted = false;
        uint32_t rid = 0;
        uint8_t rnonce[VT_JOIN_NONCE_SIZE];
        char rcode[VT_JOIN_CODE_SIZE];
        char rtok[VT_INVITE_TEXT_SIZE];
        if (vt_join_decode_response(ev.record.data, ev.record.size, &st,
                                    &granted, &rid, rnonce, rcode, rtok) &&
            memcmp(rnonce, nonce, VT_JOIN_NONCE_SIZE) == 0) {
          result->status = st;
          result->req_id = rid;
          result->granted_player = granted;
          snprintf(result->code, sizeof(result->code), "%s", rcode);
          if (st == VT_JOIN_STATUS_PENDING) {
            if (!pending_shown && on_pending) {
              pending_shown = true;
              on_pending(pending_ctx, rid, rcode);
            }
          } else if (st == VT_JOIN_STATUS_APPROVED) {
            snprintf(result->token, sizeof(result->token), "%s", rtok);
            OPENSSL_cleanse(rtok, sizeof(rtok));
            ok = result->token[0] != '\0';
            if (!ok) {
              set_err(err, err_cap, "host approval missing invite token");
            }
            qlinq_event_release(&ev);
            goto done;
          } else {
            OPENSSL_cleanse(rtok, sizeof(rtok));
            set_err(err, err_cap,
                    st == VT_JOIN_STATUS_DECLINED    ? "request declined"
                    : st == VT_JOIN_STATUS_CANCELLED ? "request cancelled"
                    : st == VT_JOIN_STATUS_EXPIRED   ? "request expired"
                    : st == VT_JOIN_STATUS_RATE_LIMITED
                        ? "too many pending requests; try again later"
                        : "join requests disabled on this host");
            qlinq_event_release(&ev);
            goto done;
          }
          OPENSSL_cleanse(rtok, sizeof(rtok));
        }
      }
      qlinq_event_release(&ev);
    }

    if (ready && !submitted && !join_cancel_requested) {
      uint8_t buf[128];
      size_t len =
          vt_join_encode_submit(buf, sizeof(buf), nonce, want_player, name);
      if (len) {
        qlinq_record_t rec = {
            .sequence = ++seq,
            .group_id = 1,
            .data = buf,
            .size = len,
            .priority = 128,
        };
        qlinq_send_result_t sres = qlinq_stream_send(req_stream, &rec);
        if (sres == QLINQ_SEND_SENT || sres == QLINQ_SEND_BUFFERED) {
          submitted = true;
        }
      }
    }

    if (ready && join_cancel_requested && !cancel_sent) {
      uint8_t buf[64];
      size_t len = vt_join_encode_cancel(buf, sizeof(buf), nonce);
      if (len) {
        qlinq_record_t rec = {
            .sequence = ++seq,
            .group_id = 2,
            .data = buf,
            .size = len,
            .priority = 128,
        };
        qlinq_send_result_t sres = qlinq_stream_send(req_stream, &rec);
        if (sres == QLINQ_SEND_SENT || sres == QLINQ_SEND_BUFFERED) {
          cancel_sent = true;
          /* wait briefly for cancellation acknowledgement */
          uint64_t c_end = vt_ipc_now() + UINT64_C(500000000);
          if (c_end < deadline) {
            deadline = c_end;
          }
        }
      }
    }
  }

  if (!ok && (!err || !err_cap || !err[0])) {
    if (join_cancel_requested) {
      result->status = VT_JOIN_STATUS_CANCELLED;
      set_err(err, err_cap, "request cancelled");
    } else {
      result->status = VT_JOIN_STATUS_EXPIRED;
      set_err(err, err_cap, "join request timed out");
    }
  }

done:
  (void)sigaction(SIGINT, &old_int, NULL);
  (void)sigaction(SIGTERM, &old_term, NULL);
  qlinq_endpoint_close(ep);
  qlinq_context_destroy(ctx);
  OPENSSL_cleanse(nonce, sizeof(nonce));
  return ok;
}
