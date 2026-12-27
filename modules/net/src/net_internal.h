#ifndef NET_INTERNAL_H
#define NET_INTERNAL_H

#include "net_ctx.h"
#include <json_parser.h>

typedef struct net_http_request_config_s {
  chttp_protocol protocol;
  uint32_t timeout_ms;
  chttp_header *headers;
  size_t header_count;
  const char *basic_user;
  const char *basic_pass;
  const char *bearer_token;
} net_http_request_config_t;

typedef struct net_http_uri_s {
  char *connection_uri;
  char *authority;
  char *target;
} net_http_uri_t;

native_io_backend_kind net_internal_io_backend(void);
toad_value_t net_internal_null_value(void);
toad_value_t net_internal_make_string_value(toad_env_t *env, const char *data, size_t len);
toad_value_t net_internal_json_to_toad_value(toad_env_t *env, const json_value_t *value);
int net_internal_parse_request_options(http_ud_t *ud, const toad_value_t *options,
                                       net_http_request_config_t *config);
int net_internal_http_uri_parse(mem_pool_t *scratch, const char *url, net_http_uri_t *out);
int net_internal_append_authorization(http_ud_t *ud, net_http_request_config_t *config);

void net_async_driver_destroy(net_async_driver_t *driver);
void net_async_register_functions(toad_env_t *env, http_ud_t *ud);

void net_server_registry_destroy(net_http_server_registry_t *registry);
void net_server_register_functions(toad_env_t *env, http_ud_t *ud);

void net_ws_async_registry_destroy(net_ws_async_registry_t *registry);
void net_ws_async_register_functions(toad_env_t *env, http_ud_t *ud);

#endif /* NET_INTERNAL_H */
