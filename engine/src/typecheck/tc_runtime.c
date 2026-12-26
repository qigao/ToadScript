#include "tc_internal.h"

/* Packed vectors lose the integer tag. Restore it only for contracts that
 * reject the double and accept the exact integer. Keep number[] packed. */
toad_value_t toad_restore_packed_integer(const toad_type_t *type, toad_value_t value,
                                         toad_env_t *env) {
  if (value.type == TOAD_VAL_NUMBER && type && !toad_type_accepts(type, value, env) &&
      value.data.number >= -9007199254740991.0 && value.data.number <= 9007199254740991.0 &&
      trunc(value.data.number) == value.data.number) {
    toad_value_t exact = toad_val_int((int64_t)value.data.number);
    if (toad_type_accepts(type, exact, env)) return exact;
  }
  return value;
}

/* A finite contract may describe an arbitrarily deep object graph.
 * Count following a back edge against one shared admission budget. */
typedef struct {
  size_t references;
  int exceeded;
} tc_value_budget_t;

static int tc_value_matches(const toad_type_t *type, toad_value_t value, toad_env_t *env,
                            unsigned depth, tc_value_budget_t *budget);

/* A Promise batch snapshots a finite sequence. This admission does not
 * give a set or typed array the mutable methods of an ordinary array. */
static int tc_sequence_value(const toad_type_t *type, toad_value_t value) {
  return value.type == TOAD_VAL_VECTOR || value.type == TOAD_VAL_LIST ||
         ((type->qualifiers & TOAD_PROMISE_BATCH) &&
          (value.type == TOAD_VAL_SET || value.type == TOAD_VAL_TYPED_ARRAY));
}

static int element_matches(const toad_type_t *type, toad_value_t value, toad_env_t *env,
                           unsigned depth, tc_value_budget_t *budget) {
  return type && (tc_value_matches(type, value, env, depth, budget) ||
                  (value.type == TOAD_VAL_NUMBER &&
                   toad_restore_packed_integer(type, value, env).type == TOAD_VAL_INTEGER));
}

/* A missing optional field and a method implemented on the prototype
 * satisfy the field without a stored value. */
static int field_matches(const toad_type_t *field, toad_value_t object, toad_env_t *env,
                         toad_value_t *child, int *present, unsigned depth,
                         tc_value_budget_t *budget) {
  if (object.type == TOAD_VAL_INSTANCE) {
    toad_instance_t *instance = object.data.instance_val.instance;
    const toad_property_t *property = toad_class_property(instance->klass, field->key, 0);
    if (property) {
      /* Structural validation must not invoke user accessors. Only compare
       * the public signatures. A later read/write executes the call frame. */
      *present = 0;
      const toad_func_t *reader = property->getter, *writer = property->setter;
      const toad_type_t *required = toad_env_type_arguments(env);
      if (!(field->qualifiers & TOAD_WRITEONLY_FIELD) &&
          (!reader || reader->access_level != TOAD_ACCESS_PUBLIC ||
           !tc_assignable_in(field, reader->data.script.body->annotation, required,
                          toad_instance_arguments_for(instance, reader->owner_class)))) return 0;
      if (!(field->qualifiers & TOAD_READONLY_FIELD) &&
          (!writer || writer->access_level != TOAD_ACCESS_PUBLIC ||
           !tc_assignable_in(writer->data.script.arg_params[0]->annotation, field,
                          toad_instance_arguments_for(instance, writer->owner_class), required))) return 0;
      return 1;
    }
    *present = toad_instance_get_field(instance, field->key, child);
    if (*present && toad_class_get_instance_field_access(instance->klass, field->key, NULL)
                        != TOAD_ACCESS_PUBLIC) {
      *present = 0;
      return 0;
    }
    if (*present && !(field->qualifiers & TOAD_READONLY_FIELD)) {
      toad_class_t *owner = NULL;
      toad_class_get_instance_field_access(instance->klass, field->key, &owner);
      const toad_type_t *declared = toad_member_type(owner, instance, field->key);
      if (declared && (declared->qualifiers & TOAD_READONLY_FIELD)) return 0;
    }
    if (!*present && field->kind == TOAD_TYPE_CALLABLE)
      return toad_instance_matches_method(instance, field, env);
  } else {
    const toad_value_t *slot = toad_map_get_ptr(&object, field->key);
    *present = slot != NULL;
    if (slot) *child = *slot;
  }
  return *present ? tc_value_matches(field, *child, env, depth, budget) : field->optional;
}

/* No script is invoked during admission. Compare the signatures we know,
 * including contravariant parameters, optional arguments and the result.
 * A native callback and unannotated values remain dynamically checked. */
static int accepts_signature(const toad_type_t *type, toad_node_t *const *params, size_t count,
                             const toad_node_t *body, const toad_type_t *required,
                             const toad_type_t *received) {
  if (tc_signature_parameters(type)) {
    if (!body || !body->type_args) return 0;
    mem_pool_t scratch;
    if (mem_init(&scratch, 0) != 0) return 0;
    tc_t ctx = {.pool = &scratch};
    toad_type_t *actual = tc_signature(&ctx, params, count, body->annotation);
    actual = tc_generic_signature(&ctx, actual, body->type_args);
    int ok = actual && tc_generic_compatible(&ctx, type, actual, required, received);
    mem_destroy(&scratch);
    return ok;
  }
  const toad_type_t *argument = type->children;
  int typed = body && body->annotation;
  for (size_t i = 0; i < count; ++i) {
    const toad_node_t *param = params[i];
    if (!param) return 0;
    if (param->annotation) typed = 1;
    int rest = param->type == TOAD_NODE_SPREAD;
    int optional = rest || param->optional_parameter || param->type == TOAD_NODE_ASSIGNMENT ||
                   param->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT;
    if ((!argument || argument->optional) && !optional) return 0;
    if (rest) {
      const toad_type_t *elem = param->annotation ? param->annotation->children : NULL;
      for (; argument; argument = argument->next) {
        const toad_type_t *actual = argument->optional == 2 ? argument->children : argument;
        if (!tc_assignable_in(elem, actual, received, required)) return 0;
      }
      break;
    }
    if (!argument) continue;
    if (argument->optional == 2 || !tc_assignable_in(param->annotation, argument, received, required)) return 0;
    argument = argument->next;
  }
  if (argument && typed) return 0;
  if (toad_is_guard(type->result) && (!body || !toad_is_guard(body->annotation))) return 0;
  return !body || tc_ignores_result(type->result) ||
         tc_assignable_in(type->result, body->annotation, required, received);
}

static const toad_type_t *parameter_type(const toad_type_t *param, toad_env_t *env) {
  const toad_type_t *arg = tc_type_argument(param, toad_env_type_arguments(env));
  return arg ? arg : param->children;
}

/* Fast O(1) inline check for non-generic, non-guarded primitive type names
 * (number, int64, string, boolean, null, void, any, unknown, float). Returns
 * 1 on match, 0 on definite mismatch, or -1 to fall through to full matching. */
static inline int tc_fast_primitive_match(const toad_type_t *type, toad_value_t value) {
  if (!type) return 1;
  if (type->kind != TOAD_TYPE_NAME || type->children || type->result || !type->name) return -1;
  const char *n = type->name;
  switch (n[0]) {
    case 'n':
      if (strcmp(n, "number") == 0)
        return value.type == TOAD_VAL_INTEGER || value.type == TOAD_VAL_NUMBER;
      if (strcmp(n, "null") == 0) return value.type == TOAD_VAL_NULL;
      break;
    case 's':
      if (strcmp(n, "string") == 0) return value.type == TOAD_VAL_STRING;
      break;
    case 'i':
      if (strcmp(n, "int64") == 0 || strcmp(n, "int") == 0 || strcmp(n, "integer") == 0)
        return value.type == TOAD_VAL_INTEGER;
      break;
    case 'b':
      if (strcmp(n, "boolean") == 0 || strcmp(n, "bool") == 0)
        return value.type == TOAD_VAL_BOOL;
      break;
    case 'a':
      if (strcmp(n, "any") == 0) return 1;
      break;
    case 'u':
      if (strcmp(n, "unknown") == 0) return 1;
      if (strcmp(n, "undefined") == 0) return value.type == TOAD_VAL_NULL;
      break;
    case 'v':
      if (strcmp(n, "void") == 0) return value.type == TOAD_VAL_NULL;
      break;
    case 'f':
      if (strcmp(n, "float") == 0) return value.type == TOAD_VAL_NUMBER;
      break;
    default: break;
  }
  return -1;
}

int toad_type_accepts(const toad_type_t *type, toad_value_t value, toad_env_t *env) {
  int fast = tc_fast_primitive_match(type, value);
  if (fast >= 0) return fast;
  tc_value_budget_t budget = {0};
  return tc_value_matches(type, value, env, 1, &budget);
}

static int tc_value_matches(const toad_type_t *type, toad_value_t value, toad_env_t *env,
                            unsigned depth, tc_value_budget_t *budget) {
  int fast = tc_fast_primitive_match(type, value);
  if (fast >= 0) return fast;
  if (named(type, "any") || named(type, "unknown")) return 1;
  if (depth > TC_MAX_DEPTH ||
      (toad_type_reference(type) && ++budget->references > TC_MAX_TYPES)) {
    budget->exceeded = 1;
    return 0;
  }
  type = toad_type_shape(type);
  if (!type) return 0;
  switch (type->kind) {
  case TOAD_TYPE_LITERAL:
    if (named(type, "string"))
      return value.type == TOAD_VAL_STRING && vstr_eq(type->literal.text, value.data.string);
    if (named(type, "boolean"))
      return value.type == TOAD_VAL_BOOL && type->literal.integer == value.data.boolean;
    if (named(type, "number"))
      return value.type == TOAD_VAL_NUMBER && type->literal.number == value.data.number;
    return value.type == TOAD_VAL_INTEGER && type->literal.integer == value.data.integer;
  case TOAD_TYPE_UNION:
    for (const toad_type_t *t = type->children; t; t = t->next)
      if (tc_value_matches(t, value, env, depth + 1, budget)) return 1;
    return 0;
  case TOAD_TYPE_TUPLE:
  case TOAD_TYPE_ARRAY: {
    int vector = value.type == TOAD_VAL_VECTOR;
    if (!tc_sequence_value(type, value)) return 0;
    if (vector && type->kind == TOAD_TYPE_ARRAY && named(type->children, "number") &&
        type->children->kind == TOAD_TYPE_NAME) return 1;
    size_t n = toad_sequence_length(value);
    const toad_type_t *item = type->children;
    for (size_t i = 0; i < n; ++i) {
      toad_value_t v = toad_sequence_get(value, i);
      if (!element_matches(item ? item : toad_tuple_tail(type), v, env, depth + 1, budget)) return 0;
      if (type->kind == TOAD_TYPE_TUPLE && item) item = item->next;
    }
    return type->kind == TOAD_TYPE_ARRAY || !item || item->optional;
  }
  case TOAD_TYPE_RECORD:
    if (!toad_value_is_object_like(&value) && value.type != TOAD_VAL_INSTANCE) return 0;
    if (type->result) {
      if (!toad_value_is_object_like(&value)) return 0;
      toad_map_iter_t it = toad_map_iter_begin(&value);
      toad_value_t item;
      while (toad_map_iter_next(&it, NULL, &item))
        if (!tc_value_matches(type->result, item, env, depth + 1, budget)) return 0;
    }
    for (const toad_type_t *field = type->children; field; field = field->next) {
      toad_value_t child;
      int present;
      if (!field_matches(field, value, env, &child, &present, depth + 1, budget)) return 0;
    }
    return 1;
  case TOAD_TYPE_CALLABLE:
    if (value.type == TOAD_VAL_FUNCTION)
      return accepts_signature(type, value.data.function.arg_params, toad_func_arg_count(value),
                               value.data.function.body, toad_env_type_arguments(env),
                               toad_env_type_arguments(value.data.function.closure_env));
    if (value.type == TOAD_VAL_BOUND_METHOD) {
      toad_func_t *method = value.data.bound_method_val.method;
      if (!method || !method->is_script) return method && !toad_is_guard(type->result);
      return accepts_signature(type, method->data.script.arg_params,
                               method->data.script.arg_count, method->data.script.body,
                               toad_env_type_arguments(env),
                               toad_instance_arguments_for(value.data.bound_method_val.instance,
                                                           method->owner_class));
    }
    return 0;
  case TOAD_TYPE_PARAMETER:
    return tc_value_matches(parameter_type(type, env), value, env, depth + 1, budget);
  case TOAD_TYPE_NAME:
    break;
  }
  if (tc_dependent(type)) {
    /* Local assertions can be evaluated in a loop. Never cache transient
     * annotations in a long-lived environment or mutate the shared AST. */
    toad_type_t view;
    const toad_type_t *resolved = tc_bind_dependent_view(type, env, &view);
    if (resolved)
      return !tc_dependent(resolved) && tc_value_matches(resolved, value, env, depth + 1, budget);
    mem_pool_t arena;
    if (mem_init(&arena, 0) != 0) return 0;
    resolved = toad_bind_contract(type, env, &arena, &view);
    int valid = resolved && !tc_dependent(resolved) &&
                tc_value_matches(resolved, value, env, depth + 1, budget);
    mem_destroy(&arena);
    return valid;
  }
  if (named(type, "@template"))
    return value.type == TOAD_VAL_STRING && tc_match_text(type, value.data.string, NULL, NULL, NULL, 0);
  if (value.type == TOAD_VAL_STRING && tc_case_kind(type))
    return tc_matches_case(tc_case_kind(type), value.data.string);
  if (named(type, "number")) return value.type == TOAD_VAL_INTEGER || value.type == TOAD_VAL_NUMBER;
  if (named(type, "float")) return value.type == TOAD_VAL_NUMBER;
  if (named(type, "int64") || named(type, "int") || named(type, "integer"))
    return value.type == TOAD_VAL_INTEGER;
  if (named(type, "boolean") || named(type, "bool")) return value.type == TOAD_VAL_BOOL;
  if (named(type, "null") || named(type, "undefined") || named(type, "void"))
    return value.type == TOAD_VAL_NULL;
  if (named(type, "object") || named(type, "map")) return toad_value_is_object_like(&value);
  if (named(type, "array")) return value.type == TOAD_VAL_LIST || value.type == TOAD_VAL_VECTOR;
  if (named(type, "function"))
    return value.type == TOAD_VAL_FUNCTION || value.type == TOAD_VAL_BOUND_METHOD;
  if (tc_generator_type(type))
    return value.type == TOAD_VAL_COROUTINE && value.data.coroutine.coro &&
           eval_generator_is_async(value.data.coroutine.coro) == named(type, "AsyncGenerator");
  if (named(type, "Promise"))
    return value.type == TOAD_VAL_ENUM &&
           vstr_eq(toad_enum_type_name(value), vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE));
  if (named(type, type_name(value.type))) return 1;
  if (value.type == TOAD_VAL_INSTANCE && type->name) {
    toad_value_t klass = toad_env_get(env, type->name);
    toad_instance_t *instance = value.data.instance_val.instance;
    return klass.type == TOAD_VAL_CLASS && toad_instance_of(instance, klass.data.class_val.klass) &&
           (!type->children || tc_matching_arguments(NULL, type->children,
                                                  toad_instance_arguments_for(instance, klass.data.class_val.klass),
                                                  toad_env_type_arguments(env), NULL));
  }
  return 0;
}

/* Only diagnose a rejected value. Follow the first failing child through
 * the same predicates used by admission, without serializing its contents. */
static void report_mismatch(const toad_type_t *type, toad_value_t value, toad_env_t *env,
                            const toad_node_t *site, const char *where) {
  type_preview_t path = {0}, expected = {0};
  tc_preview_add(&path, where ? where : "value");
  int present = 1;
  tc_value_budget_t budget = {0};
  while (type && present && path.size < sizeof(path.text) - 1) {
    type = toad_type_shape(type);
    if (type->kind == TOAD_TYPE_PARAMETER) {
      type = parameter_type(type, env);
      continue;
    }
    if (type->kind == TOAD_TYPE_RECORD &&
        (toad_value_is_object_like(&value) || value.type == TOAD_VAL_INSTANCE)) {
      const toad_type_t *field = type->children;
      toad_value_t child = {.type = TOAD_VAL_NULL};
      if (type->result) {
        toad_map_iter_t it = toad_map_iter_begin(&value);
        const char *key = NULL;
        while (toad_map_iter_next(&it, &key, &child)) {
          if (toad_type_accepts(type->result, child, env)) continue;
          tc_preview_add(&path, ".");
          tc_preview_add(&path, key);
          break;
        }
        type = type->result;
        value = child;
        continue;
      }
      while (field && field_matches(field, value, env, &child, &present, 1, &budget)) field = field->next;
      if (!field) break;
      tc_preview_add(&path, ".");
      tc_preview_add(&path, field->key);
      type = field;
      value = child;
    } else if ((type->kind == TOAD_TYPE_TUPLE || type->kind == TOAD_TYPE_ARRAY) &&
               tc_sequence_value(type, value)) {
      size_t n = toad_sequence_length(value);
      const toad_type_t *item = type->children;
      size_t i = 0;
      for (; i < n; ++i) {
        if (!item && !(item = toad_tuple_tail(type))) break;
        toad_value_t v = toad_sequence_get(value, i);
        if (!element_matches(item, v, env, 1, &budget)) { value = v; break; }
        if (type->kind == TOAD_TYPE_TUPLE) item = item->next;
      }
      if (!item) break;
      char suffix[32];
      snprintf(suffix, sizeof(suffix), "[%zu]", i);
      tc_preview_add(&path, suffix);
      type = item;
      present = i < n;
    } else break;
  }
  tc_preview_type(&expected, type, 0);
  throw_error(env, site, "Type error: %s expects '%s' but received '%s'", path.text, expected.text,
              present ? type_name(value.type) : "missing");
}

int toad_check_value(const toad_type_t *type, toad_value_t value, toad_env_t *env,
                     const toad_node_t *site, const char *where) {
  const toad_type_t *resolved = type;
  if (resolved && resolved->kind == TOAD_TYPE_PARAMETER)
    resolved = parameter_type(resolved, env);
  int fast = tc_fast_primitive_match(resolved, value);
  if (fast == 1) return 1;
  if (fast == 0) {
    report_mismatch(type, value, env, site, where);
    return 0;
  }
  tc_value_budget_t budget = {0};
  if (tc_value_matches(resolved, value, env, 1, &budget)) return 1;
  if (budget.exceeded)
    throw_error(env, site, "Type check limit exceeded for %s", where ? where : "value");
  else report_mismatch(type, value, env, site, where);
  return 0;
}

/* A partial mutation may only modify the selected variant. Switching a
 * discriminant requires a whole new value checked against the union. */
const toad_type_t *toad_active_type(const toad_type_t *contract, toad_value_t value,
                                   toad_env_t *env) {
  contract = toad_type_shape(contract);
  if (!contract) return NULL;
  if (contract->kind == TOAD_TYPE_PARAMETER) {
    const toad_type_t *actual = parameter_type(contract, env);
    return actual ? toad_active_type(actual, value, env) : contract;
  }
  if (contract->kind != TOAD_TYPE_UNION) return contract;
  for (const toad_type_t *part = contract->children; part; part = part->next)
    if (toad_type_accepts(part, value, env)) return toad_active_type(part, value, env);
  return NULL;
}

/* An empty array matches more than one variant. All old and new items
 * must fit a single branch. Never choose a different branch for each item. */
static int accepts_resize(const toad_type_t *type, toad_value_t current,
                          const toad_value_t *items, size_t count, int push, toad_env_t *env) {
  if (!type) return 1;
  if (type->qualifiers & TOAD_READONLY_ITEMS) return 0;
  if (toad_type_reference(type))
    return accepts_resize(type->result, current, items, count, push, env);
  if (type->kind == TOAD_TYPE_PARAMETER)
    return accepts_resize(parameter_type(type, env), current, items, count, push, env);
  if (type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p=type->children;p;p=p->next)
      if (toad_type_accepts(p,current,env) && accepts_resize(p,current,items,count,push,env)) return 1;
    return 0;
  }
  if (type->kind == TOAD_TYPE_TUPLE) {
    size_t size = current.type == TOAD_VAL_VECTOR ? current.data.vector.size : current.data.list.count;
    if (type->result && (type->result->qualifiers & TOAD_READONLY_ITEMS)) return 0;
    const toad_type_t *slot = type->children;
    if (!push) {
      for (; slot && !slot->optional; slot = slot->next) {
        if (!size) return 0;
        --size;
      }
      return size != 0;
    }
    /* Validate the whole batch before extending the array. Optional
     * positions are filled in order, followed by the homogeneous rest. */
    while (size && slot) {
      slot = slot->next;
      --size;
    }
    if (!slot && !type->result) return 0;
    for (size_t i = 0; i < count; ++i) {
      const toad_type_t *item = slot ? slot : toad_tuple_tail(type);
      if (!item || !toad_type_accepts(item, items[i], env)) return 0;
      if (slot) slot = slot->next;
    }
    return 1;
  }
  if (type->kind == TOAD_TYPE_ARRAY)
    for (size_t i=0;i<count;++i)
      if (!toad_type_accepts(type->children,items[i],env)) return 0;
  return 1;
}

int toad_check_resize(toad_env_t *env, const toad_node_t *site, const char *name,
                      const toad_type_t *type, toad_value_t current, const toad_value_t *items,
                      size_t count, int push) {
  if (accepts_resize(type,current,items,count,push,env)) return 1;
  if (type && (type->qualifiers & TOAD_READONLY_ITEMS))
    throw_error(env, site, "Type error: cannot resize readonly array '%s'", name);
  else if (type && type->kind == TOAD_TYPE_TUPLE && (!type->result || !push))
    throw_error(env,site,"Type error: cannot resize a tuple");
  else
    throw_error(env,site,"Type error: incompatible array elements for '%s'",name);
  return 0;
}

int toad_type_wants_integer(const toad_type_t *type) {
  if (!type) return 0;
  if (type->kind == TOAD_TYPE_PARAMETER) return toad_type_wants_integer(type->children);
  if (type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = type->children; p; p = p->next)
      if (toad_type_wants_integer(p)) return 1;
  }
  return named(type,"int64") || named(type,"int") || named(type,"integer");
}

static int type_needs_object_materialize_inner(const toad_type_t *type, toad_env_t *env,
                                               const toad_type_path_t *outer, unsigned depth) {
  if (!type) return 0;
  if (depth > 16) return 1;
  if (toad_type_reference(type)) {
    if (toad_type_parent(outer, type->result)) return 0;
    toad_type_path_t path = {type, NULL, outer};
    return type_needs_object_materialize_inner(type->result, env, &path, depth + 1);
  }
  if (type->kind == TOAD_TYPE_PARAMETER)
    return type_needs_object_materialize_inner(parameter_type(type, env), env, outer, depth + 1);
  if (type->kind == TOAD_TYPE_ARRAY || type->kind == TOAD_TYPE_TUPLE) return 1;
  if (type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = type->children; p; p = p->next)
      if (type_needs_object_materialize_inner(p, env, outer, depth + 1)) return 1;
    return 0;
  }
  if (type->kind == TOAD_TYPE_RECORD) {
    toad_type_path_t path = {type, NULL, outer};
    if (type->result && type_needs_object_materialize_inner(type->result, env, &path, depth + 1))
      return 1;
    for (const toad_type_t *f = type->children; f; f = f->next)
      if (type_needs_object_materialize_inner(f, env, &path, depth + 1)) return 1;
    return 0;
  }
  return 0;
}

int toad_type_needs_object_materialize(const toad_type_t *type, toad_env_t *env) {
  return type_needs_object_materialize_inner(type, env, NULL, 0);
}

/* Numeric literals are packed into doubles. An explicit integer element
 * contract needs an integer on every read, including from an empty array
 * after push. Only convert exactly representable elements and only in an
 * independently owned binding or result. Ordinary number[] stays packed. */
int toad_materialize_elements(const toad_type_t *type, toad_value_t *owned, toad_env_t *env) {
  if (!type || !owned || (owned->type != TOAD_VAL_VECTOR && owned->type != TOAD_VAL_LIST &&
                          !toad_value_is_object_like(owned))) return 1;
  type = toad_active_type(type,*owned,env);
  if (!type) return 1;
  if (type->kind == TOAD_TYPE_RECORD && toad_value_is_object_like(owned)) {
    if (type->result) {
      toad_map_iter_t it = toad_map_iter_begin(owned);
      const char *key;
      while (toad_map_iter_next(&it, &key, NULL)) {
        toad_value_t *item = toad_map_get_ptr(owned, key);
        if (!toad_materialize_elements(type->result, item, env)) return 0;
      }
    }
    for (const toad_type_t *p=type->children;p;p=p->next) {
      toad_value_t *item = toad_map_get_ptr(owned,p->key);
      if (item && !toad_materialize_elements(p,item,env)) return 0;
    }
    return 1;
  }
  if (type->kind != TOAD_TYPE_ARRAY && type->kind != TOAD_TYPE_TUPLE) return 1;
  int tuple = type->kind == TOAD_TYPE_TUPLE;
  const toad_type_t *element = type->children;
  const toad_type_t *rest = toad_tuple_tail(type);
  if (owned->type == TOAD_VAL_VECTOR) {
    const toad_type_t *p = element;
    while (p && !toad_type_wants_integer(p->kind == TOAD_TYPE_PARAMETER ? parameter_type(p, env) : p))
      p = tuple ? p->next : NULL;
    if (!p && !toad_type_wants_integer(rest && rest->kind == TOAD_TYPE_PARAMETER
                                           ? parameter_type(rest, env) : rest)) return 1;
    toad_value_t list = toad_val_list_empty();
    for (size_t i=0;i<owned->data.vector.size;++i) {
      toad_value_t value = toad_val_num(owned->data.vector.data[i]);
      value = toad_restore_packed_integer(element ? element : rest, value, env);
      if (toad_list_push(&list,value) != 0) {
        toad_value_destroy(&list);
        env->aborted=1;
        snprintf(env->error_msg,sizeof(env->error_msg),"Cannot store integer array");
        return 0;
      }
      if (tuple && element) element=element->next;
    }
    toad_value_destroy(owned);
    *owned=list;
  } else if (owned->type == TOAD_VAL_LIST) {
    for (size_t i=0; (element || rest) && i<owned->data.list.count; ++i) {
      toad_value_t *item=&owned->data.list.items[i];
      const toad_type_t *contract = element ? element : rest;
      if (item->type == TOAD_VAL_NUMBER)
        *item = toad_restore_packed_integer(contract, *item, env);
      else if (!toad_materialize_elements(contract,item,env)) return 0;
      if (tuple && element) element=element->next;
    }
  }
  return 1;
}

/* The constructor of the declaring class may initialize its own readonly
 * fields via this. Writing through a shallow readonly field is distinct
 * from replacing the field itself. */
int toad_check_class_write(toad_class_t *owner, const char *name, toad_instance_t *instance, int direct,
                           const toad_node_t *receiver, toad_env_t *env, toad_value_t *owned) {
  const toad_type_t *type = toad_member_type(owner, instance, name);
  if (!type) return 1;
  if (direct && (type->qualifiers & TOAD_READONLY_FIELD) &&
      (!instance || !receiver || receiver->type != TOAD_NODE_THIS ||
       !env->current_method_is_constructor || eval_current_class(env) != owner)) {
    throw_error(env, receiver, "Cannot assign readonly field '%s'", name);
    return 0;
  }
  if (type->optional && owned->type == TOAD_VAL_NULL) return 1;
  return toad_check_value(type, *owned, env, receiver, name) &&
         toad_materialize_elements(type, owned, env);
}

/* Descend through value containers without retaining a pointer across
 * another evaluation. A readonly field protects its own slot, while a
 * readonly array protects element stores through any access path. */
int toad_project_element(toad_env_t *env, const toad_node_t *site, const char *name,
                         const toad_type_t **projection, toad_value_t current, const char *key,
                         size_t index, int writing) {
  const toad_type_t *declared = *projection;
  if (!declared) return 1;
  const toad_type_t *contract = toad_active_type(declared, current, env);
  if (!contract) {
    throw_error(env, site, "Type error: no matching variant for '%s'", name);
    return 0;
  }
  const toad_type_t *type = NULL;
  if (contract->kind == TOAD_TYPE_RECORD && key) {
    type = tc_field(contract, key);
    if (!type) type = contract->result;
  } else if (contract->kind == TOAD_TYPE_ARRAY) type = contract->children;
  else if (contract->kind == TOAD_TYPE_TUPLE) {
    type = contract->children;
    while (type && index) {
      type = type->next;
      --index;
    }
    if (!type) type = toad_tuple_tail(contract);
    if (!type) {
      throw_error(env, site, "Type error: tuple index out of range");
      return 0;
    }
  }
  if (writing && (((declared->qualifiers | contract->qualifiers) & TOAD_READONLY_ITEMS) ||
                  (key && type && (type->qualifiers & TOAD_READONLY_FIELD)))) {
    throw_error(env, site, "Type error: cannot write readonly entry '%s'", key ? key : name);
    return 0;
  }
  *projection = type;
  return 1;
}

int toad_check_element(toad_env_t *env, const toad_node_t *site, const char *name, const char *key,
                       size_t index, toad_value_t value) {
  const toad_type_t *type = toad_env_annotation(env, name);
  if (!type) return 1;
  toad_value_t current = {.type = TOAD_VAL_NULL};
  if (type->kind == TOAD_TYPE_UNION || type->kind == TOAD_TYPE_PARAMETER)
    current = toad_env_get(env, name);
  return toad_project_element(env, site, name, &type, current, key, index, 1) &&
         toad_check_value(type, value, env, site, key ? key : name);
}
