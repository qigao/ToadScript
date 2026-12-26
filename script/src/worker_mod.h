#ifndef TOAD_SCRIPT_WORKER_MOD_H
#define TOAD_SCRIPT_WORKER_MOD_H

#include "internal.h"
#include "worker_pool.h"

void ts_worker_register_functions(toad_script_ctx_t *ctx);
int ts_worker_named_target(toad_env_t *env, const toad_node_t *call, const toad_node_t *arg,
                           size_t index, toad_value_t *out);
int ts_worker_is_handle(toad_value_t value);
int ts_worker_extract_handle(toad_script_ctx_t *ctx, toad_value_t value, ts_worker_handle_t *out);
toad_value_t ts_worker_convert_result(toad_script_ctx_t *ctx, toad_env_t *env,
                                      ts_worker_result_t *result);
toad_value_t ts_worker_join_value(toad_script_ctx_t *ctx, toad_env_t *env, toad_value_t handle);
toad_value_t ts_script_await_value(toad_script_ctx_t *ctx, toad_env_t *env, toad_value_t value);

#endif
