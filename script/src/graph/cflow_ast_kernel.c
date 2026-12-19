#include "cflow_ast_kernel.h"
#include <toad/detail/evaluation.h>

#include <toad/engine.h>
#include <stdlib.h>
#include <string.h>

struct ts_cflow_ast_kernel_s {
  toad_env_t *env; /* borrowed; scope must outlive binding */
  const toad_node_t *lambda;
  ts_cmeta_lambda_role_t role;
};

_Static_assert(sizeof(ts_cflow_ast_kernel_t *) <= CMETA_CAPTURE_INLINE,
               "AST kernel owner pointer must fit CMeta inline capture");

static bool ts_cflow_ast_kernel_invoke(const cmeta_callable *self, void *out,
                                       const void *const *args) {
  ts_cflow_ast_kernel_t *kernel = NULL;
  double values[2];
  double numeric_result;
  bool predicate_result;

  if (!self || !out || !args || !args[0] || self->capture_size != sizeof(kernel))
    return false;
  memcpy(&kernel, self->capture.bytes, sizeof(kernel));
  if (!kernel || !kernel->env) return false;
  size_t count = kernel->role == TS_CMETA_LAMBDA_REDUCE ? 2u : 1u;
  memcpy(&values[0], args[0], sizeof(double));
  if (count == 2u) {
    if (!args[1]) return false;
    memcpy(&values[1], args[1], sizeof(double));
  }
  if (!toad_eval_scalar_lambda(kernel->env, kernel->lambda, values, count, &numeric_result))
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

bool ts_cflow_ast_kernel_bind(toad_env_t *env,
                              const toad_node_t *lambda,
                              ts_cmeta_lambda_role_t role,
                              ts_cflow_ast_kernel_binding_t *out,
                              const char **error) {
  ts_cmeta_lambda_contract_t contract;
  ts_cflow_ast_kernel_t *kernel = NULL;
  const char *analysis_error = NULL;

  if (error) *error = NULL;
  if (out) memset(out, 0, sizeof(*out));
  if (!env || !lambda || !out) {
    if (error) *error = "AST kernel binding requires scope, lambda and output";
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
  kernel->env = env;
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

