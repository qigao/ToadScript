#include "cmeta_bridge.h"
#include <toad/grammar.h>

#include <string.h>

static double ts_cmeta_signature_map_placeholder(double value) {
  return value;
}

static _Bool ts_cmeta_signature_filter_placeholder(double value) {
  return value != 0.0;
}

static double ts_cmeta_signature_reduce_placeholder(double left, double right) {
  return left + right;
}

static bool ts_cmeta_analysis_only_invoke(const cmeta_callable *self,
                                          void *out,
                                          const void *const *args) {
  (void)self;
  (void)out;
  (void)args;
  return false;
}

static bool ts_cmeta_param_name(const toad_node_t *lambda,
                                const char *name) {
  size_t i;
  if (!lambda || !name) return false;
  for (i = 0; i < lambda->data.func_def.arg_count; ++i) {
    const toad_node_t *param = lambda->data.func_def.arg_params[i];
    if (param && param->type == TOAD_NODE_VARIABLE &&
        param->data.variable.name &&
        strcmp(param->data.variable.name, name) == 0)
      return true;
  }
  return false;
}

static cmeta_effects ts_cmeta_merge_effects(cmeta_effects left,
                                            cmeta_effects right) {
  if (!cmeta_effects_valid(left) || !cmeta_effects_valid(right))
    return CMETA_EFFECT_UNKNOWN;
  return left | right;
}

static cmeta_effects ts_cmeta_expression_effects(const toad_node_t *node,
                                                 const toad_node_t *lambda,
                                                 size_t *capture_count) {
  size_t i;
  cmeta_effects effects = CMETA_EFFECT_PURE;

  if (!node) return CMETA_EFFECT_UNKNOWN;

  switch (node->type) {
  case TOAD_NODE_NUMBER:
  case TOAD_NODE_INTEGER:
  case TOAD_NODE_STRING:
  case TOAD_NODE_NULL:
    return CMETA_EFFECT_PURE;

  case TOAD_NODE_VARIABLE:
    if (node->data.variable.name &&
        ts_cmeta_param_name(lambda, node->data.variable.name))
      return CMETA_EFFECT_PURE;
    if (capture_count) ++*capture_count;
    return CMETA_EFFECT_UNKNOWN;

  case TOAD_NODE_BINARY_OP:
    if (!node->data.binary.left &&
        (node->data.binary.op == toad_TOKEN_NOT ||
         node->data.binary.op == toad_TOKEN_PLUS ||
         node->data.binary.op == toad_TOKEN_MINUS))
      return ts_cmeta_expression_effects(node->data.binary.right, lambda,
                                         capture_count);
    return ts_cmeta_merge_effects(
        ts_cmeta_expression_effects(node->data.binary.left, lambda,
                                    capture_count),
        ts_cmeta_expression_effects(node->data.binary.right, lambda,
                                    capture_count));

  case TOAD_NODE_FLOW:
    return ts_cmeta_expression_effects(node->data.flow.value, lambda,
                                       capture_count);

  case TOAD_NODE_BLOCK:
    for (i = 0; i < node->data.block.count; ++i)
      effects = ts_cmeta_merge_effects(
          effects,
          ts_cmeta_expression_effects(node->data.block.statements[i], lambda,
                                      capture_count));
    return effects;

  case TOAD_NODE_VECTOR:
    for (i = 0; i < node->data.vector.count; ++i)
      effects = ts_cmeta_merge_effects(
          effects,
          ts_cmeta_expression_effects(node->data.vector.elements[i], lambda,
                                      capture_count));
    return effects;

  /*
   * Calls, member access, indexing, assignment, control flow and nested
   * functions require more semantic information than this first bridge owns.
   * Mark them UNKNOWN rather than guessing purity.
   */
  default:
    return CMETA_EFFECT_UNKNOWN;
  }
}

static cmeta_fn ts_cmeta_meta_for_role(ts_cmeta_lambda_role_t role) {
  cmeta_fn meta;
  switch (role) {
  case TS_CMETA_LAMBDA_FILTER:
    meta = CMETA_WRAP_TYPED_ANY(ts_cmeta_signature_filter_placeholder);
    break;
  case TS_CMETA_LAMBDA_MAP:
    meta = CMETA_WRAP_TYPED_ANY(ts_cmeta_signature_map_placeholder);
    break;
  case TS_CMETA_LAMBDA_REDUCE:
    meta = CMETA_WRAP_TYPED_ANY(ts_cmeta_signature_reduce_placeholder);
    break;
  default:
    memset(&meta, 0, sizeof(meta));
    break;
  }
  return meta;
}

static size_t ts_cmeta_expected_arity(ts_cmeta_lambda_role_t role) {
  switch (role) {
  case TS_CMETA_LAMBDA_FILTER:
  case TS_CMETA_LAMBDA_MAP:
    return 1u;
  case TS_CMETA_LAMBDA_REDUCE:
    return 2u;
  default:
    return 0u;
  }
}

bool ts_cmeta_describe_value_type(toad_value_type_t type,
                                  ts_cmeta_value_semantics_t *out) {
  if (!out) return false;
  memset(out, 0, sizeof(*out));

  switch (type) {
  case TOAD_VAL_NUMBER:
    out->shape = TS_CMETA_VALUE_SCALAR;
    out->flow_type = &cmeta_type_double;
    return true;
  case TOAD_VAL_BOOL:
    out->shape = TS_CMETA_VALUE_SCALAR;
    out->flow_type = &cmeta_type_bool;
    return true;
  case TOAD_VAL_VECTOR:
    out->shape = TS_CMETA_VALUE_VECTOR;
    out->flow_type = &cmeta_type_double;
    return true;
  default:
    return false;
  }
}

static bool accepts_scalar(const toad_type_t *type, const char *name) {
  if (!type) return true;
  if (type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *part = type->children; part; part = part->next)
      if (accepts_scalar(part, name)) return true;
    return false;
  }
  if (type->kind != TOAD_TYPE_NAME || !type->name) return false;
  return !strcmp(type->name, name) || !strcmp(type->name, "any") ||
         !strcmp(type->name, "unknown") ||
         (!strcmp(name, "number") && !strcmp(type->name, "float")) ||
         (!strcmp(name, "boolean") && !strcmp(type->name, "bool"));
}

bool ts_cmeta_check_lambda_types(const toad_node_t *lambda, ts_cmeta_lambda_role_t role,
                                 bool text_input, const char **error) {
  if (!lambda || lambda->type != TOAD_NODE_FUNCTION_EXPRESSION ||
      (lambda->data.func_def.arg_count && !lambda->data.func_def.arg_params)) return false;
  const toad_node_t *body = lambda->data.func_def.body;
  if (!body || body->type_args ||
      (body->type == TOAD_NODE_BLOCK && (body->data.block.is_generator || body->data.block.is_async_body))) {
    if (error) *error = "CFlow requires a synchronous, non-generic callback";
    return false;
  }
  for (size_t i = 0; i < lambda->data.func_def.arg_count; ++i) {
    const toad_node_t *param = lambda->data.func_def.arg_params[i];
    if (!param || !accepts_scalar(param->annotation, text_input ? "string" : "number")) {
      if (error) *error = text_input ? "CFlow text callback must accept a string" :
                                      "CFlow numeric callback must accept a number";
      return false;
    }
  }
  if (!accepts_scalar(body->annotation, role == TS_CMETA_LAMBDA_FILTER ? "boolean" : "number")) {
    if (error) *error = "CFlow callback return annotation does not match its operator";
    return false;
  }
  return true;
}

bool ts_cmeta_analyze_lambda(const toad_node_t *lambda,
                             ts_cmeta_lambda_role_t role,
                             ts_cmeta_lambda_contract_t *out,
                             const char **error) {
  size_t expected_arity;
  size_t capture_count = 0u;
  cmeta_fn meta;
  cmeta_callable callable;
  const cmeta_sig_desc *signature;
  cmeta_effects effects;
  cmeta_properties properties;
  size_t i;

  if (error) *error = NULL;
  if (!lambda || !out) {
    if (error) *error = "lambda analysis requires non-null input/output";
    return false;
  }
  memset(out, 0, sizeof(*out));

  if (lambda->type != TOAD_NODE_FUNCTION_EXPRESSION) {
    if (error) *error = "graph callable must be a Toad function expression";
    return false;
  }

  expected_arity = ts_cmeta_expected_arity(role);
  if (expected_arity == 0u ||
      lambda->data.func_def.arg_count != expected_arity) {
    if (error) *error = "lambda arity does not match graph operator";
    return false;
  }

  for (i = 0; i < lambda->data.func_def.arg_count; ++i) {
    const toad_node_t *param = lambda->data.func_def.arg_params[i];
    if (!param || param->type != TOAD_NODE_VARIABLE ||
        !param->data.variable.name) {
      if (error) *error =
          "first CMeta graph bridge supports simple named lambda parameters only";
      return false;
    }
  }

  if (!ts_cmeta_check_lambda_types(lambda, role, false, error)) return false;
  effects = ts_cmeta_expression_effects(lambda->data.func_def.body, lambda,
                                        &capture_count);
  properties = cmeta_effects_are_pure(effects)
                   ? CMETA_PROP_DETERMINISTIC
                   : CMETA_PROP_NONE;

  meta = ts_cmeta_meta_for_role(role);
  if (meta.sig == CMETA_SIG_INVALID) {
    if (error) *error = "unsupported graph lambda role";
    return false;
  }
  meta.effects = effects;
  meta.properties = properties;

  memset(&callable, 0, sizeof(callable));
  callable.meta = meta;
  callable.invoke = ts_cmeta_analysis_only_invoke;
  callable.dispatch = CMETA_CALLABLE_DISPATCH_ADAPTER;

  if (!cmeta_callable_contract_valid(callable)) {
    if (error) *error = "generated CMeta callable contract is invalid";
    return false;
  }

  signature = cmeta_callable_signature(callable);
  if (!signature || signature->param_count != expected_arity) {
    if (error) *error = "generated CMeta signature does not match lambda role";
    return false;
  }

  out->callable = callable;
  out->input_type = signature->params[0];
  out->output_type = signature->return_type;
  out->effects = effects;
  out->properties = properties;
  out->arity = expected_arity;
  out->capture_count = capture_count;
  out->executable = false;
  return true;
}
