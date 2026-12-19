#include "internal.h"

#include "../internal.h"
#include <toad/engine.h>
#include <toad/detail/evaluation.h>
#include <toad/detail/grammar_gen.h>
#include "core/vstr.h"

#include <stdalign.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  TS_HOST_MODULE_SOURCE_LIMIT = 4 * 1024 * 1024,
  TS_HOST_MODULE_AST_LIMIT = 100000,
  TS_HOST_MODULE_IMPORT_LIMIT = 64,
  TS_HOST_MODULE_EXPORT_LIMIT = 256,
  TS_HOST_MODULE_STRING_LIMIT = 4 * 1024 * 1024,
};

typedef struct ts_host_ast_usage_s {
  size_t nodes;
  size_t imports;
  size_t string_bytes;
  toad_script_ctx_t *ctx;
  toad_node_t *root;
  toad_node_t *policy_error;
  toad_script_status_t failure_status;
  const char *functions[256];
  size_t function_count;
} ts_host_ast_usage_t;

static int ts_host_closed_name(ts_host_ast_usage_t *usage, const char *name) {
  size_t slot;
  if (!name) return 0;
  if (strcmp(name, "list") == 0 || strcmp(name, "export") == 0) return 1;
  for (size_t i = 0; i < usage->function_count; ++i)
    if (strcmp(name, usage->functions[i]) == 0) return 1;
  return usage->ctx && !toad_registry_find(name) &&
         ts_host_registry_find_slot(usage->ctx, (toad_script_string_view_t){name, strlen(name)},
                                    &slot) == TOAD_SCRIPT_STATUS_OK;
}

static int ts_host_closed_top_level(ts_host_ast_usage_t *usage, const toad_node_t *node) {
  if (!usage->root || usage->root->type != TOAD_NODE_BLOCK) return 0;
  for (size_t i = 0; i < usage->root->data.block.count; ++i)
    if (usage->root->data.block.statements[i] == node) return 1;
  return 0;
}

static int ts_host_closed_prepare(ts_host_ast_usage_t *usage,
                                  const toad_script_module_options_t *options) {
  if (!usage->root || usage->root->type != TOAD_NODE_BLOCK) return 0;
  for (size_t i = 0; i < usage->root->data.block.count; ++i) {
    toad_node_t *node = usage->root->data.block.statements[i];
    if (!node || node->type != TOAD_NODE_FUNCTION_DEFINITION) continue;
    const char *name = node->data.func_def.name;
    if (!name || ts_host_closed_name(usage, name) || toad_registry_find(name) ||
        usage->function_count >= options->max_exports || usage->function_count >= 256) {
      usage->policy_error = node;
      return 0;
    }
    usage->functions[usage->function_count++] = name;
  }
  return 1;
}

static int ts_host_closed_node(ts_host_ast_usage_t *usage, const toad_node_t *node) {
  switch (node->type) {
  case TOAD_NODE_FUNCTION_CALL:
    return ts_host_closed_name(usage, node->data.function.name) &&
           (strcmp(node->data.function.name, "export") != 0 || ts_host_closed_top_level(usage, node));
  case TOAD_NODE_ASSIGNMENT:
  case TOAD_NODE_CONSTANT_DECL:
    return !ts_host_closed_name(usage, node->data.assignment.name);
  case TOAD_NODE_FUNCTION_DEFINITION:
    if (!ts_host_closed_top_level(usage, node)) return 0;
    for (size_t i = 0; i < node->data.func_def.arg_count; ++i) {
      const toad_node_t *arg = node->data.func_def.arg_params[i];
      if (!arg || arg->type != TOAD_NODE_VARIABLE || ts_host_closed_name(usage, arg->data.variable.name)) return 0;
    }
    return 1;
  case TOAD_NODE_FOR_IN:
    return !ts_host_closed_name(usage, node->data.for_in.var_name);
  case TOAD_NODE_TRY_CATCH:
    return !ts_host_closed_name(usage, node->data.try_catch.catch_var);
  case TOAD_NODE_FUNCTION_EXPRESSION:
  case TOAD_NODE_TEMPLATE_STRING:
  case TOAD_NODE_MEMBER_CALL:
  case TOAD_NODE_DESTRUCTURING_ASSIGNMENT:
  case TOAD_NODE_REST_PARAMETER:
  case TOAD_NODE_YIELD:
  case TOAD_NODE_GENERATOR_FUNCTION:
  case TOAD_NODE_CLASS_DEF:
  case TOAD_NODE_METHOD:
  case TOAD_NODE_FIELD_DECL:
  case TOAD_NODE_NEW:
  case TOAD_NODE_THIS:
  case TOAD_NODE_SUPER:
  case TOAD_NODE_INSTANCEOF:
    return 0;
  default:
    return 1; /* Recursive usage visitor remains exhaustive and fail closed. */
  }
}

static int ts_host_options_valid(const toad_script_module_options_t *options);

static toad_script_status_t ts_host_vec_status(stl_status status) {
  if (status == STL_OK) return TOAD_SCRIPT_STATUS_OK;
  if (status == STL_OUT_OF_MEMORY) return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  if (status == STL_CAPACITY_EXCEEDED) return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
  return TOAD_SCRIPT_STATUS_INVALID_STATE;
}

static int ts_host_charge(size_t *value, size_t amount, size_t limit) {
  if (*value > limit || amount > limit - *value) return 0;
  *value += amount;
  return 1;
}

static void ts_host_parse_span(const char *message, const char *source,
                               uint32_t *line_out, uint32_t *column_out) {
  unsigned line = 0;
  unsigned column = 0;
  const char *line_text = message ? strstr(message, "line ") : NULL;
  if (line_text) {
    (void)sscanf(line_text, "line %u, col %u", &line, &column);
  }
  if (line == 0 && source) {
    line = 1;
    column = 1;
    for (const char *p = source; *p; ++p) {
      if (*p == '\n') {
        ++line;
        column = 1;
      } else {
        ++column;
      }
    }
  }
  *line_out = line;
  *column_out = column;
}

static int ts_host_type_usage(const toad_type_t *type, ts_host_ast_usage_t *usage,
                              const toad_script_module_options_t *options,
                              const toad_type_path_t *outer) {
  for (; type; type = type->next) {
    toad_type_path_t path = {type, NULL, outer};
    if (!ts_host_charge(&usage->nodes, 1, options->max_ast_nodes) ||
        (type->name && !ts_host_charge(&usage->string_bytes, strlen(type->name),
                                       options->max_string_bytes)) ||
        (type->key && !ts_host_charge(&usage->string_bytes, strlen(type->key),
                                      options->max_string_bytes)) ||
        !ts_host_type_usage(type->children, usage, options, &path)) return 0;
    /* A checked Worker tree can contain recursive type links. Charge
       each owned shape once along this path, as the AST copier does. */
    if (toad_type_reference(type) && toad_type_parent(&path, type->result)) continue;
    if (!ts_host_type_usage(type->result, usage, options, &path)) return 0;
  }
  return 1;
}

static int ts_host_ast_usage(toad_node_t *node, ts_host_ast_usage_t *usage,
                             const toad_script_module_options_t *options) {
  if (!node) return 1;
  if ((options->flags & TOAD_SCRIPT_MODULE_EXPLICIT_CALLS) &&
      !ts_host_closed_node(usage, node)) {
    usage->policy_error = node;
    return 0;
  }
  if (!ts_host_charge(&usage->nodes, 1, options->max_ast_nodes) ||
      !ts_host_type_usage(node->annotation, usage, options, NULL) ||
      !ts_host_type_usage(node->type_args, usage, options, NULL)) return 0;
  switch (node->type) {
  case TOAD_NODE_TYPE_ALIAS:
  case TOAD_NODE_NUMBER:
  case TOAD_NODE_INTEGER:
  case TOAD_NODE_VARIABLE:
  case TOAD_NODE_NULL:
  case TOAD_NODE_REST_PARAMETER:
  case TOAD_NODE_THIS:
    return 1;
  case TOAD_NODE_BLOCK:
    for (size_t i = 0; i < node->data.block.count; ++i)
      if (!ts_host_ast_usage(node->data.block.statements[i], usage, options)) return 0;
    return 1;
  case TOAD_NODE_STRING:
    return ts_host_charge(&usage->string_bytes, node->data.string.value.len,
                          options->max_string_bytes);
  case TOAD_NODE_TEMPLATE_STRING: {
    size_t start = usage->string_bytes;
    for (size_t i = 0; i < node->data.template_string.part_count; ++i)
      if (!ts_host_ast_usage(node->data.template_string.parts[i], usage, options)) return 0;
    size_t charged = usage->string_bytes - start;
    return charged >= node->data.template_string.len ||
           ts_host_charge(&usage->string_bytes, node->data.template_string.len - charged,
                          options->max_string_bytes);
  }
  case TOAD_NODE_FUNCTION_EXPRESSION:
  case TOAD_NODE_FUNCTION_DEFINITION:
    for (size_t i = 0; i < node->data.func_def.arg_count; ++i)
      if (!ts_host_ast_usage(node->data.func_def.arg_params[i], usage, options)) return 0;
    return ts_host_ast_usage(node->data.func_def.body, usage, options);
  case TOAD_NODE_INVOKE:
    if (!ts_host_ast_usage(node->data.function.callee, usage, options)) return 0;
    for (size_t i = 0; i < node->data.function.arg_count; ++i)
      if (!ts_host_ast_usage(node->data.function.args[i], usage, options)) return 0;
    return 1;
  case TOAD_NODE_FUNCTION_CALL:
    if (node->data.function.name &&
        (strcmp(node->data.function.name, TOAD_MODULE_IMPORT_NAME) == 0 ||
         strcmp(node->data.function.name, "import") == 0 ||
         strcmp(node->data.function.name, "import_module") == 0) &&
        !ts_host_charge(&usage->imports, 1, options->max_imports))
      return 0;
    if (usage->ctx && node->data.function.name) {
      size_t slot = 0;
      toad_script_string_view_t fn_name = {node->data.function.name,
                                           strlen(node->data.function.name)};
      const ts_host_function_entry_t *entry = NULL;
      if (ts_host_registry_find_slot(usage->ctx, fn_name, &slot) == TOAD_SCRIPT_STATUS_OK &&
          ts_host_registry_get_slot(usage->ctx, slot, &entry) == TOAD_SCRIPT_STATUS_OK && entry &&
          (node->data.function.arg_count < entry->min_arity ||
           node->data.function.arg_count > entry->max_arity)) {
        usage->policy_error = node;
        usage->failure_status = TOAD_SCRIPT_STATUS_UNSUPPORTED_BACKEND_SEMANTIC;
        return 0;
      }
    }
    for (size_t i = 0; i < node->data.function.arg_count; ++i)
      if (!ts_host_ast_usage(node->data.function.args[i], usage, options)) return 0;
    return 1;
  case TOAD_NODE_BINARY_OP:
    return ts_host_ast_usage(node->data.binary.left, usage, options) &&
           ts_host_ast_usage(node->data.binary.right, usage, options);
  case TOAD_NODE_ASSIGNMENT:
  case TOAD_NODE_CONSTANT_DECL:
    return ts_host_ast_usage(node->data.assignment.value, usage, options);
  case TOAD_NODE_FLOW:
    return ts_host_ast_usage(node->data.flow.value, usage, options);
  case TOAD_NODE_IF:
    return ts_host_ast_usage(node->data.if_stmt.condition, usage, options) &&
           ts_host_ast_usage(node->data.if_stmt.if_branch, usage, options) &&
           ts_host_ast_usage(node->data.if_stmt.else_branch, usage, options);
  case TOAD_NODE_WHILE:
    return ts_host_ast_usage(node->data.while_loop.condition, usage, options) &&
           ts_host_ast_usage(node->data.while_loop.body, usage, options);
  case TOAD_NODE_FOR:
    return ts_host_ast_usage(node->data.for_loop.init, usage, options) &&
           ts_host_ast_usage(node->data.for_loop.condition, usage, options) &&
           ts_host_ast_usage(node->data.for_loop.post, usage, options) &&
           ts_host_ast_usage(node->data.for_loop.body, usage, options);
  case TOAD_NODE_VECTOR:
    for (size_t i = 0; i < node->data.vector.count; ++i)
      if (!ts_host_ast_usage(node->data.vector.elements[i], usage, options)) return 0;
    return 1;
  case TOAD_NODE_INDEX_SET:
  case TOAD_NODE_INDEX:
    return ts_host_ast_usage(node->data.index_access.value, usage, options) &&
           ts_host_ast_usage(node->data.index_access.array, usage, options) &&
           ts_host_ast_usage(node->data.index_access.index, usage, options);
  case TOAD_NODE_SLICE:
    return ts_host_ast_usage(node->data.slice.array, usage, options) &&
           ts_host_ast_usage(node->data.slice.start, usage, options) &&
           ts_host_ast_usage(node->data.slice.end, usage, options);
  case TOAD_NODE_MEMBER_CALL:
    if (!ts_host_ast_usage(node->data.member_call.object, usage, options)) return 0;
    for (size_t i = 0; i < node->data.member_call.arg_count; ++i)
      if (!ts_host_ast_usage(node->data.member_call.args[i], usage, options)) return 0;
    return 1;
  case TOAD_NODE_SWITCH:
    if (!ts_host_ast_usage(node->data.switch_stmt.value, usage, options)) return 0;
    for (size_t i = 0; i < node->data.switch_stmt.case_count * 2; ++i)
      if (!ts_host_ast_usage(node->data.switch_stmt.cases[i], usage, options)) return 0;
    return ts_host_ast_usage(node->data.switch_stmt.default_case, usage, options);
  case TOAD_NODE_DO_WHILE:
    return ts_host_ast_usage(node->data.do_while.body, usage, options) &&
           ts_host_ast_usage(node->data.do_while.condition, usage, options);
  case TOAD_NODE_MAP_LITERAL:
    for (size_t i = 0; i < node->data.map_literal.count; ++i)
      if (!ts_host_ast_usage(node->data.map_literal.values[i], usage, options)) return 0;
    return 1;
  case TOAD_NODE_MEMBER_ACCESS:
    return ts_host_ast_usage(node->data.member_access.object, usage, options);
  case TOAD_NODE_MEMBER_SET:
    return ts_host_ast_usage(node->data.member_set.object, usage, options) &&
           ts_host_ast_usage(node->data.member_set.value, usage, options);
  case TOAD_NODE_FOR_IN:
    return ts_host_ast_usage(node->data.for_in.collection, usage, options) &&
           ts_host_ast_usage(node->data.for_in.body, usage, options);
  case TOAD_NODE_TYPE_ASSERTION:
    return node->data.type_assertion.expression &&
           ts_host_ast_usage(node->data.type_assertion.expression, usage, options);
  case TOAD_NODE_SPREAD:
    return ts_host_ast_usage(node->data.spread.child, usage, options);
  case TOAD_NODE_DESTRUCTURING_ASSIGNMENT:
    return ts_host_ast_usage(node->data.destructuring.targets, usage, options) &&
           ts_host_ast_usage(node->data.destructuring.value, usage, options);
  case TOAD_NODE_TRY_CATCH:
    return ts_host_ast_usage(node->data.try_catch.try_body, usage, options) &&
           ts_host_ast_usage(node->data.try_catch.catch_body, usage, options) &&
           ts_host_ast_usage(node->data.try_catch.finally_body, usage, options);
  case TOAD_NODE_THROW:
    return ts_host_ast_usage(node->data.throw_stmt.value, usage, options);
  case TOAD_NODE_YIELD:
    return ts_host_ast_usage(node->data.yield_expr.value, usage, options);
  case TOAD_NODE_GENERATOR_FUNCTION:
    for (size_t i = 0; i < node->data.generator_def.arg_count; ++i)
      if (!ts_host_ast_usage(node->data.generator_def.arg_params[i], usage, options)) return 0;
    return ts_host_ast_usage(node->data.generator_def.body, usage, options);
  case TOAD_NODE_CLASS_DEF:
    if (!ts_host_ast_usage(node->data.class_def.constructor, usage, options)) return 0;
    for (size_t i = 0; i < node->data.class_def.method_count; ++i)
      if (!ts_host_ast_usage(node->data.class_def.methods[i], usage, options)) return 0;
    for (size_t i = 0; i < node->data.class_def.static_method_count; ++i)
      if (!ts_host_ast_usage(node->data.class_def.static_methods[i], usage, options)) return 0;
    return 1;
  case TOAD_NODE_METHOD:
    for (size_t i = 0; i < node->data.method.arg_count; ++i)
      if (!ts_host_ast_usage(node->data.method.arg_params[i], usage, options)) return 0;
    return ts_host_ast_usage(node->data.method.body, usage, options);
  case TOAD_NODE_FIELD_DECL:
    return ts_host_ast_usage(node->data.field_decl.initializer, usage, options);
  case TOAD_NODE_NEW:
    for (size_t i = 0; i < node->data.new_expr.arg_count; ++i)
      if (!ts_host_ast_usage(node->data.new_expr.args[i], usage, options)) return 0;
    return 1;
  case TOAD_NODE_SUPER:
    for (size_t i = 0; i < node->data.super_expr.arg_count; ++i)
      if (!ts_host_ast_usage(node->data.super_expr.args[i], usage, options)) return 0;
    return 1;
  case TOAD_NODE_INSTANCEOF:
    return ts_host_ast_usage(node->data.instanceof_expr.object, usage, options) &&
           ts_host_ast_usage(node->data.instanceof_expr.class_expr, usage, options);
  }
  return 0;
}

toad_script_status_t ts_host_module_test_ast_usage(
    toad_node_t *root, const toad_script_module_options_t *options) {
  ts_host_ast_usage_t usage = {0};
  if (!root || !ts_host_options_valid(options))
    return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  return ts_host_ast_usage(root, &usage, options)
             ? TOAD_SCRIPT_STATUS_OK
             : TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
}

static toad_script_status_t ts_host_module_fail(
    toad_script_result_t *result, toad_script_status_t status,
    toad_script_string_view_t module_name, const char *message,
    uint32_t line, uint32_t column) {
  toad_script_error_info_t error = {
      .struct_size = sizeof(error), .status = status,
      .phase = status == TOAD_SCRIPT_STATUS_INTERRUPTED ? TOAD_SCRIPT_ERROR_PHASE_INTERRUPT
                                                       : TOAD_SCRIPT_ERROR_PHASE_COMPILE,
      .line = line,
      .column = column, .length = 1, .module_name = module_name,
      .message = {message, strlen(message)}};
  (void)ts_host_result_set_error(result, &error, TS_HOST_MODULE_STRING_LIMIT);
  return status;
}

static void ts_host_export_table_destroy(ts_host_export_table_t *table) {
  if (!table || !table->entries.initialized) return;
  for (size_t i = 0; i < vec_size(&table->entries); ++i) {
    ts_host_export_entry_t *entry = (ts_host_export_entry_t *)vec_at(&table->entries, i);
    if (entry) tstr_freep(&entry->name);
  }
  vec_destroy(&table->entries);
}

static toad_node_t *ts_host_find_top_function(toad_node_t *root,
                                                const char *name, size_t size) {
  if (!root || root->type != TOAD_NODE_BLOCK) return NULL;
  for (size_t i = 0; i < root->data.block.count; ++i) {
    toad_node_t *node = root->data.block.statements[i];
    if (node && node->type == TOAD_NODE_FUNCTION_DEFINITION &&
        node->data.func_def.name && strlen(node->data.func_def.name) == size &&
        memcmp(node->data.func_def.name, name, size) == 0) return node;
  }
  return NULL;
}

static toad_script_status_t ts_host_scan_exports(
    toad_node_t *root, const toad_script_module_options_t *options,
    ts_host_export_table_t *table, toad_node_t **bad_node) {
  stl_status vec_status = vec_init_bytes(&table->entries, sizeof(ts_host_export_entry_t),
                                         alignof(ts_host_export_entry_t),
                                         TS_HOST_MODULE_EXPORT_LIMIT);
  if (vec_status != STL_OK) return ts_host_vec_status(vec_status);
  if (!root || root->type != TOAD_NODE_BLOCK) return TOAD_SCRIPT_STATUS_OK;

  /* H/E <= 256 makes this O(AST + E^2) scan bounded and deterministic. */
  for (size_t i = 0; i < root->data.block.count; ++i) {
    toad_node_t *node = root->data.block.statements[i];
    if (!node || node->type != TOAD_NODE_FUNCTION_CALL ||
        !node->data.function.name || strcmp(node->data.function.name, "export") != 0)
      continue;
    *bad_node = node;
    if (node->data.function.arg_count != 1 || !node->data.function.args ||
        !node->data.function.args[0] ||
        node->data.function.args[0]->type != TOAD_NODE_STRING)
      return TOAD_SCRIPT_STATUS_VALIDATION_ERROR;
    vstr name = node->data.function.args[0]->data.string.value;
    if (!name.data || name.len == 0 || memchr(name.data, '\0', name.len) ||
        !vstr_utf8_valid(name)) return TOAD_SCRIPT_STATUS_VALIDATION_ERROR;
    if (vec_size(&table->entries) >= options->max_exports)
      return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
    for (size_t j = 0; j < vec_size(&table->entries); ++j) {
      const ts_host_export_entry_t *prior =
          (const ts_host_export_entry_t *)vec_at_const(&table->entries, j);
      if (prior && tstr_len(prior->name) == name.len &&
          memcmp(prior->name, name.data, name.len) == 0)
        return TOAD_SCRIPT_STATUS_VALIDATION_ERROR;
    }
    toad_node_t *function = ts_host_find_top_function(root, name.data, name.len);
    if (!function || function->data.func_def.arg_count > 16)
      return TOAD_SCRIPT_STATUS_VALIDATION_ERROR;
    for (size_t j = 0; j < function->data.func_def.arg_count; ++j)
      if (!function->data.func_def.arg_params[j] ||
          function->data.func_def.arg_params[j]->type != TOAD_NODE_VARIABLE)
        return TOAD_SCRIPT_STATUS_VALIDATION_ERROR;
    ts_host_export_entry_t entry = {
        .name = tstr_dup_len(name.data, name.len),
        .arity = (uint32_t)function->data.func_def.arg_count,
        .line = (uint32_t)(node->line > 0 ? node->line : 0),
        .column = (uint32_t)(node->column > 0 ? node->column : 0),
        .declaration_node = node, .function_node = function};
    if (!entry.name) return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
    toad_script_status_t status = ts_host_vec_status(vec_push(&table->entries, &entry));
    if (status != TOAD_SCRIPT_STATUS_OK) {
      tstr_free(entry.name);
      return status;
    }
  }
  *bad_node = NULL;
  return TOAD_SCRIPT_STATUS_OK;
}

void toad_script_module_options_init(toad_script_module_options_t *options) {
  if (!options) return;
  memset(options, 0, sizeof(*options));
  options->struct_size = sizeof(*options);
  options->max_source_bytes = TS_HOST_MODULE_SOURCE_LIMIT;
  options->max_ast_nodes = TS_HOST_MODULE_AST_LIMIT;
  options->max_imports = TS_HOST_MODULE_IMPORT_LIMIT;
  options->max_exports = TS_HOST_MODULE_EXPORT_LIMIT;
  options->max_string_bytes = TS_HOST_MODULE_STRING_LIMIT;
}

static int ts_host_options_valid(const toad_script_module_options_t *options) {
  if (!options || options->struct_size != sizeof(*options) ||
      (options->flags & ~TOAD_SCRIPT_MODULE_EXPLICIT_CALLS) != 0)
    return 0;
  for (size_t i = 0; i < 4; ++i) if (options->reserved[i] != 0) return 0;
  return options->max_source_bytes <= TS_HOST_MODULE_SOURCE_LIMIT &&
         options->max_ast_nodes <= TS_HOST_MODULE_AST_LIMIT &&
         options->max_imports <= TS_HOST_MODULE_IMPORT_LIMIT &&
         options->max_exports <= TS_HOST_MODULE_EXPORT_LIMIT &&
         options->max_string_bytes <= TS_HOST_MODULE_STRING_LIMIT;
}

static toad_script_status_t ts_host_module_compile_impl(
    toad_script_ctx_t *ctx, toad_script_string_view_t source,
    const toad_script_module_options_t *options, toad_script_result_t *result,
    toad_script_module_t **out_module, int force_parse_oom, toad_node_t **worker_ast,
    int worker_budgeted, toad_script_interrupt_fn interrupt, void *interrupt_data) {
  toad_script_module_t *module = NULL;
  toad_node_t *bad_node = NULL;
  ts_host_ast_usage_t usage = {0};
  toad_env_t validation_env;
  int validation_env_ready = 0;
  int registry_acquired = 0;
  uint32_t failure_line = 0;
  uint32_t failure_column = 0;
  toad_script_status_t status;
  if (!ctx) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  (void)worker_budgeted;
  status = ts_host_check_owner_thread(ctx);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;
  status = ts_host_result_check_context(result, ctx);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;
  status = ts_host_result_reset_checked(result);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;
  if (!out_module) return ts_host_module_fail(result, TOAD_SCRIPT_STATUS_INVALID_ARGUMENT,
                                               (toad_script_string_view_t){0},
                                               "module output is required", 0, 0);
  *out_module = NULL;
  if (atomic_load_explicit(&ctx->closing, memory_order_acquire))
    return ts_host_module_fail(result, TOAD_SCRIPT_STATUS_INVALID_STATE,
                               (toad_script_string_view_t){0},
                               "context is closing", 0, 0);
  if (!ts_host_options_valid(options) || (!source.data && source.size != 0))
    return ts_host_module_fail(result, TOAD_SCRIPT_STATUS_INVALID_ARGUMENT,
                               (toad_script_string_view_t){0},
                               "invalid module compile arguments", 0, 0);
  if (interrupt && interrupt(interrupt_data))
    return ts_host_module_fail(result, TOAD_SCRIPT_STATUS_INTERRUPTED,
                               options->module_name, "module compilation interrupted", 0, 0);
  if (source.size > options->max_source_bytes)
    return ts_host_module_fail(result, TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED,
                               options->module_name, "source byte limit exceeded", 0, 0);
  if (source.size == 0 || memchr(source.data, '\0', source.size))
    return ts_host_module_fail(result, TOAD_SCRIPT_STATUS_VALIDATION_ERROR,
                               options->module_name, "source must be nonempty and NUL-free", 0, 0);
  if (!vstr_utf8_valid(vstr_from_buf(source.data, source.size)) ||
      (!options->module_name.data && options->module_name.size != 0) ||
      (options->module_name.size &&
       (memchr(options->module_name.data, '\0', options->module_name.size) ||
       !vstr_utf8_valid(vstr_from_buf(options->module_name.data, options->module_name.size)))))
    return ts_host_module_fail(result, TOAD_SCRIPT_STATUS_INVALID_UTF8,
                               options->module_name, "module text is not valid UTF-8", 0, 0);
  if (options->module_name.size > options->max_string_bytes)
    return ts_host_module_fail(result, TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED,
                               options->module_name, "module name byte limit exceeded", 0, 0);

  module = (toad_script_module_t *)calloc(1, sizeof(*module));
  if (!module) return ts_host_module_fail(result, TOAD_SCRIPT_STATUS_OUT_OF_MEMORY,
                                           options->module_name, "module allocation failed", 0, 0);
  module->ctx = ctx;
  module->ref_count = 1;
  module->accepting_instances = 1;
  module->source = tstr_dup_len(source.data, source.size);
  module->module_name = tstr_dup_len(options->module_name.data ? options->module_name.data : "",
                                     options->module_name.size);
  if (!module->source || !module->module_name) { status = TOAD_SCRIPT_STATUS_OUT_OF_MEMORY; goto fail; }
  if (worker_ast) {
    module->ast = *worker_ast;
    *worker_ast = NULL;
  } else if (force_parse_oom) {
    module->parse_count++;
    module->ast = toad_script_parse_with_error_test_oom(ctx, module->source);
  } else {
    module->parse_count++;
    module->ast = toad_script_parse_with_error(ctx, module->source);
  }
  if (!module->ast) {
    status = ctx->error_code == TOAD_SCRIPT_ERROR_OOM
                 ? TOAD_SCRIPT_STATUS_OUT_OF_MEMORY
                 : TOAD_SCRIPT_STATUS_PARSE_ERROR;
    goto fail;
  }
  if (interrupt && interrupt(interrupt_data)) {
    status = TOAD_SCRIPT_STATUS_INTERRUPTED;
    goto fail;
  }
  usage.string_bytes = options->module_name.size;
  usage.ctx = ctx;
  usage.root = module->ast;
  usage.failure_status = TOAD_SCRIPT_STATUS_OK;
  if (((options->flags & TOAD_SCRIPT_MODULE_EXPLICIT_CALLS) && !ts_host_closed_prepare(&usage, options)) ||
      !ts_host_ast_usage(module->ast, &usage, options)) {
    bad_node = usage.policy_error;
    status = usage.failure_status != TOAD_SCRIPT_STATUS_OK
                 ? usage.failure_status
                 : (bad_node ? TOAD_SCRIPT_STATUS_VALIDATION_ERROR
                             : TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    if (bad_node && status == TOAD_SCRIPT_STATUS_VALIDATION_ERROR)
      snprintf(ctx->error_msg, sizeof(ctx->error_msg), "Explicit-call module rejected ambient/dynamic callable access or rebinding");
    goto fail;
  }
  status = ts_host_scan_exports(module->ast, options, &module->exports, &bad_node);
  if (status != TOAD_SCRIPT_STATUS_OK) goto fail;
  status = ts_host_registry_acquire_module(ctx);
  if (status != TOAD_SCRIPT_STATUS_OK) goto fail;
  registry_acquired = 1;
  toad_env_init(&validation_env);
  validation_env_ready = 1;
  validation_env.parent = &ctx->env;
  status = ts_host_registry_bind_runtime(ctx, &validation_env);
  if (status != TOAD_SCRIPT_STATUS_OK) goto fail;
  if (toad_validate(module->ast, &validation_env, ctx->error_msg,
                      sizeof(ctx->error_msg)) != 0) {
    status = TOAD_SCRIPT_STATUS_VALIDATION_ERROR; goto fail;
  }
  toad_env_free(&validation_env);
  validation_env_ready = 0;
  if (interrupt && interrupt(interrupt_data)) {
    status = TOAD_SCRIPT_STATUS_INTERRUPTED;
    goto fail;
  }
  module->lower_count++;
  if (interrupt && interrupt(interrupt_data)) {
    status = TOAD_SCRIPT_STATUS_INTERRUPTED;
    goto fail;
  }
  ts_context_retain(ctx);
  *out_module = module;
  return TOAD_SCRIPT_STATUS_OK;

fail:
  if (bad_node) {
    failure_line = bad_node->line > 0 ? (uint32_t)bad_node->line : 0;
    failure_column = bad_node->column > 0 ? (uint32_t)bad_node->column : 0;
  } else if (status == TOAD_SCRIPT_STATUS_PARSE_ERROR && module) {
    ts_host_parse_span(ctx->error_msg, module->source, &failure_line,
                       &failure_column);
  }
  if (validation_env_ready) toad_env_free(&validation_env);
  if (registry_acquired) (void)ts_host_registry_release_module(ctx);
  if (module) {
    if (module->ast) toad_free(module->ast);
    ts_host_export_table_destroy(&module->exports);
    tstr_freep(&module->source);
    tstr_freep(&module->module_name);
    free(module);
  }
  const char *message = "module validation or lowering failed";
  if (status == TOAD_SCRIPT_STATUS_PARSE_ERROR) message = "module parse failed";
  if (status == TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED) message = "module compile limit exceeded";
  if (status == TOAD_SCRIPT_STATUS_INTERRUPTED) message = "module compilation interrupted";
  return ts_host_module_fail(result, status, options->module_name, message,
                             failure_line, failure_column);
}

toad_script_status_t toad_script_module_compile(
    toad_script_ctx_t *ctx, toad_script_string_view_t source,
    const toad_script_module_options_t *options, toad_script_result_t *result,
    toad_script_module_t **out_module) {
  return ts_host_module_compile_impl(ctx, source, options, result, out_module, 0, NULL, 0,
                                    NULL, NULL);
}

toad_script_status_t ts_host_module_compile_worker(
    toad_script_ctx_t *ctx, toad_script_string_view_t source, toad_node_t **ast,
    const toad_script_module_options_t *options, toad_script_interrupt_fn interrupt,
    void *interrupt_data, toad_script_result_t *result, toad_script_module_t **out_module) {
  static const char ast_source[] = "<worker function>";
  if ((ast && !*ast) || !options || options->flags != TOAD_SCRIPT_MODULE_EXPLICIT_CALLS)
    return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  if (ast) source = (toad_script_string_view_t){ast_source, sizeof(ast_source) - 1};
  return ts_host_module_compile_impl(ctx, source, options, result, out_module, 0, ast, 1,
                                    interrupt, interrupt_data);
}

toad_script_status_t ts_host_module_compile_test_parse_oom(
    toad_script_ctx_t *ctx, toad_script_string_view_t source,
    const toad_script_module_options_t *options, toad_script_result_t *result,
    toad_script_module_t **out_module) {
  return ts_host_module_compile_impl(ctx, source, options, result, out_module, 1, NULL, 0,
                                    NULL, NULL);
}

toad_script_status_t toad_script_module_destroy(toad_script_module_t *module,
                                                   toad_script_result_t *result) {
  toad_script_status_t status;
  toad_script_ctx_t *ctx;
  if (!module) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  ctx = module->ctx;
  status = ts_host_check_owner_thread(ctx);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;
  status = ts_host_result_check_context(result, ctx);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;
  status = ts_host_result_reset_checked(result);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;
  if (!module->accepting_instances) return TOAD_SCRIPT_STATUS_INVALID_STATE;
  module->accepting_instances = 0;
  ts_host_module_release(module);
  return TOAD_SCRIPT_STATUS_OK;
}

void ts_host_module_retain(toad_script_module_t *module) {
  if (!module || module->ref_count == SIZE_MAX) abort();
  module->ref_count++;
}

void ts_host_module_release(toad_script_module_t *module) {
  toad_script_ctx_t *ctx;
  toad_script_status_t status;
  if (!module || module->ref_count == 0) abort();
  module->ref_count--;
  if (module->ref_count != 0) return;
  ctx = module->ctx;
  status = ts_host_registry_release_module(ctx);
  if (status != TOAD_SCRIPT_STATUS_OK) abort();
  toad_free(module->ast);
  ts_host_export_table_destroy(&module->exports);
  tstr_freep(&module->source);
  tstr_freep(&module->module_name);
  free(module);
  ts_context_release(ctx);
}

size_t ts_host_module_export_count(const toad_script_module_t *module) {
  return module ? vec_size(&module->exports.entries) : 0;
}
static const ts_host_export_entry_t *ts_host_module_entry(const toad_script_module_t *module,
                                                          size_t index) {
  return module ? (const ts_host_export_entry_t *)vec_at_const(&module->exports.entries, index) : NULL;
}
const char *ts_host_module_export_name(const toad_script_module_t *module, size_t index) {
  const ts_host_export_entry_t *entry = ts_host_module_entry(module, index);
  return entry ? entry->name : NULL;
}
uint32_t ts_host_module_export_arity(const toad_script_module_t *module, size_t index) {
  const ts_host_export_entry_t *entry = ts_host_module_entry(module, index);
  return entry ? entry->arity : UINT32_MAX;
}
size_t ts_host_module_parse_count(const toad_script_module_t *module) { return module ? module->parse_count : 0; }
size_t ts_host_module_lower_count(const toad_script_module_t *module) { return module ? module->lower_count : 0; }
const char *ts_host_module_source(const toad_script_module_t *module) { return module ? module->source : NULL; }
const char *ts_host_module_name(const toad_script_module_t *module) { return module ? module->module_name : NULL; }

static void ts_host_module_reset_runtime(toad_script_ctx_t *runtime_ctx) {
  toad_env_t *env = &runtime_ctx->env;
  env->aborted = 0;
  env->flow = toad_FLOW_NORMAL;
  env->curr_recursion = 0;
  env->curr_nodes = 0;
  env->curr_loop_iterations = 0;
  env->last_line = 0;
  env->last_column = 0;
  env->error_line = 0;
  env->error_column = 0;
  env->error_msg[0] = '\0';
  if (env->error_value.type != TOAD_VAL_NULL) {
    toad_value_destroy(&env->error_value);
    env->error_value.type = TOAD_VAL_NULL;
  }
  runtime_ctx->error_code = TOAD_SCRIPT_ERROR_NONE;
  runtime_ctx->error_msg[0] = '\0';
}

/* Host callbacks stay bound to the frozen registry of the module's owner
 * context. A distinct runtime environment receives the same adapters the
 * engine would bind for an instance, once. */
static toad_script_status_t ts_host_module_prepare_host_calls(toad_script_module_t *module,
                                                              toad_script_ctx_t *runtime_ctx) {
  toad_script_ctx_t *owner = module ? module->ctx : NULL;
  size_t count;
  if (!owner) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  count = vec_size(&owner->host_functions);
  if (count == 0) return TOAD_SCRIPT_STATUS_OK;
  for (size_t i = 0; i < count; ++i) {
    const ts_host_function_entry_t *entry =
        (const ts_host_function_entry_t *)vec_at_const(&owner->host_functions, i);
    if (entry && toad_env_has_func(&runtime_ctx->env, entry->name))
      return TOAD_SCRIPT_STATUS_OK;
  }
  return ts_host_registry_bind_runtime(owner, &runtime_ctx->env);
}

static toad_func_t *ts_host_module_find_export_function(toad_script_ctx_t *runtime_ctx,
                                                        const char *name) {
  if (!runtime_ctx || !name) return NULL;
  for (toad_env_t *env = &runtime_ctx->env; env; env = env->parent) {
    for (toad_func_t *f = env->funcs; f; f = f->next) {
      if (f->is_script && f->name && strcmp(f->name, name) == 0 && f->data.script.body)
        return f;
    }
  }
  return NULL;
}

static int ts_host_module_invoke_export(toad_script_ctx_t *runtime_ctx, toad_func_t *func,
                                        const toad_value_t *args, size_t arg_count,
                                        toad_value_t *out_value) {
  toad_value_t local_args[16];
  toad_value_t result = {.type = TOAD_VAL_NULL};
  if (!runtime_ctx || !func || !out_value || arg_count > 16 || (!args && arg_count)) return -1;
  for (size_t i = 0; i < arg_count; ++i) local_args[i] = args[i];
  result = toad_call_script_function(func, arg_count, arg_count ? local_args : NULL,
                                     &runtime_ctx->env);
  if (runtime_ctx->env.aborted || runtime_ctx->env.flow == toad_FLOW_THROW) {
    toad_value_destroy(&result);
    return -1;
  }
  *out_value = result;
  return 0;
}

static toad_func_t *ts_host_module_resolve_export(toad_script_module_t *module,
                                                  toad_script_ctx_t *runtime_ctx,
                                                  size_t export_index, const char *name) {
  toad_func_t *func = NULL;
  if (runtime_ctx->host_export_functions && export_index < runtime_ctx->host_export_function_count)
    func = runtime_ctx->host_export_functions[export_index];
  if (!func) func = ts_host_module_find_export_function(runtime_ctx, name);
  (void)module;
  return func;
}

int ts_host_module_call_export(toad_script_module_t *module, toad_script_ctx_t *runtime_ctx,
                               size_t export_index, const toad_value_t *args,
                               size_t arg_count, toad_value_t *out_value) {
  const ts_host_export_entry_t *entry;
  toad_func_t *func;
  if (out_value) {
    memset(out_value, 0, sizeof(*out_value));
    out_value->type = TOAD_VAL_NULL;
  }
  if (!module || !runtime_ctx || !out_value ||
      export_index >= ts_host_module_export_count(module) || arg_count > 16 ||
      (!args && arg_count))
    return -1;
  entry = ts_host_module_entry(module, export_index);
  if (!entry || !entry->name || arg_count != entry->arity) return -1;
  ts_host_module_reset_runtime(runtime_ctx);
  if (ts_host_module_prepare_host_calls(module, runtime_ctx) != TOAD_SCRIPT_STATUS_OK) return -1;
  func = ts_host_module_resolve_export(module, runtime_ctx, export_index, entry->name);
  if (!func) return -1;
  return ts_host_module_invoke_export(runtime_ctx, func, args, arg_count, out_value);
}

static int ts_host_module_eval_initializer(toad_script_module_t *module,
                                           toad_script_ctx_t *runtime_ctx) {
  toad_node_t *root = module ? module->ast : NULL;
  if (!root) return -1;
  toad_value_t value = ts_ast_eval_program(root, &runtime_ctx->env, 1);
  toad_value_destroy(&value);
  return runtime_ctx->env.aborted || runtime_ctx->env.flow == toad_FLOW_THROW ? -1 : 0;
}

toad_script_status_t ts_host_module_execute_numeric(
    toad_script_module_t *module, size_t export_index, int use_jit,
    const double *args, size_t arg_count, double *out_result) {
  return ts_host_module_execute_numeric_with_runtime(
      module, module ? module->ctx : NULL, export_index, use_jit, args,
      arg_count, out_result);
}

toad_script_status_t ts_host_module_execute_numeric_with_runtime(
    toad_script_module_t *module, toad_script_ctx_t *runtime_ctx,
    size_t export_index, int use_jit, const double *args, size_t arg_count,
    double *out_result) {
  const ts_host_export_entry_t *entry;
  toad_func_t *func;
  toad_value_t values[16];
  toad_value_t result = {.type = TOAD_VAL_NULL};
  (void)use_jit;
  if (!module || !runtime_ctx || (!args && arg_count) || !out_result)
    return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  if (ts_host_check_owner_thread(module->ctx) != TOAD_SCRIPT_STATUS_OK)
    return TOAD_SCRIPT_STATUS_WRONG_THREAD;
  entry = ts_host_module_entry(module, export_index);
  if (!entry || !entry->name || arg_count > 16 || arg_count != entry->arity)
    return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  ts_host_module_reset_runtime(runtime_ctx);
  if (ts_host_module_prepare_host_calls(module, runtime_ctx) != TOAD_SCRIPT_STATUS_OK)
    return TOAD_SCRIPT_STATUS_RUNTIME_ERROR;
  func = ts_host_module_resolve_export(module, runtime_ctx, export_index, entry->name);
  if (!func) {
    if (ts_host_module_eval_initializer(module, runtime_ctx) != 0)
      return TOAD_SCRIPT_STATUS_RUNTIME_ERROR;
    func = ts_host_module_resolve_export(module, runtime_ctx, export_index, entry->name);
    if (!func) return TOAD_SCRIPT_STATUS_RUNTIME_ERROR;
  }
  for (size_t i = 0; i < arg_count; ++i) values[i] = toad_val_num(args[i]);
  if (ts_host_module_invoke_export(runtime_ctx, func, values, arg_count, &result) != 0)
    return TOAD_SCRIPT_STATUS_RUNTIME_ERROR;
  *out_result = ts_ast_numeric_value(result);
  toad_value_destroy(&result);
  return TOAD_SCRIPT_STATUS_OK;
}

toad_script_status_t ts_host_module_execute_initializer(
    toad_script_module_t *module, int use_jit) {
  return ts_host_module_execute_initializer_with_runtime(
      module, module ? module->ctx : NULL, use_jit);
}

toad_script_status_t ts_host_module_execute_initializer_with_runtime(
    toad_script_module_t *module, toad_script_ctx_t *runtime_ctx,
    int use_jit) {
  (void)use_jit;
  if (!module || !runtime_ctx) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  if (ts_host_check_owner_thread(module->ctx) != TOAD_SCRIPT_STATUS_OK)
    return TOAD_SCRIPT_STATUS_WRONG_THREAD;
  ts_host_module_reset_runtime(runtime_ctx);
  if (ts_host_module_prepare_host_calls(module, runtime_ctx) != TOAD_SCRIPT_STATUS_OK)
    return TOAD_SCRIPT_STATUS_RUNTIME_ERROR;
  return ts_host_module_eval_initializer(module, runtime_ctx) == 0
             ? TOAD_SCRIPT_STATUS_OK
             : TOAD_SCRIPT_STATUS_RUNTIME_ERROR;
}
