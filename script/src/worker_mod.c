#include "worker_mod.h"

#include "core/clock.h"
#include "file/fs.h"
#include "closure_analysis.h"
#include "host/internal.h"
#include "task.h"
#include "worker_codec.h"
#include <toad/engine.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  SCRIPT_WORKER_COUNT = 8,
  SCRIPT_WORKER_CAPACITY = 64,
  SCRIPT_WORKER_MAX_BYTES = 4 * 1024 * 1024,
  SCRIPT_WORKER_MAX_NODES = 4096,
  SCRIPT_WORKER_MAX_DEPTH = 32,
};

static const char worker_handle_type[] = "WorkerHandle";

int ts_worker_named_target(toad_env_t *env, const toad_node_t *call, const toad_node_t *arg,
                           size_t index, toad_value_t *out) {
  if (index > 1 || arg->type != TOAD_NODE_VARIABLE) return 0;
  int target = 0;
  if (call->type == TOAD_NODE_FUNCTION_CALL && call->data.function.name) {
    target = strcmp(call->data.function.name, index == 0 ? "worker.spawn" : "worker.map") == 0;
  } else if (call->type == TOAD_NODE_MEMBER_CALL && call->data.member_call.object &&
             call->data.member_call.object->type == TOAD_NODE_VARIABLE &&
             call->data.member_call.method && call->data.member_call.object->data.variable.name) {
    target = strcmp(call->data.member_call.object->data.variable.name, "worker") == 0 &&
             strcmp(call->data.member_call.method, index == 0 ? "spawn" : "map") == 0;
  }
  const char *name = arg->data.variable.name;
  if (!target || !name || toad_env_has(env, name)) return 0;

  for (toad_env_t *scope = env; scope; scope = scope->parent) {
    for (toad_func_t *func = scope->funcs; func; func = func->next) {
      if (func->name && strcmp(func->name, name) == 0) {
        if (!func->is_script || !func->data.script.body || func->owner_class) return 0;
        toad_value_t target = {.type = TOAD_VAL_FUNCTION};
        target.data.function.arg_params = func->data.script.arg_params;
        target.data.function.body = func->data.script.body;
        target.data.function.closure_env = func->closure_env;
        toad_func_set_meta(&target, func->data.script.arg_count, func->access_level, 0);
        *out = toad_value_retain(target);
        return 1;
      }
    }
  }
  return 0;
}

static toad_value_t worker_error(toad_env_t *env, const char *message) {
  toad_value_t value = {.type = TOAD_VAL_NULL};
  snprintf(env->error_msg, sizeof(env->error_msg), "%s", message);
  if (toad_value_copy_to_env(toad_val_str(vstr_from_cstr(message)), env, &value) == 0) {
    toad_value_destroy(&env->error_value);
    env->error_value = value;
    env->flow = toad_FLOW_THROW;
  }
  return toad_val_num(0);
}

int ts_worker_is_handle(toad_value_t value) {
  return value.type == TOAD_VAL_ENUM && value.data.enum_val.type_name &&
         value.data.enum_val.type_name_len == sizeof(worker_handle_type) - 1 &&
         memcmp(value.data.enum_val.type_name, worker_handle_type,
                sizeof(worker_handle_type) - 1) == 0;
}

static ts_host_value_limits_t worker_limits(toad_script_ctx_t *ctx) {
  size_t bytes = ctx->memory_policy.max_external_value_bytes;
  if (!bytes || bytes > SCRIPT_WORKER_MAX_BYTES) bytes = SCRIPT_WORKER_MAX_BYTES;
  return (ts_host_value_limits_t){SCRIPT_WORKER_MAX_DEPTH, SCRIPT_WORKER_MAX_NODES, bytes};
}

static toad_script_status_t worker_load_source(toad_script_ctx_t *ctx, vstr path, size_t limit,
                                              toad_script_string_view_t *source) {
  char name[SALTS_FS_MAX_PATH];
  char resolved[SALTS_FS_MAX_PATH];
  if (!path.data || !path.len || path.len >= sizeof(name) || memchr(path.data, '\0', path.len))
    return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  memcpy(name, path.data, path.len);
  name[path.len] = '\0';
  if (ts_resolve_script_path(ctx, name, resolved, sizeof(resolved)) != 0)
    return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  fs_stat_t st;
  if (fs_stat(resolved, &st) != 0 || !st.is_file) return TOAD_SCRIPT_STATUS_NOT_FOUND;
  if (st.size > limit) return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
  if (st.size > (uint64_t)SIZE_MAX - 1u) return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
  size_t capacity = (size_t)st.size + 1u;
  char *data = malloc(capacity);
  if (!data) return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  file_t file = fs_open(resolved, SALTS_FS_O_RDONLY, 0);
  if (file == SALTS_INVALID_FILE) {
    free(data);
    return TOAD_SCRIPT_STATUS_HOST_ERROR;
  }
  size_t size = 0;
  toad_script_status_t status = TOAD_SCRIPT_STATUS_OK;
  while (size < capacity) {
    int count = fs_read(file, data + size, capacity - size);
    if (count < 0) {
      status = TOAD_SCRIPT_STATUS_HOST_ERROR;
      break;
    }
    if (!count) break;
    size += (size_t)count;
  }
  if (fs_close(file) != 0 && status == TOAD_SCRIPT_STATUS_OK)
    status = TOAD_SCRIPT_STATUS_HOST_ERROR;
  if (status == TOAD_SCRIPT_STATUS_OK && size == capacity)
    status = TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
  if (status != TOAD_SCRIPT_STATUS_OK) {
    free(data);
    return status;
  }
  data[size] = '\0';
  *source = (toad_script_string_view_t){data, size};
  return TOAD_SCRIPT_STATUS_OK;
}

static int worker_positive_u32(toad_value_t value, uint32_t *out) {
  if (value.type == TOAD_VAL_INTEGER && value.data.integer > 0 && value.data.integer <= UINT32_MAX) {
    *out = (uint32_t)value.data.integer;
    return 1;
  }
  if (value.type == TOAD_VAL_NUMBER && value.data.number >= 1 &&
      value.data.number <= UINT32_MAX && (double)(uint32_t)value.data.number == value.data.number) {
    *out = (uint32_t)value.data.number;
    return 1;
  }
  return 0;
}

static int worker_options(toad_value_t options, ts_worker_request_t *request, size_t *chunk_size) {
  if (!toad_value_is_object_like(&options)) return 0;
  size_t known = 0;
  if (toad_map_has(&options, "mode")) {
    toad_value_t mode = toad_map_get(&options, "mode");
    if (mode.type != TOAD_VAL_STRING || !mode.data.string.data) return 0;
    if (mode.data.string.len == 3 && memcmp(mode.data.string.data, "jit", 3) == 0)
      request->mode = TOAD_SCRIPT_EXEC_JIT;
    else if (mode.data.string.len != 6 || memcmp(mode.data.string.data, "interp", 6) != 0)
      return 0;
    ++known;
  }
  if (toad_map_has(&options, "timeout_ms")) {
    uint32_t ms;
    if (!worker_positive_u32(toad_map_get(&options, "timeout_ms"), &ms)) return 0;
    uint64_t now = monotonic_ms();
    if (now > UINT64_MAX - ms) return 0;
    request->deadline_ms = now + ms;
    ++known;
  }
  if (chunk_size && toad_map_has(&options, "chunk_size")) {
    uint32_t size;
    if (!worker_positive_u32(toad_map_get(&options, "chunk_size"), &size)) return 0;
    *chunk_size = size;
    ++known;
  }
  return known == toad_map_count(&options);
}

static toad_script_status_t worker_submit_request(toad_script_ctx_t *ctx,
                                                  ts_worker_request_t *request,
                                                  const ts_host_value_limits_t *limits,
                                                  const ts_worker_map_options_t *map,
                                                  ts_worker_handle_t *handle) {
  if (atomic_load_explicit(&ctx->closing, memory_order_acquire))
    return TOAD_SCRIPT_STATUS_INVALID_STATE;
  request->max_payload_bytes = limits->max_bytes;
  request->max_instance_bytes = ctx->memory_policy.max_task_bytes;
  if (!ctx->worker_pool) {
    int cpus = cpu_count();
    size_t workers = cpus < 1 ? 1 : cpus > SCRIPT_WORKER_COUNT ? SCRIPT_WORKER_COUNT : (size_t)cpus;
    const ts_worker_pool_config_t config = {
        .workers = workers, .capacity = SCRIPT_WORKER_CAPACITY,
        .max_payload_bytes = SCRIPT_WORKER_MAX_BYTES,
        .max_value_nodes = limits->max_nodes, .max_value_depth = limits->max_depth,
    };
    toad_script_status_t status = ts_worker_pool_create(&config, &ctx->worker_pool);
    if (status != TOAD_SCRIPT_STATUS_OK) return status;
  }
  return map ? ts_worker_submit_map(ctx->worker_pool, request, map, handle)
             : ts_worker_submit(ctx->worker_pool, request, handle);
}

typedef struct {
  toad_node_t root;
  toad_node_t function;
  toad_node_t declaration;
  toad_node_t name;
  toad_node_t *statements[2];
  toad_node_t *export_args[1];
} worker_function_ast_t;

static const char *worker_function_name(toad_value_t target, toad_env_t *env) {
  for (toad_env_t *scope = env; scope; scope = scope->parent) {
    for (toad_func_t *func = scope->funcs; func; func = func->next) {
      if (func->is_script && func->data.script.body == target.data.function.body)
        return func->name;
    }
  }
  return "__worker_entry";
}

static const char *worker_function_request(toad_script_ctx_t *ctx, toad_env_t *env,
                                          toad_value_t target, worker_function_ast_t *ast,
                                          const ts_host_value_limits_t *limits,
                                          ts_worker_request_t *request) {
  size_t arg_count = toad_func_arg_count(target);
  if (!target.data.function.body || (target.flags & TOAD_FUNC_FLAG_PROMISE_SETTLER) ||
      target.data.function.owner_class || arg_count > 16)
    return "worker.spawn: expected an unbound script function with at most 16 arguments";
  for (size_t i = 0; i < arg_count; ++i) {
    const toad_node_t *param = target.data.function.arg_params[i];
    if (!param || param->type != TOAD_NODE_VARIABLE)
      return "worker.spawn: function parameters must be identifiers";
  }

  const char *name = worker_function_name(target, env);
  ast->function.type = TOAD_NODE_FUNCTION_DEFINITION;
  ast->function.data.func_def.name = (char *)name;
  ast->function.data.func_def.arg_params = target.data.function.arg_params;
  ast->function.data.func_def.arg_count = arg_count;
  ast->function.data.func_def.body = target.data.function.body;
  ast->name.type = TOAD_NODE_STRING;
  ast->name.data.string.value = vstr_from_cstr(name);
  ast->export_args[0] = &ast->name;
  ast->declaration.type = TOAD_NODE_FUNCTION_CALL;
  ast->declaration.data.function.name = "export";
  ast->declaration.data.function.args = ast->export_args;
  ast->declaration.data.function.arg_count = 1;
  ast->statements[0] = &ast->function;
  ast->statements[1] = &ast->declaration;
  ast->root.type = TOAD_NODE_BLOCK;
  ast->root.data.block.statements = ast->statements;
  ast->root.data.block.count = 2;
  if (!ts_worker_ast_fits(&ast->root, limits))
    return "worker.spawn: unsupported function syntax or exceeded AST transfer budget";

  ts_closure_analysis_t *analysis =
      ts_analyze_closure(target.data.function.body, target.data.function.arg_params,
                          arg_count, target.data.function.closure_env,
                          ctx->active_program ? ctx->active_program->root : NULL);
  if (!analysis) return "worker.spawn: unable to analyze function captures";
  int eligible = analysis->can_jit && !analysis->captured_count;
  ts_closure_analysis_free(analysis);
  if (!eligible) return "worker.spawn: captured variables and nested closures are unsupported";
  request->ast = &ast->root;
  request->entry = (toad_script_string_view_t){name, strlen(name)};
  return NULL;
}

static toad_value_t worker_handle_value(uint64_t ticket) {
  return toad_val_enum(vstr_from_cstr(worker_handle_type), (vstr){0}, (int64_t)ticket, 0);
}

static toad_value_t fn_worker_spawn(size_t count, toad_value_t *args, toad_env_t *env, void *data) {
  toad_script_ctx_t *ctx = data;
  ts_worker_request_t request = {0};
  request.mode = TOAD_SCRIPT_EXEC_INTERPRETER;
  if (count < 1 || count > 3 ||
      (args[0].type != TOAD_VAL_FUNCTION && !toad_value_is_object_like(&args[0])))
    return worker_error(env, "worker.spawn: expected a script function or module target");
  if (count == 3 && !worker_options(args[2], &request, NULL))
    return worker_error(env, "worker.spawn: expected mode ('interp' or 'jit') and/or a positive timeout_ms");
  if (count >= 2 && args[1].type != TOAD_VAL_LIST && args[1].type != TOAD_VAL_VECTOR &&
      args[1].type != TOAD_VAL_NULL)
    return worker_error(env, "worker.spawn: arguments must be a list or vector");
  ts_host_value_limits_t limits = worker_limits(ctx);
  worker_function_ast_t function = {0};
  toad_script_status_t status = TOAD_SCRIPT_STATUS_OK;
  if (args[0].type == TOAD_VAL_FUNCTION) {
    const char *error = worker_function_request(ctx, env, args[0], &function, &limits, &request);
    if (error) return worker_error(env, error);
  } else {
    toad_value_t module = toad_map_get(&args[0], "module");
    toad_value_t entry = toad_map_get(&args[0], "entry");
    if (module.type != TOAD_VAL_STRING || entry.type != TOAD_VAL_STRING || !entry.data.string.len)
      return worker_error(env, "worker.spawn: module and entry must be non-empty strings");
    request.entry = (toad_script_string_view_t){entry.data.string.data, entry.data.string.len};
    status = worker_load_source(ctx, module.data.string, limits.max_bytes, &request.source);
    if (status != TOAD_SCRIPT_STATUS_OK)
      return worker_error(env, "worker.spawn: unable to read module within the worker source budget");
  }

  mem_pool_t scratch;
  if (mem_init(&scratch, 0) != 0) {
    free((void *)request.source.data);
    return worker_error(env, "worker.spawn: unable to allocate argument storage");
  }
  if (count >= 2 && args[1].type != TOAD_VAL_NULL) {
    toad_script_value_view_t view;
    status = ts_host_view_from_engine(&scratch, &args[1], &limits, &view);
    if (status == TOAD_SCRIPT_STATUS_OK) request.arguments = view.as.array;
  }
  ts_worker_handle_t handle = {0};
  if (status == TOAD_SCRIPT_STATUS_OK)
    status = worker_submit_request(ctx, &request, &limits, NULL, &handle);
  mem_destroy(&scratch);
  free((void *)request.source.data);
  if (status != TOAD_SCRIPT_STATUS_OK) {
    char message[96];
    snprintf(message, sizeof(message), "worker.spawn: submission failed (status %d)", (int)status);
    return worker_error(env, message);
  }
  return worker_handle_value(handle.generation);
}

static toad_value_t fn_worker_map(size_t count, toad_value_t *args, toad_env_t *env, void *data) {
  toad_script_ctx_t *ctx = data;
  ts_worker_request_t request = {.mode = TOAD_SCRIPT_EXEC_INTERPRETER};
  ts_worker_map_options_t map = {0};
  if (count < 2 || count > 3 ||
      (args[0].type != TOAD_VAL_LIST && args[0].type != TOAD_VAL_VECTOR) ||
      args[1].type != TOAD_VAL_FUNCTION || toad_func_arg_count(args[1]) != 1)
    return worker_error(env, "worker.map: expected a list or vector and a single-argument script function");
  if (count == 3 && !worker_options(args[2], &request, &map.chunk_size))
    return worker_error(env, "worker.map: invalid mode, timeout_ms or chunk_size");

  ts_host_value_limits_t limits = worker_limits(ctx);
  worker_function_ast_t function = {0};
  const char *error = worker_function_request(ctx, env, args[1], &function, &limits, &request);
  if (error) return worker_error(env, error);
  mem_pool_t scratch;
  if (mem_init(&scratch, 0) != 0) return worker_error(env, "worker.map: unable to allocate argument storage");
  toad_script_status_t status = TOAD_SCRIPT_STATUS_OK;
  if (args[0].type == TOAD_VAL_VECTOR) {
    map.numeric_items = args[0].data.vector.data;
    map.numeric_count = args[0].data.vector.size;
  } else {
    toad_script_value_view_t view;
    status = ts_host_view_from_engine(&scratch, &args[0], &limits, &view);
    if (status == TOAD_SCRIPT_STATUS_OK) request.arguments = view.as.array;
  }
  ts_worker_handle_t handle = {0};
  if (status == TOAD_SCRIPT_STATUS_OK)
    status = worker_submit_request(ctx, &request, &limits, &map, &handle);
  mem_destroy(&scratch);
  if (status != TOAD_SCRIPT_STATUS_OK) {
    char message[96];
    snprintf(message, sizeof(message), "worker.map: submission failed (status %d)", (int)status);
    return worker_error(env, message);
  }
  return worker_handle_value(handle.generation);
}

static toad_script_status_t worker_join_request(toad_script_ctx_t *ctx, ts_worker_handle_t handle,
                                                ts_worker_result_t *result) {
  if (coro_executor_current() != ctx->executor)
    return ts_worker_join(ctx->worker_pool, handle, result);
  if (ts_task_execution_env(ctx) == &ctx->env)
    return TOAD_SCRIPT_STATUS_UNSUPPORTED_BACKEND_SEMANTIC;
  coro_executor_await_t await;
  if (coro_executor_await_begin(&await) != SALTS_OK) return TOAD_SCRIPT_STATUS_INVALID_STATE;
  toad_script_status_t status =
      ts_worker_await_begin(ctx->worker_pool, handle, ctx->executor, await);
  if (status != TOAD_SCRIPT_STATUS_OK) {
    (void)coro_executor_await_abort(await);
    return status;
  }
  int completed = 0;
  int rc = ts_task_wait_await(ctx, await, &completed);
  int success = rc == SALTS_OK && completed == SALTS_OK;
  status = ts_worker_await_finish(ctx->worker_pool, handle, await, success ? result : NULL);
  if (!success) return TOAD_SCRIPT_STATUS_INTERRUPTED;
  return status;
}

static int worker_get_handle(toad_script_ctx_t *ctx, toad_value_t value, ts_worker_handle_t *out) {
  return ts_worker_is_handle(value) && value.data.enum_val.value > 0 &&
         ts_worker_find(ctx->worker_pool, (uint64_t)value.data.enum_val.value, out) ==
             TOAD_SCRIPT_STATUS_OK;
}

toad_value_t ts_worker_join_value(toad_script_ctx_t *ctx, toad_env_t *env, toad_value_t value) {
  ts_worker_handle_t handle;
  if (!worker_get_handle(ctx, value, &handle))
    return worker_error(env, "worker.join: unknown or consumed WorkerHandle");

  ts_worker_result_t result = {0};
  toad_script_status_t status = worker_join_request(ctx, handle, &result);
  if (status == TOAD_SCRIPT_STATUS_UNSUPPORTED_BACKEND_SEMANTIC)
    return worker_error(env, "worker.join: use task.spawn to await from an executor callback");
  if (status != TOAD_SCRIPT_STATUS_OK)
    return worker_error(env, status == TOAD_SCRIPT_STATUS_INTERRUPTED
                             ? "worker.join: interrupted" : "worker.join: handle is already being joined");
  if (result.status != TOAD_SCRIPT_STATUS_OK) {
    char message[360];
    if (result.line) {
      snprintf(message, sizeof(message), "worker.join: line %u, col %u: %s", result.line,
               result.column, result.message);
    } else {
      snprintf(message, sizeof(message), "worker.join: %s", result.message);
    }
    ts_worker_result_dispose(&result);
    return worker_error(env, message);
  }
  toad_script_value_view_t view;
  toad_value_t converted;
  ts_host_value_limits_t limits = worker_limits(ctx);
  status = ts_worker_result_get_value(&result, &view);
  if (status == TOAD_SCRIPT_STATUS_OK)
    status = ts_host_value_from_view_in_env(env, &view, &limits, &converted);
  ts_worker_result_dispose(&result);
  return status == TOAD_SCRIPT_STATUS_OK ? converted
      : worker_error(env, "worker.join: result does not fit the receiving value budget");
}

static toad_value_t fn_worker_join(size_t count, toad_value_t *args, toad_env_t *env, void *data) {
  if (count != 1) return worker_error(env, "worker.join: expected one WorkerHandle");
  return ts_worker_join_value(data, env, args[0]);
}

static toad_value_t fn_worker_join_all(size_t count, toad_value_t *args, toad_env_t *env, void *data) {
  toad_script_ctx_t *ctx = data;
  if (count != 1 || args[0].type != TOAD_VAL_LIST ||
      args[0].data.list.count > SCRIPT_WORKER_CAPACITY)
    return worker_error(env, "worker.join_all: expected a bounded list of WorkerHandle values");
  const size_t count_handles = args[0].data.list.count;
  int64_t tickets[SCRIPT_WORKER_CAPACITY];
  for (size_t i = 0; i < count_handles; ++i) {
    toad_value_t current = args[0].data.list.items[i];
    ts_worker_handle_t unused;
    if (!worker_get_handle(ctx, current, &unused))
      return worker_error(env, "worker.join_all: unknown or consumed WorkerHandle");
    for (size_t j = 0; j < i; ++j) {
      if (tickets[j] == current.data.enum_val.value)
        return worker_error(env, "worker.join_all: duplicate WorkerHandle");
    }
    tickets[i] = current.data.enum_val.value;
  }
  toad_value_t list = toad_val_list_empty();
  for (size_t i = 0; i < count_handles; ++i) {
    toad_value_t handle = worker_handle_value((uint64_t)tickets[i]);
    toad_value_t value = ts_worker_join_value(ctx, env, handle);
    int failed = env->flow != toad_FLOW_NORMAL || env->aborted;
    int appended = !failed && toad_list_push(&list, value) == 0;
    toad_value_destroy(&value);
    if (!appended) {
      toad_value_destroy(&list);
      return failed ? toad_val_num(0) : worker_error(env, "worker.join_all: unable to build results");
    }
  }
  return list;
}

static toad_value_t fn_worker_cancel(size_t count, toad_value_t *args, toad_env_t *env, void *data) {
  toad_script_ctx_t *ctx = data;
  ts_worker_handle_t handle;
  int requested = 0;
  if (count != 1 || !worker_get_handle(ctx, args[0], &handle) ||
      ts_worker_cancel(ctx->worker_pool, handle, &requested) != TOAD_SCRIPT_STATUS_OK)
    return worker_error(env, "worker.cancel: expected a live WorkerHandle");
  return toad_val_bool(requested);
}

static toad_value_t fn_await(size_t count, toad_value_t *args, toad_env_t *env, void *data) {
  if (count != 1) return worker_error(env, "await: expected one value");
  return ts_script_await_value(data, env, args[0]);
}

void ts_worker_register_functions(toad_script_ctx_t *ctx) {
  toad_env_register_func(&ctx->env, "worker.spawn", fn_worker_spawn, ctx);
  toad_env_register_func(&ctx->env, "worker.map", fn_worker_map, ctx);
  toad_env_register_func(&ctx->env, "worker.join", fn_worker_join, ctx);
  toad_env_register_func(&ctx->env, "worker.join_all", fn_worker_join_all, ctx);
  toad_env_register_func(&ctx->env, "worker.cancel", fn_worker_cancel, ctx);
  toad_env_register_func(&ctx->env, "await", fn_await, ctx);
}
