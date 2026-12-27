/**
 * @file mod_ws_async.c
 * @brief Non-blocking async WebSocket client for Toad:
 *        ws.open_async / ws.send_async / ws.recv_async / ws.close_async.
 *
 * Backed by `chttp_async_websocket` (HTTP/1.1 Upgrade and HTTP/2 RFC 8441
 * Extended CONNECT) and Toad's External Promise Bridge (`toad_script_promise_*`).
 */
#include "net_internal.h"

#include <core/clock.h>
#include <core/tstr.h>
#include <threads/threads.h>
#include <toad/module.h>
#include <toad/script.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  NET_WS_ASYNC_MAX_CONNS = 16,
  NET_WS_ASYNC_EVENT_CAP = 64,
  NET_WS_ASYNC_SEND_CAP = 32,
  NET_WS_ASYNC_POLL_MS = 5,
  NET_WS_ASYNC_DEFAULT_CONNECT_TIMEOUT_MS = 10000,
  NET_WS_ASYNC_DEFAULT_RECV_TIMEOUT_MS = 30000,
  NET_WS_ASYNC_CLOSE_TIMEOUT_MS = 5000
};

typedef struct {
  chttp_websocket_event_kind kind;
  chttp_websocket_message_type message_type;
  char *data;
  size_t size;
  uint16_t close_code;
} net_ws_async_event_t;

typedef struct {
  int active;
  uint64_t tag;
  toad_script_promise_t *promise;
  chttp_websocket_operation op;
} net_ws_async_send_t;

typedef struct {
  uint32_t conn_id;
  unsigned int http_status;
  char *uri;
} ws_open_payload_t;

typedef struct {
  size_t bytes_sent;
} ws_send_payload_t;

typedef struct net_ws_async_conn_s {
  uint32_t id;
  sync_mutex_t lock;
  sync_thread_t io_thread;
  int thread_started;
  int thread_exited;

  int stopping;
  int opened;
  int closed;
  int close_requested;
  int close_sent;
  uint16_t close_code;
  char *close_reason;
  size_t close_reason_len;

  chttp_async_websocket ws;

  /* Connect configuration (owned by conn for its lifetime). */
  char *uri;
  char *subprotocol;
  chttp_header *headers;
  char **header_strings;
  size_t header_count;
  chttp_protocol protocol;
  uint32_t connect_timeout_ms;

  /* In-flight Promises. */
  toad_script_promise_t *open_promise;
  toad_script_promise_t *close_promise;
  toad_script_promise_t *recv_waiter;
  uint64_t recv_deadline_ms;
  uint64_t recv_gen;
  int recv_cancel_requested;

  /* Bounded incoming event FIFO ring. */
  net_ws_async_event_t eq[NET_WS_ASYNC_EVENT_CAP];
  size_t eq_head;
  size_t eq_count;

  /* Bounded in-flight send table. */
  net_ws_async_send_t sends[NET_WS_ASYNC_SEND_CAP];
  uint64_t next_send_tag;
  size_t in_flight_sends;
} net_ws_async_conn_t;

struct net_ws_async_registry_s {
  net_ws_async_conn_t *conns[NET_WS_ASYNC_MAX_CONNS];
  uint32_t next_id;
};

/* ============================================================================
 * Small helpers & value builders
 * ============================================================================ */

static char *ws_strdup_buf(const char *src, size_t len) {
  char *dst = (char *)malloc(len + 1u);
  if (!dst) return NULL;
  if (len != 0u && src) memcpy(dst, src, len);
  dst[len] = '\0';
  return dst;
}

static int ws_value_to_int64(const toad_value_t *v, int64_t *out) {
  if (!v || !out) return 0;
  if (v->type == TOAD_VAL_INTEGER) {
    *out = v->data.integer;
    return 1;
  }
  if (v->type == TOAD_VAL_NUMBER && isfinite(v->data.number) &&
      floor(v->data.number) == v->data.number &&
      v->data.number >= -9007199254740991.0 &&
      v->data.number <= 9007199254740991.0) {
    *out = (int64_t)v->data.number;
    return 1;
  }
  return 0;
}

static toad_value_t ws_async_throw(toad_env_t *env, const char *msg) {
  if (env) {
    toad_value_t err = net_internal_make_string_value(env, msg, strlen(msg));
    toad_value_destroy(&env->error_value);
    env->error_value = err;
    env->flow = toad_FLOW_THROW;
    snprintf(env->error_msg, sizeof(env->error_msg), "%s", msg);
  }
  return net_internal_null_value();
}

static toad_value_t ws_async_rejected_promise(toad_env_t *env, const char *msg) {
  toad_script_promise_t *p = NULL;
  toad_value_t handle = net_internal_null_value();
  if (toad_script_promise_create(env, NULL, NULL, 0u, &p, &handle) == TOAD_SCRIPT_STATUS_OK) {
    (void)toad_script_promise_reject(p, msg);
    return handle;
  }
  return ws_async_throw(env, msg);
}

static void ws_open_payload_free(void *ud) {
  ws_open_payload_t *p = (ws_open_payload_t *)ud;
  if (!p) return;
  free(p->uri);
  free(p);
}

static int ws_open_build_value(toad_env_t *env, void *ud, toad_value_t *out) {
  ws_open_payload_t *p = (ws_open_payload_t *)ud;
  if (!env || !p || !out) return -1;
  toad_value_t obj = toad_val_object();
  toad_value_t uv = net_internal_make_string_value(env, p->uri ? p->uri : "",
                                                   p->uri ? strlen(p->uri) : 0u);
  toad_map_set(&obj, "id", toad_val_int((int64_t)p->conn_id));
  toad_map_set(&obj, "status", toad_val_int((int64_t)p->http_status));
  toad_map_set(&obj, "url", uv);
  toad_value_destroy(&uv);
  *out = obj;
  return 0;
}

static void ws_send_payload_free(void *ud) {
  free(ud);
}

static int ws_send_build_value(toad_env_t *env, void *ud, toad_value_t *out) {
  ws_send_payload_t *p = (ws_send_payload_t *)ud;
  (void)env;
  if (!p || !out) return -1;
  *out = toad_val_int((int64_t)p->bytes_sent);
  return 0;
}

static void ws_event_payload_free(void *ud) {
  net_ws_async_event_t *ev = (net_ws_async_event_t *)ud;
  if (!ev) return;
  free(ev->data);
  free(ev);
}

static int ws_event_build_value(toad_env_t *env, void *ud, toad_value_t *out) {
  net_ws_async_event_t *ev = (net_ws_async_event_t *)ud;
  if (!env || !ev || !out) return -1;
  const char *kind_s = "message";
  switch (ev->kind) {
    case CHTTP_WEBSOCKET_EVENT_MESSAGE: kind_s = "message"; break;
    case CHTTP_WEBSOCKET_EVENT_PING: kind_s = "ping"; break;
    case CHTTP_WEBSOCKET_EVENT_PONG: kind_s = "pong"; break;
    case CHTTP_WEBSOCKET_EVENT_CLOSE: kind_s = "close"; break;
  }
  toad_value_t obj = toad_val_object();
  toad_value_t kv = net_internal_make_string_value(env, kind_s, strlen(kind_s));
  toad_map_set(&obj, "kind", kv);
  toad_value_destroy(&kv);

  if (ev->kind == CHTTP_WEBSOCKET_EVENT_MESSAGE) {
    const char *type_s =
        (ev->message_type == CHTTP_WEBSOCKET_MESSAGE_BINARY) ? "binary" : "text";
    toad_value_t tv = net_internal_make_string_value(env, type_s, strlen(type_s));
    toad_value_t dv = net_internal_make_string_value(env, ev->data ? ev->data : "", ev->size);
    toad_map_set(&obj, "type", tv);
    toad_map_set(&obj, "data", dv);
    toad_value_destroy(&tv);
    toad_value_destroy(&dv);
  } else if (ev->kind == CHTTP_WEBSOCKET_EVENT_CLOSE) {
    toad_value_t dv = net_internal_make_string_value(env, ev->data ? ev->data : "", ev->size);
    toad_map_set(&obj, "code", toad_val_int((int64_t)ev->close_code));
    toad_map_set(&obj, "reason", dv);
    toad_value_destroy(&dv);
  } else {
    toad_value_t dv = net_internal_make_string_value(env, ev->data ? ev->data : "", ev->size);
    toad_map_set(&obj, "data", dv);
    toad_value_destroy(&dv);
  }
  *out = obj;
  return 0;
}

static int ws_bool_true_build(toad_env_t *env, void *ud, toad_value_t *out) {
  (void)env;
  (void)ud;
  if (!out) return -1;
  *out = toad_val_bool(1);
  return 0;
}

/* ============================================================================
 * CHttp async WebSocket callbacks (run on conn->io_thread)
 * ============================================================================ */

static void ws_cb_on_open(void *user, int status, unsigned int http_status) {
  net_ws_async_conn_t *c = (net_ws_async_conn_t *)user;
  toad_script_promise_t *p = NULL;
  uint32_t conn_id = 0u;
  char *uri_copy = NULL;

  sync_mutex_lock(&c->lock);
  p = c->open_promise;
  c->open_promise = NULL;
  conn_id = c->id;
  if (status == SALTS_OK) {
    c->opened = 1;
    uri_copy = ws_strdup_buf(c->uri ? c->uri : "", c->uri ? strlen(c->uri) : 0u);
  } else {
    c->closed = 1;
  }
  sync_mutex_unlock(&c->lock);

  if (!p) {
    free(uri_copy);
    return;
  }
  if (status == SALTS_OK) {
    ws_open_payload_t *payload = (ws_open_payload_t *)calloc(1u, sizeof(*payload));
    if (!payload) {
      free(uri_copy);
      (void)toad_script_promise_reject(p, "ws.open_async: out of memory");
      return;
    }
    payload->conn_id = conn_id;
    payload->http_status = http_status;
    payload->uri = uri_copy;
    (void)toad_script_promise_resolve(p, ws_open_build_value, ws_open_payload_free, payload);
  } else {
    char msg[128];
    snprintf(msg, sizeof(msg), "ws.open_async: connect failed (status=%d, http=%u)",
             status, http_status);
    (void)toad_script_promise_reject(p, msg);
  }
}

static void ws_cb_on_send(void *user, chttp_websocket_operation op, uint64_t tag,
                          size_t size, int status) {
  net_ws_async_conn_t *c = (net_ws_async_conn_t *)user;
  (void)op;
  toad_script_promise_t *p = NULL;

  sync_mutex_lock(&c->lock);
  for (size_t i = 0; i < NET_WS_ASYNC_SEND_CAP; ++i) {
    if (c->sends[i].active && c->sends[i].tag == tag) {
      p = c->sends[i].promise;
      c->sends[i].active = 0;
      c->sends[i].promise = NULL;
      if (c->in_flight_sends > 0u) c->in_flight_sends--;
      break;
    }
  }
  sync_mutex_unlock(&c->lock);

  if (!p) return;
  if (status == SALTS_OK) {
    ws_send_payload_t *payload = (ws_send_payload_t *)calloc(1u, sizeof(*payload));
    if (!payload) {
      (void)toad_script_promise_reject(p, "ws.send_async: out of memory");
      return;
    }
    payload->bytes_sent = size;
    (void)toad_script_promise_resolve(p, ws_send_build_value, ws_send_payload_free, payload);
  } else {
    char msg[96];
    snprintf(msg, sizeof(msg), "ws.send_async: send failed (%d)", status);
    (void)toad_script_promise_reject(p, msg);
  }
}

static void ws_cb_on_event(void *user, const chttp_websocket_event *ev) {
  net_ws_async_conn_t *c = (net_ws_async_conn_t *)user;
  if (!c || !ev) return;

  net_ws_async_event_t copy = {0};
  copy.kind = ev->kind;
  copy.message_type = ev->message_type;
  copy.close_code = ev->close_code;
  if (ev->data && ev->size > 0u) {
    copy.data = ws_strdup_buf((const char *)ev->data, ev->size);
    if (!copy.data) return;
    copy.size = ev->size;
  }

  toad_script_promise_t *waiter = NULL;
  sync_mutex_lock(&c->lock);
  if (c->recv_waiter) {
    waiter = c->recv_waiter;
    c->recv_waiter = NULL;
    c->recv_deadline_ms = 0u;
    c->recv_cancel_requested = 0;
  } else if (c->eq_count < NET_WS_ASYNC_EVENT_CAP) {
    size_t tail = (c->eq_head + c->eq_count) % NET_WS_ASYNC_EVENT_CAP;
    c->eq[tail] = copy;
    c->eq_count++;
    copy.data = NULL;
  } else {
    /* Bounded queue full: drop oldest to preserve bounded memory. */
    free(c->eq[c->eq_head].data);
    c->eq[c->eq_head] = copy;
    c->eq_head = (c->eq_head + 1u) % NET_WS_ASYNC_EVENT_CAP;
    copy.data = NULL;
  }
  sync_mutex_unlock(&c->lock);

  if (waiter) {
    net_ws_async_event_t *payload = (net_ws_async_event_t *)calloc(1u, sizeof(*payload));
    if (!payload) {
      free(copy.data);
      (void)toad_script_promise_reject(waiter, "ws.recv_async: out of memory");
      return;
    }
    *payload = copy;
    (void)toad_script_promise_resolve(waiter, ws_event_build_value, ws_event_payload_free,
                                      payload);
  } else {
    free(copy.data);
  }
}

static void ws_cb_on_closed(void *user, int status) {
  net_ws_async_conn_t *c = (net_ws_async_conn_t *)user;
  (void)status;
  toad_script_promise_t *open_p = NULL;
  toad_script_promise_t *close_p = NULL;
  toad_script_promise_t *recv_p = NULL;

  sync_mutex_lock(&c->lock);
  c->closed = 1;
  open_p = c->open_promise;
  c->open_promise = NULL;
  close_p = c->close_promise;
  c->close_promise = NULL;
  if (c->recv_waiter && c->eq_count == 0u) {
    recv_p = c->recv_waiter;
    c->recv_waiter = NULL;
    c->recv_deadline_ms = 0u;
    c->recv_cancel_requested = 0;
  }
  sync_mutex_unlock(&c->lock);

  if (open_p) (void)toad_script_promise_reject(open_p, "ws.open_async: connection closed");
  if (close_p) (void)toad_script_promise_resolve(close_p, ws_bool_true_build, NULL, NULL);
  if (recv_p) (void)toad_script_promise_reject(recv_p, "ws.recv_async: connection closed");
}

/* ============================================================================
 * Dedicated progress thread per async WebSocket connection
 * ============================================================================ */

static void ws_async_io_thread(void *arg) {
  net_ws_async_conn_t *c = (net_ws_async_conn_t *)arg;

  chttp_async_websocket_config cfg = {0};
  cfg.client.size = sizeof(cfg.client);
  cfg.client.network.backend = net_internal_io_backend();
  cfg.client.network.connection_capacity = 1u;
  cfg.client.network.command_capacity = 32u;
  cfg.client.network.request_capacity = 16u;
  cfg.client.network.completion_batch_capacity = 16u;
  cfg.client.network.event_capacity = 32u;
  cfg.client.network.max_send_bytes = 1024u * 1024u;
  cfg.client.network.receive_buffer_bytes = 64u * 1024u;
  cfg.client.network.connect_timeout_ms = c->connect_timeout_ms;
  cfg.client.network.read_timeout_ms = 60000u;
  cfg.client.network.write_timeout_ms = 30000u;
  cfg.client.max_frame_bytes = 64u * 1024u;
  cfg.client.max_message_bytes = 256u * 1024u;
  cfg.client.max_buffered_input_bytes = 256u * 1024u;
  cfg.client.max_handshake_header_bytes = 16u * 1024u;
  cfg.client.event_capacity = 32u;
  cfg.command_capacity = NET_WS_ASYNC_SEND_CAP;
  cfg.pending_byte_capacity = 512u * 1024u;
  cfg.close_timeout_ms = NET_WS_ASYNC_CLOSE_TIMEOUT_MS;
  cfg.callbacks = (chttp_async_websocket_callbacks){
      .user = c,
      .on_open = ws_cb_on_open,
      .on_send = ws_cb_on_send,
      .on_event = ws_cb_on_event,
      .on_closed = ws_cb_on_closed
  };

  int rc = chttp_async_websocket_init(&c->ws, &cfg);
  if (rc != SALTS_OK) {
    ws_cb_on_open(c, rc, 0u);
    sync_mutex_lock(&c->lock);
    c->closed = 1;
    c->thread_exited = 1;
    sync_mutex_unlock(&c->lock);
    return;
  }

  chttp_websocket_connect_options copts = {0};
  copts.size = sizeof(copts);
  copts.uri = c->uri;
  copts.headers = c->headers;
  copts.header_count = c->header_count;
  copts.timeout_ms = c->connect_timeout_ms;
  copts.protocol = c->protocol;
  copts.subprotocol = c->subprotocol;

  rc = chttp_async_websocket_connect(&c->ws, &copts);
  if (rc != SALTS_OK) {
    ws_cb_on_open(c, rc, 0u);
    (void)chttp_async_websocket_stop(&c->ws, NET_WS_ASYNC_CLOSE_TIMEOUT_MS);
    (void)chttp_async_websocket_destroy(&c->ws);
    sync_mutex_lock(&c->lock);
    c->closed = 1;
    c->thread_exited = 1;
    sync_mutex_unlock(&c->lock);
    return;
  }

  for (;;) {
    size_t callbacks = 0u;
    (void)chttp_async_websocket_poll(&c->ws, NET_WS_ASYNC_POLL_MS, &callbacks);

    int do_close = 0;
    uint16_t close_code = 1000u;
    const char *close_reason = NULL;
    size_t close_reason_len = 0u;
    int should_exit = 0;
    toad_script_promise_t *timeout_recv = NULL;
    toad_script_promise_t *cancel_recv = NULL;

    uint64_t now = monotonic_ms();
    sync_mutex_lock(&c->lock);
    if (c->recv_waiter) {
      if (c->recv_cancel_requested) {
        cancel_recv = c->recv_waiter;
        c->recv_waiter = NULL;
        c->recv_deadline_ms = 0u;
        c->recv_cancel_requested = 0;
      } else if (c->recv_deadline_ms != 0u && now >= c->recv_deadline_ms) {
        timeout_recv = c->recv_waiter;
        c->recv_waiter = NULL;
        c->recv_deadline_ms = 0u;
      }
    }
    if (c->close_requested && !c->close_sent && !c->closed && c->in_flight_sends == 0u) {
      do_close = 1;
      close_code = c->close_code;
      close_reason = c->close_reason;
      close_reason_len = c->close_reason_len;
    }
    if (c->stopping || (c->closed && (c->close_requested || !c->opened))) {
      should_exit = 1;
    }
    sync_mutex_unlock(&c->lock);

    if (cancel_recv) toad_script_promise_abandon(cancel_recv);
    if (timeout_recv) (void)toad_script_promise_reject(timeout_recv, "ws.recv_async: timed out");

    if (do_close) {
      int crc = chttp_async_websocket_close(&c->ws, close_code, close_reason, close_reason_len);
      if (crc != SALTS_EBUSY) {
        sync_mutex_lock(&c->lock);
        c->close_sent = 1;
        sync_mutex_unlock(&c->lock);
      }
    }

    if (should_exit) break;
  }

  (void)chttp_async_websocket_stop(&c->ws, NET_WS_ASYNC_CLOSE_TIMEOUT_MS);
  (void)chttp_async_websocket_destroy(&c->ws);

  /* Abandon any remaining unsettled Promises before exiting thread. */
  toad_script_promise_t *open_p = NULL;
  toad_script_promise_t *close_p = NULL;
  toad_script_promise_t *recv_p = NULL;
  toad_script_promise_t *send_ps[NET_WS_ASYNC_SEND_CAP];
  size_t send_p_count = 0u;

  sync_mutex_lock(&c->lock);
  c->closed = 1;
  c->thread_exited = 1;
  open_p = c->open_promise;
  c->open_promise = NULL;
  close_p = c->close_promise;
  c->close_promise = NULL;
  recv_p = c->recv_waiter;
  c->recv_waiter = NULL;
  for (size_t i = 0; i < NET_WS_ASYNC_SEND_CAP; ++i) {
    if (c->sends[i].active && c->sends[i].promise) {
      send_ps[send_p_count++] = c->sends[i].promise;
      c->sends[i].active = 0;
      c->sends[i].promise = NULL;
    }
  }
  sync_mutex_unlock(&c->lock);

  if (open_p) toad_script_promise_abandon(open_p);
  if (close_p) (void)toad_script_promise_resolve(close_p, ws_bool_true_build, NULL, NULL);
  if (recv_p) toad_script_promise_abandon(recv_p);
  for (size_t i = 0; i < send_p_count; ++i) toad_script_promise_abandon(send_ps[i]);
}

static void ws_async_conn_destroy(net_ws_async_conn_t *c) {
  if (!c) return;
  if (c->thread_started) {
    sync_mutex_lock(&c->lock);
    c->stopping = 1;
    sync_mutex_unlock(&c->lock);
    (void)sync_thread_join(&c->io_thread);
    c->thread_started = 0;
  }
  for (size_t i = 0; i < c->eq_count; ++i) {
    size_t idx = (c->eq_head + i) % NET_WS_ASYNC_EVENT_CAP;
    free(c->eq[idx].data);
  }
  free(c->uri);
  free(c->subprotocol);
  free(c->close_reason);
  if (c->header_strings) {
    for (size_t i = 0; i < c->header_count * 2u; ++i) free(c->header_strings[i]);
    free(c->header_strings);
  }
  free(c->headers);
  sync_mutex_destroy(&c->lock);
  free(c);
}

static net_ws_async_registry_t *ws_async_registry_ensure(net_ctx_t *ctx) {
  if (!ctx) return NULL;
  if (!ctx->ws_async_registry) {
    ctx->ws_async_registry = (net_ws_async_registry_t *)calloc(1u, sizeof(*ctx->ws_async_registry));
  }
  return ctx->ws_async_registry;
}

void net_ws_async_registry_destroy(net_ws_async_registry_t *registry) {
  if (!registry) return;
  for (size_t i = 0; i < NET_WS_ASYNC_MAX_CONNS; ++i) {
    if (registry->conns[i]) {
      ws_async_conn_destroy(registry->conns[i]);
      registry->conns[i] = NULL;
    }
  }
  free(registry);
}

static net_ws_async_conn_t *ws_async_lookup(net_ctx_t *ctx, const toad_value_t *arg) {
  int64_t id = 0;
  if (toad_value_is_object_like(arg) && toad_map_has(arg, "id")) {
    toad_value_t iv = toad_map_get(arg, "id");
    if (!ws_value_to_int64(&iv, &id) || id <= 0) return NULL;
  } else if (!ws_value_to_int64(arg, &id) || id <= 0) {
    return NULL;
  }
  net_ws_async_registry_t *reg = ctx ? ctx->ws_async_registry : NULL;
  if (!reg) return NULL;
  for (size_t i = 0; i < NET_WS_ASYNC_MAX_CONNS; ++i) {
    if (reg->conns[i] && reg->conns[i]->id == (uint32_t)id) return reg->conns[i];
  }
  return NULL;
}

static void ws_async_on_recv_cancel(void *user_data, uint64_t tag) {
  net_ws_async_conn_t *c = (net_ws_async_conn_t *)user_data;
  if (!c) return;
  sync_mutex_lock(&c->lock);
  if (c->recv_waiter && c->recv_gen == tag) {
    c->recv_cancel_requested = 1;
  }
  sync_mutex_unlock(&c->lock);
}

/* ============================================================================
 * Toad Script API: ws.open_async / ws.send_async / ws.recv_async / ws.close_async
 * ============================================================================ */

static toad_value_t fn_ws_open_async(size_t argc, toad_value_t *args, toad_env_t *env,
                                     void *user_data) {
  http_ud_t *ud = (http_ud_t *)user_data;
  if (!ud || !ud->ctx || !env) return net_internal_null_value();
  if (argc < 1u || argc > 2u || args[0].type != TOAD_VAL_STRING ||
      args[0].data.string.len == 0u) {
    return ws_async_rejected_promise(env, "ws.open_async: expected (url, options?)");
  }

  uint32_t timeout_ms = NET_WS_ASYNC_DEFAULT_CONNECT_TIMEOUT_MS;
  chttp_protocol protocol = CHTTP_HTTP_1_1;
  char *subprotocol = NULL;
  chttp_header *headers = NULL;
  char **header_strings = NULL;
  size_t header_count = 0u;

  if (argc == 2u && args[1].type != TOAD_VAL_NULL) {
    const toad_value_t *opts = &args[1];
    if (!toad_value_is_object_like(opts)) {
      return ws_async_rejected_promise(env, "ws.open_async: options must be an object");
    }
    if (toad_map_has(opts, "timeout")) {
      toad_value_t tv = toad_map_get(opts, "timeout");
      int64_t ms = 0;
      if (!ws_value_to_int64(&tv, &ms) || ms <= 0 || ms > (int64_t)UINT32_MAX) {
        return ws_async_rejected_promise(env, "ws.open_async: timeout must be positive ms");
      }
      timeout_ms = (uint32_t)ms;
    }
    if (toad_map_has(opts, "transport")) {
      toad_value_t pv = toad_map_get(opts, "transport");
      if (pv.type != TOAD_VAL_STRING) {
        return ws_async_rejected_promise(env, "ws.open_async: transport must be a string");
      }
      if (pv.data.string.len == 2u && tstr_ncasecmp(pv.data.string.data, "h2", 2u) == 0) {
        protocol = CHTTP_HTTP_2;
      } else if ((pv.data.string.len == 2u && tstr_ncasecmp(pv.data.string.data, "h1", 2u) == 0) ||
                 (pv.data.string.len == 4u && tstr_ncasecmp(pv.data.string.data, "auto", 4u) == 0)) {
        protocol = CHTTP_HTTP_1_1;
      } else {
        return ws_async_rejected_promise(env, "ws.open_async: transport must be 'auto', 'h1', or 'h2'");
      }
    }
    if (toad_map_has(opts, "subprotocol")) {
      toad_value_t sp = toad_map_get(opts, "subprotocol");
      if (sp.type != TOAD_VAL_STRING || sp.data.string.len == 0u) {
        return ws_async_rejected_promise(env, "ws.open_async: subprotocol must be non-empty string");
      }
      subprotocol = ws_strdup_buf(sp.data.string.data, sp.data.string.len);
      if (!subprotocol) return ws_async_rejected_promise(env, "ws.open_async: out of memory");
    }
    if (toad_map_has(opts, "headers")) {
      toad_value_t hv = toad_map_get(opts, "headers");
      if (!toad_value_is_object_like(&hv)) {
        free(subprotocol);
        return ws_async_rejected_promise(env, "ws.open_async: headers must be an object");
      }
      toad_map_iter_t it = toad_map_iter_begin(&hv);
      const char *k = NULL;
      toad_value_t ev;
      size_t count = 0u;
      while (toad_map_iter_next(&it, &k, &ev)) count++;
      if (count > 0u) {
        headers = (chttp_header *)calloc(count, sizeof(*headers));
        header_strings = (char **)calloc(count * 2u, sizeof(*header_strings));
        if (!headers || !header_strings) {
          free(headers);
          free(header_strings);
          free(subprotocol);
          return ws_async_rejected_promise(env, "ws.open_async: out of memory");
        }
        it = toad_map_iter_begin(&hv);
        size_t idx = 0u;
        while (toad_map_iter_next(&it, &k, &ev)) {
          if (!k || k[0] == '\0' || ev.type != TOAD_VAL_STRING) {
            for (size_t j = 0; j < idx * 2u; ++j) free(header_strings[j]);
            free(headers);
            free(header_strings);
            free(subprotocol);
            return ws_async_rejected_promise(env, "ws.open_async: header values must be strings");
          }
          char *kc = ws_strdup_buf(k, strlen(k));
          char *vc = ws_strdup_buf(ev.data.string.data ? ev.data.string.data : "",
                                   ev.data.string.len);
          if (!kc || !vc) {
            free(kc);
            free(vc);
            for (size_t j = 0; j < idx * 2u; ++j) free(header_strings[j]);
            free(headers);
            free(header_strings);
            free(subprotocol);
            return ws_async_rejected_promise(env, "ws.open_async: out of memory");
          }
          header_strings[idx * 2u] = kc;
          header_strings[idx * 2u + 1u] = vc;
          headers[idx] = (chttp_header){.name = kc, .value = vc};
          idx++;
        }
        header_count = idx;
      }
    }
  }

  net_ws_async_registry_t *reg = ws_async_registry_ensure(ud->ctx);
  if (!reg) {
    for (size_t j = 0; j < header_count * 2u; ++j) free(header_strings[j]);
    free(headers);
    free(header_strings);
    free(subprotocol);
    return ws_async_rejected_promise(env, "ws.open_async: out of memory");
  }

  /* Reap any already-exited connections before allocating a slot. */
  size_t slot = NET_WS_ASYNC_MAX_CONNS;
  for (size_t i = 0; i < NET_WS_ASYNC_MAX_CONNS; ++i) {
    if (reg->conns[i]) {
      sync_mutex_lock(&reg->conns[i]->lock);
      int exited = reg->conns[i]->thread_exited;
      sync_mutex_unlock(&reg->conns[i]->lock);
      if (exited) {
        ws_async_conn_destroy(reg->conns[i]);
        reg->conns[i] = NULL;
      }
    }
    if (!reg->conns[i] && slot == NET_WS_ASYNC_MAX_CONNS) slot = i;
  }

  if (slot == NET_WS_ASYNC_MAX_CONNS) {
    for (size_t j = 0; j < header_count * 2u; ++j) free(header_strings[j]);
    free(headers);
    free(header_strings);
    free(subprotocol);
    return ws_async_rejected_promise(env, "ws.open_async: connection capacity exhausted (16)");
  }

  toad_script_promise_t *open_promise = NULL;
  toad_value_t handle = net_internal_null_value();
  toad_script_status_t pst =
      toad_script_promise_create(env, NULL, NULL, 0u, &open_promise, &handle);
  if (pst != TOAD_SCRIPT_STATUS_OK) {
    for (size_t j = 0; j < header_count * 2u; ++j) free(header_strings[j]);
    free(headers);
    free(header_strings);
    free(subprotocol);
    return ws_async_throw(env, "ws.open_async: async event loop is unavailable");
  }

  net_ws_async_conn_t *c = (net_ws_async_conn_t *)calloc(1u, sizeof(*c));
  if (!c) {
    toad_script_promise_abandon(open_promise);
    toad_value_destroy(&handle);
    for (size_t j = 0; j < header_count * 2u; ++j) free(header_strings[j]);
    free(headers);
    free(header_strings);
    free(subprotocol);
    return ws_async_rejected_promise(env, "ws.open_async: out of memory");
  }

  sync_mutex_init(&c->lock);
  c->id = ++reg->next_id;
  if (c->id == 0u) c->id = ++reg->next_id;
  c->uri = ws_strdup_buf(args[0].data.string.data, args[0].data.string.len);
  c->subprotocol = subprotocol;
  c->headers = headers;
  c->header_strings = header_strings;
  c->header_count = header_count;
  c->protocol = protocol;
  c->connect_timeout_ms = timeout_ms;
  c->open_promise = open_promise;

  if (!c->uri || sync_thread_create(&c->io_thread, ws_async_io_thread, c) != 0) {
    c->open_promise = NULL;
    toad_script_promise_reject(open_promise, "ws.open_async: failed to start I/O thread");
    ws_async_conn_destroy(c);
    return handle;
  }
  c->thread_started = 1;
  reg->conns[slot] = c;
  return handle;
}

static toad_value_t fn_ws_send_async(size_t argc, toad_value_t *args, toad_env_t *env,
                                     void *user_data) {
  http_ud_t *ud = (http_ud_t *)user_data;
  if (!ud || !ud->ctx || !env) return net_internal_null_value();
  if (argc != 2u || args[1].type != TOAD_VAL_STRING) {
    return ws_async_rejected_promise(env, "ws.send_async: expected (socket, message)");
  }

  net_ws_async_conn_t *c = ws_async_lookup(ud->ctx, &args[0]);
  if (!c) return ws_async_rejected_promise(env, "ws.send_async: invalid or closed socket");

  toad_script_promise_t *p = NULL;
  toad_value_t handle = net_internal_null_value();
  if (toad_script_promise_create(env, NULL, NULL, 0u, &p, &handle) != TOAD_SCRIPT_STATUS_OK) {
    return ws_async_throw(env, "ws.send_async: async event loop is unavailable");
  }

  size_t slot = NET_WS_ASYNC_SEND_CAP;
  uint64_t tag = 0u;
  int closed = 0;

  sync_mutex_lock(&c->lock);
  closed = c->closed || c->stopping || c->close_requested;
  if (!closed) {
    for (size_t i = 0; i < NET_WS_ASYNC_SEND_CAP; ++i) {
      if (!c->sends[i].active) {
        slot = i;
        tag = ++c->next_send_tag;
        if (tag == 0u) tag = ++c->next_send_tag;
        c->sends[i].active = 1;
        c->sends[i].tag = tag;
        c->sends[i].promise = p;
        c->in_flight_sends++;
        break;
      }
    }
  }
  sync_mutex_unlock(&c->lock);

  if (closed) {
    (void)toad_script_promise_reject(p, "ws.send_async: socket is closed");
    return handle;
  }
  if (slot == NET_WS_ASYNC_SEND_CAP) {
    (void)toad_script_promise_reject(p, "ws.send_async: send queue capacity exhausted");
    return handle;
  }

  chttp_websocket_operation op = {0};
  int rc = chttp_async_websocket_send_text(
      &c->ws, args[1].data.string.data ? args[1].data.string.data : "",
      args[1].data.string.len, tag, &op);
  if (rc != SALTS_OK && op.generation == 0u) {
    sync_mutex_lock(&c->lock);
    if (c->sends[slot].active && c->sends[slot].tag == tag) {
      c->sends[slot].active = 0;
      c->sends[slot].promise = NULL;
      if (c->in_flight_sends > 0u) c->in_flight_sends--;
    }
    sync_mutex_unlock(&c->lock);
    char msg[96];
    snprintf(msg, sizeof(msg), "ws.send_async: send admission failed (%d)", rc);
    (void)toad_script_promise_reject(p, msg);
  }
  return handle;
}

static toad_value_t fn_ws_recv_async(size_t argc, toad_value_t *args, toad_env_t *env,
                                     void *user_data) {
  http_ud_t *ud = (http_ud_t *)user_data;
  if (!ud || !ud->ctx || !env) return net_internal_null_value();
  if (argc < 1u || argc > 2u) {
    return ws_async_rejected_promise(env, "ws.recv_async: expected (socket, timeout_ms?)");
  }

  uint32_t timeout_ms = NET_WS_ASYNC_DEFAULT_RECV_TIMEOUT_MS;
  if (argc == 2u && args[1].type != TOAD_VAL_NULL) {
    int64_t ms = -1;
    if (!ws_value_to_int64(&args[1], &ms) || ms < 0 || ms > (int64_t)UINT32_MAX) {
      return ws_async_rejected_promise(env, "ws.recv_async: timeout_ms must be >= 0");
    }
    timeout_ms = (uint32_t)ms;
  }

  net_ws_async_conn_t *c = ws_async_lookup(ud->ctx, &args[0]);
  if (!c) return ws_async_rejected_promise(env, "ws.recv_async: invalid or closed socket");

  /* Fast-path: deliver already-buffered event immediately if present. */
  net_ws_async_event_t buffered = {0};
  int has_buffered = 0;
  int busy = 0;
  int closed = 0;
  uint64_t gen = 0u;

  sync_mutex_lock(&c->lock);
  if (c->eq_count > 0u) {
    buffered = c->eq[c->eq_head];
    memset(&c->eq[c->eq_head], 0, sizeof(c->eq[c->eq_head]));
    c->eq_head = (c->eq_head + 1u) % NET_WS_ASYNC_EVENT_CAP;
    c->eq_count--;
    has_buffered = 1;
  } else if (c->recv_waiter) {
    busy = 1;
  } else if (c->closed || c->stopping) {
    closed = 1;
  } else {
    gen = ++c->recv_gen;
    if (gen == 0u) gen = ++c->recv_gen;
  }
  sync_mutex_unlock(&c->lock);

  if (has_buffered) {
    toad_script_promise_t *p = NULL;
    toad_value_t handle = net_internal_null_value();
    if (toad_script_promise_create(env, NULL, NULL, 0u, &p, &handle) != TOAD_SCRIPT_STATUS_OK) {
      free(buffered.data);
      return ws_async_throw(env, "ws.recv_async: async event loop is unavailable");
    }
    net_ws_async_event_t *payload = (net_ws_async_event_t *)calloc(1u, sizeof(*payload));
    if (!payload) {
      free(buffered.data);
      (void)toad_script_promise_reject(p, "ws.recv_async: out of memory");
      return handle;
    }
    *payload = buffered;
    (void)toad_script_promise_resolve(p, ws_event_build_value, ws_event_payload_free, payload);
    return handle;
  }

  if (busy) {
    return ws_async_rejected_promise(env, "ws.recv_async: another receive is already pending");
  }
  if (closed) {
    return ws_async_rejected_promise(env, "ws.recv_async: socket is closed");
  }

  toad_script_promise_t *p = NULL;
  toad_value_t handle = net_internal_null_value();
  if (toad_script_promise_create(env, ws_async_on_recv_cancel, c, gen, &p, &handle) !=
      TOAD_SCRIPT_STATUS_OK) {
    return ws_async_throw(env, "ws.recv_async: async event loop is unavailable");
  }

  /* Re-check under lock in case an event or close arrived while creating Promise. */
  sync_mutex_lock(&c->lock);
  if (c->eq_count > 0u) {
    buffered = c->eq[c->eq_head];
    memset(&c->eq[c->eq_head], 0, sizeof(c->eq[c->eq_head]));
    c->eq_head = (c->eq_head + 1u) % NET_WS_ASYNC_EVENT_CAP;
    c->eq_count--;
    has_buffered = 1;
  } else if (c->closed || c->stopping) {
    closed = 1;
  } else {
    c->recv_waiter = p;
    c->recv_cancel_requested = 0;
    c->recv_deadline_ms = timeout_ms > 0u ? (monotonic_ms() + (uint64_t)timeout_ms) : 0u;
  }
  sync_mutex_unlock(&c->lock);

  if (has_buffered) {
    net_ws_async_event_t *payload = (net_ws_async_event_t *)calloc(1u, sizeof(*payload));
    if (!payload) {
      free(buffered.data);
      (void)toad_script_promise_reject(p, "ws.recv_async: out of memory");
    } else {
      *payload = buffered;
      (void)toad_script_promise_resolve(p, ws_event_build_value, ws_event_payload_free, payload);
    }
  } else if (closed) {
    (void)toad_script_promise_reject(p, "ws.recv_async: socket is closed");
  }
  return handle;
}

static toad_value_t fn_ws_close_async(size_t argc, toad_value_t *args, toad_env_t *env,
                                      void *user_data) {
  http_ud_t *ud = (http_ud_t *)user_data;
  if (!ud || !ud->ctx || !env) return net_internal_null_value();
  if (argc < 1u || argc > 3u) {
    return ws_async_rejected_promise(env, "ws.close_async: expected (socket, code?, reason?)");
  }

  uint16_t code = 1000u;
  if (argc >= 2u && args[1].type != TOAD_VAL_NULL) {
    int64_t c = 0;
    if (!ws_value_to_int64(&args[1], &c) || c < 1000 || c > 4999) {
      return ws_async_rejected_promise(env, "ws.close_async: code must be in 1000..4999");
    }
    code = (uint16_t)c;
  }
  const char *reason = NULL;
  size_t reason_len = 0u;
  if (argc >= 3u && args[2].type != TOAD_VAL_NULL) {
    if (args[2].type != TOAD_VAL_STRING) {
      return ws_async_rejected_promise(env, "ws.close_async: reason must be a string");
    }
    reason = args[2].data.string.data;
    reason_len = args[2].data.string.len;
  }

  toad_script_promise_t *p = NULL;
  toad_value_t handle = net_internal_null_value();
  if (toad_script_promise_create(env, NULL, NULL, 0u, &p, &handle) != TOAD_SCRIPT_STATUS_OK) {
    return ws_async_throw(env, "ws.close_async: async event loop is unavailable");
  }

  net_ws_async_conn_t *c = ws_async_lookup(ud->ctx, &args[0]);
  if (!c) {
    (void)toad_script_promise_resolve(p, ws_bool_true_build, NULL, NULL);
    return handle;
  }

  int already_closed = 0;
  sync_mutex_lock(&c->lock);
  if (c->closed || c->thread_exited) {
    already_closed = 1;
  } else if (!c->close_requested) {
    c->close_requested = 1;
    c->close_code = code;
    if (reason && reason_len > 0u) {
      c->close_reason = ws_strdup_buf(reason, reason_len);
      c->close_reason_len = c->close_reason ? reason_len : 0u;
    }
    c->close_promise = p;
  } else {
    already_closed = 1;
  }
  sync_mutex_unlock(&c->lock);

  if (already_closed) {
    (void)toad_script_promise_resolve(p, ws_bool_true_build, NULL, NULL);
  }
  return handle;
}

void net_ws_async_register_functions(toad_env_t *env, http_ud_t *ud) {
  if (!env || !ud) return;
  toad_env_register_func(env, "ws.open_async", fn_ws_open_async, ud);
  toad_env_register_func(env, "ws.send_async", fn_ws_send_async, ud);
  toad_env_register_func(env, "ws.recv_async", fn_ws_recv_async, ud);
  toad_env_register_func(env, "ws.close_async", fn_ws_close_async, ud);
}
