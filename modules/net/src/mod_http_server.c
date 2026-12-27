/**
 * @file mod_http_server.c
 * @brief Async HTTP/1.1 + HTTP/2 server for Toad: http.serve / http.close.
 *
 * Backed by CHttp::App (`chttp_application`) for bounded, non-blocking I/O,
 * worker isolation, SSE streaming (`chttp_invocation_sse_response`), static
 * file & asset serving (`chttp_invocation_serve_file` / `chttp_assets`), and
 * native CORS (`chttp_server_cors_options`). Bridged onto Toad's single-threaded
 * event loop via `toad_script_dispatcher_*`.
 */
#include "net_internal.h"

#include <chttp_app/app.h>
#include <cmeta/component.h>
#include <cmeta/data_reflect.h>
#include <cmeta/object.h>
#include <core/tstr.h>
#include <json_parser.h>
#include <threads/threads.h>
#include <toad/module.h>
#include <toad/script.h>

#include <errno.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  NET_SRV_MAX_SERVERS = 16,
  NET_SRV_MAX_ROUTES = 64,
  NET_SRV_MAX_WS_ROUTES = 16,
  NET_SRV_MAX_WS_PEERS = 64,
  NET_SRV_DEFAULT_WORKERS = 8,
  NET_SRV_MAX_WORKERS = 32,
  NET_SRV_WORKER_CAPACITY = 64,
  NET_SRV_MAX_RESP_HEADERS = 32,
  NET_SRV_MAX_CORS_ORIGINS = 32,
  NET_SRV_MAX_SSE_BATCH = 1024,
  NET_SRV_SSE_SCRATCH_BYTES = 16384,
  NET_SRV_SSE_CHUNK_BYTES = 4096,
  NET_SRV_MAX_JSON_DEPTH = 32,
  NET_SRV_MAX_JSON_BYTES = 2 * 1024 * 1024,
  NET_SRV_CLOSE_TIMEOUT_MS = 5000,
  NET_SRV_WAIT_SLICE_NS = 50000000ULL /* 50ms */
};

/* ============================================================================
 * Reflected Bean metadata for chttp_application
 * ============================================================================ */

typedef struct {
  int unused;
} net_http_srv_bean_t;

cmeta_reflect_data(net_http_srv_bean_t, "toad.net.HttpServer",
                   cmeta_field(int, unused));

cmeta_component_empty(net_http_srv_component);

/* ============================================================================
 * Server, SSE, File, Assets, CORS & Request data structures
 * ============================================================================ */

typedef struct {
  char *name;
  char *value;
} net_srv_kv_t;

typedef struct {
  chttp_method method;
  char *pattern;
  uint32_t handler_id;
} net_srv_route_t;

typedef struct {
  char *pattern;
  char *subprotocol;
  uint32_t on_open_id;
  int has_on_open;
  uint32_t on_message_id;
  uint32_t on_close_id;
  int has_on_close;
} net_srv_ws_route_t;

typedef struct net_srv_ws_peer_s {
  atomic_uint refs;
  uint32_t id;
  struct net_http_server_s *srv;
  const net_srv_ws_route_t *route;
  chttp_server_websocket_session session;
  char *path;
  char *query;
  net_srv_kv_t *headers;
  size_t header_count;
  net_srv_kv_t *params;
  size_t param_count;
  int close_notified;
  int active;
} net_srv_ws_peer_t;

typedef struct {
  atomic_uint refs;
  struct net_http_server_s *srv;
  net_srv_ws_peer_t *peer;
  int kind; /* 0 = open, 1 = message, 2 = close */
  int is_binary;
  char *data;
  size_t data_len;
  uint16_t close_code;
  int done;
} net_srv_ws_dispatch_t;

typedef struct {
  char *event;
  size_t event_len;
  char *data;
  size_t data_len;
  char *id;
  size_t id_len;
  uint64_t retry_ms;
  bool has_event;
  bool has_data;
  bool has_id;
  bool has_retry;
} net_srv_sse_item_t;

typedef struct net_http_server_s {
  uint32_t id;
  net_http_srv_bean_t bean;
  salts_configurator_provider_binding provider;
  salts_configurator_deployment deployment;
  chttp_action actions[NET_SRV_MAX_ROUTES];
  chttp_websocket_endpoint ws_endpoints[NET_SRV_MAX_WS_ROUTES];
  chttp_controller controller;
  chttp_application app;

  /* Optional static asset mount storage (kept immutable for server lifetime). */
  int has_assets;
  chttp_web_asset_mount asset_mount;
  chttp_assets assets;
  char *asset_prefix;
  char *asset_root;
  char *asset_cache_control;
  char *asset_immutable_cache_control;
  char *asset_spa_prefix;
  char *asset_spa_fallback;

  /* Optional CORS storage (kept immutable for server lifetime). */
  int has_cors;
  chttp_server_cors_options cors;
  char **cors_origins;
  size_t cors_origin_count;
  char *cors_methods;
  char *cors_allowed_headers;
  char *cors_exposed_headers;

  char *host;
  uint16_t port;

  net_srv_route_t routes[NET_SRV_MAX_ROUTES];
  size_t route_count;

  net_srv_ws_route_t ws_routes[NET_SRV_MAX_WS_ROUTES];
  size_t ws_route_count;
  net_srv_ws_peer_t *ws_peers[NET_SRV_MAX_WS_PEERS];
  uint32_t next_ws_peer_id;

  toad_script_dispatcher_t *dispatcher;

  sync_mutex_t lock;
  sync_cond_t req_cv;
  int closing;
  int stopped;
} net_http_server_t;

struct net_http_server_registry_s {
  net_http_server_t *servers[NET_SRV_MAX_SERVERS];
  uint32_t next_id;
};

typedef enum {
  NET_SRV_RESP_BUFFERED = 0,
  NET_SRV_RESP_FILE = 1,
  NET_SRV_RESP_SSE_ARRAY = 2,
  NET_SRV_RESP_SSE_PRODUCER = 3
} net_srv_resp_kind_t;

typedef struct net_srv_pending_req_s {
  atomic_uint refs;
  net_http_server_t *srv;

  /* Request snapshot (copied on CHttp worker before posting to Toad loop). */
  const char *method_str;
  char *path;
  char *target;
  char *query;
  char http_version[16];
  net_srv_kv_t *headers;
  size_t header_count;
  net_srv_kv_t *params;
  size_t param_count;
  char *body;
  size_t body_size;
  int is_json;

  /* Response snapshot (populated on Toad event loop before signalling worker). */
  int completed;
  net_srv_resp_kind_t resp_kind;
  unsigned int status_code;
  char *resp_content_type;
  net_srv_kv_t *resp_headers;
  size_t resp_header_count;
  char *resp_body;
  size_t resp_body_size;

  /* File response fields (when resp_kind == NET_SRV_RESP_FILE). */
  char *resp_file_path;
  char *resp_file_etag;

  /* SSE fields (when resp_kind == NET_SRV_RESP_SSE_ARRAY / PRODUCER). */
  net_srv_sse_item_t *sse_items;
  size_t sse_item_count;
  uint32_t sse_producer_id;
  int sse_has_producer;
} net_srv_pending_req_t;

/* Refcounted one-shot pull exchange for live async/sync SSE producer functions. */
typedef struct {
  atomic_uint refs;
  net_http_server_t *srv;
  int done;
  int eof;
  int failed;
  net_srv_sse_item_t item;
} net_srv_sse_pull_t;

/* Heap-owned SSE source state retained across CHttp's response source lifecycle. */
typedef struct {
  chttp_web_sse_stream stream;
  char scratch[NET_SRV_SSE_SCRATCH_BYTES];
  net_http_server_t *srv;
  int is_producer;
  /* Array mode */
  net_srv_sse_item_t *items;
  size_t item_count;
  size_t cursor;
  /* Live producer mode */
  uint32_t producer_handler_id;
  int has_producer;
  net_srv_sse_item_t current_item;
} net_srv_sse_state_t;

/* ============================================================================
 * Small string / value / JSON helpers
 * ============================================================================ */

static char *srv_strdup_buf(const char *src, size_t len) {
  char *dst = (char *)malloc(len + 1u);
  if (!dst) return NULL;
  if (len != 0u && src) memcpy(dst, src, len);
  dst[len] = '\0';
  return dst;
}

static char *srv_strdup_lower(const char *src, size_t len) {
  char *dst = (char *)malloc(len + 1u);
  if (!dst) return NULL;
  for (size_t i = 0; i < len; ++i) {
    unsigned char c = (unsigned char)src[i];
    dst[i] = (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : (char)c;
  }
  dst[len] = '\0';
  return dst;
}

static void srv_sse_item_clear(net_srv_sse_item_t *item) {
  if (!item) return;
  free(item->event);
  free(item->data);
  free(item->id);
  memset(item, 0, sizeof(*item));
}

static void srv_sse_items_free(net_srv_sse_item_t *items, size_t count) {
  if (!items) return;
  for (size_t i = 0; i < count; ++i) srv_sse_item_clear(&items[i]);
  free(items);
}

static const char *srv_method_name(chttp_method method) {
  switch (method) {
    case CHTTP_METHOD_GET: return "GET";
    case CHTTP_METHOD_HEAD: return "HEAD";
    case CHTTP_METHOD_POST: return "POST";
    case CHTTP_METHOD_PUT: return "PUT";
    case CHTTP_METHOD_DELETE: return "DELETE";
    case CHTTP_METHOD_OPTIONS: return "OPTIONS";
    case CHTTP_METHOD_PATCH: return "PATCH";
    default: return "UNKNOWN";
  }
}

static int srv_parse_method(vstr sv, chttp_method *out) {
  if (!sv.data || sv.len == 0u || !out) return 0;
  if (sv.len == 3u && tstr_ncasecmp(sv.data, "GET", 3u) == 0) {
    *out = CHTTP_METHOD_GET;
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
  if (sv.len == 4u && tstr_ncasecmp(sv.data, "HEAD", 4u) == 0) {
    *out = CHTTP_METHOD_HEAD;
    return 1;
  }
  if (sv.len == 7u && tstr_ncasecmp(sv.data, "OPTIONS", 7u) == 0) {
    *out = CHTTP_METHOD_OPTIONS;
    return 1;
  }
  return 0;
}

static int srv_value_to_int64(const toad_value_t *v, int64_t *out) {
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

static toad_value_t srv_throw(toad_env_t *env, const char *msg) {
  if (env) {
    toad_value_t err = net_internal_make_string_value(env, msg, strlen(msg));
    toad_value_destroy(&env->error_value);
    env->error_value = err;
    env->flow = toad_FLOW_THROW;
    snprintf(env->error_msg, sizeof(env->error_msg), "%s", msg);
  }
  return net_internal_null_value();
}

/* ============================================================================
 * Bounded JSON serializer (Toad value -> RFC 8259 UTF-8 JSON bytes)
 * ============================================================================ */

typedef struct {
  char *data;
  size_t len;
  size_t cap;
} srv_strbuf_t;

static int sb_reserve(srv_strbuf_t *sb, size_t extra) {
  if (extra > NET_SRV_MAX_JSON_BYTES || sb->len > NET_SRV_MAX_JSON_BYTES - extra) return 0;
  size_t needed = sb->len + extra + 1u;
  if (needed <= sb->cap) return 1;
  size_t next_cap = sb->cap ? sb->cap * 2u : 256u;
  while (next_cap < needed) {
    if (next_cap > NET_SRV_MAX_JSON_BYTES / 2u) {
      next_cap = NET_SRV_MAX_JSON_BYTES + 1u;
      break;
    }
    next_cap *= 2u;
  }
  char *grown = (char *)realloc(sb->data, next_cap);
  if (!grown) return 0;
  sb->data = grown;
  sb->cap = next_cap;
  return 1;
}

static int sb_append_bytes(srv_strbuf_t *sb, const char *src, size_t len) {
  if (!sb_reserve(sb, len)) return 0;
  if (len != 0u) memcpy(sb->data + sb->len, src, len);
  sb->len += len;
  sb->data[sb->len] = '\0';
  return 1;
}

static int sb_append_cstr(srv_strbuf_t *sb, const char *s) {
  return sb_append_bytes(sb, s, strlen(s));
}

static int sb_append_json_string(srv_strbuf_t *sb, const char *s, size_t len) {
  if (!sb_append_bytes(sb, "\"", 1u)) return 0;
  for (size_t i = 0; i < len; ++i) {
    unsigned char c = (unsigned char)s[i];
    switch (c) {
      case '"':  if (!sb_append_bytes(sb, "\\\"", 2u)) return 0; break;
      case '\\': if (!sb_append_bytes(sb, "\\\\", 2u)) return 0; break;
      case '\b': if (!sb_append_bytes(sb, "\\b", 2u)) return 0; break;
      case '\f': if (!sb_append_bytes(sb, "\\f", 2u)) return 0; break;
      case '\n': if (!sb_append_bytes(sb, "\\n", 2u)) return 0; break;
      case '\r': if (!sb_append_bytes(sb, "\\r", 2u)) return 0; break;
      case '\t': if (!sb_append_bytes(sb, "\\t", 2u)) return 0; break;
      default:
        if (c < 0x20u) {
          char esc[8];
          snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
          if (!sb_append_bytes(sb, esc, 6u)) return 0;
        } else {
          if (!sb_append_bytes(sb, (const char *)&c, 1u)) return 0;
        }
        break;
    }
  }
  return sb_append_bytes(sb, "\"", 1u);
}

static int sb_append_toad_json(srv_strbuf_t *sb, const toad_value_t *v, unsigned depth) {
  if (!v || depth > NET_SRV_MAX_JSON_DEPTH) return 0;
  switch (v->type) {
    case TOAD_VAL_NULL:
      return sb_append_cstr(sb, "null");
    case TOAD_VAL_BOOL:
      return sb_append_cstr(sb, v->data.boolean ? "true" : "false");
    case TOAD_VAL_INTEGER: {
      char buf[32];
      int n = snprintf(buf, sizeof(buf), "%lld", (long long)v->data.integer);
      return n > 0 && sb_append_bytes(sb, buf, (size_t)n);
    }
    case TOAD_VAL_NUMBER: {
      if (!isfinite(v->data.number)) return sb_append_cstr(sb, "null");
      char buf[64];
      int n = snprintf(buf, sizeof(buf), "%.17g", v->data.number);
      return n > 0 && sb_append_bytes(sb, buf, (size_t)n);
    }
    case TOAD_VAL_STRING:
      return sb_append_json_string(sb, v->data.string.data ? v->data.string.data : "",
                                   v->data.string.len);
    case TOAD_VAL_LIST: {
      if (!sb_append_bytes(sb, "[", 1u)) return 0;
      for (size_t i = 0; i < v->data.list.count; ++i) {
        if (i > 0u && !sb_append_bytes(sb, ",", 1u)) return 0;
        if (!sb_append_toad_json(sb, &v->data.list.items[i], depth + 1u)) return 0;
      }
      return sb_append_bytes(sb, "]", 1u);
    }
    case TOAD_VAL_MAP:
    case TOAD_VAL_OBJECT: {
      toad_map_iter_t it = toad_map_iter_begin(v);
      const char *key = NULL;
      toad_value_t entry;
      size_t count = 0u;
      if (!sb_append_bytes(sb, "{", 1u)) return 0;
      while (toad_map_iter_next(&it, &key, &entry)) {
        if (count++ > 0u && !sb_append_bytes(sb, ",", 1u)) return 0;
        if (!sb_append_json_string(sb, key ? key : "", key ? strlen(key) : 0u)) return 0;
        if (!sb_append_bytes(sb, ":", 1u)) return 0;
        if (!sb_append_toad_json(sb, &entry, depth + 1u)) return 0;
      }
      return sb_append_bytes(sb, "}", 1u);
    }
    default:
      return sb_append_cstr(sb, "null");
  }
}

/* Converts one Toad value (string or { event?, id?, data?, json?, retry? }) into an SSE item. */
static int srv_parse_sse_item(const toad_value_t *v, net_srv_sse_item_t *out) {
  memset(out, 0, sizeof(*out));
  if (!v) return 0;
  if (v->type == TOAD_VAL_STRING) {
    out->data = srv_strdup_buf(v->data.string.data ? v->data.string.data : "", v->data.string.len);
    if (!out->data) return 0;
    out->data_len = v->data.string.len;
    out->has_data = true;
    return 1;
  }
  if (!toad_value_is_object_like(v)) return 0;

  if (toad_map_has(v, "event")) {
    toad_value_t ev = toad_map_get(v, "event");
    if (ev.type == TOAD_VAL_STRING) {
      out->event = srv_strdup_buf(ev.data.string.data ? ev.data.string.data : "",
                                  ev.data.string.len);
      if (!out->event) goto fail;
      out->event_len = ev.data.string.len;
      out->has_event = true;
    }
  }
  if (toad_map_has(v, "id")) {
    toad_value_t iv = toad_map_get(v, "id");
    if (iv.type == TOAD_VAL_STRING) {
      out->id = srv_strdup_buf(iv.data.string.data ? iv.data.string.data : "",
                               iv.data.string.len);
      if (!out->id) goto fail;
      out->id_len = iv.data.string.len;
      out->has_id = true;
    }
  }
  if (toad_map_has(v, "retry")) {
    toad_value_t rv = toad_map_get(v, "retry");
    int64_t ms = -1;
    if (srv_value_to_int64(&rv, &ms) && ms >= 0) {
      out->retry_ms = (uint64_t)ms;
      out->has_retry = true;
    }
  }
  if (toad_map_has(v, "json")) {
    toad_value_t jv = toad_map_get(v, "json");
    srv_strbuf_t sb = {0};
    if (!sb_append_toad_json(&sb, &jv, 0u)) {
      free(sb.data);
      goto fail;
    }
    out->data = sb.data;
    out->data_len = sb.len;
    out->has_data = true;
  } else if (toad_map_has(v, "data")) {
    toad_value_t dv = toad_map_get(v, "data");
    if (dv.type == TOAD_VAL_STRING) {
      out->data = srv_strdup_buf(dv.data.string.data ? dv.data.string.data : "",
                                 dv.data.string.len);
      if (!out->data) goto fail;
      out->data_len = dv.data.string.len;
      out->has_data = true;
    }
  }
  return out->has_event || out->has_data || out->has_id || out->has_retry;
fail:
  srv_sse_item_clear(out);
  return 0;
}

static void srv_sse_item_to_event(const net_srv_sse_item_t *src, chttp_web_sse_event *dst) {
  *dst = (chttp_web_sse_event)CHTTP_WEB_SSE_EVENT_INIT;
  dst->has_event = src->has_event;
  if (src->has_event) dst->event = (chttp_web_string_view){src->event, src->event_len};
  dst->has_data = src->has_data;
  if (src->has_data) dst->data = (chttp_web_string_view){src->data, src->data_len};
  dst->has_id = src->has_id;
  if (src->has_id) dst->id = (chttp_web_string_view){src->id, src->id_len};
  dst->has_retry = src->has_retry;
  if (src->has_retry) dst->retry_ms = src->retry_ms;
}

/* ============================================================================
 * Pending request & SSE source lifecycle
 * ============================================================================ */

static void srv_kv_array_free(net_srv_kv_t *items, size_t count) {
  if (!items) return;
  for (size_t i = 0; i < count; ++i) {
    free(items[i].name);
    free(items[i].value);
  }
  free(items);
}

static void srv_pending_req_release(net_srv_pending_req_t *req) {
  if (!req) return;
  if (atomic_fetch_sub_explicit(&req->refs, 1u, memory_order_acq_rel) == 1u) {
    if (req->sse_has_producer && req->srv && req->srv->dispatcher) {
      toad_script_dispatcher_unregister_handler(req->srv->dispatcher, req->sse_producer_id);
      req->sse_has_producer = 0;
    }
    free(req->path);
    free(req->target);
    free(req->query);
    srv_kv_array_free(req->headers, req->header_count);
    srv_kv_array_free(req->params, req->param_count);
    free(req->body);
    free(req->resp_content_type);
    srv_kv_array_free(req->resp_headers, req->resp_header_count);
    free(req->resp_body);
    free(req->resp_file_path);
    free(req->resp_file_etag);
    srv_sse_items_free(req->sse_items, req->sse_item_count);
    free(req);
  }
}

static void srv_sse_pull_release(net_srv_sse_pull_t *pull) {
  if (!pull) return;
  if (atomic_fetch_sub_explicit(&pull->refs, 1u, memory_order_acq_rel) == 1u) {
    srv_sse_item_clear(&pull->item);
    free(pull);
  }
}

static void srv_sse_on_pull_done(toad_env_t *env, toad_script_status_t status,
                                 const toad_value_t *result_or_error,
                                 const char *error_message, void *user_data) {
  net_srv_sse_pull_t *pull = (net_srv_sse_pull_t *)user_data;
  (void)env;
  (void)error_message;
  if (!pull) return;

  if (status != TOAD_SCRIPT_STATUS_OK) {
    pull->failed = 1;
  } else if (!result_or_error || result_or_error->type == TOAD_VAL_NULL) {
    pull->eof = 1;
  } else if (!srv_parse_sse_item(result_or_error, &pull->item)) {
    pull->failed = 1;
  }

  sync_mutex_lock(&pull->srv->lock);
  pull->done = 1;
  sync_cond_broadcast(&pull->srv->req_cv);
  sync_mutex_unlock(&pull->srv->lock);

  srv_sse_pull_release(pull);
}

static int srv_sse_next(void *user, chttp_web_sse_event *out_event) {
  net_srv_sse_state_t *st = (net_srv_sse_state_t *)user;
  if (!st || !out_event) return SALTS_EINVAL;

  if (!st->is_producer) {
    if (st->cursor >= st->item_count) return SALTS_ENOENT;
    srv_sse_item_to_event(&st->items[st->cursor++], out_event);
    return SALTS_OK;
  }

  srv_sse_item_clear(&st->current_item);
  if (!st->has_producer || !st->srv || !st->srv->dispatcher) return SALTS_ECANCELED;

  sync_mutex_lock(&st->srv->lock);
  int closing = st->srv->closing;
  sync_mutex_unlock(&st->srv->lock);
  if (closing) return SALTS_ECANCELED;

  net_srv_sse_pull_t *pull = (net_srv_sse_pull_t *)calloc(1u, sizeof(*pull));
  if (!pull) return SALTS_ENOMEM;
  atomic_init(&pull->refs, 2u);
  pull->srv = st->srv;

  if (toad_script_dispatcher_call(st->srv->dispatcher, st->producer_handler_id, NULL, 0u,
                                  srv_sse_on_pull_done, pull) != TOAD_SCRIPT_STATUS_OK) {
    atomic_store_explicit(&pull->refs, 1u, memory_order_relaxed);
    srv_sse_pull_release(pull);
    return SALTS_ECANCELED;
  }

  int aborted = 0;
  sync_mutex_lock(&st->srv->lock);
  while (!pull->done) {
    if (st->srv->closing) {
      aborted = 1;
      break;
    }
    (void)sync_cond_timedwait(&st->srv->req_cv, &st->srv->lock, NET_SRV_WAIT_SLICE_NS);
  }
  sync_mutex_unlock(&st->srv->lock);

  int rc = SALTS_OK;
  if (aborted) {
    rc = SALTS_ECANCELED;
  } else if (pull->eof) {
    rc = SALTS_ENOENT;
  } else if (pull->failed) {
    rc = SALTS_EIO;
  } else {
    /* Transfer owned item strings from pull into st->current_item so views stay
     * valid until the next srv_sse_next call or srv_sse_close. */
    st->current_item = pull->item;
    memset(&pull->item, 0, sizeof(pull->item));
    srv_sse_item_to_event(&st->current_item, out_event);
  }

  srv_sse_pull_release(pull);
  return rc;
}

static void srv_sse_close(void *user, int status) {
  net_srv_sse_state_t *st = (net_srv_sse_state_t *)user;
  (void)status;
  if (!st) return;
  if (st->has_producer && st->srv && st->srv->dispatcher) {
    toad_script_dispatcher_unregister_handler(st->srv->dispatcher, st->producer_handler_id);
    st->has_producer = 0;
  }
  srv_sse_item_clear(&st->current_item);
  srv_sse_items_free(st->items, st->item_count);
  free(st);
}

/* ============================================================================
 * Route pattern matching (mirrors CHttp origin-form :param routing)
 * ============================================================================ */

static int srv_match_pattern(const char *pattern, const char *path, int *exact_segments_out) {
  const char *p = pattern;
  const char *s = path;
  int exact = 0;

  if (!p || !s) return 0;
  if (*p == '/') ++p;
  if (*s == '/') ++s;

  while (*p || *s) {
    const char *p_end = strchr(p, '/');
    const char *s_end = strchr(s, '/');
    size_t p_len = p_end ? (size_t)(p_end - p) : strlen(p);
    size_t s_len = s_end ? (size_t)(s_end - s) : strlen(s);

    if (p_len == 0u && s_len == 0u) {
      if (!p_end && !s_end) break;
      if (!p_end || !s_end) return 0;
      p = p_end + 1;
      s = s_end + 1;
      continue;
    }
    if (p_len == 0u || s_len == 0u) return 0;

    if (p[0] == ':' && p_len > 1u) {
      /* Named parameter segment matches any non-empty segment. */
    } else if (p_len == s_len && memcmp(p, s, p_len) == 0) {
      exact++;
    } else {
      return 0;
    }

    if (p_end && s_end) {
      p = p_end + 1;
      s = s_end + 1;
    } else if (!p_end && !s_end) {
      break;
    } else {
      return 0;
    }
  }

  *exact_segments_out = exact;
  return 1;
}

static const net_srv_route_t *srv_find_route(const net_http_server_t *srv,
                                             chttp_method method,
                                             const char *path) {
  const net_srv_route_t *best = NULL;
  int best_exact = -1;

  for (size_t i = 0; i < srv->route_count; ++i) {
    int exact = 0;
    if (srv->routes[i].method != method) continue;
    if (srv_match_pattern(srv->routes[i].pattern, path, &exact)) {
      if (exact > best_exact) {
        best = &srv->routes[i];
        best_exact = exact;
      }
    }
  }
  return best;
}

/* ============================================================================
 * Event-loop callbacks (build Toad `req`, extract Toad response)
 * ============================================================================ */

static int srv_build_req_args(toad_env_t *env, void *user_data,
                              toad_value_t *out_args, size_t *out_arg_count) {
  net_srv_pending_req_t *req = (net_srv_pending_req_t *)user_data;
  if (!req || !req->srv || !env || !out_args || !out_arg_count) return -1;

  sync_mutex_lock(&req->srv->lock);
  int closing = req->srv->closing;
  sync_mutex_unlock(&req->srv->lock);
  if (closing) return -1;

  toad_value_t obj = toad_val_object();
  toad_value_t method_v = net_internal_make_string_value(env, req->method_str,
                                                         strlen(req->method_str));
  toad_value_t path_v = net_internal_make_string_value(env, req->path ? req->path : "/",
                                                       req->path ? strlen(req->path) : 1u);
  toad_value_t target_v = net_internal_make_string_value(env, req->target ? req->target : "/",
                                                         req->target ? strlen(req->target) : 1u);
  toad_value_t query_v = net_internal_make_string_value(env, req->query ? req->query : "",
                                                        req->query ? strlen(req->query) : 0u);
  toad_value_t ver_v = net_internal_make_string_value(env, req->http_version,
                                                      strlen(req->http_version));
  toad_value_t body_v = net_internal_make_string_value(env, req->body ? req->body : "",
                                                       req->body_size);

  toad_map_set(&obj, "method", method_v);
  toad_map_set(&obj, "path", path_v);
  toad_map_set(&obj, "target", target_v);
  toad_map_set(&obj, "query", query_v);
  toad_map_set(&obj, "http_version", ver_v);
  toad_map_set(&obj, "body", body_v);
  toad_value_destroy(&method_v);
  toad_value_destroy(&path_v);
  toad_value_destroy(&target_v);
  toad_value_destroy(&query_v);
  toad_value_destroy(&ver_v);
  toad_value_destroy(&body_v);

  toad_value_t headers_v = toad_val_map();
  for (size_t i = 0; i < req->header_count; ++i) {
    const char *k = req->headers[i].name ? req->headers[i].name : "";
    const char *v = req->headers[i].value ? req->headers[i].value : "";
    toad_value_t hv = net_internal_make_string_value(env, v, strlen(v));
    toad_map_set(&headers_v, k, hv);
    toad_value_destroy(&hv);
  }
  toad_map_set(&obj, "headers", headers_v);
  toad_value_destroy(&headers_v);

  toad_value_t params_v = toad_val_map();
  for (size_t i = 0; i < req->param_count; ++i) {
    const char *k = req->params[i].name ? req->params[i].name : "";
    const char *v = req->params[i].value ? req->params[i].value : "";
    toad_value_t pv = net_internal_make_string_value(env, v, strlen(v));
    toad_map_set(&params_v, k, pv);
    toad_value_destroy(&pv);
  }
  toad_map_set(&obj, "params", params_v);
  toad_value_destroy(&params_v);

  toad_value_t data_v = net_internal_null_value();
  if (req->is_json && req->body && req->body_size > 0u) {
    json_value_t *parsed = json_parse(req->body, req->body_size);
    if (parsed) {
      data_v = net_internal_json_to_toad_value(env, parsed);
      json_free(parsed);
    }
  }
  toad_map_set(&obj, "data", data_v);
  toad_value_destroy(&data_v);

  out_args[0] = obj;
  *out_arg_count = 1u;
  return 0;
}

static void srv_set_plain_response(net_srv_pending_req_t *req, unsigned int status,
                                   const char *ct, const char *body, size_t body_len) {
  req->resp_kind = NET_SRV_RESP_BUFFERED;
  req->status_code = status;
  free(req->resp_content_type);
  req->resp_content_type = ct ? srv_strdup_buf(ct, strlen(ct)) : NULL;
  free(req->resp_body);
  req->resp_body = NULL;
  req->resp_body_size = 0u;
  if (body && body_len > 0u) {
    req->resp_body = srv_strdup_buf(body, body_len);
    req->resp_body_size = req->resp_body ? body_len : 0u;
  }
}

static void srv_extract_response_from_value(net_srv_pending_req_t *req,
                                            const toad_value_t *val) {
  if (!val || val->type == TOAD_VAL_NULL) {
    req->status_code = 204u;
    return;
  }
  if (val->type == TOAD_VAL_STRING) {
    srv_set_plain_response(req, 200u, "text/plain; charset=utf-8",
                           val->data.string.data ? val->data.string.data : "",
                           val->data.string.len);
    return;
  }
  if (!toad_value_is_object_like(val)) {
    srv_strbuf_t sb = {0};
    if (sb_append_toad_json(&sb, val, 0u)) {
      req->status_code = 200u;
      req->resp_content_type = srv_strdup_buf("application/json", 16u);
      req->resp_body = sb.data;
      req->resp_body_size = sb.len;
    } else {
      free(sb.data);
      srv_set_plain_response(req, 500u, "text/plain; charset=utf-8",
                             "Failed to serialize response", 28u);
    }
    return;
  }

  unsigned int status = 200u;
  if (toad_map_has(val, "status")) {
    toad_value_t sv = toad_map_get(val, "status");
    int64_t code = 0;
    if (srv_value_to_int64(&sv, &code) && code >= 100 && code <= 599) {
      status = (unsigned int)code;
    }
  }
  req->status_code = status;

  if (toad_map_has(val, "content_type")) {
    toad_value_t ctv = toad_map_get(val, "content_type");
    if (ctv.type == TOAD_VAL_STRING && ctv.data.string.len > 0u) {
      req->resp_content_type = srv_strdup_buf(ctv.data.string.data, ctv.data.string.len);
    }
  }

  if (toad_map_has(val, "headers")) {
    toad_value_t hv = toad_map_get(val, "headers");
    if (toad_value_is_object_like(&hv)) {
      toad_map_iter_t it = toad_map_iter_begin(&hv);
      const char *k = NULL;
      toad_value_t ev;
      size_t count = 0u;
      while (toad_map_iter_next(&it, &k, &ev)) {
        if (k && k[0] != '\0' && ev.type == TOAD_VAL_STRING &&
            count < NET_SRV_MAX_RESP_HEADERS) {
          count++;
        }
      }
      if (count > 0u) {
        req->resp_headers = (net_srv_kv_t *)calloc(count, sizeof(*req->resp_headers));
        if (req->resp_headers) {
          it = toad_map_iter_begin(&hv);
          size_t idx = 0u;
          while (toad_map_iter_next(&it, &k, &ev) && idx < count) {
            if (!k || k[0] == '\0' || ev.type != TOAD_VAL_STRING) continue;
            if (strlen(k) == 12u && tstr_ncasecmp(k, "content-type", 12u) == 0) {
              if (!req->resp_content_type && ev.data.string.len > 0u) {
                req->resp_content_type =
                    srv_strdup_buf(ev.data.string.data, ev.data.string.len);
              }
              continue;
            }
            req->resp_headers[idx].name = srv_strdup_buf(k, strlen(k));
            req->resp_headers[idx].value =
                srv_strdup_buf(ev.data.string.data ? ev.data.string.data : "",
                               ev.data.string.len);
            if (req->resp_headers[idx].name && req->resp_headers[idx].value) {
              idx++;
            } else {
              free(req->resp_headers[idx].name);
              free(req->resp_headers[idx].value);
              req->resp_headers[idx].name = NULL;
              req->resp_headers[idx].value = NULL;
            }
          }
          req->resp_header_count = idx;
        }
      }
    }
  }

  /* 1. SSE streaming response: { sse: [...] | () => event | async () => event } */
  if (toad_map_has(val, "sse")) {
    toad_value_t ssev = toad_map_get(val, "sse");
    if (ssev.type == TOAD_VAL_LIST) {
      size_t n = ssev.data.list.count;
      if (n > NET_SRV_MAX_SSE_BATCH) {
        srv_set_plain_response(req, 500u, "text/plain; charset=utf-8",
                               "SSE batch exceeds maximum event count", 37u);
        return;
      }
      if (n > 0u) {
        req->sse_items = (net_srv_sse_item_t *)calloc(n, sizeof(*req->sse_items));
        if (!req->sse_items) {
          srv_set_plain_response(req, 500u, "text/plain; charset=utf-8",
                                 "SSE out of memory", 17u);
          return;
        }
        for (size_t i = 0; i < n; ++i) {
          if (!srv_parse_sse_item(&ssev.data.list.items[i], &req->sse_items[i])) {
            srv_sse_items_free(req->sse_items, i);
            req->sse_items = NULL;
            srv_set_plain_response(req, 500u, "text/plain; charset=utf-8",
                                   "Invalid SSE event in response array", 35u);
            return;
          }
        }
        req->sse_item_count = n;
      }
      req->resp_kind = NET_SRV_RESP_SSE_ARRAY;
      return;
    }
    if (ssev.type == TOAD_VAL_FUNCTION ||
        (ssev.type == TOAD_VAL_BOUND_METHOD && ssev.data.bound_method_val.method)) {
      uint32_t pid = 0u;
      if (req->srv && req->srv->dispatcher &&
          toad_script_dispatcher_register_handler(req->srv->dispatcher, &ssev, &pid) ==
              TOAD_SCRIPT_STATUS_OK) {
        req->resp_kind = NET_SRV_RESP_SSE_PRODUCER;
        req->sse_producer_id = pid;
        req->sse_has_producer = 1;
        return;
      }
      srv_set_plain_response(req, 500u, "text/plain; charset=utf-8",
                             "Failed to register SSE stream producer", 38u);
      return;
    }
    srv_set_plain_response(req, 500u, "text/plain; charset=utf-8",
                           "Invalid sse field: expected array or producer function", 54u);
    return;
  }

  /* 2. Static file response: { file: "/path" | { path, content_type?, etag? }, etag? } */
  if (toad_map_has(val, "file")) {
    toad_value_t fv = toad_map_get(val, "file");
    if (fv.type == TOAD_VAL_STRING && fv.data.string.len > 0u) {
      req->resp_file_path = srv_strdup_buf(fv.data.string.data, fv.data.string.len);
    } else if (toad_value_is_object_like(&fv) && toad_map_has(&fv, "path")) {
      toad_value_t pv = toad_map_get(&fv, "path");
      if (pv.type == TOAD_VAL_STRING && pv.data.string.len > 0u) {
        req->resp_file_path = srv_strdup_buf(pv.data.string.data, pv.data.string.len);
      }
      if (!req->resp_content_type && toad_map_has(&fv, "content_type")) {
        toad_value_t ctv = toad_map_get(&fv, "content_type");
        if (ctv.type == TOAD_VAL_STRING && ctv.data.string.len > 0u) {
          req->resp_content_type = srv_strdup_buf(ctv.data.string.data, ctv.data.string.len);
        }
      }
      if (toad_map_has(&fv, "etag")) {
        toad_value_t ev = toad_map_get(&fv, "etag");
        if (ev.type == TOAD_VAL_STRING && ev.data.string.len > 0u) {
          req->resp_file_etag = srv_strdup_buf(ev.data.string.data, ev.data.string.len);
        }
      }
    }
    if (!req->resp_file_etag && toad_map_has(val, "etag")) {
      toad_value_t ev = toad_map_get(val, "etag");
      if (ev.type == TOAD_VAL_STRING && ev.data.string.len > 0u) {
        req->resp_file_etag = srv_strdup_buf(ev.data.string.data, ev.data.string.len);
      }
    }
    if (!req->resp_file_path) {
      srv_set_plain_response(req, 500u, "text/plain; charset=utf-8",
                             "Invalid file response: non-empty path required", 46u);
      return;
    }
    req->resp_kind = NET_SRV_RESP_FILE;
    return;
  }

  /* 3. JSON / buffered text response */
  if (toad_map_has(val, "json")) {
    toad_value_t jv = toad_map_get(val, "json");
    srv_strbuf_t sb = {0};
    if (sb_append_toad_json(&sb, &jv, 0u)) {
      if (!req->resp_content_type) {
        req->resp_content_type = srv_strdup_buf("application/json", 16u);
      }
      req->resp_body = sb.data;
      req->resp_body_size = sb.len;
    } else {
      free(sb.data);
      srv_set_plain_response(req, 500u, "text/plain; charset=utf-8",
                             "Failed to serialize JSON response", 33u);
    }
  } else if (toad_map_has(val, "body")) {
    toad_value_t bv = toad_map_get(val, "body");
    if (bv.type == TOAD_VAL_STRING) {
      if (!req->resp_content_type) {
        req->resp_content_type = srv_strdup_buf("text/plain; charset=utf-8", 25u);
      }
      if (bv.data.string.len > 0u) {
        req->resp_body = srv_strdup_buf(bv.data.string.data, bv.data.string.len);
        req->resp_body_size = req->resp_body ? bv.data.string.len : 0u;
      }
    }
  }
}

static void srv_on_dispatch_done(toad_env_t *env, toad_script_status_t status,
                                 const toad_value_t *result_or_error,
                                 const char *error_message, void *user_data) {
  net_srv_pending_req_t *req = (net_srv_pending_req_t *)user_data;
  (void)env;
  if (!req) return;

  if (status == TOAD_SCRIPT_STATUS_OK) {
    srv_extract_response_from_value(req, result_or_error);
  } else if (status == TOAD_SCRIPT_STATUS_INTERRUPTED) {
    srv_set_plain_response(req, 503u, "text/plain; charset=utf-8",
                           "Service Unavailable", 19u);
  } else {
    const char *msg = error_message ? error_message : "Internal Server Error";
    size_t msg_len = strlen(msg);
    if (result_or_error && result_or_error->type == TOAD_VAL_STRING &&
        result_or_error->data.string.len > 0u) {
      msg = result_or_error->data.string.data;
      msg_len = result_or_error->data.string.len;
    }
    srv_set_plain_response(req, 500u, "text/plain; charset=utf-8", msg, msg_len);
  }

  sync_mutex_lock(&req->srv->lock);
  req->completed = 1;
  sync_cond_broadcast(&req->srv->req_cv);
  sync_mutex_unlock(&req->srv->lock);

  srv_pending_req_release(req);
}

/* ============================================================================
 * CHttp worker callback (executes on chttp_application worker pool)
 * ============================================================================ */

static cmeta_status SALTS_CONFIGURATOR_CALL net_http_srv_bean_create(
    void *provider_context, const cmeta_data_desc *config_data,
    const void *config_value,
    const salts_configurator_dependency *dependencies, size_t dependency_count,
    cmeta_object_ref *out_instance) {
  (void)config_data;
  (void)config_value;
  (void)dependencies;
  (void)dependency_count;
  return cmeta_object_borrow(out_instance, provider_context,
                             cmeta_reflected_data(net_http_srv_bean_t), NULL);
}

static int net_http_srv_action(void *self, const chttp_invocation *inv) {
  net_http_server_t *srv = (net_http_server_t *)self;
  const chttp_server_request_view *view = chttp_invocation_request(inv);
  if (!srv || !view) return SALTS_EINVAL;

  const net_srv_route_t *route =
      srv_find_route(srv, view->method, view->path ? view->path : "/");
  if (!route) {
    static const char nf[] = "Not Found";
    return chttp_invocation_respond(inv, 404u, "text/plain; charset=utf-8",
                                    nf, sizeof(nf) - 1u);
  }

  net_srv_pending_req_t *req = (net_srv_pending_req_t *)calloc(1u, sizeof(*req));
  if (!req) return SALTS_ENOMEM;
  atomic_init(&req->refs, 2u);
  req->srv = srv;
  req->method_str = srv_method_name(view->method);
  req->path = srv_strdup_buf(view->path ? view->path : "/",
                             view->path ? strlen(view->path) : 1u);
  req->target = srv_strdup_buf(view->target ? view->target : "/",
                               view->target ? strlen(view->target) : 1u);
  if (view->target) {
    const char *q = strchr(view->target, '?');
    req->query = q ? srv_strdup_buf(q + 1, strlen(q + 1)) : srv_strdup_buf("", 0u);
  } else {
    req->query = srv_strdup_buf("", 0u);
  }
  snprintf(req->http_version, sizeof(req->http_version), "%u.%u",
           view->http_major, view->http_minor);

  if (!req->path || !req->target || !req->query) {
    atomic_store_explicit(&req->refs, 1u, memory_order_relaxed);
    srv_pending_req_release(req);
    return SALTS_ENOMEM;
  }

  if (view->headers && view->header_count > 0u) {
    req->headers = (net_srv_kv_t *)calloc(view->header_count, sizeof(*req->headers));
    if (!req->headers) {
      atomic_store_explicit(&req->refs, 1u, memory_order_relaxed);
      srv_pending_req_release(req);
      return SALTS_ENOMEM;
    }
    req->header_count = view->header_count;
    for (size_t i = 0; i < view->header_count; ++i) {
      const char *k = view->headers[i].name ? view->headers[i].name : "";
      const char *v = view->headers[i].value ? view->headers[i].value : "";
      req->headers[i].name = srv_strdup_lower(k, strlen(k));
      req->headers[i].value = srv_strdup_buf(v, strlen(v));
      if (!req->headers[i].name || !req->headers[i].value) {
        atomic_store_explicit(&req->refs, 1u, memory_order_relaxed);
        srv_pending_req_release(req);
        return SALTS_ENOMEM;
      }
    }
  }

  {
    const char *ct = chttp_server_request_header(view, "content-type");
    req->is_json = ct != NULL && strstr(ct, "json") != NULL;
  }

  if (view->params && view->param_count > 0u) {
    req->params = (net_srv_kv_t *)calloc(view->param_count, sizeof(*req->params));
    if (!req->params) {
      atomic_store_explicit(&req->refs, 1u, memory_order_relaxed);
      srv_pending_req_release(req);
      return SALTS_ENOMEM;
    }
    req->param_count = view->param_count;
    for (size_t i = 0; i < view->param_count; ++i) {
      const char *k = view->params[i].name ? view->params[i].name : "";
      const char *v = view->params[i].value ? view->params[i].value : "";
      req->params[i].name = srv_strdup_buf(k, strlen(k));
      req->params[i].value = srv_strdup_buf(v, strlen(v));
      if (!req->params[i].name || !req->params[i].value) {
        atomic_store_explicit(&req->refs, 1u, memory_order_relaxed);
        srv_pending_req_release(req);
        return SALTS_ENOMEM;
      }
    }
  }

  if (view->body && view->body_size > 0u) {
    req->body = srv_strdup_buf((const char *)view->body, view->body_size);
    if (!req->body) {
      atomic_store_explicit(&req->refs, 1u, memory_order_relaxed);
      srv_pending_req_release(req);
      return SALTS_ENOMEM;
    }
    req->body_size = view->body_size;
  }

  toad_script_status_t dst = toad_script_dispatcher_call(
      srv->dispatcher, route->handler_id, srv_build_req_args, 1u,
      srv_on_dispatch_done, req);
  if (dst != TOAD_SCRIPT_STATUS_OK) {
    atomic_store_explicit(&req->refs, 1u, memory_order_relaxed);
    srv_pending_req_release(req);
    static const char unavail[] = "Service Unavailable";
    return chttp_invocation_respond(inv, 503u, "text/plain; charset=utf-8",
                                    unavail, sizeof(unavail) - 1u);
  }

  int aborted = 0;
  sync_mutex_lock(&srv->lock);
  while (!req->completed) {
    if (srv->closing) {
      aborted = 1;
      break;
    }
    (void)sync_cond_timedwait(&srv->req_cv, &srv->lock, NET_SRV_WAIT_SLICE_NS);
    if (req->completed || srv->closing) {
      aborted = !req->completed;
      break;
    }
    sync_mutex_unlock(&srv->lock);
    bool cancelled = false;
    if (chttp_invocation_cancelled(inv, &cancelled) == SALTS_OK && cancelled) {
      aborted = 1;
      sync_mutex_lock(&srv->lock);
      break;
    }
    sync_mutex_lock(&srv->lock);
  }
  sync_mutex_unlock(&srv->lock);

  int rc = SALTS_OK;
  if (aborted) {
    static const char unavail[] = "Service Unavailable";
    rc = chttp_invocation_respond(inv, 503u, "text/plain; charset=utf-8",
                                  unavail, sizeof(unavail) - 1u);
  } else {
    for (size_t i = 0; i < req->resp_header_count; ++i) {
      if (req->resp_headers[i].name && req->resp_headers[i].value) {
        (void)chttp_invocation_set_header(inv, req->resp_headers[i].name,
                                          req->resp_headers[i].value);
      }
    }

    if (req->resp_kind == NET_SRV_RESP_SSE_ARRAY ||
        req->resp_kind == NET_SRV_RESP_SSE_PRODUCER) {
      net_srv_sse_state_t *sse = (net_srv_sse_state_t *)calloc(1u, sizeof(*sse));
      if (!sse) {
        static const char oom[] = "SSE out of memory";
        rc = chttp_invocation_respond(inv, 500u, "text/plain; charset=utf-8",
                                      oom, sizeof(oom) - 1u);
      } else {
        sse->srv = srv;
        sse->is_producer = (req->resp_kind == NET_SRV_RESP_SSE_PRODUCER);
        if (sse->is_producer) {
          sse->producer_handler_id = req->sse_producer_id;
          sse->has_producer = req->sse_has_producer;
          req->sse_has_producer = 0; /* Ownership transferred to sse state. */
        } else {
          sse->items = req->sse_items;
          sse->item_count = req->sse_item_count;
          req->sse_items = NULL;
          req->sse_item_count = 0u;
        }
        chttp_web_error werr = CHTTP_WEB_ERROR_INIT;
        if (chttp_web_sse_stream_init(&sse->stream, srv_sse_next, srv_sse_close, sse,
                                      sse->scratch, sizeof(sse->scratch), &werr) != CHTTP_WEB_OK) {
          srv_sse_close(sse, SALTS_EINVAL);
          static const char init_err[] = "Failed to initialize SSE stream";
          rc = chttp_invocation_respond(inv, 500u, "text/plain; charset=utf-8",
                                        init_err, sizeof(init_err) - 1u);
        } else {
          rc = chttp_invocation_sse_response(inv, &sse->stream, NET_SRV_SSE_CHUNK_BYTES);
          if (rc != SALTS_OK) {
            /* Ownership did not transfer on failure; release sse state directly. */
            srv_sse_close(sse, rc);
          }
        }
      }
    } else if (req->resp_kind == NET_SRV_RESP_FILE) {
      chttp_server_file_options fopts = {
          .path = req->resp_file_path,
          .content_type = req->resp_content_type,
          .etag = req->resp_file_etag
      };
      rc = chttp_invocation_serve_file(inv, &fopts);
      if (rc == SALTS_ENOENT || rc == SALTS_ENOTDIR || rc == -ENOENT || rc == -ENOTDIR
#if defined(_WIN32)
          || rc == -2 || rc == -3
#endif
      ) {
        static const char nf[] = "File Not Found";
        rc = chttp_invocation_respond(inv, 404u, "text/plain; charset=utf-8",
                                      nf, sizeof(nf) - 1u);
      }
    } else {
      unsigned int status = req->status_code ? req->status_code : 200u;
      const char *ct =
          req->resp_content_type ? req->resp_content_type : "text/plain; charset=utf-8";
      rc = chttp_invocation_respond(inv, status, ct,
                                    req->resp_body ? req->resp_body : "",
                                    req->resp_body_size);
    }
  }

  srv_pending_req_release(req);
  return rc;
}

CHTTP_ACTION(net_http_srv_action);

/* ============================================================================
 * Server-side WebSocket endpoints (chttp_websocket_endpoint)
 * ============================================================================ */

static void srv_ws_peer_release(net_srv_ws_peer_t *peer) {
  if (!peer) return;
  if (atomic_fetch_sub_explicit(&peer->refs, 1u, memory_order_acq_rel) == 1u) {
    free(peer->path);
    free(peer->query);
    srv_kv_array_free(peer->headers, peer->header_count);
    srv_kv_array_free(peer->params, peer->param_count);
    free(peer);
  }
}

static void srv_ws_dispatch_release(net_srv_ws_dispatch_t *d) {
  if (!d) return;
  if (atomic_fetch_sub_explicit(&d->refs, 1u, memory_order_acq_rel) == 1u) {
    free(d->data);
    srv_ws_peer_release(d->peer);
    free(d);
  }
}

static const net_srv_ws_route_t *srv_find_ws_route(const net_http_server_t *srv,
                                                   const char *path) {
  const net_srv_ws_route_t *best = NULL;
  int best_exact = -1;
  for (size_t i = 0; i < srv->ws_route_count; ++i) {
    int exact = 0;
    if (srv_match_pattern(srv->ws_routes[i].pattern, path, &exact)) {
      if (exact > best_exact) {
        best = &srv->ws_routes[i];
        best_exact = exact;
      }
    }
  }
  return best;
}

static net_srv_ws_peer_t *srv_ws_find_peer_retain(
    net_http_server_t *srv, const chttp_server_websocket_session *session) {
  if (!srv || !session) return NULL;
  net_srv_ws_peer_t *found = NULL;
  sync_mutex_lock(&srv->lock);
  for (size_t i = 0; i < NET_SRV_MAX_WS_PEERS; ++i) {
    net_srv_ws_peer_t *p = srv->ws_peers[i];
    if (p && p->active &&
        p->session.connection_slot == session->connection_slot &&
        p->session.connection_generation == session->connection_generation &&
        p->session.stream_id == session->stream_id) {
      (void)atomic_fetch_add_explicit(&p->refs, 1u, memory_order_relaxed);
      found = p;
      break;
    }
  }
  sync_mutex_unlock(&srv->lock);
  return found;
}

static toad_value_t srv_ws_build_peer_object(toad_env_t *env, const net_srv_ws_peer_t *peer) {
  toad_value_t obj = toad_val_object();
  toad_value_t path_v = net_internal_make_string_value(env, peer->path ? peer->path : "/",
                                                       peer->path ? strlen(peer->path) : 1u);
  toad_value_t query_v = net_internal_make_string_value(env, peer->query ? peer->query : "",
                                                        peer->query ? strlen(peer->query) : 0u);
  toad_map_set(&obj, "id", toad_val_int((int64_t)peer->id));
  toad_map_set(&obj, "path", path_v);
  toad_map_set(&obj, "query", query_v);
  toad_value_destroy(&path_v);
  toad_value_destroy(&query_v);

  toad_value_t headers_v = toad_val_map();
  for (size_t i = 0; i < peer->header_count; ++i) {
    const char *k = peer->headers[i].name ? peer->headers[i].name : "";
    const char *v = peer->headers[i].value ? peer->headers[i].value : "";
    toad_value_t hv = net_internal_make_string_value(env, v, strlen(v));
    toad_map_set(&headers_v, k, hv);
    toad_value_destroy(&hv);
  }
  toad_map_set(&obj, "headers", headers_v);
  toad_value_destroy(&headers_v);

  toad_value_t params_v = toad_val_map();
  for (size_t i = 0; i < peer->param_count; ++i) {
    const char *k = peer->params[i].name ? peer->params[i].name : "";
    const char *v = peer->params[i].value ? peer->params[i].value : "";
    toad_value_t pv = net_internal_make_string_value(env, v, strlen(v));
    toad_map_set(&params_v, k, pv);
    toad_value_destroy(&pv);
  }
  toad_map_set(&obj, "params", params_v);
  toad_value_destroy(&params_v);
  return obj;
}

static int srv_ws_build_args(toad_env_t *env, void *user_data,
                             toad_value_t *out_args, size_t *out_arg_count) {
  net_srv_ws_dispatch_t *d = (net_srv_ws_dispatch_t *)user_data;
  if (!d || !d->srv || !d->peer || !env || !out_args || !out_arg_count) return -1;

  sync_mutex_lock(&d->srv->lock);
  int closing = d->srv->closing;
  sync_mutex_unlock(&d->srv->lock);
  if (closing) return -1;

  out_args[0] = srv_ws_build_peer_object(env, d->peer);
  if (d->kind == 0) {
    *out_arg_count = 1u;
    return 0;
  }
  if (d->kind == 1) {
    toad_value_t msg = toad_val_object();
    const char *type_s = d->is_binary ? "binary" : "text";
    toad_value_t tv = net_internal_make_string_value(env, type_s, strlen(type_s));
    toad_value_t dv = net_internal_make_string_value(env, d->data ? d->data : "", d->data_len);
    toad_map_set(&msg, "type", tv);
    toad_map_set(&msg, "data", dv);
    toad_value_destroy(&tv);
    toad_value_destroy(&dv);
    out_args[1] = msg;
    *out_arg_count = 2u;
    return 0;
  }
  toad_value_t info = toad_val_object();
  toad_value_t rv = net_internal_make_string_value(env, d->data ? d->data : "", d->data_len);
  toad_map_set(&info, "code", toad_val_int((int64_t)d->close_code));
  toad_map_set(&info, "reason", rv);
  toad_value_destroy(&rv);
  out_args[1] = info;
  *out_arg_count = 2u;
  return 0;
}

static void srv_ws_on_dispatch_done(toad_env_t *env, toad_script_status_t status,
                                    const toad_value_t *result_or_error,
                                    const char *error_message, void *user_data) {
  net_srv_ws_dispatch_t *d = (net_srv_ws_dispatch_t *)user_data;
  (void)env;
  (void)status;
  (void)result_or_error;
  (void)error_message;
  if (!d) return;
  sync_mutex_lock(&d->srv->lock);
  d->done = 1;
  sync_cond_broadcast(&d->srv->req_cv);
  sync_mutex_unlock(&d->srv->lock);
  srv_ws_dispatch_release(d);
}

static void srv_ws_dispatch_and_wait(net_http_server_t *srv, net_srv_ws_peer_t *peer,
                                     uint32_t handler_id, int kind, int is_binary,
                                     const void *data, size_t data_len,
                                     uint16_t close_code, int wait_for_done) {
  net_srv_ws_dispatch_t *d = (net_srv_ws_dispatch_t *)calloc(1u, sizeof(*d));
  if (!d) return;
  atomic_init(&d->refs, wait_for_done ? 2u : 1u);
  d->srv = srv;
  (void)atomic_fetch_add_explicit(&peer->refs, 1u, memory_order_relaxed);
  d->peer = peer;
  d->kind = kind;
  d->is_binary = is_binary;
  d->close_code = close_code;
  if (data && data_len > 0u) {
    d->data = srv_strdup_buf((const char *)data, data_len);
    if (!d->data) {
      atomic_store_explicit(&d->refs, 1u, memory_order_relaxed);
      srv_ws_dispatch_release(d);
      return;
    }
    d->data_len = data_len;
  }

  size_t max_args = (kind == 0) ? 1u : 2u;
  if (toad_script_dispatcher_call(srv->dispatcher, handler_id, srv_ws_build_args, max_args,
                                  srv_ws_on_dispatch_done, d) != TOAD_SCRIPT_STATUS_OK) {
    atomic_store_explicit(&d->refs, 1u, memory_order_relaxed);
    srv_ws_dispatch_release(d);
    return;
  }

  if (!wait_for_done) return;

  sync_mutex_lock(&srv->lock);
  while (!d->done && !srv->closing) {
    (void)sync_cond_timedwait(&srv->req_cv, &srv->lock, NET_SRV_WAIT_SLICE_NS);
  }
  sync_mutex_unlock(&srv->lock);
  srv_ws_dispatch_release(d);
}

static void net_http_ws_terminal(void *user, const chttp_response_outcome *outcome) {
  net_srv_ws_peer_t *peer = (net_srv_ws_peer_t *)user;
  (void)outcome;
  if (!peer || !peer->srv) return;
  net_http_server_t *srv = peer->srv;
  int should_notify_close = 0;

  sync_mutex_lock(&srv->lock);
  peer->active = 0;
  for (size_t i = 0; i < NET_SRV_MAX_WS_PEERS; ++i) {
    if (srv->ws_peers[i] == peer) {
      srv->ws_peers[i] = NULL;
      break;
    }
  }
  if (!peer->close_notified && peer->route && peer->route->has_on_close && !srv->closing) {
    peer->close_notified = 1;
    should_notify_close = 1;
  }
  sync_mutex_unlock(&srv->lock);

  if (should_notify_close) {
    /* Terminal callback must never wait for App close; fire-and-forget. */
    srv_ws_dispatch_and_wait(srv, peer, peer->route->on_close_id, 2, 0, NULL, 0u, 1006u, 0);
  }
  srv_ws_peer_release(peer);
}

static int net_http_ws_opening(void *self, const chttp_invocation *inv) {
  net_http_server_t *srv = (net_http_server_t *)self;
  const chttp_server_request_view *view = chttp_invocation_request(inv);
  if (!srv || !view) return SALTS_EINVAL;

  const net_srv_ws_route_t *route = srv_find_ws_route(srv, view->path ? view->path : "/");
  if (!route) {
    static const char nf[] = "Not Found";
    return chttp_invocation_respond(inv, 404u, "text/plain; charset=utf-8",
                                    nf, sizeof(nf) - 1u);
  }

  if (route->subprotocol &&
      chttp_server_request_header(view, "sec-websocket-protocol") != NULL) {
    int sp_rc = chttp_invocation_select_websocket_subprotocol(inv, route->subprotocol);
    if (sp_rc != SALTS_OK && sp_rc != SALTS_EPROTO) return sp_rc;
  }

  net_srv_ws_peer_t *peer = (net_srv_ws_peer_t *)calloc(1u, sizeof(*peer));
  if (!peer) return SALTS_ENOMEM;
  atomic_init(&peer->refs, 1u);
  peer->srv = srv;
  peer->route = route;
  peer->path = srv_strdup_buf(view->path ? view->path : "/",
                              view->path ? strlen(view->path) : 1u);
  if (view->target) {
    const char *q = strchr(view->target, '?');
    peer->query = q ? srv_strdup_buf(q + 1, strlen(q + 1)) : srv_strdup_buf("", 0u);
  } else {
    peer->query = srv_strdup_buf("", 0u);
  }
  if (!peer->path || !peer->query) {
    srv_ws_peer_release(peer);
    return SALTS_ENOMEM;
  }

  if (view->headers && view->header_count > 0u) {
    peer->headers = (net_srv_kv_t *)calloc(view->header_count, sizeof(*peer->headers));
    if (!peer->headers) {
      srv_ws_peer_release(peer);
      return SALTS_ENOMEM;
    }
    peer->header_count = view->header_count;
    for (size_t i = 0; i < view->header_count; ++i) {
      const char *k = view->headers[i].name ? view->headers[i].name : "";
      const char *v = view->headers[i].value ? view->headers[i].value : "";
      peer->headers[i].name = srv_strdup_lower(k, strlen(k));
      peer->headers[i].value = srv_strdup_buf(v, strlen(v));
      if (!peer->headers[i].name || !peer->headers[i].value) {
        srv_ws_peer_release(peer);
        return SALTS_ENOMEM;
      }
    }
  }

  if (view->params && view->param_count > 0u) {
    peer->params = (net_srv_kv_t *)calloc(view->param_count, sizeof(*peer->params));
    if (!peer->params) {
      srv_ws_peer_release(peer);
      return SALTS_ENOMEM;
    }
    peer->param_count = view->param_count;
    for (size_t i = 0; i < view->param_count; ++i) {
      const char *k = view->params[i].name ? view->params[i].name : "";
      const char *v = view->params[i].value ? view->params[i].value : "";
      peer->params[i].name = srv_strdup_buf(k, strlen(k));
      peer->params[i].value = srv_strdup_buf(v, strlen(v));
      if (!peer->params[i].name || !peer->params[i].value) {
        srv_ws_peer_release(peer);
        return SALTS_ENOMEM;
      }
    }
  }

  size_t slot = NET_SRV_MAX_WS_PEERS;
  sync_mutex_lock(&srv->lock);
  if (!srv->closing) {
    for (size_t i = 0; i < NET_SRV_MAX_WS_PEERS; ++i) {
      if (!srv->ws_peers[i]) {
        slot = i;
        peer->id = ++srv->next_ws_peer_id;
        if (peer->id == 0u) peer->id = ++srv->next_ws_peer_id;
        peer->active = 1;
        srv->ws_peers[i] = peer;
        break;
      }
    }
  }
  sync_mutex_unlock(&srv->lock);

  if (slot == NET_SRV_MAX_WS_PEERS) {
    srv_ws_peer_release(peer);
    static const char full[] = "WebSocket peer capacity exhausted";
    return chttp_invocation_respond(inv, 503u, "text/plain; charset=utf-8",
                                    full, sizeof(full) - 1u);
  }

  /* Attach transfers peer ownership to net_http_ws_terminal on SALTS_OK. */
  int rc = chttp_invocation_websocket_attach(inv, &peer->session, net_http_ws_terminal, peer);
  if (rc != SALTS_OK) {
    sync_mutex_lock(&srv->lock);
    if (srv->ws_peers[slot] == peer) srv->ws_peers[slot] = NULL;
    peer->active = 0;
    sync_mutex_unlock(&srv->lock);
    srv_ws_peer_release(peer);
    return rc;
  }

  return chttp_invocation_websocket_accept(inv);
}

static int net_http_ws_ready(void *self, const chttp_websocket_event_view *ev) {
  net_http_server_t *srv = (net_http_server_t *)self;
  if (!srv || !ev || !ev->peer) return SALTS_EINVAL;

  net_srv_ws_peer_t *peer = srv_ws_find_peer_retain(srv, ev->peer);
  if (!peer) return SALTS_OK;
  if (peer->route && peer->route->has_on_open) {
    srv_ws_dispatch_and_wait(srv, peer, peer->route->on_open_id, 0, 0, NULL, 0u, 0u, 1);
  }
  srv_ws_peer_release(peer);
  return SALTS_OK;
}

static int net_http_ws_event(void *self, const chttp_websocket_event_view *ev) {
  net_http_server_t *srv = (net_http_server_t *)self;
  if (!srv || !ev || !ev->peer || !ev->event) return SALTS_EINVAL;

  net_srv_ws_peer_t *peer = srv_ws_find_peer_retain(srv, ev->peer);
  if (!peer) return SALTS_OK;

  if (ev->event->kind == CHTTP_WEBSOCKET_EVENT_MESSAGE && peer->route) {
    int is_bin = (ev->event->message_type == CHTTP_WEBSOCKET_MESSAGE_BINARY);
    srv_ws_dispatch_and_wait(srv, peer, peer->route->on_message_id, 1, is_bin,
                             ev->event->data, ev->event->size, 0u, 1);
  } else if (ev->event->kind == CHTTP_WEBSOCKET_EVENT_CLOSE && peer->route &&
             peer->route->has_on_close) {
    int notify = 0;
    sync_mutex_lock(&srv->lock);
    if (!peer->close_notified) {
      peer->close_notified = 1;
      notify = 1;
    }
    sync_mutex_unlock(&srv->lock);
    if (notify) {
      srv_ws_dispatch_and_wait(srv, peer, peer->route->on_close_id, 2, 0,
                               ev->event->data, ev->event->size, ev->event->close_code, 1);
    }
  }

  srv_ws_peer_release(peer);
  return SALTS_OK;
}

CHTTP_ACTION(net_http_ws_opening);
CHTTP_WEBSOCKET_EVENT_ACTION(net_http_ws_ready);
CHTTP_WEBSOCKET_EVENT_ACTION(net_http_ws_event);

/* ============================================================================
 * Server lifecycle & shutdown
 * ============================================================================ */

static void net_http_server_stop_app(net_http_server_t *srv) {
  if (!srv) return;
  chttp_server_websocket_session active_sessions[NET_SRV_MAX_WS_PEERS];
  size_t active_session_count = 0u;

  sync_mutex_lock(&srv->lock);
  if (srv->stopped) {
    sync_mutex_unlock(&srv->lock);
    return;
  }
  srv->closing = 1;
  srv->stopped = 1;
  for (size_t i = 0; i < NET_SRV_MAX_WS_PEERS; ++i) {
    if (srv->ws_peers[i] && srv->ws_peers[i]->active) {
      active_sessions[active_session_count++] = srv->ws_peers[i]->session;
    }
  }
  sync_cond_broadcast(&srv->req_cv);
  sync_mutex_unlock(&srv->lock);

  for (size_t i = 0; i < active_session_count; ++i) {
    (void)chttp_server_websocket_abort(&active_sessions[i]);
  }

  if (srv->app.impl) {
    if (chttp_application_close(&srv->app, NET_SRV_CLOSE_TIMEOUT_MS) != SALTS_OK) {
      abort();
    }
  }
}

static void net_http_server_on_script_shutdown(void *user_data) {
  net_http_server_stop_app((net_http_server_t *)user_data);
}

static void net_http_server_free_struct(net_http_server_t *srv, int close_dispatcher) {
  if (!srv) return;
  net_http_server_stop_app(srv);
  if (srv->dispatcher) {
    if (close_dispatcher) toad_script_dispatcher_close(srv->dispatcher);
    toad_script_dispatcher_release(srv->dispatcher);
    srv->dispatcher = NULL;
  }
  for (size_t i = 0; i < srv->route_count; ++i) {
    free(srv->routes[i].pattern);
  }
  for (size_t i = 0; i < srv->ws_route_count; ++i) {
    free(srv->ws_routes[i].pattern);
    free(srv->ws_routes[i].subprotocol);
  }
  free(srv->asset_prefix);
  free(srv->asset_root);
  free(srv->asset_cache_control);
  free(srv->asset_immutable_cache_control);
  free(srv->asset_spa_prefix);
  free(srv->asset_spa_fallback);
  if (srv->cors_origins) {
    for (size_t i = 0; i < srv->cors_origin_count; ++i) free(srv->cors_origins[i]);
    free(srv->cors_origins);
  }
  free(srv->cors_methods);
  free(srv->cors_allowed_headers);
  free(srv->cors_exposed_headers);
  free(srv->host);
  sync_cond_destroy(&srv->req_cv);
  sync_mutex_destroy(&srv->lock);
  free(srv);
}

static net_http_server_registry_t *net_server_registry_ensure(net_ctx_t *ctx) {
  if (!ctx) return NULL;
  if (!ctx->server_registry) {
    ctx->server_registry = (net_http_server_registry_t *)calloc(1u, sizeof(*ctx->server_registry));
  }
  return ctx->server_registry;
}

void net_server_registry_destroy(net_http_server_registry_t *registry) {
  if (!registry) return;
  for (size_t i = 0; i < NET_SRV_MAX_SERVERS; ++i) {
    if (registry->servers[i]) {
      net_http_server_free_struct(registry->servers[i], 0);
      registry->servers[i] = NULL;
    }
  }
  free(registry);
}

/* ============================================================================
 * Options parsers for `assets` and `cors`
 * ============================================================================ */

static int srv_parse_assets_option(const toad_value_t *av, net_http_server_t *srv,
                                   const char **err_out) {
  if (!toad_value_is_object_like(av)) {
    *err_out = "http.serve: options.assets must be an object { prefix, root, ... }";
    return 0;
  }
  if (!toad_map_has(av, "prefix") || !toad_map_has(av, "root")) {
    *err_out = "http.serve: options.assets requires prefix and root";
    return 0;
  }
  toad_value_t pv = toad_map_get(av, "prefix");
  toad_value_t rv = toad_map_get(av, "root");
  if (pv.type != TOAD_VAL_STRING || pv.data.string.len == 0u || pv.data.string.data[0] != '/') {
    *err_out = "http.serve: options.assets.prefix must start with '/'";
    return 0;
  }
  if (rv.type != TOAD_VAL_STRING || rv.data.string.len == 0u) {
    *err_out = "http.serve: options.assets.root must be a non-empty path";
    return 0;
  }
  srv->asset_prefix = srv_strdup_buf(pv.data.string.data, pv.data.string.len);
  srv->asset_root = srv_strdup_buf(rv.data.string.data, rv.data.string.len);
  if (!srv->asset_prefix || !srv->asset_root) {
    *err_out = "http.serve: out of memory";
    return 0;
  }

  if (toad_map_has(av, "cache_control")) {
    toad_value_t v = toad_map_get(av, "cache_control");
    if (v.type != TOAD_VAL_STRING) {
      *err_out = "http.serve: options.assets.cache_control must be a string";
      return 0;
    }
    srv->asset_cache_control = srv_strdup_buf(v.data.string.data, v.data.string.len);
    if (!srv->asset_cache_control) {
      *err_out = "http.serve: out of memory";
      return 0;
    }
  }
  if (toad_map_has(av, "spa_prefix")) {
    toad_value_t v = toad_map_get(av, "spa_prefix");
    if (v.type != TOAD_VAL_STRING || v.data.string.len == 0u) {
      *err_out = "http.serve: options.assets.spa_prefix must be a non-empty string";
      return 0;
    }
    srv->asset_spa_prefix = srv_strdup_buf(v.data.string.data, v.data.string.len);
    if (!srv->asset_spa_prefix) {
      *err_out = "http.serve: out of memory";
      return 0;
    }
  }
  if (toad_map_has(av, "spa_fallback")) {
    toad_value_t v = toad_map_get(av, "spa_fallback");
    if (v.type != TOAD_VAL_STRING || v.data.string.len == 0u) {
      *err_out = "http.serve: options.assets.spa_fallback must be a non-empty string";
      return 0;
    }
    srv->asset_spa_fallback = srv_strdup_buf(v.data.string.data, v.data.string.len);
    if (!srv->asset_spa_fallback) {
      *err_out = "http.serve: out of memory";
      return 0;
    }
  }

  srv->asset_mount = (chttp_web_asset_mount)CHTTP_WEB_ASSET_MOUNT_INIT;
  srv->asset_mount.url_prefix = srv->asset_prefix;
  srv->asset_mount.filesystem_root = srv->asset_root;
  srv->asset_mount.max_relative_path_bytes = 1024u;
  srv->asset_mount.cache_control = srv->asset_cache_control;
  srv->asset_mount.spa_url_prefix = srv->asset_spa_prefix;
  srv->asset_mount.spa_fallback_relative_path = srv->asset_spa_fallback;

  memset(&srv->assets, 0, sizeof(srv->assets));
  srv->assets.mount = &srv->asset_mount;
  srv->has_assets = 1;
  return 1;
}

static int srv_parse_cors_option(const toad_value_t *cv, net_http_server_t *srv,
                                 const char **err_out) {
  if (!toad_value_is_object_like(cv)) {
    *err_out = "http.serve: options.cors must be an object { origins: [...], ... }";
    return 0;
  }
  if (!toad_map_has(cv, "origins")) {
    *err_out = "http.serve: options.cors.origins is required";
    return 0;
  }
  toad_value_t ov = toad_map_get(cv, "origins");
  if (ov.type != TOAD_VAL_LIST || ov.data.list.count == 0u ||
      ov.data.list.count > NET_SRV_MAX_CORS_ORIGINS) {
    *err_out = "http.serve: options.cors.origins must be an array of 1..32 origin strings";
    return 0;
  }
  srv->cors_origins = (char **)calloc(ov.data.list.count, sizeof(*srv->cors_origins));
  if (!srv->cors_origins) {
    *err_out = "http.serve: out of memory";
    return 0;
  }
  srv->cors_origin_count = ov.data.list.count;
  for (size_t i = 0; i < ov.data.list.count; ++i) {
    const toad_value_t *item = &ov.data.list.items[i];
    if (item->type != TOAD_VAL_STRING || item->data.string.len == 0u) {
      *err_out = "http.serve: each CORS origin must be a non-empty string";
      return 0;
    }
    srv->cors_origins[i] = srv_strdup_buf(item->data.string.data, item->data.string.len);
    if (!srv->cors_origins[i]) {
      *err_out = "http.serve: out of memory";
      return 0;
    }
  }

  if (toad_map_has(cv, "methods")) {
    toad_value_t mv = toad_map_get(cv, "methods");
    if (mv.type != TOAD_VAL_STRING || mv.data.string.len == 0u) {
      *err_out = "http.serve: options.cors.methods must be a non-empty string";
      return 0;
    }
    srv->cors_methods = srv_strdup_buf(mv.data.string.data, mv.data.string.len);
  } else {
    static const char def_methods[] = "GET,POST,PUT,DELETE,PATCH,OPTIONS";
    srv->cors_methods = srv_strdup_buf(def_methods, sizeof(def_methods) - 1u);
  }
  if (!srv->cors_methods) {
    *err_out = "http.serve: out of memory";
    return 0;
  }

  if (toad_map_has(cv, "allowed_headers")) {
    toad_value_t ahv = toad_map_get(cv, "allowed_headers");
    if (ahv.type != TOAD_VAL_STRING) {
      *err_out = "http.serve: options.cors.allowed_headers must be a string";
      return 0;
    }
    if (ahv.data.string.len > 0u) {
      srv->cors_allowed_headers = srv_strdup_buf(ahv.data.string.data, ahv.data.string.len);
      if (!srv->cors_allowed_headers) {
        *err_out = "http.serve: out of memory";
        return 0;
      }
    }
  }

  if (toad_map_has(cv, "exposed_headers")) {
    toad_value_t ehv = toad_map_get(cv, "exposed_headers");
    if (ehv.type != TOAD_VAL_STRING) {
      *err_out = "http.serve: options.cors.exposed_headers must be a string";
      return 0;
    }
    if (ehv.data.string.len > 0u) {
      srv->cors_exposed_headers = srv_strdup_buf(ehv.data.string.data, ehv.data.string.len);
      if (!srv->cors_exposed_headers) {
        *err_out = "http.serve: out of memory";
        return 0;
      }
    }
  }

  uint32_t max_age = 0u;
  if (toad_map_has(cv, "max_age")) {
    toad_value_t mav = toad_map_get(cv, "max_age");
    int64_t ma = -1;
    if (!srv_value_to_int64(&mav, &ma) || ma < 0 || ma > (int64_t)UINT32_MAX) {
      *err_out = "http.serve: options.cors.max_age must be a non-negative integer";
      return 0;
    }
    max_age = (uint32_t)ma;
  }

  int allow_credentials = 0;
  if (toad_map_has(cv, "credentials")) {
    toad_value_t crv = toad_map_get(cv, "credentials");
    allow_credentials = toad_script_value_as_bool(crv) ? 1 : 0;
  }

  srv->cors = (chttp_server_cors_options){
      .origins = (const char *const *)srv->cors_origins,
      .origin_count = srv->cors_origin_count,
      .methods = srv->cors_methods,
      .allowed_headers = srv->cors_allowed_headers,
      .exposed_headers = srv->cors_exposed_headers,
      .max_age_seconds = max_age,
      .allow_credentials = allow_credentials
  };
  srv->has_cors = 1;
  return 1;
}

/* ============================================================================
 * Toad Script API: http.serve(options) & http.close(server_or_id)
 * ============================================================================ */

static toad_value_t fn_http_serve(size_t argc, toad_value_t *args, toad_env_t *env,
                                  void *user_data) {
  http_ud_t *ud = (http_ud_t *)user_data;
  if (!ud || !ud->ctx || !env) return net_internal_null_value();
  if (argc != 1u || !toad_value_is_object_like(&args[0])) {
    return srv_throw(env, "http.serve: expected options object { routes?, assets?, cors?, ... }");
  }

  const toad_value_t *opts = &args[0];
  int has_routes = toad_map_has(opts, "routes");
  int has_ws = toad_map_has(opts, "websockets");
  int has_assets_opt = toad_map_has(opts, "assets");
  toad_value_t routes_val = has_routes ? toad_map_get(opts, "routes") : net_internal_null_value();
  toad_value_t ws_val = has_ws ? toad_map_get(opts, "websockets") : net_internal_null_value();

  if (has_routes) {
    if (routes_val.type != TOAD_VAL_LIST) {
      return srv_throw(env, "http.serve: options.routes must be an array");
    }
    if (routes_val.data.list.count > NET_SRV_MAX_ROUTES) {
      return srv_throw(env, "http.serve: route count exceeds limit (64)");
    }
  }
  if (has_ws) {
    if (ws_val.type != TOAD_VAL_LIST) {
      return srv_throw(env, "http.serve: options.websockets must be an array");
    }
    if (ws_val.data.list.count > NET_SRV_MAX_WS_ROUTES) {
      return srv_throw(env, "http.serve: websocket endpoint count exceeds limit (16)");
    }
  }
  size_t route_count = has_routes ? routes_val.data.list.count : 0u;
  size_t ws_count = has_ws ? ws_val.data.list.count : 0u;
  if (route_count == 0u && ws_count == 0u && !has_assets_opt) {
    return srv_throw(
        env, "http.serve: provide non-empty options.routes, options.websockets, or options.assets");
  }

  const char *host = "127.0.0.1";
  size_t host_len = 9u;
  if (toad_map_has(opts, "host")) {
    toad_value_t hv = toad_map_get(opts, "host");
    if (hv.type != TOAD_VAL_STRING || hv.data.string.len == 0u) {
      return srv_throw(env, "http.serve: options.host must be a non-empty string");
    }
    host = hv.data.string.data;
    host_len = hv.data.string.len;
  }

  uint16_t port = 0u;
  if (toad_map_has(opts, "port")) {
    toad_value_t pv = toad_map_get(opts, "port");
    int64_t p = -1;
    if (!srv_value_to_int64(&pv, &p) || p < 0 || p > 65535) {
      return srv_throw(env, "http.serve: options.port must be an integer in 0..65535");
    }
    port = (uint16_t)p;
  }

  int enable_http2 = 1;
  if (toad_map_has(opts, "http2")) {
    toad_value_t h2v = toad_map_get(opts, "http2");
    enable_http2 = toad_script_value_as_bool(h2v) ? 1 : 0;
  }

  size_t workers = NET_SRV_DEFAULT_WORKERS;
  if (toad_map_has(opts, "workers")) {
    toad_value_t wv = toad_map_get(opts, "workers");
    int64_t w = 0;
    if (!srv_value_to_int64(&wv, &w) || w < 1 || w > NET_SRV_MAX_WORKERS) {
      return srv_throw(env, "http.serve: options.workers must be an integer in 1..32");
    }
    workers = (size_t)w;
  }

  net_http_server_registry_t *reg = net_server_registry_ensure(ud->ctx);
  if (!reg) return srv_throw(env, "http.serve: out of memory");

  size_t reg_slot = NET_SRV_MAX_SERVERS;
  for (size_t i = 0; i < NET_SRV_MAX_SERVERS; ++i) {
    if (!reg->servers[i]) {
      reg_slot = i;
      break;
    }
  }
  if (reg_slot == NET_SRV_MAX_SERVERS) {
    return srv_throw(env, "http.serve: active server capacity exhausted (16)");
  }

  net_http_server_t *srv = (net_http_server_t *)calloc(1u, sizeof(*srv));
  if (!srv) return srv_throw(env, "http.serve: out of memory");
  sync_mutex_init(&srv->lock);
  sync_cond_init(&srv->req_cv);
  srv->host = srv_strdup_buf(host, host_len);
  if (!srv->host) {
    net_http_server_free_struct(srv, 1);
    return srv_throw(env, "http.serve: out of memory");
  }

  if (has_assets_opt) {
    toad_value_t av = toad_map_get(opts, "assets");
    const char *parse_err = NULL;
    if (!srv_parse_assets_option(&av, srv, &parse_err)) {
      net_http_server_free_struct(srv, 0);
      return srv_throw(env, parse_err);
    }
  }

  if (toad_map_has(opts, "cors")) {
    toad_value_t cv = toad_map_get(opts, "cors");
    const char *parse_err = NULL;
    if (!srv_parse_cors_option(&cv, srv, &parse_err)) {
      net_http_server_free_struct(srv, 0);
      return srv_throw(env, parse_err);
    }
  }

  srv->dispatcher = toad_script_dispatcher_acquire(
      env, net_http_server_on_script_shutdown, srv);
  if (!srv->dispatcher) {
    net_http_server_free_struct(srv, 0);
    return srv_throw(env, "http.serve: async event loop is unavailable in this environment");
  }

  for (size_t i = 0; i < route_count; ++i) {
    const toad_value_t *r = &routes_val.data.list.items[i];
    if (!toad_value_is_object_like(r)) {
      net_http_server_free_struct(srv, 1);
      return srv_throw(env, "http.serve: each route must be an object { method?, path, handler }");
    }
    chttp_method method = CHTTP_METHOD_GET;
    if (toad_map_has(r, "method")) {
      toad_value_t mv = toad_map_get(r, "method");
      if (mv.type != TOAD_VAL_STRING || !srv_parse_method(mv.data.string, &method)) {
        net_http_server_free_struct(srv, 1);
        return srv_throw(env, "http.serve: invalid HTTP method in route");
      }
    }
    if (!toad_map_has(r, "path") || !toad_map_has(r, "handler")) {
      net_http_server_free_struct(srv, 1);
      return srv_throw(env, "http.serve: route requires path and handler");
    }
    toad_value_t path_v = toad_map_get(r, "path");
    toad_value_t fn_v = toad_map_get(r, "handler");
    if (path_v.type != TOAD_VAL_STRING || path_v.data.string.len == 0u ||
        path_v.data.string.data[0] != '/') {
      net_http_server_free_struct(srv, 1);
      return srv_throw(env, "http.serve: route path must be an origin-form string starting with '/'");
    }
    uint32_t handler_id = 0u;
    if (toad_script_dispatcher_register_handler(srv->dispatcher, &fn_v, &handler_id) !=
        TOAD_SCRIPT_STATUS_OK) {
      net_http_server_free_struct(srv, 1);
      return srv_throw(env, "http.serve: route handler must be a callable function");
    }
    char *pattern = srv_strdup_buf(path_v.data.string.data, path_v.data.string.len);
    if (!pattern) {
      net_http_server_free_struct(srv, 1);
      return srv_throw(env, "http.serve: out of memory");
    }
    srv->routes[i].method = method;
    srv->routes[i].pattern = pattern;
    srv->routes[i].handler_id = handler_id;
    srv->actions[i] = (chttp_action)CHTTP_MAPPING(method, pattern, net_http_srv_action);
    srv->route_count++;
  }

  for (size_t i = 0; i < ws_count; ++i) {
    const toad_value_t *w = &ws_val.data.list.items[i];
    if (!toad_value_is_object_like(w)) {
      net_http_server_free_struct(srv, 1);
      return srv_throw(env, "http.serve: each websocket endpoint must be an object { path, on_message, ... }");
    }
    if (!toad_map_has(w, "path") || !toad_map_has(w, "on_message")) {
      net_http_server_free_struct(srv, 1);
      return srv_throw(env, "http.serve: websocket endpoint requires path and on_message");
    }
    toad_value_t path_v = toad_map_get(w, "path");
    toad_value_t msg_fn = toad_map_get(w, "on_message");
    if (path_v.type != TOAD_VAL_STRING || path_v.data.string.len == 0u ||
        path_v.data.string.data[0] != '/') {
      net_http_server_free_struct(srv, 1);
      return srv_throw(env, "http.serve: websocket path must start with '/'");
    }
    uint32_t msg_id = 0u;
    if (toad_script_dispatcher_register_handler(srv->dispatcher, &msg_fn, &msg_id) !=
        TOAD_SCRIPT_STATUS_OK) {
      net_http_server_free_struct(srv, 1);
      return srv_throw(env, "http.serve: websocket on_message must be a callable function");
    }
    uint32_t open_id = 0u;
    int has_open = 0;
    if (toad_map_has(w, "on_open")) {
      toad_value_t open_fn = toad_map_get(w, "on_open");
      if (open_fn.type != TOAD_VAL_NULL) {
        if (toad_script_dispatcher_register_handler(srv->dispatcher, &open_fn, &open_id) !=
            TOAD_SCRIPT_STATUS_OK) {
          net_http_server_free_struct(srv, 1);
          return srv_throw(env, "http.serve: websocket on_open must be a callable function");
        }
        has_open = 1;
      }
    }
    uint32_t close_id = 0u;
    int has_close = 0;
    if (toad_map_has(w, "on_close")) {
      toad_value_t close_fn = toad_map_get(w, "on_close");
      if (close_fn.type != TOAD_VAL_NULL) {
        if (toad_script_dispatcher_register_handler(srv->dispatcher, &close_fn, &close_id) !=
            TOAD_SCRIPT_STATUS_OK) {
          net_http_server_free_struct(srv, 1);
          return srv_throw(env, "http.serve: websocket on_close must be a callable function");
        }
        has_close = 1;
      }
    }
    char *subproto = NULL;
    if (toad_map_has(w, "subprotocol")) {
      toad_value_t sp_v = toad_map_get(w, "subprotocol");
      if (sp_v.type != TOAD_VAL_STRING || sp_v.data.string.len == 0u) {
        net_http_server_free_struct(srv, 1);
        return srv_throw(env, "http.serve: websocket subprotocol must be a non-empty string");
      }
      subproto = srv_strdup_buf(sp_v.data.string.data, sp_v.data.string.len);
      if (!subproto) {
        net_http_server_free_struct(srv, 1);
        return srv_throw(env, "http.serve: out of memory");
      }
    }
    char *pattern = srv_strdup_buf(path_v.data.string.data, path_v.data.string.len);
    if (!pattern) {
      free(subproto);
      net_http_server_free_struct(srv, 1);
      return srv_throw(env, "http.serve: out of memory");
    }
    srv->ws_routes[i].pattern = pattern;
    srv->ws_routes[i].subprotocol = subproto;
    srv->ws_routes[i].on_open_id = open_id;
    srv->ws_routes[i].has_on_open = has_open;
    srv->ws_routes[i].on_message_id = msg_id;
    srv->ws_routes[i].on_close_id = close_id;
    srv->ws_routes[i].has_on_close = has_close;

    srv->ws_endpoints[i] = (chttp_websocket_endpoint){
        .opening = (chttp_action)CHTTP_GET(pattern, net_http_ws_opening),
        .event_abi = FunctionAbi(net_http_ws_event),
        .event = net_http_ws_event,
        .event_capacity = 16u,
        .max_frame_bytes = 16u * 1024u,
        .max_message_bytes = 64u * 1024u,
        .max_buffered_input_bytes = 64u * 1024u,
        .ready_abi = FunctionAbi(net_http_ws_ready),
        .ready = net_http_ws_ready
    };
    srv->ws_route_count++;
  }

  chttp_application_config cfg = chttp_application_config_default();
  cfg.http.host = srv->host;
  cfg.http.port = port;
  cfg.http.enable_http2 = enable_http2;
  size_t total_routes = srv->route_count + srv->ws_route_count;
  cfg.http.route_capacity = total_routes > 16u ? total_routes + 4u : 16u;
  cfg.http.network.connection_capacity = 64u;
  cfg.workers.workers = workers;
  cfg.workers.capacity = NET_SRV_WORKER_CAPACITY;

  if (srv->route_count > 0u || srv->ws_route_count > 0u) {
    srv->provider.struct_size = sizeof(srv->provider);
    srv->provider.abi_version = SALTS_CONFIGURATOR_PROVIDER_BINDING_ABI_VERSION;
    srv->provider.component = cmeta_component_meta(net_http_srv_component);
    srv->provider.provider_context = srv;
    srv->provider.create = net_http_srv_bean_create;
    srv->deployment.provider = &srv->provider;

    srv->controller.component_id = "net_http_srv_component";
    srv->controller.receiver = cmeta_reflected_data(net_http_srv_bean_t);
    srv->controller.actions = srv->route_count > 0u ? srv->actions : NULL;
    srv->controller.action_count = srv->route_count;
    srv->controller.websockets = srv->ws_route_count > 0u ? srv->ws_endpoints : NULL;
    srv->controller.websocket_count = srv->ws_route_count;

    cfg.components = &srv->deployment;
    cfg.component_count = 1u;
    cfg.controllers = &srv->controller;
    cfg.controller_count = 1u;
  }

  if (srv->has_assets) cfg.assets = &srv->assets;
  if (srv->has_cors) cfg.cors = &srv->cors;

  if (srv->ws_route_count > 0u) {
    if (cfg.http.network.max_send_bytes < 256u * 1024u) {
      cfg.http.network.max_send_bytes = 256u * 1024u;
    }
    if (cfg.workers.retained_bytes < 4u * 1024u * 1024u) {
      cfg.workers.retained_bytes = 4u * 1024u * 1024u;
    }
  }

  int rc = chttp_application_init(&srv->app, &cfg);
  if (rc != SALTS_OK) {
    char msg[128];
    snprintf(msg, sizeof(msg), "http.serve: failed to initialize CHttp application (%d)", rc);
    net_http_server_free_struct(srv, 1);
    return srv_throw(env, msg);
  }
  rc = chttp_application_start(&srv->app);
  if (rc != SALTS_OK) {
    net_http_server_free_struct(srv, 1);
    return srv_throw(env, "http.serve: failed to start HTTP listener");
  }
  rc = chttp_application_port(&srv->app, &srv->port);
  if (rc != SALTS_OK || srv->port == 0u) {
    net_http_server_free_struct(srv, 1);
    return srv_throw(env, "http.serve: failed to query bound port");
  }

  srv->id = ++reg->next_id;
  if (srv->id == 0u) srv->id = ++reg->next_id;
  reg->servers[reg_slot] = srv;

  char url_buf[256];
  char ws_url_buf[256];
  int url_n = snprintf(url_buf, sizeof(url_buf), "http://%s:%u", srv->host, (unsigned)srv->port);
  int ws_n = snprintf(ws_url_buf, sizeof(ws_url_buf), "ws://%s:%u", srv->host, (unsigned)srv->port);
  if (url_n < 0 || (size_t)url_n >= sizeof(url_buf)) {
    url_buf[0] = '\0';
    url_n = 0;
  }
  if (ws_n < 0 || (size_t)ws_n >= sizeof(ws_url_buf)) {
    ws_url_buf[0] = '\0';
    ws_n = 0;
  }

  toad_value_t handle = toad_val_object();
  toad_value_t host_v = net_internal_make_string_value(env, srv->host, strlen(srv->host));
  toad_value_t url_v = net_internal_make_string_value(env, url_buf, (size_t)url_n);
  toad_value_t ws_v = net_internal_make_string_value(env, ws_url_buf, (size_t)ws_n);
  toad_map_set(&handle, "id", toad_val_int((int64_t)srv->id));
  toad_map_set(&handle, "host", host_v);
  toad_map_set(&handle, "port", toad_val_int((int64_t)srv->port));
  toad_map_set(&handle, "url", url_v);
  toad_map_set(&handle, "ws_url", ws_v);
  toad_value_destroy(&host_v);
  toad_value_destroy(&url_v);
  toad_value_destroy(&ws_v);
  return handle;
}

static net_http_server_t *srv_lookup_by_arg(net_ctx_t *ctx, const toad_value_t *arg,
                                            toad_env_t *env, const char *fn_name) {
  int64_t target_id = 0;
  if (toad_value_is_object_like(arg) && toad_map_has(arg, "id")) {
    toad_value_t id_v = toad_map_get(arg, "id");
    if (!srv_value_to_int64(&id_v, &target_id) || target_id <= 0) {
      char msg[128];
      snprintf(msg, sizeof(msg), "%s: invalid server handle id", fn_name);
      (void)srv_throw(env, msg);
      return NULL;
    }
  } else if (!srv_value_to_int64(arg, &target_id) || target_id <= 0) {
    char msg[128];
    snprintf(msg, sizeof(msg), "%s: expected server handle or positive integer id", fn_name);
    (void)srv_throw(env, msg);
    return NULL;
  }
  net_http_server_registry_t *reg = ctx->server_registry;
  if (!reg) return NULL;
  for (size_t i = 0; i < NET_SRV_MAX_SERVERS; ++i) {
    if (reg->servers[i] && reg->servers[i]->id == (uint32_t)target_id) {
      return reg->servers[i];
    }
  }
  return NULL;
}

static int srv_extract_peer_id(const toad_value_t *arg, uint32_t *out_id) {
  int64_t pid = 0;
  if (toad_value_is_object_like(arg) && toad_map_has(arg, "id")) {
    toad_value_t id_v = toad_map_get(arg, "id");
    if (!srv_value_to_int64(&id_v, &pid) || pid <= 0 || pid > (int64_t)UINT32_MAX) return 0;
  } else if (!srv_value_to_int64(arg, &pid) || pid <= 0 || pid > (int64_t)UINT32_MAX) {
    return 0;
  }
  *out_id = (uint32_t)pid;
  return 1;
}

static int srv_ws_copy_session(net_http_server_t *srv, uint32_t peer_id,
                               chttp_server_websocket_session *out_session) {
  int found = 0;
  sync_mutex_lock(&srv->lock);
  for (size_t i = 0; i < NET_SRV_MAX_WS_PEERS; ++i) {
    net_srv_ws_peer_t *p = srv->ws_peers[i];
    if (p && p->active && p->id == peer_id) {
      *out_session = p->session;
      found = 1;
      break;
    }
  }
  sync_mutex_unlock(&srv->lock);
  return found;
}

static toad_value_t fn_http_ws_send(size_t argc, toad_value_t *args, toad_env_t *env,
                                    void *user_data) {
  http_ud_t *ud = (http_ud_t *)user_data;
  if (!ud || !ud->ctx || !env) return toad_val_bool(0);
  if (argc != 3u) {
    return srv_throw(env, "http.ws_send: expected (server, peer_or_id, message)");
  }
  net_http_server_t *srv = srv_lookup_by_arg(ud->ctx, &args[0], env, "http.ws_send");
  if (env->flow == toad_FLOW_THROW) return net_internal_null_value();
  if (!srv) return toad_val_bool(0);

  uint32_t peer_id = 0u;
  if (!srv_extract_peer_id(&args[1], &peer_id)) {
    return srv_throw(env, "http.ws_send: invalid peer handle or id");
  }
  if (args[2].type != TOAD_VAL_STRING) {
    return srv_throw(env, "http.ws_send: message must be a string");
  }

  chttp_server_websocket_session session = {0};
  if (!srv_ws_copy_session(srv, peer_id, &session)) return toad_val_bool(0);

  int rc = chttp_server_websocket_send_text(
      &session, args[2].data.string.data ? args[2].data.string.data : "",
      args[2].data.string.len);
  return toad_val_bool(rc == SALTS_OK ? 1 : 0);
}

static toad_value_t fn_http_ws_close(size_t argc, toad_value_t *args, toad_env_t *env,
                                     void *user_data) {
  http_ud_t *ud = (http_ud_t *)user_data;
  if (!ud || !ud->ctx || !env) return toad_val_bool(0);
  if (argc < 2u || argc > 4u) {
    return srv_throw(env, "http.ws_close: expected (server, peer_or_id, code?, reason?)");
  }
  net_http_server_t *srv = srv_lookup_by_arg(ud->ctx, &args[0], env, "http.ws_close");
  if (env->flow == toad_FLOW_THROW) return net_internal_null_value();
  if (!srv) return toad_val_bool(0);

  uint32_t peer_id = 0u;
  if (!srv_extract_peer_id(&args[1], &peer_id)) {
    return srv_throw(env, "http.ws_close: invalid peer handle or id");
  }

  uint16_t code = 1000u;
  if (argc >= 3u && args[2].type != TOAD_VAL_NULL) {
    int64_t c = 0;
    if (!srv_value_to_int64(&args[2], &c) || c < 1000 || c > 4999) {
      return srv_throw(env, "http.ws_close: code must be an integer in 1000..4999");
    }
    code = (uint16_t)c;
  }

  const char *reason = NULL;
  size_t reason_len = 0u;
  if (argc >= 4u && args[3].type != TOAD_VAL_NULL) {
    if (args[3].type != TOAD_VAL_STRING) {
      return srv_throw(env, "http.ws_close: reason must be a string");
    }
    reason = args[3].data.string.data;
    reason_len = args[3].data.string.len;
  }

  chttp_server_websocket_session session = {0};
  if (!srv_ws_copy_session(srv, peer_id, &session)) return toad_val_bool(0);

  int rc = chttp_server_websocket_close(&session, code, reason, reason_len);
  return toad_val_bool(rc == SALTS_OK ? 1 : 0);
}

static toad_value_t fn_http_close(size_t argc, toad_value_t *args, toad_env_t *env,
                                  void *user_data) {
  http_ud_t *ud = (http_ud_t *)user_data;
  if (!ud || !ud->ctx || !env) return toad_val_bool(0);
  if (argc != 1u) {
    return srv_throw(env, "http.close: expected server handle or numeric server id");
  }

  int64_t target_id = 0;
  if (toad_value_is_object_like(&args[0]) && toad_map_has(&args[0], "id")) {
    toad_value_t id_v = toad_map_get(&args[0], "id");
    if (!srv_value_to_int64(&id_v, &target_id) || target_id <= 0) {
      return srv_throw(env, "http.close: invalid server handle id");
    }
  } else if (!srv_value_to_int64(&args[0], &target_id) || target_id <= 0) {
    return srv_throw(env, "http.close: expected server handle or positive integer id");
  }

  net_http_server_registry_t *reg = ud->ctx->server_registry;
  if (!reg) return toad_val_bool(0);

  for (size_t i = 0; i < NET_SRV_MAX_SERVERS; ++i) {
    if (reg->servers[i] && reg->servers[i]->id == (uint32_t)target_id) {
      net_http_server_t *srv = reg->servers[i];
      reg->servers[i] = NULL;
      net_http_server_free_struct(srv, 1);
      return toad_val_bool(1);
    }
  }
  return toad_val_bool(0);
}

void net_server_register_functions(toad_env_t *env, http_ud_t *ud) {
  if (!env || !ud) return;
  toad_env_register_func(env, "http.serve", fn_http_serve, ud);
  toad_env_register_func(env, "http.close", fn_http_close, ud);
  toad_env_register_func(env, "http.ws_send", fn_http_ws_send, ud);
  toad_env_register_func(env, "http.ws_close", fn_http_ws_close, ud);
}
