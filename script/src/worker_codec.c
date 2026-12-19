#include "worker_codec.h"
#include <toad/engine.h>
#include <toad/detail/evaluation.h>

#include <stdlib.h>
#include <string.h>

static ts_worker_payload_t *worker_payload_create(void) {
  ts_worker_payload_t *payload = calloc(1, sizeof(*payload));
  if (payload && mem_init(&payload->arena, 0) != 0) {
    free(payload);
    return NULL;
  }
  return payload;
}

void ts_worker_payload_destroy(ts_worker_payload_t *payload) {
  if (!payload) return;
  for (size_t i = 0; i < payload->child_count; ++i)
    ts_worker_payload_destroy(payload->children[i]);
  if (payload->numbers) mem_buffer_release(payload->numbers);
  mem_destroy(&payload->arena);
  free(payload);
}

static char *worker_copy_text(mem_pool_t *arena, toad_script_string_view_t text) {
  if (!arena || (text.size && !text.data) || text.size == SIZE_MAX) return NULL;
  char *copy = mem_alloc(arena, text.size + 1);
  if (copy) {
    memcpy(copy, text.data, text.size);
    copy[text.size] = '\0';
  }
  return copy;
}

static int charge_text(size_t *left, toad_script_string_view_t text) {
  if (text.size >= *left) return 0;
  *left -= text.size + 1;
  return 1;
}

/* Account for each owned node, pointer array and text allocation before the
 * Engine copy. Limit depth before walking any child of an admitted node. */
typedef struct {
  size_t bytes;
  size_t nodes;
  uint32_t max_depth;
  unsigned char *key;
  size_t key_size;
  size_t key_capacity;
} worker_ast_budget_t;

static int ast_key_write(worker_ast_budget_t *budget, const void *data, size_t size) {
  if (size > budget->key_capacity - budget->key_size) return 0;
  if (size && budget->key) memcpy(budget->key + budget->key_size, data, size);
  budget->key_size += size;
  return 1;
}

#define AST_KEY_FIELD(budget, field) ast_key_write((budget), &(field), sizeof(field))

static int ast_charge(worker_ast_budget_t *budget, size_t count, size_t size) {
  if (!budget || !size || count > budget->bytes / size) return 0;
  budget->bytes -= count * size;
  return 1;
}

static int ast_name(worker_ast_budget_t *budget, const char *name) {
  if (!budget || !name) return 0;
  size_t length = strlen(name);
  if (length == SIZE_MAX) return 0;
  size_t size = length + 1;
  return AST_KEY_FIELD(budget, size) && ast_charge(budget, size, 1) &&
         ast_key_write(budget, name, size);
}

static int ast_node(worker_ast_budget_t *budget, const toad_node_t *node, uint32_t depth);

static int ast_list(worker_ast_budget_t *budget, toad_node_t *const *items, size_t count,
                    uint32_t depth) {
  if ((count && !items) || !AST_KEY_FIELD(budget, count) ||
      !ast_charge(budget, count, sizeof(*items))) return 0;
  for (size_t i = 0; i < count; ++i) {
    if (!items[i]) return 0;
    if (!ast_node(budget, items[i], depth)) return 0;
  }
  return 1;
}

static int ast_type_path(worker_ast_budget_t *budget, const toad_type_t *type, uint32_t depth,
                         const toad_type_path_t *outer) {
  for (; type; type = type->next) {
    if (!budget->nodes || depth > budget->max_depth ||
        !ast_charge(budget, 1, sizeof(*type)) ||
        !AST_KEY_FIELD(budget, type->kind) || !AST_KEY_FIELD(budget, type->optional) ||
        !AST_KEY_FIELD(budget, type->qualifiers) ||
        !ast_name(budget, type->name) || !ast_name(budget, type->key ? type->key : "")) return 0;
    --budget->nodes;
    if (type->kind == TOAD_TYPE_LITERAL) {
      if (!strcmp(type->name, "string")) {
        vstr text = type->literal.text;
        if (text.len == SIZE_MAX || (!text.data && text.len) ||
            !ast_charge(budget, text.len + 1, 1) || !AST_KEY_FIELD(budget, text.len) ||
            !ast_key_write(budget, text.data, text.len)) return 0;
      } else if (!strcmp(type->name, "number")) {
        if (!AST_KEY_FIELD(budget, type->literal.number)) return 0;
      } else if (!AST_KEY_FIELD(budget, type->literal.integer)) return 0;
    }
    toad_type_path_t path = {type, NULL, outer};
    if (!ast_type_path(budget, type->children, depth + 1, &path)) return 0;
    if (toad_type_reference(type)) {
      /* Cache keys encode an ancestor distance, never an arena address.
       * A projected subtree may reach its definition here for the first time. */
      if (!type->result) return 0;
      uint32_t distance = 1;
      const toad_type_path_t *p = &path;
      for (; p && p->source != type->result; p = p->outer) ++distance;
      if (!p) distance = 0;
      if (!AST_KEY_FIELD(budget, distance)) return 0;
      if (distance) continue;
    }
    if (!ast_type_path(budget, type->result, depth + 1, &path)) return 0;
  }
  int end = -1;
  return AST_KEY_FIELD(budget, end);
}

static int ast_type(worker_ast_budget_t *budget, const toad_type_t *type, uint32_t depth) {
  return ast_type_path(budget, type, depth, NULL);
}

static int ast_node(worker_ast_budget_t *budget, const toad_node_t *node, uint32_t depth) {
  int type = node ? (int)node->type : -1;
  if (!AST_KEY_FIELD(budget, type)) return 0;
  if (!node) return 1;
  if (!budget->nodes || depth > budget->max_depth ||
      !ast_charge(budget, 1, sizeof(*node)) ||
      !AST_KEY_FIELD(budget, node->optional_chain) || !AST_KEY_FIELD(budget, node->update) ||
      !AST_KEY_FIELD(budget, node->line) || !AST_KEY_FIELD(budget, node->column)) return 0;
  --budget->nodes;
  ++depth;
  if (!AST_KEY_FIELD(budget, node->optional_parameter) ||
      !ast_type(budget, node->annotation, depth) ||
      !ast_type(budget, node->type_args, depth)) return 0;
  switch (node->type) {
    case TOAD_NODE_INTEGER:
      return AST_KEY_FIELD(budget, node->data.integer);
    case TOAD_NODE_NUMBER:
      return AST_KEY_FIELD(budget, node->inferred_type) && AST_KEY_FIELD(budget, node->data.number);
    case TOAD_NODE_NULL:
      return 1;
    case TOAD_NODE_STRING:
      return (node->data.string.value.len == 0 || node->data.string.value.data) &&
             node->data.string.value.len < SIZE_MAX &&
             ast_charge(budget, node->data.string.value.len + 1, 1) &&
             AST_KEY_FIELD(budget, node->data.string.value.len) &&
             ast_key_write(budget, node->data.string.value.data, node->data.string.value.len);
    case TOAD_NODE_TYPE_ALIAS:
    case TOAD_NODE_VARIABLE:
      return ast_name(budget, node->data.variable.name);
    case TOAD_NODE_CONSTANT_DECL:
    case TOAD_NODE_ASSIGNMENT:
      return AST_KEY_FIELD(budget, node->data.assignment.declaration) &&
             ast_name(budget, node->data.assignment.name) &&
             ast_node(budget, node->data.assignment.value, depth);
    case TOAD_NODE_BLOCK:
      return AST_KEY_FIELD(budget, node->data.block.bind_receiver) &&
             AST_KEY_FIELD(budget, node->data.block.is_generator) &&
             AST_KEY_FIELD(budget, node->data.block.is_async_body) &&
             ast_list(budget, node->data.block.statements, node->data.block.count, depth);
    case TOAD_NODE_GENERATOR_FUNCTION:
    case TOAD_NODE_FUNCTION_DEFINITION:
      return ast_name(budget, node->data.func_def.name) &&
             ast_list(budget, node->data.func_def.arg_params, node->data.func_def.arg_count, depth) &&
             ast_node(budget, node->data.func_def.body, depth);
    case TOAD_NODE_INVOKE:
      return node->data.function.callee && ast_node(budget, node->data.function.callee, depth) &&
             ast_list(budget, node->data.function.args, node->data.function.arg_count, depth);
    case TOAD_NODE_FUNCTION_CALL:
      return ast_name(budget, node->data.function.name) &&
             ast_list(budget, node->data.function.args, node->data.function.arg_count, depth);
    case TOAD_NODE_FLOW:
      return AST_KEY_FIELD(budget, node->data.flow.type) &&
             ast_node(budget, node->data.flow.value, depth);
    case TOAD_NODE_BINARY_OP:
      return AST_KEY_FIELD(budget, node->data.binary.op) &&
             ast_node(budget, node->data.binary.left, depth) &&
             ast_node(budget, node->data.binary.right, depth);
    case TOAD_NODE_IF:
      return ast_node(budget, node->data.if_stmt.condition, depth) &&
             ast_node(budget, node->data.if_stmt.if_branch, depth) &&
             ast_node(budget, node->data.if_stmt.else_branch, depth);
    case TOAD_NODE_WHILE:
      return ast_node(budget, node->data.while_loop.condition, depth) &&
             ast_node(budget, node->data.while_loop.body, depth);
    case TOAD_NODE_DO_WHILE:
      return ast_node(budget, node->data.do_while.condition, depth) &&
             ast_node(budget, node->data.do_while.body, depth);
    case TOAD_NODE_FOR:
      return ast_node(budget, node->data.for_loop.init, depth) &&
             ast_node(budget, node->data.for_loop.condition, depth) &&
             ast_node(budget, node->data.for_loop.post, depth) &&
             ast_node(budget, node->data.for_loop.body, depth);
    case TOAD_NODE_FOR_IN:
      return AST_KEY_FIELD(budget, node->data.for_in.declaration) &&
             AST_KEY_FIELD(budget, node->data.for_in.of_values) &&
             ast_name(budget, node->data.for_in.var_name) &&
             ast_node(budget, node->data.for_in.collection, depth) &&
             ast_node(budget, node->data.for_in.body, depth);
    case TOAD_NODE_VECTOR:
      return ast_list(budget, node->data.vector.elements, node->data.vector.count, depth);
    case TOAD_NODE_MAP_LITERAL:
      if ((node->data.map_literal.count && !node->data.map_literal.keys) ||
          !ast_charge(budget, node->data.map_literal.count, sizeof(char *)) ||
          !ast_list(budget, node->data.map_literal.values, node->data.map_literal.count, depth))
        return 0;
      for (size_t i = 0; i < node->data.map_literal.count; ++i) {
        if (!ast_name(budget, node->data.map_literal.keys[i])) return 0;
      }
      return 1;
    case TOAD_NODE_INDEX_SET:
    case TOAD_NODE_INDEX:
      return AST_KEY_FIELD(budget, node->data.index_access.op) &&
             ast_node(budget, node->data.index_access.value, depth) &&
             ast_node(budget, node->data.index_access.array, depth) &&
             ast_node(budget, node->data.index_access.index, depth);
    case TOAD_NODE_SLICE:
      return ast_node(budget, node->data.slice.array, depth) &&
             ast_node(budget, node->data.slice.start, depth) &&
             ast_node(budget, node->data.slice.end, depth);
    case TOAD_NODE_MEMBER_ACCESS:
      return AST_KEY_FIELD(budget, node->data.member_access.optional) &&
             ast_name(budget, node->data.member_access.member) &&
             ast_node(budget, node->data.member_access.object, depth);
    case TOAD_NODE_MEMBER_SET:
      return ast_name(budget, node->data.member_set.member) &&
             ast_node(budget, node->data.member_set.object, depth) &&
             ast_node(budget, node->data.member_set.value, depth);
    case TOAD_NODE_TYPE_ASSERTION:
      return node->data.type_assertion.expression &&
             (unsigned)node->data.type_assertion.kind <= TOAD_ASSERT_NON_NULL &&
             (node->data.type_assertion.kind >= TOAD_ASSERT_CONST || node->annotation) &&
             AST_KEY_FIELD(budget, node->data.type_assertion.kind) &&
             ast_node(budget, node->data.type_assertion.expression, depth);
    case TOAD_NODE_SPREAD:
      return ast_node(budget, node->data.spread.child, depth);
    case TOAD_NODE_YIELD:
      return ast_node(budget, node->data.yield_expr.value, depth);
    case TOAD_NODE_THROW:
      return ast_node(budget, node->data.throw_stmt.value, depth);
    case TOAD_NODE_TRY_CATCH:
      return ast_name(budget, node->data.try_catch.catch_var ? node->data.try_catch.catch_var : "") &&
             ast_node(budget, node->data.try_catch.try_body, depth) &&
             ast_node(budget, node->data.try_catch.catch_body, depth) &&
             ast_node(budget, node->data.try_catch.finally_body, depth);
    default:
      return 0;
  }
}

static worker_ast_budget_t ast_budget(const ts_host_value_limits_t *limits) {
  return (worker_ast_budget_t){.bytes = limits->max_bytes, .nodes = limits->max_nodes,
                               .max_depth = limits->max_depth, .key_capacity = SIZE_MAX};
}

int ts_worker_ast_fits(const toad_node_t *node, const ts_host_value_limits_t *limits) {
  if (!node || !limits) return 0;
  worker_ast_budget_t budget = ast_budget(limits);
  return ast_node(&budget, node, 1);
}

static toad_script_status_t worker_clone_ast(const toad_node_t *source,
                                            const worker_ast_budget_t *budget,
                                            worker_ast_budget_t *copied,
                                            toad_node_t **out) {
  mem_pool_t *arena = malloc(sizeof(*arena));
  if (!arena) return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  if (mem_init(arena, 0) != 0) {
    free(arena);
    return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  }
  toad_node_t *copy = toad_node_copy(source, arena);
  if (!copy || !ast_node(copied, copy, 1) || copied->bytes != budget->bytes ||
      copied->nodes != budget->nodes || copied->key_size != budget->key_size) {
    mem_destroy(arena);
    free(arena);
    return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  }
  *out = copy;
  return TOAD_SCRIPT_STATUS_OK;
}

toad_script_status_t ts_worker_clone_ast(const toad_node_t *source,
                                        const ts_host_value_limits_t *limits,
                                        toad_node_t **out) {
  if (!source || !limits || !out) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  *out = NULL;
  worker_ast_budget_t budget = ast_budget(limits);
  if (!ast_node(&budget, source, 1)) return TOAD_SCRIPT_STATUS_VALIDATION_ERROR;
  worker_ast_budget_t copied = ast_budget(limits);
  return worker_clone_ast(source, &budget, &copied, out);
}

static toad_script_status_t worker_copy_ast(const toad_node_t *source,
                                            ts_host_value_limits_t *limits,
                                            ts_worker_input_t *input) {
  worker_ast_budget_t budget = ast_budget(limits);
  if (!ast_node(&budget, source, 1)) return TOAD_SCRIPT_STATUS_VALIDATION_ERROR;
  if (budget.key_size > budget.bytes) return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
  worker_ast_budget_t copied = ast_budget(limits);
  copied.key = mem_alloc(&input->payload->arena, budget.key_size);
  if (!copied.key) return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  copied.key_capacity = budget.key_size;
  toad_script_status_t status = worker_clone_ast(source, &budget, &copied, &input->ast);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;
  limits->max_bytes = budget.bytes - budget.key_size;
  input->code_key = vstr_from_buf((const char *)copied.key, copied.key_size);
  return TOAD_SCRIPT_STATUS_OK;
}

void ts_worker_input_dispose(ts_worker_input_t *input) {
  if (input->ast) toad_free(input->ast);
  ts_worker_payload_destroy(input->payload);
  *input = (ts_worker_input_t){0};
}

toad_script_status_t ts_worker_encode_input(const ts_worker_request_t *source,
                                             const ts_worker_map_options_t *map,
                                             const ts_host_value_limits_t *limits,
                                             ts_worker_input_t *out) {
  if (!source || !limits || !out) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  *out = (ts_worker_input_t){0};
  if ((!source->ast && (!source->source.data || !source->source.size)) ||
      (source->ast && source->source.size) || !source->entry.data ||
      !source->entry.size ||
      (source->mode != TOAD_SCRIPT_EXEC_INTERPRETER && source->mode != TOAD_SCRIPT_EXEC_JIT))
    return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;

  ts_host_value_limits_t remaining = *limits;
  if (!charge_text(&remaining.max_bytes, source->source) ||
      !charge_text(&remaining.max_bytes, source->entry) || !remaining.max_bytes)
    return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;

  if (memchr(source->entry.data, '\0', source->entry.size) ||
      (source->source.size && memchr(source->source.data, '\0', source->source.size)))
    return TOAD_SCRIPT_STATUS_VALIDATION_ERROR;

  ts_worker_payload_t *payload = worker_payload_create();
  if (!payload) return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  ts_worker_input_t input = {.payload = payload};
  toad_script_status_t status = TOAD_SCRIPT_STATUS_OK;
  if (source->ast) status = worker_copy_ast(source->ast, &remaining, &input);
  toad_script_value_view_t arguments = {.kind = TOAD_SCRIPT_VALUE_ARRAY};
  arguments.as.array = source->arguments;
  if (status == TOAD_SCRIPT_STATUS_OK && !remaining.max_bytes)
    status = TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
  if (status == TOAD_SCRIPT_STATUS_OK) {
    if (map && map->numeric_count) {
      size_t count = map->numeric_count;
      if (!map->numeric_items || count >= remaining.max_nodes || remaining.max_depth < 2 ||
          count > remaining.max_bytes / sizeof(double)) {
        status = TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
      } else {
        size_t bytes = count * sizeof(double);
        payload->numbers = mem_get_buffer(&payload->arena, bytes);
        if (!payload->numbers) status = TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
        else {
          memcpy(payload->numbers->data, map->numeric_items, bytes);
          mem_set_used(payload->numbers, bytes);
        }
      }
    } else {
      status = ts_host_clone_value_view(&payload->arena, &arguments, &remaining, &payload->value);
    }
  }
  if (status == TOAD_SCRIPT_STATUS_OK) {
    ts_worker_request_t copy = *source;
    copy.ast = NULL;
    if (input.ast) copy.source = (toad_script_string_view_t){0};
    else copy.source.data = worker_copy_text(&payload->arena, source->source);
    copy.entry.data = worker_copy_text(&payload->arena, source->entry);
    if ((copy.source.data || input.ast) && copy.entry.data) {
      copy.arguments = payload->value.as.array;
      input.request = copy;
      *out = input;
      return TOAD_SCRIPT_STATUS_OK;
    }
    status = TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  }
  ts_worker_input_dispose(&input);
  return status;
}

toad_script_status_t ts_worker_output_array(size_t count, ts_host_value_limits_t *remaining,
                                           ts_worker_payload_t **out,
                                           toad_script_value_view_t **items) {
  if (!remaining || !out || !items) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  *out = NULL;
  *items = NULL;
  if (count >= remaining->max_nodes || count > remaining->max_bytes / sizeof(**items) ||
      (count && remaining->max_depth < 2)) return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
  ts_worker_payload_t *payload = worker_payload_create();
  if (!payload) return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  toad_script_value_view_t *views = NULL;
  if (count) {
    views = mem_alloc_array(&payload->arena, sizeof(*views), count);
    if (!views) {
      ts_worker_payload_destroy(payload);
      return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
    }
  }
  payload->value.kind = TOAD_SCRIPT_VALUE_ARRAY;
  payload->value.as.array = (toad_script_array_view_t){views, count};
  remaining->max_bytes -= count * sizeof(*views);
  --remaining->max_nodes;
  --remaining->max_depth;
  *out = payload;
  *items = views;
  return TOAD_SCRIPT_STATUS_OK;
}

toad_script_status_t ts_worker_merge_arrays(ts_worker_result_t *parts, size_t count,
                                          const ts_host_value_limits_t *limits,
                                          ts_worker_payload_t **out) {
  if ((!parts && count) || !limits || !out) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  *out = NULL;
  size_t size = 0;
  for (size_t i = 0; i < count; ++i) {
    if (!parts[i].payload || parts[i].payload->value.kind != TOAD_SCRIPT_VALUE_ARRAY)
      return TOAD_SCRIPT_STATUS_VALIDATION_ERROR;
    size_t n = parts[i].payload->value.as.array.count;
    if (n > limits->max_nodes - size) return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
    size += n;
  }
  ts_host_value_limits_t budget = *limits;
  ts_worker_payload_t *merged;
  toad_script_value_view_t *views;
  toad_script_status_t status = ts_worker_output_array(size, &budget, &merged, &views);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;
  size_t position = 0;
  for (size_t i = 0; i < count; ++i) {
    toad_script_array_view_t part = parts[i].payload->value.as.array;
    if (part.count) memcpy(views + position, part.items, part.count * sizeof(*views));
    position += part.count;
  }
  status = ts_host_validate_value_view(&merged->value, limits);
  if (status == TOAD_SCRIPT_STATUS_OK) {
    merged->children = mem_alloc_array(&merged->arena, sizeof(*merged->children), count);
    if (!merged->children) status = TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  }
  if (status != TOAD_SCRIPT_STATUS_OK) {
    ts_worker_payload_destroy(merged);
    return status;
  }
  for (size_t i = 0; i < count; ++i) {
    merged->children[i] = parts[i].payload;
    parts[i].payload = NULL;
  }
  merged->child_count = count;
  *out = merged;
  return TOAD_SCRIPT_STATUS_OK;
}

toad_script_status_t ts_worker_encode_output(const toad_script_value_view_t *value,
                                              const ts_host_value_limits_t *limits,
                                              ts_worker_payload_t **out) {
  if (!value || !limits || !out) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  *out = NULL;
  ts_worker_payload_t *payload = worker_payload_create();
  if (!payload) return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  toad_script_status_t status =
      ts_host_clone_value_view(&payload->arena, value, limits, &payload->value);
  if (status == TOAD_SCRIPT_STATUS_OK) {
    *out = payload;
  } else {
    ts_worker_payload_destroy(payload);
  }
  return status;
}
