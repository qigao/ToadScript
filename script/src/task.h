#ifndef TOAD_SCRIPT_TASK_H
#define TOAD_SCRIPT_TASK_H

#include "internal.h"

enum { TS_TASK_DEFAULT_CAPACITY = 64 };

typedef void (*ts_task_completion_fn)(toad_script_ctx_t *ctx, int cancelled,
                                      const char *error, void *arg);

int ts_task_scheduler_init(toad_script_ctx_t *ctx, size_t capacity);
void ts_task_scheduler_shutdown(toad_script_ctx_t *ctx);
void ts_task_scheduler_destroy(toad_script_ctx_t *ctx);
void ts_task_flush_ready(toad_script_ctx_t *ctx);
int ts_task_register_functions(toad_script_ctx_t *ctx);
int ts_async_is_handle(toad_value_t value);
toad_value_t ts_async_await(toad_script_ctx_t *ctx, toad_env_t *env, toad_value_t handle);
int ts_task_wait_await(toad_script_ctx_t *ctx, coro_executor_await_t await, int *status);
int ts_task_spawn_managed(toad_script_ctx_t *ctx, toad_value_t callback,
                          ts_task_completion_fn completion, void *completion_arg,
                          int64_t *id_out);
int ts_task_cancel_managed(toad_script_ctx_t *ctx, int64_t id);
size_t ts_task_scheduler_capacity(toad_script_ctx_t *ctx);

#endif /* TOAD_SCRIPT_TASK_H */
