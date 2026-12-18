/**
 * @file ast_exec.c
 * @brief Native AST execution backend for the Toad script runtime.
 *
 * The script layer executes parsed Toad ASTs directly with the engine
 * evaluator. Compiled scripts are retained ASTs tracked by the context so
 * functions and closures defined by one run remain callable by later runs.
 */
#include "internal.h"
#include "graph/cflow_runtime.h"
#include "task.h"
#include "worker_mod.h"
#include <toad/engine.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/time.h>
#endif

static uint64_t ts_ast_time_us(void) {
#ifdef _WIN32
  LARGE_INTEGER freq, counter;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&counter);
  return (uint64_t)((counter.QuadPart * 1000000ULL) / freq.QuadPart);
#else
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
#endif
}

double ts_ast_numeric_value(toad_value_t value) {
  if (value.type == TOAD_VAL_INTEGER) return (double)value.data.integer;
  if (value.type == TOAD_VAL_NUMBER) return value.data.number;
  if (value.type == TOAD_VAL_BOOL) return value.data.boolean ? 1.0 : 0.0;
  return 0.0;
}

static toad_value_t ts_ast_cflow_fail(toad_script_ctx_t *ctx, toad_env_t *env,
                                      const char *message, int *handled) {
  const char *text = (message && message[0]) ? message : "CFlow stream execution failed";
  env->aborted = 1;
  snprintf(env->error_msg, sizeof(env->error_msg), "%s", text);
  if (ctx->error_code == TOAD_SCRIPT_ERROR_NONE) ctx->error_code = TOAD_SCRIPT_ERROR_RUNTIME;
  if (ctx->error_msg[0] == '\0') snprintf(ctx->error_msg, sizeof(ctx->error_msg), "%s", text);
  *handled = 1;
  return toad_val_num(0.0);
}

/* Only explicit stream pipelines use the CFlow fast path; ordinary pipe
 * primitives (filter/map over vectors) keep the legacy engine semantics. */
static int ts_ast_is_stream_expr(const toad_node_t *node, const toad_env_t *env,
                                 unsigned depth) {
  if (!node || depth > 64u) return 0;
  if (node->type == TOAD_NODE_VARIABLE) {
    if (env && node->data.variable.name) {
      toad_value_t value = toad_env_get((toad_env_t *)env, node->data.variable.name);
      return toad_value_is_object_like(&value) && toad_map_has(&value, "__ts_stream_kind");
    }
    return 0;
  }
  if (node->type == TOAD_NODE_FUNCTION_CALL) {
    if (node->data.function.name &&
        strncmp(node->data.function.name, "stream.", 7u) == 0)
      return 1;
    for (size_t i = 0; i < node->data.function.arg_count; ++i)
      if (ts_ast_is_stream_expr(node->data.function.args[i], env, depth + 1u)) return 1;
    return 0;
  }
  if (node->type == TOAD_NODE_MEMBER_CALL) {
    const toad_node_t *object = node->data.member_call.object;
    if (node->data.member_call.method &&
        strcmp(node->data.member_call.method, "stream") == 0)
      return 1;
    if (object && object->type == TOAD_NODE_VARIABLE &&
        object->data.variable.name &&
        strcmp(object->data.variable.name, "stream") == 0)
      return 1;
    if (ts_ast_is_stream_expr(object, env, depth + 1u)) return 1;
    for (size_t i = 0; i < node->data.member_call.arg_count; ++i)
      if (ts_ast_is_stream_expr(node->data.member_call.args[i], env, depth + 1u)) return 1;
    return 0;
  }
  if (node->type == TOAD_NODE_BINARY_OP)
    return ts_ast_is_stream_expr(node->data.binary.left, env, depth + 1u) ||
           ts_ast_is_stream_expr(node->data.binary.right, env, depth + 1u);
  return 0;
}

/* Statement/expression fast path used by the engine AST evaluator: admitted
 * CFlow stream pipelines run through the CFlow runtime before the legacy
 * evaluator handles them, preserving eager materialization and error rules. */
static toad_value_t ts_ast_try_cflow_expr(const toad_node_t *node, toad_env_t *env,
                                          int *handled) {
  toad_script_ctx_t *ctx = env ? (toad_script_ctx_t *)env->try_fast_expr_user_data : NULL;
  char cflow_error[256] = {0};
  toad_value_t result = {.type = TOAD_VAL_NULL};
  ts_cflow_runtime_status_t status;
  *handled = 0;
  if (!ctx || !node || !env) return toad_val_num(0.0);

  if (node->type == TOAD_NODE_ASSIGNMENT || node->type == TOAD_NODE_CONSTANT_DECL) {
    const toad_node_t *rhs = node->data.assignment.value;
    const char *name = node->data.assignment.name;
    if (!rhs || !name) return toad_val_num(0.0);
    if (!ts_ast_is_stream_expr(rhs, env, 0u)) return toad_val_num(0.0);
    status = ts_cflow_runtime_try_scalar_terminal(ctx, rhs, &result, cflow_error,
                                                  sizeof(cflow_error));
    if (status == TS_CFLOW_RUNTIME_NOT_APPLICABLE)
      status = ts_cflow_runtime_try_materialized_stream(ctx, rhs, &result, cflow_error,
                                                        sizeof(cflow_error));
    if (status == TS_CFLOW_RUNTIME_NOT_APPLICABLE) return toad_val_num(0.0);
    if (status == TS_CFLOW_RUNTIME_ERROR)
      return ts_ast_cflow_fail(ctx, env, cflow_error, handled);
    if (node->type == TOAD_NODE_CONSTANT_DECL)
      toad_env_set_constant(env, name, result);
    else
      toad_env_set(env, name, result);
    *handled = 1;
    return toad_env_get(env, name);
  }

  if (node->type == TOAD_NODE_MEMBER_CALL || node->type == TOAD_NODE_FUNCTION_CALL) {
    if (!ts_ast_is_stream_expr(node, env, 0u)) return toad_val_num(0.0);
    status = ts_cflow_runtime_try_scalar_terminal(ctx, node, &result, cflow_error,
                                                  sizeof(cflow_error));
    if (status == TS_CFLOW_RUNTIME_NOT_APPLICABLE) return toad_val_num(0.0);
    if (status == TS_CFLOW_RUNTIME_ERROR)
      return ts_ast_cflow_fail(ctx, env, cflow_error, handled);
    *handled = 1;
    return result;
  }
  return toad_val_num(0.0);
}

void ts_ast_install_fast_expr_hook(toad_env_t *env, toad_script_ctx_t *ctx) {
  if (!env) return;
  env->try_fast_expr = ts_ast_try_cflow_expr;
  env->try_fast_expr_user_data = ctx;
}

toad_value_t ts_script_await_value(toad_script_ctx_t *ctx, toad_env_t *env,
                                   toad_value_t value) {
  if (ts_async_is_handle(value)) return ts_async_await(ctx, env, value);
  if (ts_worker_is_handle(value)) return ts_worker_join_value(ctx, env, value);
  return toad_value_retain(value);
}

/* The context retains every compiled script AST for as long as its script
 * functions and closures can reference those nodes. */
static int ts_ast_track_compiled(toad_script_ctx_t *ctx, toad_node_t *ast) {
  if (!ctx || !ast) return 0;
  for (size_t i = 0; i < ctx->compiled_ast_count; ++i) {
    if (ctx->compiled_asts[i] == ast) return 1;
  }
  if (ctx->compiled_ast_count >= ctx->compiled_ast_capacity) {
    size_t new_cap = ctx->compiled_ast_capacity == 0 ? 16 : ctx->compiled_ast_capacity * 2;
    toad_node_t **new_asts =
        (toad_node_t **)realloc(ctx->compiled_asts, new_cap * sizeof(toad_node_t *));
    if (!new_asts) return 0;
    ctx->compiled_asts = new_asts;
    ctx->compiled_ast_capacity = new_cap;
  }
  ctx->compiled_asts[ctx->compiled_ast_count++] = ast;
  return 1;
}

static void ts_ast_reset_env_state(toad_script_ctx_t *ctx) {
  toad_env_t *env = &ctx->env;
  env->aborted = 0;
  env->flow = toad_FLOW_NORMAL;
  env->curr_nodes = 0;
  env->curr_loop_iterations = 0;
  env->curr_recursion = 0;
  env->last_line = 0;
  env->last_column = 0;
  env->error_line = 0;
  env->error_column = 0;
  env->error_msg[0] = '\0';
}

static int ts_ast_finish_env_state(toad_script_ctx_t *ctx) {
  toad_env_t *env = &ctx->env;
  if (!env->aborted && env->flow != toad_FLOW_THROW) return 0;
  if (ctx->error_code == TOAD_SCRIPT_ERROR_NONE) ctx->error_code = TOAD_SCRIPT_ERROR_RUNTIME;
  if (ctx->error_msg[0] == '\0') {
    const char *msg = env->error_msg[0] ? env->error_msg : "script runtime error";
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "%s", msg);
  }
  return -1;
}

static int ts_ast_compile_prepared_locked(toad_script_ctx_t *ctx, const char *script,
                                          toad_node_t *provided_ast) {
  uint64_t start_time = 0;
  toad_node_t *ast = provided_ast;

  if (!ctx) return -1;
  if (ctx->memory_exhausted) {
    ctx->error_code = TOAD_SCRIPT_ERROR_STATE;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg),
             "memory policy: context is exhausted and must be recreated");
    return -1;
  }
  ctx->error_code = TOAD_SCRIPT_ERROR_NONE;
  ctx->error_msg[0] = '\0';
  if (!ast && !script) {
    ctx->error_code = TOAD_SCRIPT_ERROR_ARGUMENT;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "compile error: script is NULL");
    return -1;
  }
  if (ctx->jit_stats_enabled) start_time = ts_ast_time_us();

  if (!ast) {
    if (ts_script_prepare_expr(ctx, script) != 0) return -1;
    ast = ctx->expr;
  }
  if (!ast) {
    ctx->error_code = TOAD_SCRIPT_ERROR_ARGUMENT;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "compile error: script is NULL");
    return -1;
  }
  if (toad_validate(ast, &ctx->env, ctx->error_msg, sizeof(ctx->error_msg)) != 0) {
    ctx->error_code = TOAD_SCRIPT_ERROR_VALIDATE;
    return -1;
  }
  if (!ts_ast_track_compiled(ctx, ast)) {
    ctx->error_code = TOAD_SCRIPT_ERROR_OOM;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "compile error: out of memory");
    return -1;
  }
  if (ctx->expr == ast) ctx->expr_in_compiled_asts = 1;
  ctx->prepared_ast = ast;
  if (ctx->jit_stats_enabled) {
    ctx->jit_stats.compile_count++;
    ctx->jit_stats.total_compile_time_us += ts_ast_time_us() - start_time;
  }
  return 0;
}

static int ts_ast_run_prepared_locked(toad_script_ctx_t *ctx, toad_value_t *out_value) {
  toad_value_t result;
  int rc;

  if (!ctx->prepared_ast) {
    ctx->error_code = TOAD_SCRIPT_ERROR_STATE;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "exec error: no compiled module");
    return -1;
  }
  ts_ast_reset_env_state(ctx);
  result = toad_eval(ctx->prepared_ast, &ctx->env);
  rc = ts_ast_finish_env_state(ctx);
  if (out_value) {
    *out_value = result;
  } else {
    toad_value_destroy(&result);
  }
  return rc;
}

int ts_ast_run_script_value(toad_script_ctx_t *ctx, const char *script,
                            toad_value_t *out_value) {
  if (!ctx) return -1;
  if (out_value) out_value->type = TOAD_VAL_NULL;
  if (ctx->memory_exhausted) {
    ctx->error_code = TOAD_SCRIPT_ERROR_STATE;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg),
             "memory policy: context is exhausted and must be recreated");
    return -1;
  }
  ctx->error_code = TOAD_SCRIPT_ERROR_NONE;
  ctx->error_msg[0] = '\0';
  if (!script) {
    ctx->error_code = TOAD_SCRIPT_ERROR_ARGUMENT;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "script is NULL");
    return -1;
  }
  if (ts_ast_compile_prepared_locked(ctx, script, NULL) != 0) return -1;
  return ts_ast_run_prepared_locked(ctx, out_value);
}

TOAD_SCRIPT_C_API int toad_script_run_ast(toad_script_ctx_t *ctx, const char *script) {
  int rc;
  if (!ctx) return -1;
  ts_env_lock(ctx);
  rc = ctx->waiting_for_async ? -1 : ts_ast_run_script_value(ctx, script, NULL);
  ts_env_unlock(ctx);
  return rc;
}

/* Internal compile/execute API used by the REPL and behavioral tests. */
static int ts_ast_compile_entry(toad_script_ctx_t *ctx, const char *script,
                                toad_node_t *provided_ast) {
  int rc;
  if (!ctx) return -1;
  ts_env_lock(ctx);
  rc = ctx->waiting_for_async ? -1
                              : ts_ast_compile_prepared_locked(ctx, script, provided_ast);
  ts_env_unlock(ctx);
  return rc;
}

TOAD_SCRIPT_C_API int toad_script_compile_ast(toad_script_ctx_t *ctx, const char *script) {
  return ts_ast_compile_entry(ctx, script, NULL);
}

TOAD_SCRIPT_C_API int toad_script_compile_ast_node(toad_script_ctx_t *ctx, toad_node_t *ast,
                                                    const char *script) {
  return ts_ast_compile_entry(ctx, script, ast);
}

static int ts_ast_exec_entry(toad_script_ctx_t *ctx, double *result_out) {
  toad_value_t result = {.type = TOAD_VAL_NULL};
  int rc;
  if (!ctx) return -1;
  ts_env_lock(ctx);
  if (ctx->waiting_for_async) {
    ts_env_unlock(ctx);
    return -1;
  }
  ctx->error_code = TOAD_SCRIPT_ERROR_NONE;
  ctx->error_msg[0] = '\0';
  rc = ts_ast_run_prepared_locked(ctx, result_out ? &result : NULL);
  if (rc == 0 && result_out) {
    *result_out = ts_ast_numeric_value(result);
    toad_value_destroy(&result);
  }
  ts_env_unlock(ctx);
  return rc;
}

TOAD_SCRIPT_C_API int toad_script_exec_ast(toad_script_ctx_t *ctx) {
  return ts_ast_exec_entry(ctx, NULL);
}

TOAD_SCRIPT_C_API int toad_script_exec_ast_result(toad_script_ctx_t *ctx,
                                                   double *result_out) {
  return ts_ast_exec_entry(ctx, result_out);
}

static uint64_t ts_ast_hash_script(const char *s) {
  uint64_t h = 0xcbf29ce484222325ULL;
  size_t len = 0;
  for (; *s; s++, len++) {
    h ^= (uint8_t)*s;
    h *= 0x100000001b3ULL;
  }
  h ^= len;
  return h;
}

TOAD_SCRIPT_C_API int toad_script_run_jit(toad_script_ctx_t *ctx, const char *script) {
  uint64_t exec_start_time = 0;
  uint64_t hash;
  uint32_t slot;
  uint64_t env_epoch;
  int result;

  if (!ctx) return -1;
  if (atomic_load_explicit(&ctx->closing, memory_order_acquire)) return -1;
  ts_env_lock(ctx);
  if (ctx->waiting_for_async) {
    ts_env_unlock(ctx);
    return -1;
  }
  if (ctx->memory_exhausted) {
    ctx->error_code = TOAD_SCRIPT_ERROR_STATE;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg),
             "memory policy: context is exhausted and must be recreated");
    ts_env_unlock(ctx);
    return -1;
  }
  ctx->error_code = TOAD_SCRIPT_ERROR_NONE;
  ctx->error_msg[0] = '\0';
  if (!script) {
    ctx->error_code = TOAD_SCRIPT_ERROR_ARGUMENT;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "run error: script is NULL");
    ts_env_unlock(ctx);
    return -1;
  }

  hash = ts_ast_hash_script(script);
  slot = (uint32_t)(hash % TS_JIT_CACHE_SIZE);
  env_epoch = ctx->env.structure_epoch;
  if (ctx->jit_cache[slot].hash == hash && ctx->jit_cache[slot].env_epoch == env_epoch &&
      ctx->jit_cache[slot].script && strcmp(ctx->jit_cache[slot].script, script) == 0 &&
      ctx->jit_cache[slot].fn_ptr) {
    ctx->jit_cache[slot].access_count++;
    if (ctx->jit_stats_enabled) ctx->jit_stats.cache_hit_count++;
    ctx->prepared_ast = (toad_node_t *)ctx->jit_cache[slot].fn_ptr;
  } else {
    if (ctx->jit_stats_enabled) ctx->jit_stats.cache_miss_count++;
    if (ts_ast_compile_prepared_locked(ctx, script, NULL) != 0) {
      ts_env_unlock(ctx);
      return -1;
    }
    free(ctx->jit_cache[slot].script);
    ctx->jit_cache[slot].script = strdup(script);
    if (!ctx->jit_cache[slot].script) {
      ctx->jit_cache[slot].hash = 0;
      ctx->jit_cache[slot].env_epoch = 0;
      ctx->jit_cache[slot].fn_ptr = NULL;
      ctx->jit_cache[slot].access_count = 0;
      ctx->error_code = TOAD_SCRIPT_ERROR_OOM;
      snprintf(ctx->error_msg, sizeof(ctx->error_msg), "out of memory");
      ts_env_unlock(ctx);
      return -1;
    }
    ctx->jit_cache[slot].hash = hash;
    ctx->jit_cache[slot].env_epoch = env_epoch;
    ctx->jit_cache[slot].fn_ptr = ctx->prepared_ast;
    ctx->jit_cache[slot].access_count = 1;
  }

  if (ctx->jit_stats_enabled) {
    ctx->jit_stats.exec_count++;
    exec_start_time = ts_ast_time_us();
  }
  result = ts_ast_run_prepared_locked(ctx, NULL);
  if (ctx->jit_stats_enabled) {
    ctx->jit_stats.total_exec_time_us += ts_ast_time_us() - exec_start_time;
  }
  result = ts_memory_finish_run(ctx, result);
  ts_env_unlock(ctx);
  return result;
}



