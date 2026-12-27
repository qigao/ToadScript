/**
 * @file mod_http_async.c
 * @brief Non-blocking Promise-based HTTP client (http.fetch / http.get_async /
 *        http.post_async) backed by chttp_async_client and Toad's External
 *        Promise Bridge.
 */
#include "net_internal.h"
#include <toad/script.h>
#include <core/tstr.h>
#include <threads/threads.h>
#include <json_parser.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  NET_ASYNC_REQUEST_CAPACITY = 64u,
  NET_ASYNC_CONNECTION_CAPACITY = 16u,
  NET_ASYNC_CMD_CAPACITY = 128u, /* power of two */
  NET_ASYNC_POLL_SLICE_MS = 5u,
  NET_ASYNC_STOP_TIMEOUT_MS = 10000u
};

typedef struct net_async_req_payload_s {
  char *connection_uri;
  char *authority;
  char *target;
  chttp_method method;
  chttp_protocol protocol;
  uint32_t timeout_ms;
  chttp_header *headers;
  char **header_strings;
  size_t header_count;
  char *body;
  size_t body_size;
  toad_script_promise_t *promise;
  uint32_t slot_index;
  uint32_t generation;
} net_async_req_payload_t;

typedef struct net_async_header_s {
  char *name;
  char *value;
} net_async_header_t;

typedef struct net_async_response_s {
  unsigned int status_code;
  char *body;
  size_t body_size;
  net_async_header_t *headers;
  size_t header_count;
  int is_json;
} net_async_response_t;

typedef struct net_async_slot_s {
  struct net_async_driver_s *driver;
  uint32_t index;
  uint32_t generation;
  int reserved;
  int cancel_requested;
  /* Owned exclusively by the I/O thread while chttp_active != 0. */
  int chttp_active;
  int chttp_cancel_sent;
  chttp_request chttp_req;
  toad_script_promise_t *promise;
} net_async_slot_t;

struct net_async_driver_s {
  chttp_async_client client;
  sync_thread_t io_thread;
  int thread_started;

  sync_mutex_t lock;
  sync_cond_t cmd_available;
  sync_cond_t init_cv;
  int init_done;
  int init_status;
  int stopping;
  int cancel_pending;

  net_async_slot_t slots[NET_ASYNC_REQUEST_CAPACITY];
  net_async_req_payload_t *cmd_ring[NET_ASYNC_CMD_CAPACITY];
  size_t cmd_head;
  size_t cmd_count;
  size_t cmd_reserved;
  size_t in_flight;
};

static uint32_t net_async_next_gen(uint32_t gen) {
  ++gen;
  return gen == 0u ? 1u : gen;
}

static char *net_async_strdup_buf(const char *src, size_t len) {
  char *dst = (char *)malloc(len + 1u);
  if (!dst) return NULL;
  if (len != 0u) memcpy(dst, src, len);
  dst[len] = '\0';
  return dst;
}

static char *net_async_strdup_lower(const char *src, size_t len) {
  char *dst = (char *)malloc(len + 1u);
  if (!dst) return NULL;
  for (size_t i = 0; i < len; ++i) {
    unsigned char c = (unsigned char)src[i];
    dst[i] = (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : (char)c;
  }
  dst[len] = '\0';
  return dst;
}

static void net_async_req_payload_free(net_async_req_payload_t *p) {
  if (!p) return;
  free(p->connection_uri);
  free(p->authority);
  free(p->target);
  if (p->header_strings) {
    for (size_t i = 0; i < p->header_count * 2u; ++i) free(p->header_strings[i]);
    free(p->header_strings);
  }
  free(p->headers);
  free(p->body);
  free(p);
}

static void net_async_response_free(void *user_data) {
  net_async_response_t *res = (net_async_response_t *)user_data;
  if (!res) return;
  free(res->body);
  if (res->headers) {
    for (size_t i = 0; i < res->header_count; ++i) {
      free(res->headers[i].name);
      free(res->headers[i].value);
    }
    free(res->headers);
  }
  free(res);
}

static int net_async_build_response_value(toad_env_t *dst_env, void *user_data,
                                          toad_value_t *out_value) {
  const net_async_response_t *res = (const net_async_response_t *)user_data;
  toad_value_t result;
  toad_value_t body;
  toad_value_t headers;
  toad_value_t data;

  if (!dst_env || !res || !out_value) return -1;

  result = toad_val_map();
  toad_map_set(&result, "status", toad_val_num((double)res->status_code));

  body = net_internal_make_string_value(dst_env, res->body ? res->body : "", res->body_size);
  if (dst_env->aborted) {
    toad_value_destroy(&body);
    toad_value_destroy(&result);
    return -1;
  }
  toad_map_set(&result, "body", body);
  toad_value_destroy(&body);

  headers = toad_val_map();
  for (size_t i = 0; i < res->header_count; ++i) {
    const char *name = res->headers[i].name;
    const char *val = res->headers[i].value;
    toad_value_t hv;
    if (!name || !val) continue;
    hv = net_internal_make_string_value(dst_env, val, strlen(val));
    if (dst_env->aborted) {
      toad_value_destroy(&hv);
      toad_value_destroy(&headers);
      toad_value_destroy(&result);
      return -1;
    }
    toad_map_set(&headers, name, hv);
    toad_value_destroy(&hv);
  }
  toad_map_set(&result, "headers", headers);
  toad_value_destroy(&headers);

  data = net_internal_null_value();
  if (res->is_json && res->body && res->body_size > 0u) {
    json_value_t *json = json_parse(res->body, res->body_size);
    if (json) {
      data = net_internal_json_to_toad_value(dst_env, json);
      json_free(json);
      if (dst_env->aborted) {
        toad_value_destroy(&data);
        toad_value_destroy(&result);
        return -1;
      }
    }
  }
  toad_map_set(&result, "data", data);
  toad_value_destroy(&data);
  toad_map_set(&result, "error", net_internal_null_value());

  *out_value = result;
  return 0;
}

static chttp_client_config net_async_http_client_config(void) {
  const cnet_client_config net_cfg = {
      .backend = net_internal_io_backend(),
      .connection_capacity = NET_ASYNC_CONNECTION_CAPACITY,
      .command_capacity = 128u,
      .request_capacity = NET_ASYNC_REQUEST_CAPACITY,
      .completion_batch_capacity = 32u,
      .event_capacity = 128u,
      .max_send_bytes = 1024u * 1024u,
      .receive_buffer_bytes = 64u * 1024u,
      .connect_timeout_ms = 10000u,
      .read_timeout_ms = 30000u,
      .write_timeout_ms = 30000u};
  const chttp_client_config cfg = {
      .network = net_cfg,
      .request_capacity = NET_ASYNC_REQUEST_CAPACITY,
      .max_start_line_bytes = 4096u,
      .max_header_count = 64u,
      .max_header_bytes = 32u * 1024u,
      .max_request_body_bytes = 1024u * 1024u,
      .max_response_body_bytes = 1024u * 1024u,
      .max_informational_responses = 4u};
  return cfg;
}

static void net_async_on_complete(void *user, chttp_request req,
                                  const chttp_response_view *resp,
                                  const chttp_error *err) {
  net_async_slot_t *slot = (net_async_slot_t *)user;
  net_async_driver_t *driver;
  toad_script_promise_t *promise;
  (void)req;

  if (!slot || !slot->driver) return;
  driver = slot->driver;
  promise = slot->promise;
  slot->promise = NULL;
  slot->chttp_active = 0;
  slot->chttp_cancel_sent = 0;
  slot->chttp_req = (chttp_request){0};
  if (driver->in_flight > 0u) driver->in_flight--;

  sync_mutex_lock(&driver->lock);
  slot->reserved = 0;
  slot->cancel_requested = 0;
  sync_mutex_unlock(&driver->lock);

  if (!promise) return;

  if (resp != NULL) {
    net_async_response_t *payload = (net_async_response_t *)calloc(1u, sizeof(*payload));
    if (!payload) {
      (void)toad_script_promise_reject(promise, "HTTP response allocation failed");
      return;
    }
    payload->status_code = resp->status_code;
    if (resp->body && resp->body_size > 0u) {
      payload->body = net_async_strdup_buf((const char *)resp->body, resp->body_size);
      if (!payload->body) {
        net_async_response_free(payload);
        (void)toad_script_promise_reject(promise, "HTTP response body allocation failed");
        return;
      }
      payload->body_size = resp->body_size;
    }
    if (resp->headers && resp->header_count > 0u) {
      payload->headers =
          (net_async_header_t *)calloc(resp->header_count, sizeof(*payload->headers));
      if (!payload->headers) {
        net_async_response_free(payload);
        (void)toad_script_promise_reject(promise, "HTTP response headers allocation failed");
        return;
      }
      payload->header_count = resp->header_count;
      for (size_t i = 0; i < resp->header_count; ++i) {
        const char *name = resp->headers[i].name ? resp->headers[i].name : "";
        const char *val = resp->headers[i].value ? resp->headers[i].value : "";
        payload->headers[i].name = net_async_strdup_lower(name, strlen(name));
        payload->headers[i].value = net_async_strdup_buf(val, strlen(val));
        if (!payload->headers[i].name || !payload->headers[i].value) {
          net_async_response_free(payload);
          (void)toad_script_promise_reject(promise, "HTTP response header allocation failed");
          return;
        }
      }
    }
    {
      const char *ct = chttp_response_view_header(resp, "content-type");
      payload->is_json = ct != NULL && strstr(ct, "json") != NULL;
    }
    (void)toad_script_promise_resolve(promise, net_async_build_response_value,
                                      net_async_response_free, payload);
    return;
  }

  {
    char msg[192];
    if (err && err->status == SALTS_ETIMEDOUT) {
      snprintf(msg, sizeof(msg), "CHTTP request timed out (%s)",
               err->stage ? err->stage : "timeout");
    } else if (err && err->status == SALTS_ECANCELED) {
      snprintf(msg, sizeof(msg), "CHTTP request cancelled");
    } else if (err) {
      snprintf(msg, sizeof(msg), "CHTTP request failed: %s (%d)",
               err->stage ? err->stage : "transport", err->status);
    } else {
      snprintf(msg, sizeof(msg), "CHTTP request failed");
    }
    (void)toad_script_promise_reject(promise, msg);
  }
}

static void net_async_on_cancel(void *user_data, uint64_t tag) {
  net_async_driver_t *driver = (net_async_driver_t *)user_data;
  uint32_t slot_index = (uint32_t)(tag >> 32);
  uint32_t generation = (uint32_t)tag;

  if (!driver || slot_index >= NET_ASYNC_REQUEST_CAPACITY || generation == 0u) return;

  sync_mutex_lock(&driver->lock);
  if (!driver->stopping) {
    net_async_slot_t *slot = &driver->slots[slot_index];
    if (slot->reserved && slot->generation == generation) {
      slot->cancel_requested = 1;
      driver->cancel_pending = 1;
      sync_cond_signal(&driver->cmd_available);
    }
  }
  sync_mutex_unlock(&driver->lock);
}

static void net_async_submit_on_io_thread(net_async_driver_t *driver,
                                          net_async_req_payload_t *payload) {
  net_async_slot_t *slot = &driver->slots[payload->slot_index];
  int cancelled = 0;
  chttp_request_options opts;
  chttp_request req = {0};
  int status;

  sync_mutex_lock(&driver->lock);
  cancelled = driver->stopping || slot->cancel_requested || slot->generation != payload->generation;
  if (cancelled) {
    slot->reserved = 0;
    slot->cancel_requested = 0;
  }
  sync_mutex_unlock(&driver->lock);

  if (cancelled) {
    (void)toad_script_promise_reject(payload->promise, "CHTTP request cancelled");
    net_async_req_payload_free(payload);
    return;
  }

  memset(&opts, 0, sizeof(opts));
  opts.connection_uri = payload->connection_uri;
  opts.authority = payload->authority;
  opts.target = payload->target;
  opts.method = payload->method;
  opts.headers = payload->headers;
  opts.header_count = payload->header_count;
  opts.body = payload->body;
  opts.body_size = payload->body_size;
  opts.on_complete = net_async_on_complete;
  opts.user = slot;
  opts.protocol = payload->protocol;

  slot->promise = payload->promise;
  if (payload->timeout_ms > 0u) {
    const chttp_request_timeouts timeouts = {
        .total_timeout_ms = payload->timeout_ms,
        .response_idle_timeout_ms = 0u};
    status = chttp_async_client_submit_with_timeouts(&driver->client, &opts, &timeouts, &req);
    if (status == SALTS_ENOBUFS) {
      size_t completions = 0u;
      (void)chttp_async_client_poll(&driver->client, 0u, &completions);
      status = chttp_async_client_submit_with_timeouts(&driver->client, &opts, &timeouts, &req);
    }
  } else {
    status = chttp_async_client_submit(&driver->client, &opts, &req);
    if (status == SALTS_ENOBUFS) {
      size_t completions = 0u;
      (void)chttp_async_client_poll(&driver->client, 0u, &completions);
      status = chttp_async_client_submit(&driver->client, &opts, &req);
    }
  }

  if (status != SALTS_OK) {
    char msg[128];
    toad_script_promise_t *p = slot->promise;
    slot->promise = NULL;
    sync_mutex_lock(&driver->lock);
    slot->reserved = 0;
    slot->cancel_requested = 0;
    sync_mutex_unlock(&driver->lock);
    snprintf(msg, sizeof(msg), "CHTTP async submit failed (%d)", status);
    (void)toad_script_promise_reject(p, msg);
    net_async_req_payload_free(payload);
    return;
  }

  slot->chttp_req = req;
  slot->chttp_active = 1;
  slot->chttp_cancel_sent = 0;
  driver->in_flight++;
  /* CHttp copied URI, headers, and body before submit returned. */
  net_async_req_payload_free(payload);
}

static void net_async_io_thread_main(void *arg) {
  net_async_driver_t *driver = (net_async_driver_t *)arg;
  chttp_client_config cfg = net_async_http_client_config();
  int init_status = chttp_async_client_init(&driver->client, &cfg);

  sync_mutex_lock(&driver->lock);
  driver->init_status = init_status;
  driver->init_done = 1;
  sync_cond_broadcast(&driver->init_cv);
  sync_mutex_unlock(&driver->lock);

  if (init_status != SALTS_OK) return;

  for (;;) {
    net_async_req_payload_t *batch[NET_ASYNC_CMD_CAPACITY];
    size_t batch_count = 0u;
    int do_cancels = 0;
    int stopping = 0;

    sync_mutex_lock(&driver->lock);
    while (!driver->stopping && driver->cmd_count == 0u && driver->in_flight == 0u &&
           !driver->cancel_pending) {
      sync_cond_wait(&driver->cmd_available, &driver->lock);
    }
    stopping = driver->stopping;
    while (driver->cmd_count > 0u) {
      batch[batch_count++] = driver->cmd_ring[driver->cmd_head];
      driver->cmd_ring[driver->cmd_head] = NULL;
      driver->cmd_head = (driver->cmd_head + 1u) & (NET_ASYNC_CMD_CAPACITY - 1u);
      driver->cmd_count--;
    }
    do_cancels = driver->cancel_pending;
    driver->cancel_pending = 0;
    sync_mutex_unlock(&driver->lock);

    for (size_t i = 0; i < batch_count; ++i) {
      if (stopping) {
        net_async_slot_t *slot = &driver->slots[batch[i]->slot_index];
        sync_mutex_lock(&driver->lock);
        slot->reserved = 0;
        slot->cancel_requested = 0;
        sync_mutex_unlock(&driver->lock);
        toad_script_promise_abandon(batch[i]->promise);
        net_async_req_payload_free(batch[i]);
      } else {
        net_async_submit_on_io_thread(driver, batch[i]);
      }
    }

    if (do_cancels && !stopping) {
      for (size_t i = 0; i < NET_ASYNC_REQUEST_CAPACITY; ++i) {
        net_async_slot_t *slot = &driver->slots[i];
        int need_cancel = 0;
        sync_mutex_lock(&driver->lock);
        need_cancel = slot->cancel_requested != 0;
        sync_mutex_unlock(&driver->lock);
        if (need_cancel && slot->chttp_active && !slot->chttp_cancel_sent) {
          slot->chttp_cancel_sent = 1;
          (void)chttp_async_request_cancel(&driver->client, slot->chttp_req);
        }
      }
    }

    if (stopping) break;

    if (driver->in_flight > 0u) {
      size_t completions = 0u;
      (void)chttp_async_client_poll(&driver->client, NET_ASYNC_POLL_SLICE_MS, &completions);
    }
  }

  /* Drain and stop all in-flight CHTTP requests before destroying client. */
  if (chttp_async_client_stop(&driver->client, NET_ASYNC_STOP_TIMEOUT_MS) != SALTS_OK) {
    abort();
  }
  if (chttp_async_client_destroy(&driver->client) != SALTS_OK) {
    abort();
  }
  for (size_t i = 0; i < NET_ASYNC_REQUEST_CAPACITY; ++i) {
    if (driver->slots[i].promise) {
      toad_script_promise_abandon(driver->slots[i].promise);
      driver->slots[i].promise = NULL;
    }
  }
}

static net_async_driver_t *net_async_driver_ensure(net_ctx_t *ctx) {
  net_async_driver_t *driver;

  if (!ctx) return NULL;
  if (ctx->async_driver) return ctx->async_driver;

  driver = (net_async_driver_t *)calloc(1u, sizeof(*driver));
  if (!driver) return NULL;
  sync_mutex_init(&driver->lock);
  sync_cond_init(&driver->cmd_available);
  sync_cond_init(&driver->init_cv);
  if (!driver->lock || !driver->cmd_available || !driver->init_cv) {
    sync_cond_destroy(&driver->init_cv);
    sync_cond_destroy(&driver->cmd_available);
    sync_mutex_destroy(&driver->lock);
    free(driver);
    return NULL;
  }
  for (size_t i = 0; i < NET_ASYNC_REQUEST_CAPACITY; ++i) {
    driver->slots[i].driver = driver;
    driver->slots[i].index = (uint32_t)i;
  }
  if (sync_thread_create(&driver->io_thread, net_async_io_thread_main, driver) != 0) {
    sync_cond_destroy(&driver->init_cv);
    sync_cond_destroy(&driver->cmd_available);
    sync_mutex_destroy(&driver->lock);
    free(driver);
    return NULL;
  }
  driver->thread_started = 1;

  sync_mutex_lock(&driver->lock);
  while (!driver->init_done) sync_cond_wait(&driver->init_cv, &driver->lock);
  int init_status = driver->init_status;
  sync_mutex_unlock(&driver->lock);

  if (init_status != SALTS_OK) {
    (void)sync_thread_join(&driver->io_thread);
    sync_cond_destroy(&driver->init_cv);
    sync_cond_destroy(&driver->cmd_available);
    sync_mutex_destroy(&driver->lock);
    free(driver);
    return NULL;
  }

  ctx->async_driver = driver;
  return driver;
}

void net_async_driver_destroy(net_async_driver_t *driver) {
  if (!driver) return;
  if (driver->thread_started) {
    sync_mutex_lock(&driver->lock);
    driver->stopping = 1;
    sync_cond_broadcast(&driver->cmd_available);
    sync_mutex_unlock(&driver->lock);
    (void)sync_thread_join(&driver->io_thread);
    driver->thread_started = 0;
  }
  sync_cond_destroy(&driver->init_cv);
  sync_cond_destroy(&driver->cmd_available);
  sync_mutex_destroy(&driver->lock);
  free(driver);
}

static toad_value_t net_async_throw(toad_env_t *env, const char *msg) {
  if (env) {
    toad_value_t err = net_internal_make_string_value(env, msg, strlen(msg));
    toad_value_destroy(&env->error_value);
    env->error_value = err;
    env->flow = toad_FLOW_THROW;
    snprintf(env->error_msg, sizeof(env->error_msg), "%s", msg);
  }
  return net_internal_null_value();
}

static toad_value_t net_async_rejected_promise(toad_env_t *env, const char *msg) {
  toad_script_promise_t *promise = NULL;
  toad_value_t handle = net_internal_null_value();
  if (toad_script_promise_create(env, NULL, NULL, 0u, &promise, &handle) ==
      TOAD_SCRIPT_STATUS_OK) {
    (void)toad_script_promise_reject(promise, msg);
    return handle;
  }
  return net_async_throw(env, msg);
}

static int net_async_parse_method(vstr sv, chttp_method *out) {
  if (!sv.data || sv.len == 0u || !out) return 0;
  if (sv.len == 3u && tstr_ncasecmp(sv.data, "GET", 3u) == 0) {
    *out = CHTTP_METHOD_GET;
    return 1;
  }
  if (sv.len == 4u && tstr_ncasecmp(sv.data, "HEAD", 4u) == 0) {
    *out = CHTTP_METHOD_HEAD;
    return 1;
  }
  if (sv.len == 4u && tstr_ncasecmp(sv.data, "POST", 4u) == 0) {
    *out = CHTTP_METHOD_POST;
    return 1;
  }
  if (sv.len == 3u && tstr_ncasecmp(sv.data, "PUT", 3u) == 0) {
    *out = CHTTP_METHOD_PUT;
    return 1;
  }
  if (sv.len == 6u && tstr_ncasecmp(sv.data, "DELETE", 6u) == 0) {
    *out = CHTTP_METHOD_DELETE;
    return 1;
  }
  if (sv.len == 5u && tstr_ncasecmp(sv.data, "PATCH", 5u) == 0) {
    *out = CHTTP_METHOD_PATCH;
    return 1;
  }
  if (sv.len == 7u && tstr_ncasecmp(sv.data, "OPTIONS", 7u) == 0) {
    *out = CHTTP_METHOD_OPTIONS;
    return 1;
  }
  return 0;
}

static toad_value_t net_http_fetch_impl(http_ud_t *ud, chttp_method default_method, vstr url_sv,
                                        const vstr *explicit_body, const toad_value_t *options,
                                        toad_env_t *env) {
  http_ud_t call_ud;
  net_http_request_config_t config;
  net_http_uri_t uri;
  chttp_method method = default_method;
  vstr body_sv = {NULL, 0u};
  int has_body = 0;
  char *url;
  net_async_driver_t *driver;
  net_async_req_payload_t *payload = NULL;
  uint32_t slot_index = UINT32_MAX;
  uint32_t generation = 0u;
  uint64_t cancel_tag = 0u;
  toad_script_promise_t *promise = NULL;
  toad_value_t handle = net_internal_null_value();
  toad_script_status_t pst;

  if (!ud || !ud->ctx || !env) return net_async_throw(env, "http.fetch: invalid context");
  call_ud = *ud;
  call_ud.env = env;
  ud = &call_ud;

  if (!net_internal_parse_request_options(ud, options, &config))
    return net_async_rejected_promise(env, "http.fetch: invalid HTTP request options");

  if (options && toad_value_is_object_like(options)) {
    if (toad_map_has(options, "method")) {
      toad_value_t mv = toad_map_get(options, "method");
      if (mv.type != TOAD_VAL_STRING || !net_async_parse_method(mv.data.string, &method))
        return net_async_rejected_promise(env, "http.fetch: invalid HTTP method");
    }
    if (!explicit_body && toad_map_has(options, "body")) {
      toad_value_t bv = toad_map_get(options, "body");
      if (bv.type == TOAD_VAL_STRING) {
        body_sv = bv.data.string;
        has_body = 1;
      } else if (bv.type != TOAD_VAL_NULL) {
        return net_async_rejected_promise(env, "http.fetch: body must be a string");
      }
    }
  }
  if (explicit_body) {
    body_sv = *explicit_body;
    has_body = 1;
  }

  url = net_arena_cstr(ud->scratch, url_sv);
  if (!url) return net_async_rejected_promise(env, "http.fetch: URL allocation failed");
  if (!net_internal_http_uri_parse(ud->scratch, url, &uri))
    return net_async_rejected_promise(env, "http.fetch: invalid HTTP URL");
  if (!net_internal_append_authorization(ud, &config))
    return net_async_rejected_promise(env, "http.fetch: invalid HTTP authorization");

  driver = net_async_driver_ensure(ud->ctx);
  if (!driver)
    return net_async_rejected_promise(env, "http.fetch: CHTTP async client initialization failed");

  payload = (net_async_req_payload_t *)calloc(1u, sizeof(*payload));
  if (!payload) return net_async_rejected_promise(env, "http.fetch: out of memory");

  payload->connection_uri = net_async_strdup_buf(uri.connection_uri, strlen(uri.connection_uri));
  payload->authority = net_async_strdup_buf(uri.authority, strlen(uri.authority));
  payload->target = net_async_strdup_buf(uri.target, strlen(uri.target));
  payload->method = method;
  payload->protocol = config.protocol;
  payload->timeout_ms = config.timeout_ms;
  if (!payload->connection_uri || !payload->authority || !payload->target) {
    net_async_req_payload_free(payload);
    return net_async_rejected_promise(env, "http.fetch: out of memory");
  }

  if (config.header_count > 0u) {
    payload->headers = (chttp_header *)calloc(config.header_count, sizeof(*payload->headers));
    payload->header_strings =
        (char **)calloc(config.header_count * 2u, sizeof(*payload->header_strings));
    if (!payload->headers || !payload->header_strings) {
      net_async_req_payload_free(payload);
      return net_async_rejected_promise(env, "http.fetch: out of memory");
    }
    payload->header_count = config.header_count;
    for (size_t i = 0; i < config.header_count; ++i) {
      const char *k = config.headers[i].name ? config.headers[i].name : "";
      const char *v = config.headers[i].value ? config.headers[i].value : "";
      char *kc = net_async_strdup_buf(k, strlen(k));
      char *vc = net_async_strdup_buf(v, strlen(v));
      if (!kc || !vc) {
        free(kc);
        free(vc);
        net_async_req_payload_free(payload);
        return net_async_rejected_promise(env, "http.fetch: out of memory");
      }
      payload->header_strings[i * 2u] = kc;
      payload->header_strings[i * 2u + 1u] = vc;
      payload->headers[i] = (chttp_header){.name = kc, .value = vc};
    }
  }

  if (has_body && body_sv.len > 0u) {
    payload->body = net_async_strdup_buf(body_sv.data, body_sv.len);
    if (!payload->body) {
      net_async_req_payload_free(payload);
      return net_async_rejected_promise(env, "http.fetch: out of memory");
    }
    payload->body_size = body_sv.len;
  }

  /* Reserve one request slot and one command-ring slot atomically. */
  sync_mutex_lock(&driver->lock);
  if (driver->stopping) {
    sync_mutex_unlock(&driver->lock);
    net_async_req_payload_free(payload);
    return net_async_rejected_promise(env, "http.fetch: HTTP driver is shutting down");
  }
  if (driver->cmd_count + driver->cmd_reserved < NET_ASYNC_CMD_CAPACITY) {
    for (size_t i = 0; i < NET_ASYNC_REQUEST_CAPACITY; ++i) {
      if (!driver->slots[i].reserved) {
        driver->slots[i].reserved = 1;
        driver->slots[i].cancel_requested = 0;
        driver->slots[i].generation = net_async_next_gen(driver->slots[i].generation);
        slot_index = (uint32_t)i;
        generation = driver->slots[i].generation;
        driver->cmd_reserved++;
        break;
      }
    }
  }
  sync_mutex_unlock(&driver->lock);

  if (slot_index == UINT32_MAX) {
    net_async_req_payload_free(payload);
    return net_async_rejected_promise(env, "http.fetch: concurrent HTTP request capacity exhausted");
  }

  cancel_tag = ((uint64_t)slot_index << 32) | (uint64_t)generation;
  pst = toad_script_promise_create(env, net_async_on_cancel, driver, cancel_tag, &promise, &handle);
  if (pst != TOAD_SCRIPT_STATUS_OK) {
    sync_mutex_lock(&driver->lock);
    driver->cmd_reserved--;
    driver->slots[slot_index].reserved = 0;
    driver->slots[slot_index].cancel_requested = 0;
    sync_mutex_unlock(&driver->lock);
    net_async_req_payload_free(payload);
    return net_async_throw(
        env, pst == TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED
                 ? "http.fetch: script async task capacity exhausted"
                 : "http.fetch: async event loop is unavailable in this environment");
  }

  payload->promise = promise;
  payload->slot_index = slot_index;
  payload->generation = generation;

  sync_mutex_lock(&driver->lock);
  driver->cmd_reserved--;
  if (driver->stopping) {
    driver->slots[slot_index].reserved = 0;
    driver->slots[slot_index].cancel_requested = 0;
    sync_mutex_unlock(&driver->lock);
    (void)toad_script_promise_reject(promise, "http.fetch: HTTP driver is shutting down");
    net_async_req_payload_free(payload);
    return handle;
  }
  {
    const size_t tail = (driver->cmd_head + driver->cmd_count) & (NET_ASYNC_CMD_CAPACITY - 1u);
    driver->cmd_ring[tail] = payload;
    driver->cmd_count++;
  }
  sync_cond_signal(&driver->cmd_available);
  sync_mutex_unlock(&driver->lock);

  return handle;
}

static toad_value_t fn_http_fetch(size_t argc, toad_value_t *args, toad_env_t *env,
                                  void *user_data) {
  http_ud_t *ud = (http_ud_t *)user_data;
  if (argc == 1u && args[0].type == TOAD_VAL_STRING)
    return net_http_fetch_impl(ud, CHTTP_METHOD_GET, args[0].data.string, NULL, NULL, env);
  if (argc == 2u && args[0].type == TOAD_VAL_STRING && toad_value_is_object_like(&args[1]))
    return net_http_fetch_impl(ud, CHTTP_METHOD_GET, args[0].data.string, NULL, &args[1], env);
  return net_async_rejected_promise(env, "http.fetch: expected (url, options?)");
}

static toad_value_t fn_http_get_async(size_t argc, toad_value_t *args, toad_env_t *env,
                                      void *user_data) {
  http_ud_t *ud = (http_ud_t *)user_data;
  if (argc == 1u && args[0].type == TOAD_VAL_STRING)
    return net_http_fetch_impl(ud, CHTTP_METHOD_GET, args[0].data.string, NULL, NULL, env);
  if (argc == 2u && args[0].type == TOAD_VAL_STRING && toad_value_is_object_like(&args[1]))
    return net_http_fetch_impl(ud, CHTTP_METHOD_GET, args[0].data.string, NULL, &args[1], env);
  return net_async_rejected_promise(env, "http.get_async: expected (url, options?)");
}

static toad_value_t fn_http_post_async(size_t argc, toad_value_t *args, toad_env_t *env,
                                       void *user_data) {
  http_ud_t *ud = (http_ud_t *)user_data;
  if (argc == 2u && args[0].type == TOAD_VAL_STRING && args[1].type == TOAD_VAL_STRING)
    return net_http_fetch_impl(ud, CHTTP_METHOD_POST, args[0].data.string, &args[1].data.string,
                               NULL, env);
  if (argc == 3u && args[0].type == TOAD_VAL_STRING && args[1].type == TOAD_VAL_STRING &&
      toad_value_is_object_like(&args[2]))
    return net_http_fetch_impl(ud, CHTTP_METHOD_POST, args[0].data.string, &args[1].data.string,
                               &args[2], env);
  return net_async_rejected_promise(env, "http.post_async: expected (url, body, options?)");
}

void net_async_register_functions(toad_env_t *env, http_ud_t *ud) {
  toad_env_register_func(env, "http.fetch", fn_http_fetch, ud);
  toad_env_register_func(env, "http.get_async", fn_http_get_async, ud);
  toad_env_register_func(env, "http.post_async", fn_http_post_async, ud);
}
