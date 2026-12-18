#include "cflow_ast_kernel.h"
#include "../internal.h"

#include <toad/engine.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct ts_cflow_ast_kernel_s {
  toad_script_ctx_t *runtime_ctx; /* borrowed; context must outlive binding */
  const toad_node_t *lambda;
  ts_cmeta_lambda_role_t role;
};

_Static_assert(sizeof(ts_cflow_ast_kernel_t *) <= CMETA_CAPTURE_INLINE,
               "AST kernel owner pointer must fit CMeta inline capture");

static int ts_cflow_ast_kernel_eval(ts_cflow_ast_kernel_t *kernel, double input,
                                    double right, double *out_result) {
  const toad_node_t *lambda = kernel ? kernel->lambda : NULL;
  toad_env_t local;
  toad_value_t values[2];
  size_t argc;

  if (!kernel || !kernel->runtime_ctx || !lambda ||
      lambda->type != TOAD_NODE_FUNCTION_EXPRESSION || !out_result)
    return 0;
  toad_env_init_child(&local, &kernel->runtime_ctx->env);
  local.aborted = 0;
  local.flow = toad_FLOW_NORMAL;
  local.max_nodes = UINT32_MAX;
  local.max_loop_iterations = UINT32_MAX;
  local.max_recursion = kernel->runtime_ctx->env.max_recursion;

  values[0] = toad_val_num(input);
  values[1] = toad_val_num(right);
  argc = kernel->role == TS_CMETA_LAMBDA_REDUCE ? 2u : 1u;
  for (size_t i = 0; i < argc && i < lambda->data.func_def.arg_count; ++i) {
    const toad_node_t *param = lambda->data.func_def.arg_params[i];
    if (!param) continue;
    if (param->type == TOAD_NODE_ASSIGNMENT)
      toad_env_set_local(&local, param->data.assignment.name, values[i]);
    else
      eval_destructure((toad_node_t *)param, values[i], &local, 0);
  }

  toad_value_t value = toad_eval(lambda->data.func_def.body, &local);
  if (local.flow == toad_FLOW_RETURN) value = local.return_value;
  if (local.aborted || local.flow == toad_FLOW_THROW) {
    toad_env_t *env = &kernel->runtime_ctx->env;
    env->aborted = local.aborted || env->aborted;
    if (local.flow == toad_FLOW_THROW) env->flow = toad_FLOW_THROW;
    if (local.error_msg[0])
      snprintf(env->error_msg, sizeof(env->error_msg), "%s", local.error_msg);
    if (local.error_line) {
      env->error_line = local.error_line;
      env->error_column = local.error_column;
    }
    toad_value_destroy(&value);
    toad_env_free(&local);
    return 0;
  }

  if (value.type == TOAD_VAL_NUMBER)
    *out_result = value.data.number;
  else if (value.type == TOAD_VAL_INTEGER)
    *out_result = (double)value.data.integer;
  else if (value.type == TOAD_VAL_BOOL)
    *out_result = value.data.boolean ? 1.0 : 0.0;
  else if (value.type == TOAD_VAL_NULL)
    *out_result = 0.0;
  else {
    toad_value_destroy(&value);
    toad_env_free(&local);
    return 0;
  }
  toad_value_destroy(&value);
  toad_env_free(&local);
  return 1;
}

static bool ts_cflow_ast_kernel_invoke(const cmeta_callable *self, void *out,
                                       const void *const *args) {
  ts_cflow_ast_kernel_t *kernel = NULL;
  double input;
  double right = 0.0;
  double numeric_result;
  bool predicate_result;

  if (!self || !out || !args || !args[0] || self->capture_size != sizeof(kernel))
    return false;
  memcpy(&kernel, self->capture.bytes, sizeof(kernel));
  if (!kernel || !kernel->runtime_ctx) return false;
  memcpy(&input, args[0], sizeof(input));
  if (kernel->role == TS_CMETA_LAMBDA_REDUCE) {
    if (!args[1]) return false;
    memcpy(&right, args[1], sizeof(right));
  }

  kernel->runtime_ctx->env.aborted = 0;
  kernel->runtime_ctx->env.flow = toad_FLOW_NORMAL;
  kernel->runtime_ctx->env.error_msg[0] = '\0';
  if (!ts_cflow_ast_kernel_eval(kernel, input, right, &numeric_result)) return false;
  if (kernel->runtime_ctx->env.aborted ||
      kernel->runtime_ctx->env.flow == toad_FLOW_THROW)
    return false;

  if (kernel->role == TS_CMETA_LAMBDA_FILTER) {
    predicate_result = numeric_result != 0.0;
    memcpy(out, &predicate_result, sizeof(predicate_result));
    return true;
  }
  if (kernel->role == TS_CMETA_LAMBDA_MAP || kernel->role == TS_CMETA_LAMBDA_REDUCE) {
    memcpy(out, &numeric_result, sizeof(numeric_result));
    return true;
  }
  return false;
}

static void ts_cflow_ast_kernel_destroy(ts_cflow_ast_kernel_t *kernel) {
  free(kernel);
}

bool ts_cflow_ast_kernel_bind(toad_script_ctx_t *runtime_ctx,
                              const toad_node_t *lambda,
                              ts_cmeta_lambda_role_t role,
                              ts_cflow_ast_kernel_binding_t *out,
                              const char **error) {
  ts_cmeta_lambda_contract_t contract;
  ts_cflow_ast_kernel_t *kernel = NULL;
  const char *analysis_error = NULL;

  if (error) *error = NULL;
  if (out) memset(out, 0, sizeof(*out));
  if (!runtime_ctx || !lambda || !out) {
    if (error) *error = "AST kernel binding requires context, lambda and output";
    return false;
  }
  if (role != TS_CMETA_LAMBDA_MAP && role != TS_CMETA_LAMBDA_FILTER &&
      role != TS_CMETA_LAMBDA_REDUCE) {
    if (error) *error = "CFlow kernel role is unsupported";
    return false;
  }
  if (!ts_cmeta_analyze_lambda(lambda, role, &contract, &analysis_error)) {
    if (error) *error = analysis_error ? analysis_error : "CMeta lambda analysis failed";
    return false;
  }
  if (!cmeta_effects_are_pure(contract.effects) || contract.capture_count != 0u) {
    if (error) *error = "CFlow kernel requires PURE capture-free lambda";
    return false;
  }

  kernel = (ts_cflow_ast_kernel_t *)calloc(1, sizeof(*kernel));
  if (!kernel) {
    if (error) *error = "out of memory creating CFlow kernel";
    return false;
  }
  kernel->runtime_ctx = runtime_ctx;
  kernel->lambda = lambda;
  kernel->role = role;

  out->callable = contract.callable;
  out->callable.invoke = ts_cflow_ast_kernel_invoke;
  out->callable.generate = NULL;
  out->callable.dispatch = CMETA_CALLABLE_DISPATCH_ADAPTER;
  out->callable.capture_size = sizeof(kernel);
  memset(out->callable.capture.bytes, 0, sizeof(out->callable.capture.bytes));
  memcpy(out->callable.capture.bytes, &kernel, sizeof(kernel));
  if (!cmeta_callable_contract_valid(out->callable)) {
    if (error) *error = "generated CFlow callable contract is invalid";
    memset(out, 0, sizeof(*out));
    ts_cflow_ast_kernel_destroy(kernel);
    return false;
  }
  out->owner = kernel;
  return true;
}

void ts_cflow_ast_kernel_binding_destroy(ts_cflow_ast_kernel_binding_t *binding) {
  if (!binding) return;
  ts_cflow_ast_kernel_destroy(binding->owner);
  memset(binding, 0, sizeof(*binding));
}

