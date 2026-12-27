/**
 * @file net_ctx.h
 * @brief Net plugin context — HTTP client lifecycle.
 */
#ifndef NET_CTX_H
#define NET_CTX_H

#include <toad/engine.h>
#include "memory/buffer.h"
#include <http_client/http.h>

#include <string.h>
#include <stdlib.h>
#include <stdint.h>

#define NET_WS_TASK_CONNECTION_CAPACITY 256

typedef struct net_ws_task_connection_s {
    const void                *owner;
    chttp_websocket_client    *client;
} net_ws_task_connection_t;

typedef struct net_async_driver_s net_async_driver_t;
typedef struct net_http_server_registry_s net_http_server_registry_t;
typedef struct net_ws_async_registry_s net_ws_async_registry_t;

typedef struct net_ctx_s {
    /* CHTTP is sequential and caller-driven. The context owns its one
     * requests client, bounded WebSocket clients, lazy async HTTP driver,
     * bounded async HTTP server registry, and bounded async WebSocket registry. */
    chttp_client *client;
    chttp_websocket_client *ws_client;
    net_async_driver_t *async_driver;
    net_http_server_registry_t *server_registry;
    net_ws_async_registry_t *ws_async_registry;
    net_ws_task_connection_t ws_task_connections[NET_WS_TASK_CONNECTION_CAPACITY];
    size_t ws_task_connection_count;
    char           error_msg[256];
} net_ctx_t;

typedef struct {
    net_ctx_t     *ctx;
    toad_env_t  *env;
    mem_pool_t *scratch;
} http_ud_t;

#define NET_ZERO ((toad_value_t){TOAD_VAL_NUMBER, .data.number = 0.0})

chttp_client *net_ctx_ensure_client(net_ctx_t *ctx);

static inline char *net_arena_cstr(mem_pool_t *a, vstr sv) {
    if (!a || sv.len == SIZE_MAX || (!sv.data && sv.len != 0u)) return NULL;
    char *buf = mem_alloc(a, sv.len + 1);
    if (buf) {
        if (sv.len != 0u) memcpy(buf, sv.data, sv.len);
        buf[sv.len] = '\0';
    }
    return buf;
}

void *net_ctx_create(void);
void net_ctx_destroy(void *ctx);
void net_load(void *ctx, void *env, void *scratch);

#endif /* NET_CTX_H */
