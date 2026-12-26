#include "tc_internal.h"

static int tc_charge_path(tc_t *ctx, const toad_type_t *type, unsigned depth,
                          const toad_type_path_t *outer) {
  for (; type; type = type->next) {
    if (depth > TC_MAX_DEPTH || ++ctx->persisted > TC_MAX_TYPES) return 0;
    if (type->kind == TOAD_TYPE_LITERAL && named(type, "string")) {
      size_t units = type->literal.text.len / sizeof(toad_type_t);
      if (units > TC_MAX_TYPES - ctx->persisted) return 0;
      ctx->persisted += units;
    }
    toad_type_path_t path = {type, NULL, outer};
    if (type->children && !tc_charge_path(ctx, type->children, depth + 1, &path)) return 0;
    if (toad_type_reference(type) && toad_type_parent(&path, type->result)) continue;
    if (type->result && !tc_charge_path(ctx, type->result, depth + 1, &path)) return 0;
  }
  return 1;
}

static int tc_charge_copy(tc_t *ctx, const toad_type_t *type, unsigned depth) {
  return tc_charge_path(ctx, type, depth, NULL);
}

toad_type_t *tc_persist(tc_t *ctx, const toad_node_t *site, const toad_type_t *type) {
  if (ctx->failed) return NULL;
  if (!tc_charge_copy(ctx, type, 1)) {
    tc_error(ctx, site, "Type expansion limit exceeded");
    return NULL;
  }
  return toad_type_copy(type, ctx->syntax);
}

toad_type_t *tc_annotation(tc_t *ctx, toad_node_t *site) {
  if (!site || !site->annotation || ctx->failed) return NULL;
  toad_type_t *type = tc_resolve(ctx, site, site->annotation);
  if (ctx->failed) return NULL;
  toad_type_t *owned = tc_persist(ctx, site, type);
  if (!owned) {
    tc_error(ctx, site, "Out of memory resolving an annotation");
    return NULL;
  }
  site->annotation = owned;
  return owned;
}

static const char *param_name(const toad_node_t *arg) {
  if (!arg) return NULL;
  switch (arg->type) {
  case TOAD_NODE_VARIABLE:
    return arg->data.variable.name;
  case TOAD_NODE_ASSIGNMENT:
    return arg->data.assignment.name;
  case TOAD_NODE_SPREAD:
    return param_name(arg->data.spread.child);
  default:
    return NULL;
  }
}

toad_type_t *tc_generic_signature(tc_t *ctx, toad_type_t *type, toad_type_t *parameters) {
  if (!type || !parameters) return type;
  type->result = tc_item(ctx, type->result, NULL);
  if (!type->result) return NULL;
  type->result->next = parameters;
  type->qualifiers |= TOAD_GENERIC_CALLABLE;
  return type;
}

toad_type_t *tc_signature(tc_t *ctx, toad_node_t *const *args, size_t count,
                                 toad_type_t *returns) {
  toad_type_t *type = tc_new(ctx, TOAD_TYPE_CALLABLE, "function");
  if (!type) return NULL;
  toad_type_t **tail = &type->children;
  for (size_t i = 0; i < count; ++i) {
    toad_node_t *arg = args[i];
    if (!arg) continue;
    toad_type_t *t = arg->annotation;
    toad_type_t *item = tc_item(ctx, t, param_name(arg));
    if (!item) return NULL;
    item->optional = arg->type == TOAD_NODE_SPREAD
                         ? 2
                         : arg->optional_parameter || arg->type == TOAD_NODE_ASSIGNMENT ||
                           arg->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT;
    *tail = item;
    tail = &item->next;
  }
  type->result = returns;
  return type;
}

static toad_node_t *tc_other_accessor(const toad_node_t *owner, const toad_node_t *member) {
  const char *name = member->data.method.name + TOAD_ACCESSOR_PREFIX_SIZE;
  for (size_t i = 0; i < owner->data.class_def.method_count; ++i) {
    toad_node_t *other = owner->data.class_def.methods[i];
    if (!other || other == member || other->type != TOAD_NODE_METHOD ||
        other->data.method.is_static != member->data.method.is_static ||
        !toad_accessor_kind(other->data.method.name)) continue;
    if (!strcmp(name, other->data.method.name + TOAD_ACCESSOR_PREFIX_SIZE)) return other;
  }
  return NULL;
}

void tc_check_properties(tc_t *ctx, toad_node_t *owner) {
  for (size_t i = 0; i < owner->data.class_def.method_count && !ctx->failed; ++i) {
    toad_node_t *getter = owner->data.class_def.methods[i];
    if (!getter || getter->type != TOAD_NODE_METHOD ||
        toad_accessor_kind(getter->data.method.name) != TOAD_GETTER) continue;
    toad_node_t *setter = tc_other_accessor(owner, getter);
    if (!setter) continue;
    toad_node_t *body = getter->data.method.body;
    toad_type_t *result = body ? body->annotation : getter->annotation;
    toad_node_t *arg = setter->data.method.arg_params[0];
    if (!arg->annotation && result) {
      /* In a pair, an omitted setter type inherits the getter result.
       * Give the parameter its own syntax as both are cloned separately. */
      arg->annotation = tc_persist(ctx, setter, result);
      if (!arg->annotation) tc_error(ctx, setter, "Cannot resolve setter parameter");
    }
    tc_require(ctx, setter, arg->annotation, result, "Setter parameter");
  }
}

toad_type_t *tc_interface(tc_t *ctx, toad_node_t *node) {
  toad_type_t *type = tc_new(ctx, TOAD_TYPE_RECORD, node->data.class_def.name);
  if (!type) return NULL;
  toad_type_t **tail = &type->children;
  for (size_t i = 0; i < node->data.class_def.method_count; ++i) {
    toad_node_t *member = node->data.class_def.methods[i];
    if (!member) continue;
    /* Static requirements live on the class, outside its instance shape. */
    if ((member->type == TOAD_NODE_FIELD_DECL && member->data.field_decl.is_static) ||
        (member->type == TOAD_NODE_METHOD && member->data.method.is_static)) continue;
    toad_type_t *field;
    if (member->type == TOAD_NODE_FIELD_DECL) {
      field = tc_item(ctx, member->annotation, member->data.field_decl.name);
    } else if (member->type == TOAD_NODE_METHOD) {
      const char *name = member->data.method.name;
      toad_accessor_kind_t accessor = toad_accessor_kind(name);
      if (accessor) {
        toad_node_t *other = tc_other_accessor(node, member);
        if (accessor == TOAD_SETTER && other) continue;
        toad_type_t *value = accessor == TOAD_GETTER ? member->annotation
                                                    : member->data.method.arg_params[0]->annotation;
        field = tc_item(ctx, value, name + TOAD_ACCESSOR_PREFIX_SIZE);
        if (field && !other)
          field->qualifiers |= accessor == TOAD_GETTER ? TOAD_READONLY_FIELD : TOAD_WRITEONLY_FIELD;
      } else {
        field = tc_signature(ctx, member->data.method.arg_params, member->data.method.arg_count,
                             member->annotation);
        /* The method declaration is checked separately. Keep the original
         * names here so every interface instantiation resolves its own T. */
        toad_type_t *params = NULL, **end = &params;
        for (toad_type_t *p = member->type_args; p; p = p->next) {
          *end = tc_item(ctx, p, NULL);
          if (!*end) return NULL;
          (*end)->result = p->result;
          end = &(*end)->next;
        }
        field = tc_generic_signature(ctx, field, params);
        if (field) field->key = name;
      }
    } else continue;
    if (!field) return NULL;
    field->optional = member->optional_parameter;
    *tail = field;
    tail = &field->next;
  }
  return type;
}



/* Distribute a projection over the source variants before joining results.
 * Each binding gets the selected field/slot rather than an entire variant. */
int toad_pattern_selects_key(const toad_node_t *pattern, const char *key) {
  if (!key) return 0;
  for (size_t i = 0; i < pattern->data.map_literal.count; ++i) {
    const char *name = pattern->data.map_literal.keys[i];
    if (name && !strcmp(name, key)) return 1;
  }
  return 0;
}

static toad_type_t *tc_project(tc_t *ctx, toad_type_t *type, toad_node_t *pattern, size_t index) {
  type = tc_shape(ctx, type);
  if (!type || named(type,"any") || named(type,"unknown")) return NULL;
  if (type->kind == TOAD_TYPE_PARAMETER) return tc_project(ctx,type->children,pattern,index);
  if (type->kind == TOAD_TYPE_UNION) {
    toad_type_t *result = NULL;
    for (toad_type_t *part = type->children; part; part = part->next) {
      toad_type_t *item = tc_project(ctx,part,pattern,index);
      if (!item) return NULL;
      result = result ? tc_union(ctx,result,item) : item;
    }
    return result;
  }
  if (pattern->type == TOAD_NODE_VECTOR) {
    toad_node_t *element = pattern->data.vector.elements[index];
    int rest = element && element->type == TOAD_NODE_SPREAD;
    if (type->kind == TOAD_TYPE_ARRAY) return rest ? type : type->children;
    if (named(type, "AsyncGenerator")) {
      tc_error(ctx, pattern, "An async generator requires for await...of");
      return NULL;
    }
    if (named(type, "Generator") || named(type, "string")) {
      toad_type_t *item = named(type, "string") ? &tc_prim_string : type->children;
      if (!item) return NULL;
      item = tc_item(ctx, item, NULL);
      if (rest) {
        toad_type_t *array = tc_new(ctx, TOAD_TYPE_ARRAY, "Array");
        if (array) array->children = item;
        return array;
      }
      if (element && element->type == TOAD_NODE_ASSIGNMENT) {
        if (item) item->optional = 1;
        return item;
      }
      return tc_union(ctx, item, &tc_prim_null);
    }
    if (type->kind != TOAD_TYPE_TUPLE) return NULL;
    toad_type_t *item = type->children;
    for (size_t i = 0; i < index && item; ++i) item = item->next;
    if (!rest) {
      if (item && item->optional && element && element->type != TOAD_NODE_ASSIGNMENT)
        return tc_union(ctx, item, &tc_prim_null);
      return item ? item : toad_tuple_tail(type);
    }
    if (!item && type->result) return type->result;
    toad_type_t *tuple = tc_new(ctx, TOAD_TYPE_TUPLE, "tuple");
    if (tuple) {
      tuple->children = item;
      tuple->result = type->result;
    }
    return tuple;
  }
  if (type->kind != TOAD_TYPE_RECORD) return NULL;
  const char *key = pattern->data.map_literal.keys[index];
  if (key) {
    toad_node_t *target = pattern->data.map_literal.values[index];
    toad_type_t *field = tc_field(type,key);
    if (field && field->optional && target && target->type != TOAD_NODE_ASSIGNMENT &&
        target->type != TOAD_NODE_DESTRUCTURING_ASSIGNMENT)
      return tc_union(ctx,field,&tc_prim_null);
    return field;
  }
  toad_type_t *rest = tc_new(ctx,TOAD_TYPE_RECORD,"object");
  if (!rest) return NULL;
  toad_type_t **tail = &rest->children;
  for (toad_type_t *p = type->children; p; p = p->next) {
    if (toad_pattern_selects_key(pattern, p->key)) continue;
    *tail = tc_item(ctx,p,p->key);
    if (!*tail) return NULL;
    tail = &(*tail)->next;
  }
  return rest;
}

toad_type_t *tc_write_type(tc_symbol_t *sym) {
  return sym->binding ? sym->binding->type : sym->type;
}

void tc_flow(tc_t *ctx, tc_symbol_t *sym, toad_type_t *type, int write) {
  if (!sym || !type || (sym->type == type && !write)) return;
  tc_symbol_t *visible = tc_bind(ctx, sym->name, type, sym->definition, 0);
  if (!visible) return;
  visible->binding = sym->binding ? sym->binding : sym;
  visible->written = write || sym->written;
}


/* Even an unannotated binding needs call-site substitutions for generic
 * code. Track the current receiver as a flow fact. A replacement remains
 * legal and invalidates the old signature, including after a branch. */
int tc_call_target(tc_t *ctx, const toad_type_t *value) {
  if (!value) return 0;
  if (value->kind == TOAD_TYPE_CALLABLE)
    return tc_signature_parameters(value) || toad_is_guard(value->result);
  if (value->kind == TOAD_TYPE_RECORD) {
    for (toad_type_t *p = value->children; p; p = p->next)
      if (tc_signature_parameters(p) ||
          (p->kind == TOAD_TYPE_CALLABLE && toad_is_guard(p->result))) return 1;
  } else if (value->kind == TOAD_TYPE_NAME && !tc_primitive_name(value->name) &&
             value->name[0] != '@') {
    toad_node_t *cls = tc_class(ctx, value->name);
    return cls && tc_has_class_signatures(cls);
  }
  return 0;
}

/* The selected value determines subsequent reads of a union. Matching a
 * single alternative preserves its optional fields and mutable leaf types. */
void tc_written(tc_t *ctx, tc_symbol_t *sym, toad_type_t *value) {
  toad_type_t *declared = tc_write_type(sym);
  if (ctx->failed) return;
  if (!declared) {
    if (tc_call_target(ctx, value)) tc_flow(ctx, sym, value, 1);
    else if (sym->binding && sym->type) tc_flow(ctx, sym, &tc_prim_any, 1);
    return;
  }
  if (declared->kind != TOAD_TYPE_UNION) {
    /* A predicate can narrow even unknown or a broad record. A later
     * write must invalidate the proof for the previous value. */
    if (sym->binding && sym->type != declared) tc_flow(ctx, sym, declared, 1);
    return;
  }
  toad_type_t *selected = NULL;
  if (value && !named(value, "any") && !named(value, "unknown")) {
    for (toad_type_t *p = declared->children; p; p = p->next) {
      if (!tc_assignable(p, value)) continue;
      if (selected) { selected = NULL; break; }
      selected = p;
    }
    if (!selected && value->kind == TOAD_TYPE_UNION) selected = value;
  }
  tc_flow(ctx, sym, selected ? selected : declared, 1);
}

static tc_symbol_t *tc_state(tc_symbol_t *symbols, const tc_symbol_t *binding) {
  for (tc_symbol_t *p = symbols; p; p = p->next)
    if (p == binding || p->binding == binding) return p;
  return NULL;
}

/* Merge only paths which reach the next statement. A block's own names
 * have no declaration in base and never affect an outer namesake. */
void tc_merge_flow(tc_t *ctx, tc_symbol_t *base, tc_symbol_t *a, tc_symbol_t *b) {
  ctx->symbols = base;
  tc_symbol_t *paths[] = {a, b};
  for (size_t i = 0; i < (a == b ? 1u : 2u); ++i) {
    for (tc_symbol_t *p = paths[i]; p && p != base && !ctx->failed; p = p->next) {
      if (!p->binding || (a != b && !p->written)) continue;
      tc_symbol_t *outer = tc_state(base, p->binding);
      if (!outer || tc_state(ctx->symbols, p->binding) != outer) continue;
      tc_symbol_t *left = tc_state(a, p->binding);
      tc_symbol_t *right = a == b ? left : tc_state(b, p->binding);
      if (!left || !right) continue;
      toad_type_t *type = left == right ? left->type : tc_union(ctx, left->type, right->type);
      tc_flow(ctx, outer, type, left->written || right->written);
    }
  }
}

void tc_pattern_bind(tc_t *ctx, toad_node_t *node, toad_type_t *type, int declaration,
                            int contract) {
  if (!node) return;
  if (node->type == TOAD_NODE_ASSIGNMENT || node->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT) {
    int pattern = node->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT;
    toad_type_t *fallback = tc_walk(ctx, pattern ? node->data.destructuring.value
                                                 : node->data.assignment.value);
    if (type && contract) tc_require(ctx, node, type, fallback, "Default parameter");
    if (!type && !pattern) type = fallback;
    else if (type && type->optional == 1 && !contract && fallback && !tc_assignable(type, fallback))
      type = tc_union(ctx, type, fallback);
    if (pattern) node = node->data.destructuring.targets;
  }
  const char *name = param_name(node);
  if (name) {
    if (!declaration) {
      tc_symbol_t *sym = tc_find(ctx, name, 0);
      if (tc_erased_binding(ctx, node, sym)) return;
      if (sym) {
        tc_require(ctx, node, tc_write_type(sym), type, name);
        tc_written(ctx, sym, type);
      }
    } else {
      /* Widen the selected value only. Widening the whole input tuple
       * first would make every binding a union of unrelated positions. */
      if (!contract && declaration != toad_TOKEN_CONST && type &&
          (type->kind == TOAD_TYPE_LITERAL || named(type, "null")))
        type = named(type, "null") ? NULL : tc_widen_scalar(type);
      tc_bind(ctx, name, type, NULL, 0);
    }
    return;
  }
  if (node->type != TOAD_NODE_MAP_LITERAL && node->type != TOAD_NODE_VECTOR) return;
  int map = node->type == TOAD_NODE_MAP_LITERAL;
  size_t count = map ? node->data.map_literal.count : node->data.vector.count;
  if (!map && !count && named(type, "AsyncGenerator"))
    tc_error(ctx, node, "An async generator requires for await...of");
  toad_node_t **items = map ? node->data.map_literal.values : node->data.vector.elements;
  for (size_t i = 0; i < count && !ctx->failed; ++i)
    tc_pattern_bind(ctx, items[i], tc_project(ctx,type,node,i), declaration, contract);
}

static void tc_pattern(tc_t *ctx, toad_node_t *node, toad_type_t *type) {
  tc_pattern_bind(ctx, node, type, toad_TOKEN_CONST, 1);
}

int tc_terminates(const toad_node_t *node) {
  if (!node) return 0;
  switch (node->type) {
  case TOAD_NODE_FLOW:
    return node->data.flow.type == toad_TOKEN_RETURN;
  case TOAD_NODE_THROW:
    return 1;
  case TOAD_NODE_IF:
    return tc_terminates(node->data.if_stmt.if_branch) && tc_terminates(node->data.if_stmt.else_branch);
  case TOAD_NODE_BLOCK:
    for (size_t i = 0; i < node->data.block.count; ++i)
      if (tc_terminates(node->data.block.statements[i])) return 1;
    return 0;
  case TOAD_NODE_SWITCH:
    if (!tc_terminates(node->data.switch_stmt.default_case)) return 0;
    for (size_t i = 0; i < node->data.switch_stmt.case_count; ++i)
      if (!tc_terminates(node->data.switch_stmt.cases[i * 2 + 1])) return 0;
    return 1;
  case TOAD_NODE_TRY_CATCH:
    return tc_terminates(node->data.try_catch.finally_body) ||
           (tc_terminates(node->data.try_catch.try_body) &&
            (!node->data.try_catch.catch_body || tc_terminates(node->data.try_catch.catch_body)));
  default:
    return 0;
  }
}

/* Aliases and interfaces can depend on concrete operands. Validate
 * their defaults here and expand them again in declaration order on use. */
void tc_open_parameters(tc_t *ctx, toad_node_t *site) {
  for (toad_type_t *p = site->type_args; p && !ctx->failed; p = p->next) {
    toad_type_t *placeholder = tc_item(ctx, p, NULL);
    if (!placeholder) return;
    placeholder->children = tc_resolve(ctx, site, p->children);
    if (p->result) {
      toad_type_t *value = tc_resolve(ctx, site, p->result);
      tc_require(ctx, site, placeholder->children, value, "Generic default");
    }
    tc_bind(ctx, p->name, placeholder, NULL, 1);
  }
}

void tc_parameters(tc_t *ctx, toad_node_t *site, toad_type_t *params, int prepare,
                          int class_parameters) {
  for (toad_type_t *t = params; t && !ctx->failed; t = t->next) {
    if (prepare) {
      if (class_parameters) t->qualifiers |= TOAD_CLASS_PARAMETER;
      if (t->children) {
        toad_type_t *constraint = tc_resolve(ctx, site, t->children);
        t->children = tc_persist(ctx, site, constraint);
        if (!t->children) tc_error(ctx, site, "Cannot retain generic constraint");
      }
      if (t->result) {
        toad_type_t *value = tc_resolve(ctx, site, t->result);
        tc_require(ctx, site, t->children, value, "Generic default");
        t->result = tc_persist(ctx, site, value);
        if (!t->result) tc_error(ctx, site, "Cannot retain generic default");
      }
    }
    tc_bind(ctx, t->name, t, NULL, 1);
  }
}

toad_type_t *tc_function_body(tc_t *ctx, toad_node_t *fn, int body_pass,
                                      toad_type_t *const *hints, size_t hint_count) {
  int method = fn->type == TOAD_NODE_METHOD;
  toad_node_t *body = method ? fn->data.method.body : fn->data.func_def.body;
  size_t count = method ? fn->data.method.arg_count : fn->data.func_def.arg_count;
  toad_node_t **args = method ? fn->data.method.arg_params : fn->data.func_def.arg_params;
  tc_symbol_t *saved = ctx->symbols;
  toad_type_t *outer = ctx->returns;
  const toad_type_t *outer_result = ctx->constant_result;
  int outer_async = ctx->async_body;
  int outer_getter = ctx->getter_body;
  toad_type_t *outer_generator = ctx->generator;
  int generator = body && body->type == TOAD_NODE_BLOCK && body->data.block.is_generator;
  int async_body = body && body->type == TOAD_NODE_BLOCK && body->data.block.is_async_body;
  toad_type_t *parameters = body ? body->type_args : fn->type_args;
  tc_parameters(ctx, fn, parameters, !body_pass, 0);
  toad_type_t *ret = body ? body->annotation : fn->annotation;
  if (!body_pass) {
    if (ret) ret = tc_annotation(ctx, body ? body : fn);
    const char *generator_name = async_body ? "AsyncGenerator" : "Generator";
    if (generator && ret && !named(ret, generator_name))
      tc_error(ctx, fn, "Generator return annotation must be %s<Yield, Return, Next>", generator_name);
    if (async_body && !generator && ret && !named(ret, "Promise"))
      tc_error(ctx, fn, "Async return annotation must be Promise<T>");
    for (size_t i = 0; i < count; ++i) {
      toad_node_t *arg = args[i];
      if (!arg) continue;
      toad_type_t *type = tc_annotation(ctx, arg);
      if (type && arg->type == TOAD_NODE_SPREAD && type->kind != TOAD_TYPE_ARRAY)
        tc_error(ctx, arg, "Rest parameter requires an array type");
    }
  } else if (body) {
    ctx->async_body = async_body;
    ctx->getter_body = method && toad_accessor_kind(fn->data.method.name) == TOAD_GETTER;
    if (ctx->getter_body && (named(ret, "void") || !tc_terminates(body)))
      tc_error(ctx, fn, "Getter must return a value on every path");
    ctx->generator = generator ? ret : NULL;
    ctx->returns = async_body && ret ? ret->children : ret;
    if (toad_is_guard(ret)) ctx->returns = toad_is_assertion(ret) ? &tc_prim_void : &tc_prim_boolean;
    if (generator) ctx->returns = ret && ret->children ? ret->children->next : NULL;
    for (size_t i = 0; i < count; ++i) {
      toad_node_t *arg = args[i];
      if (!arg) continue;
      toad_type_t *type = arg->annotation;
      if (!type && i < hint_count && arg->type != TOAD_NODE_SPREAD) type = hints[i];
      tc_pattern(ctx, arg, type);
    }
    if (ctx->returns && !named(ctx->returns, "void") && !named(ctx->returns, "any") && !tc_terminates(body))
      tc_error(ctx, fn, "Function must return a value on every path");
    if (ctx->has_erased_bindings && body->type == TOAD_NODE_BLOCK && body->data.block.has_var)
      toad_visit_var_names(body, ctx, tc_shadow_erased);
    ctx->constant_result = NULL;
    toad_type_t *observed = tc_walk(ctx, body);
    /* If every exit returns the same literal, it must satisfy every
     * reachable concrete arm, even before the first call. A throw or
     * varying expression instead needs the specialized frame check. */
    if (named(ctx->returns, "@conditional") && ctx->constant_result &&
        ctx->constant_result->kind == TOAD_TYPE_LITERAL && !ctx->failed) {
      toad_type_t *subject = ctx->returns->children;
      toad_type_t *test = subject->next;
      int guaranteed = subject->kind == TOAD_TYPE_PARAMETER && subject->children &&
                       !ctx->returns->result && tc_assignable(test, subject->children);
      for (toad_type_t *arm = test->next; arm && !ctx->failed; arm = arm->next) {
        toad_type_t one = *arm;
        one.next = NULL;
        if (!toad_type_needs_bindings(&one))
          tc_require(ctx, fn, &one, ctx->constant_result, "Constant return value");
        if (guaranteed) break;
      }
    }
    if (!ret && !generator && body->type == TOAD_NODE_BLOCK && body->data.block.count == 1) {
      toad_node_t *only = body->data.block.statements[0];
      if (only && only->type == TOAD_NODE_FLOW && only->data.flow.type == toad_TOKEN_RETURN)
        ret = async_body ? tc_promise(ctx, observed) : observed;
    }
  }
  ctx->returns = outer;
  ctx->constant_result = outer_result;
  ctx->async_body = outer_async;
  ctx->getter_body = outer_getter;
  ctx->generator = outer_generator;
  if (generator && !ret) ret = tc_new(ctx, TOAD_TYPE_NAME, async_body ? "AsyncGenerator" : "Generator");
  ctx->symbols = saved;
  toad_type_t *signature = tc_signature(ctx, args, count, ret);
  if (signature && !body_pass && !ctx->failed) tc_validate_guard(ctx, fn, ret, signature->children);
  return tc_generic_signature(ctx, signature, parameters);
}

toad_type_t *tc_function(tc_t *ctx, toad_node_t *fn, int body_pass) {
  return tc_function_body(ctx, fn, body_pass, NULL, 0);
}



toad_type_t *tc_spread_element(tc_t *ctx, toad_node_t *site, toad_type_t *sequence) {
  if (!sequence || named(sequence, "any") || named(sequence, "unknown")) return &tc_prim_any;
  if (sequence->kind == TOAD_TYPE_ARRAY || sequence->kind == TOAD_TYPE_TUPLE)
    return tc_sequence_element(ctx, sequence);
  if (named(sequence, "Generator")) return sequence->children;
  if (named(sequence, "string")) return &tc_prim_string;
  if (numeric(sequence) || named(sequence, "boolean") || named(sequence, "null"))
    tc_error(ctx, site, "A spread requires an iterable");
  return &tc_prim_any;
}

static void tc_infer(tc_t *ctx, toad_node_t *site, tc_generic_t *bindings,
                     toad_type_t *pattern, toad_type_t *actual) {
  if (!pattern || !actual || ctx->failed || named(actual, "any")) return;
  if (toad_type_reference(pattern) ||
      (toad_type_reference(actual) && pattern->kind != TOAD_TYPE_PARAMETER)) {
    if (toad_type_reference(pattern)) pattern = pattern->result;
    if (toad_type_reference(actual)) actual = actual->result;
    if (tc_revisits(ctx->inferring, pattern, actual)) return;
    tc_relation_t frame = {pattern, actual, ctx->inferring};
    ctx->inferring = &frame;
    tc_infer(ctx, site, bindings, pattern, actual);
    ctx->inferring = frame.outer;
    return;
  }
  if (pattern->qualifiers & TOAD_DEFERRED_TYPE) {
    tc_operator_t op = tc_operator(pattern);
    if (op == TC_PARTIAL || op == TC_REQUIRED || op == TC_NON_NULLABLE ||
        op == TC_PICK || op == TC_OMIT || op == TC_INTERSECTION)
      tc_infer(ctx, site, bindings, pattern->children, actual);
    return;
  }
  if (named(pattern, "@template") && actual->kind == TOAD_TYPE_LITERAL &&
      named(actual, "string") && tc_dependent(pattern)) {
    toad_type_t *captures = NULL;
    if (!tc_match_text(pattern, actual->literal.text, ctx, site, &captures, 0)) return;
    for (toad_type_t *p = captures; p && !ctx->failed; p = p->next) {
      toad_type_t param = {.kind = TOAD_TYPE_PARAMETER, .name = p->key,
                           .qualifiers = p->qualifiers & TOAD_CLASS_PARAMETER};
      toad_type_t *value = tc_item(ctx, p, NULL);
      if (!value) return;
      value->qualifiers &= ~TOAD_CLASS_PARAMETER;
      tc_infer(ctx, site, bindings, &param, value);
    }
    return;
  }
  if (pattern->kind == TOAD_TYPE_PARAMETER) {
    tc_generic_t *binding = tc_generic(bindings, pattern);
    if (binding && !binding->actual) {
      toad_type_t *constraint = tc_specialize(ctx, site, binding->next, binding->constraint);
      if (!(binding->preserve_tuple && actual->kind == TOAD_TYPE_TUPLE) &&
          !(binding->preserve_literal && actual->kind == TOAD_TYPE_LITERAL)) {
        toad_type_t *mutable = tc_mutable(ctx, actual);
        if (!constraint || tc_assignable(constraint, mutable)) actual = mutable;
      }
      tc_require(ctx, site, constraint, actual, "Generic constraint");
      binding->actual = actual;
    }
    return;
  }
  if (pattern->kind == TOAD_TYPE_ARRAY && actual->kind == TOAD_TYPE_TUPLE) {
    tc_infer(ctx, site, bindings, pattern->children, tc_sequence_element(ctx, actual));
    return;
  }
  if (pattern->kind == TOAD_TYPE_UNION) {
    /* Match fixed alternatives first. In T | null, only the remaining
     * union contributes to T. An empty remainder must not prevent another
     * argument from inferring T or its declaration from supplying a default. */
    toad_type_t *hole = NULL;
    for (toad_type_t *p = pattern->children; p; p = p->next) {
      if (p->kind == TOAD_TYPE_PARAMETER && tc_generic(bindings, p)) {
        if (hole) { hole = NULL; break; }
        hole = p;
      }
    }
    if (hole) {
      tc_variants_t rest = {0};
      int union_input = actual->kind == TOAD_TYPE_UNION;
      for (toad_type_t *a = union_input ? actual->children : actual; a && !ctx->failed;
           a = union_input ? a->next : NULL) {
        int covered = 0;
        for (toad_type_t *p = pattern->children; p; p = p->next) {
          if (!tc_expand(ctx, site, 0)) return;
          if (p != hole && tc_assignable(p, a)) { covered = 1; break; }
        }
        if (!covered) tc_variant(ctx, site, &rest, a);
      }
      if (rest.first) tc_infer(ctx, site, bindings, hole, tc_variants(ctx, &rest));
      else tc_generic(bindings, hole)->empty_candidate = 1;
      return;
    }
    for (toad_type_t *p = pattern->children; p; p = p->next)
      if (tc_assignable(p, actual)) return;
    for (toad_type_t *p = pattern->children; p; p = p->next)
      if (p->kind == TOAD_TYPE_PARAMETER || p->kind == actual->kind)
        tc_infer(ctx, site, bindings, p, actual);
    return;
  }
  if (pattern->kind != actual->kind) return;
  if (pattern->kind == TOAD_TYPE_RECORD) {
    for (toad_type_t *p = pattern->children; p; p = p->next)
      tc_infer(ctx, site, bindings, p, tc_field(actual, p->key));
    return;
  }
  toad_type_t *a = actual->children;
  for (toad_type_t *p = pattern->children; p && a; p = p->next, a = a->next)
    tc_infer(ctx, site, bindings, p, a);
  if (pattern->kind == TOAD_TYPE_TUPLE && pattern->result && a) {
    toad_type_t remaining = {.kind = TOAD_TYPE_TUPLE, .name = "tuple",
                             .children = a, .result = actual->result};
    tc_infer(ctx, site, bindings, pattern->result, &remaining);
  } else tc_infer(ctx, site, bindings, pattern->result, actual->result);
}

static tc_generic_t *tc_local_parameter(tc_t *ctx, tc_generic_t *outer, const char *name,
                                         const toad_type_t *value) {
  tc_generic_t *entry = MEM_ALLOC(ctx->pool, tc_generic_t);
  if (!entry) {
    tc_error(ctx, NULL, "Cannot bind callable type parameters");
    return NULL;
  }
  *entry = (tc_generic_t){.name = name, .actual = value, .next = outer};
  return entry;
}

/* Evaluate only the selected arm. A projection such as T["value"] may
 * be valid on just that member of a distributive conditional. */
static void tc_substitute_condition(tc_t *ctx, const toad_node_t *site, tc_variants_t *out,
                                    tc_generic_t *bindings, toad_type_t *pattern,
                                    toad_type_t *value, unsigned depth) {
  if (!value || !tc_expand(ctx, site, depth)) return;
  toad_type_t *subject = pattern->children;
  int distribute = !!(pattern->qualifiers & TOAD_DISTRIBUTIVE_TYPE);
  if (distribute && named(value, "never")) return;
  if (distribute && value->kind == TOAD_TYPE_UNION) {
    for (toad_type_t *part = value->children; part && !ctx->failed; part = part->next) {
      tc_generic_t local = {.name = subject->name, .actual = part, .next = bindings,
                            .class_parameter = !!(subject->qualifiers & TOAD_CLASS_PARAMETER)};
      tc_substitute_condition(ctx, site, out,
                              subject->kind == TOAD_TYPE_PARAMETER ? &local : bindings,
                              pattern, tc_item(ctx, part, NULL), depth + 1);
    }
    return;
  }
  toad_type_t *test = tc_specialize(ctx, site, bindings, subject->next);
  if (!test || ctx->failed) return;
  toad_type_t *yes = subject->next->next, *no = yes->next;
  toad_type_t *names = pattern->result, *captures = NULL;
  int open = toad_type_needs_bindings(value) || toad_type_needs_bindings(test);
  int both = tc_either_branch(value, test);
  int matches = !open && (names ? tc_match_pattern(ctx, site, test, value, &captures, depth + 1)
                               : tc_assignable(test, value));
  tc_generic_t *inner = bindings;
  if (open || matches || both) {
    for (toad_type_t *p = names; p && !ctx->failed; p = p->next) {
      toad_type_t *actual = tc_inferred_type(ctx, site, p, captures, open);
      inner = tc_local_parameter(ctx, inner, p->name, actual);
    }
  }
  if (open) {
    ++ctx->conditional_arm;
    toad_type_t *positive = tc_specialize(ctx, site, inner, yes);
    toad_type_t *negative = tc_specialize(ctx, site, bindings, no);
    --ctx->conditional_arm;
    tc_variant(ctx, site, out, tc_pending_condition(ctx, value, test, positive, negative,
                                                    names, distribute));
    return;
  }
  if (matches || both) tc_variant(ctx, site, out, tc_specialize(ctx, site, inner, yes));
  if (!matches || both) tc_variant(ctx, site, out, tc_specialize(ctx, site, bindings, no));
}

toad_type_t *tc_specialize(tc_t *ctx, const toad_node_t *site, tc_generic_t *bindings,
                                  toad_type_t *pattern) {
  if (ctx->failed || !pattern) return NULL;
  if (!bindings) return pattern;
  if (!tc_expand(ctx, site, 0)) return NULL;
  if (toad_type_reference(pattern)) {
    toad_type_t *reference = tc_item(ctx, pattern, pattern->key);
    if (!reference) return NULL;
    toad_type_t **tail = &reference->children;
    for (toad_type_t *p = pattern->children; p; p = p->next) {
      *tail = tc_specialize(ctx, site, bindings, p);
      if (!*tail) return NULL;
      tail = &(*tail)->next;
    }
    *tail = NULL;
    const toad_type_path_t *ancestor = toad_type_parent(ctx->specializing, pattern->result);
    if (ancestor) reference->result = ancestor->copy;
    else {
      toad_type_t *target = tc_new(ctx, pattern->result->kind, pattern->result->name);
      if (!target) return NULL;
      toad_type_path_t frame = {pattern->result, target, ctx->specializing};
      ctx->specializing = &frame;
      toad_type_t *resolved = tc_specialize(ctx, site, bindings, pattern->result);
      ctx->specializing = frame.outer;
      if (!resolved || ctx->failed) return NULL;
      *target = *resolved;
      target->next = NULL;
      reference->result = target;
    }
    return reference;
  }
  if (pattern->kind == TOAD_TYPE_PARAMETER) {
    tc_generic_t *binding = tc_generic(bindings, pattern);
    if (!binding) return tc_item(ctx, pattern, pattern->key);
    const toad_type_t *actual = binding->actual;
    if (!actual) actual = tc_specialize(ctx, site, binding->next, binding->constraint);
    toad_type_t *type = tc_item(ctx, actual, pattern->key);
    if (type) {
      type->optional = pattern->optional;
      if (type->kind != TOAD_TYPE_PARAMETER) type->qualifiers &= ~TOAD_CLASS_PARAMETER;
      type->qualifiers |= pattern->qualifiers & ~TOAD_CLASS_PARAMETER;
    }
    return type;
  }
  if (named(pattern, "@mapped")) {
    toad_type_t *value = tc_mapped(ctx, site, pattern->children, bindings);
    if (!value) return NULL;
    value->key = pattern->key;
    value->optional = pattern->optional;
    value->qualifiers |= pattern->qualifiers & ~TOAD_DEFERRED_TYPE;
    return value;
  }
  if (named(pattern, "@conditional")) {
    tc_variants_t variants = {0};
    toad_type_t *source = tc_specialize(ctx, site, bindings, pattern->children);
    tc_substitute_condition(ctx, site, &variants, bindings, pattern, source, 1);
    toad_type_t *value = tc_variants(ctx, &variants);
    if (!value) return NULL;
    value->key = pattern->key;
    value->optional = pattern->optional;
    value->qualifiers |= pattern->qualifiers & ~(TOAD_DEFERRED_TYPE | TOAD_DISTRIBUTIVE_TYPE);
    return value;
  }
  toad_type_t *type = tc_item(ctx, pattern, pattern->key);
  if (!type) return NULL;
  /* An outer instantiation can specialize a method bound but cannot
   * replace its locally declared type variables, even on a name clash. */
  toad_type_t *locals = NULL, **last = &locals;
  for (toad_type_t *p = tc_signature_parameters(pattern); p && !ctx->failed; p = p->next) {
    if (!tc_expand(ctx, site, 0) || !(*last = tc_item(ctx, p, NULL))) return NULL;
    (*last)->children = tc_specialize(ctx, site, bindings, p->children);
    (*last)->result = tc_specialize(ctx, site, bindings, p->result);
    bindings = tc_local_parameter(ctx, bindings, p->name, *last);
    last = &(*last)->next;
  }
  toad_type_t **tail = &type->children;
  for (toad_type_t *p = pattern->children; p && !ctx->failed; p = p->next) {
    *tail = tc_specialize(ctx, site, bindings, p);
    if (!*tail) return NULL;
    tail = &(*tail)->next;
  }
  type->result = tc_specialize(ctx, site, bindings, pattern->result);
  if (locals && type->result) type->result->next = locals;
  if (tc_dependent(pattern) && !ctx->failed) {
    toad_type_t *value = named(type, "@template")
        ? tc_template(ctx, site, type->children)
        : tc_apply_resolved(ctx, site, type, tc_operator(type), type->children, type->result);
    if (!value) return NULL;
    value->key = pattern->key;
    value->optional = pattern->optional;
    value->qualifiers |= pattern->qualifiers & ~TOAD_DEFERRED_TYPE;
    return value;
  }
  return type;
}

static toad_node_t *tc_callable_body(toad_node_t *definition) {
  if (!definition) return NULL;
  switch (definition->type) {
  case TOAD_NODE_FUNCTION_DEFINITION:
  case TOAD_NODE_GENERATOR_FUNCTION:
  case TOAD_NODE_FUNCTION_EXPRESSION: return definition->data.func_def.body;
  case TOAD_NODE_METHOD: return definition->data.method.body;
  default: return NULL;
  }
}

/* Reflection has no call arguments from which to infer T. Remove the
 * declaration's own type variables using their bounds, in scope order. */
toad_type_t *tc_reflect_binding(tc_t *ctx, const toad_node_t *site, tc_symbol_t *binding) {
  toad_node_t *body = tc_callable_body(binding->definition);
  toad_type_t *parameters = tc_signature_parameters(binding->type);
  if (!parameters && body) parameters = body->type_args;
  if (!parameters) return tc_item(ctx, binding->type, NULL);
  tc_generic_t *bindings = NULL;
  for (toad_type_t *p = parameters; p && !ctx->failed; p = p->next) {
    tc_generic_t *entry = MEM_ALLOC(ctx->pool, tc_generic_t);
    if (!entry) {
      tc_error(ctx, site, "Cannot resolve callable type parameters");
      return NULL;
    }
    toad_type_t *bound = tc_specialize(ctx, site, binding->receiver, p->children);
    bound = tc_specialize(ctx, site, bindings, bound);
    *entry = (tc_generic_t){.name = p->name, .actual = bound ? bound : &tc_prim_unknown,
                            .next = bindings};
    bindings = entry;
  }
  toad_type_t invocation = *binding->type;
  invocation.qualifiers &= ~TOAD_GENERIC_CALLABLE;
  return tc_specialize(ctx, site, bindings, &invocation);
}

static tc_generic_t *tc_class_argument(tc_t *ctx, const toad_node_t *site, tc_generic_t *bindings,
                                       const toad_type_t *formal, const toad_type_t *actual) {
  tc_generic_t *entry = MEM_ALLOC(ctx->pool, tc_generic_t);
  if (!entry) {
    tc_error(ctx, site, "Cannot bind class type arguments");
    return NULL;
  }
  *entry = (tc_generic_t){.name = formal->name, .actual = actual,
                          .class_parameter = 1, .next = bindings};
  return entry;
}

tc_generic_t *tc_bind_class_args(tc_t *ctx, const toad_node_t *definition,
                                        const toad_type_t *actuals) {
  tc_generic_t *bindings = NULL;
  toad_type_t *formal = definition->type_args;
  for (; formal && actuals && !ctx->failed; formal = formal->next, actuals = actuals->next)
    bindings = tc_class_argument(ctx, definition, bindings, formal, actuals);
  if (formal || actuals)
    tc_error(ctx, definition, "Wrong number of type arguments for '%s'", definition->data.class_def.name);
  return bindings;
}

/* Only caller-owned scratch lists are extended. Runtime instance binding
 * requires a complete list, including defaults of inherited parameters. */
toad_type_t *tc_class_arguments(tc_t *ctx, const toad_node_t *site,
                                        const toad_node_t *def, toad_type_t *actuals) {
  tc_generic_t *bindings = NULL;
  toad_type_t **arg = &actuals;
  const toad_type_t *p = def->type_args;
  for (; p && !ctx->failed; p = p->next, arg = &(*arg)->next) {
    if (!*arg && p->result)
      *arg = tc_item(ctx, tc_specialize(ctx, site, bindings, p->result), NULL);
    if (!*arg) break;
    if (p->children)
      tc_require_type_argument(ctx, site, tc_specialize(ctx, site, bindings, p->children),
                               *arg, "Generic constraint");
    if (p->next) bindings = tc_class_argument(ctx, site, bindings, p, *arg);
  }
  if (p || *arg)
    tc_error(ctx, site, "Wrong number of type arguments for '%s'", def->data.class_def.name);
  return actuals;
}

/* Resolve each inheritance step in the declaring class's parameter
 * scope. A derived class may rename, reorder or nest the base arguments. */
toad_type_t *tc_base(tc_t *ctx, const toad_node_t *site, const toad_node_t *def,
                            const toad_type_t *object, unsigned depth) {
  toad_type_t *base = toad_class_base_type(def);
  if (!base || ctx->failed) return NULL;
  if (depth >= TC_MAX_DEPTH) {
    tc_error(ctx, site, "Circular or excessive class inheritance");
    return NULL;
  }
  if (!base->children || !def->type_args || !object->children)
    return tc_item(ctx, base, NULL);
  tc_generic_t *bindings = tc_bind_class_args(ctx, def, object->children);
  return tc_specialize(ctx, site, bindings, base);
}

const toad_type_t *tc_as_base(tc_t *ctx, const toad_node_t *site,
                                    const toad_type_t *value, const char *name) {
  for (unsigned depth = 0; value && !ctx->failed; ++depth) {
    if (named(value, name)) return value;
    value = tc_base(ctx, site, tc_class(ctx, value->name), value, depth);
  }
  return NULL;
}

typedef struct tc_local_types_s {
  const toad_type_t *params;
  const struct tc_local_types_s *outer;
} tc_local_types_t;

static int tc_free_parameter(const toad_type_t *type, const tc_local_types_t *scope) {
  if (!type) return 0;
  if (type->kind == TOAD_TYPE_PARAMETER) {
    if (type->qualifiers & TOAD_CLASS_PARAMETER) return 1;
    for (const tc_local_types_t *s = scope; s; s = s->outer)
      for (const toad_type_t *p = s->params; p; p = p->next)
        if (named(p, type->name)) return 0;
    return 1;
  }
  if (named(type, "@mapped")) {
    const toad_type_t *param = type->children;
    tc_local_types_t key = {.params = param, .outer = scope};
    return tc_free_parameter(param->children, scope) ||
           tc_free_parameter(param->children->next, &key) || tc_free_parameter(param->result, &key);
  }
  if (named(type, "@conditional")) {
    const toad_type_t *value = type->children, *test = value->next, *yes = test->next;
    tc_local_types_t captures = {.params = type->result, .outer = scope};
    return tc_free_parameter(value, scope) || tc_free_parameter(test, scope) ||
           tc_free_parameter(yes, &captures) || tc_free_parameter(yes->next, scope);
  }
  tc_local_types_t inner = {.params = tc_signature_parameters(type), .outer = scope};
  if (inner.params) {
    scope = &inner;
    for (const toad_type_t *p = inner.params; p; p = p->next)
      if (tc_free_parameter(p->children, scope) || tc_free_parameter(p->result, scope)) return 1;
  }
  for (const toad_type_t *p = type->children; p; p = p->next)
    if (tc_free_parameter(p, scope)) return 1;
  return !toad_type_reference(type) && tc_free_parameter(type->result, scope);
}

int toad_type_needs_bindings(const toad_type_t *type) {
  for (; type; type = type->next)
    if (tc_free_parameter(type, NULL)) return 1;
  return 0;
}

static tc_generic_t *tc_bound_arguments(tc_t *ctx, const toad_type_t *args) {
  tc_generic_t *bindings = NULL;
  for (const toad_type_t *p = args; p; p = p->next) {
    tc_generic_t *entry = MEM_ALLOC(ctx->pool, tc_generic_t);
    if (!entry || !p->key) {
      tc_error(ctx, NULL, "Cannot bind generic arguments");
      return NULL;
    }
    *entry = (tc_generic_t){.name = p->key, .actual = p,
                            .class_parameter = !!(p->qualifiers & TOAD_CLASS_PARAMETER),
                            .next = bindings};
    bindings = entry;
  }
  return bindings;
}

/* Alpha-rename both parameter lists onto the same placeholders. The
 * implementation must admit every type allowed by the declared bound.
 * Only its caller chooses the defaults, so those may differ. */
int tc_generic_compatible(tc_t *ctx, const toad_type_t *want, const toad_type_t *got,
                                 const toad_type_t *required, const toad_type_t *received) {
  toad_type_t *a = tc_signature_parameters(want), *b = tc_signature_parameters(got);
  tc_generic_t *left = tc_bound_arguments(ctx, required);
  tc_generic_t *right = tc_bound_arguments(ctx, received);
  for (; a && b && !ctx->failed; a = a->next, b = b->next) {
    toad_type_t *bound = tc_specialize(ctx, NULL, left, a->children);
    toad_type_t *accepted = tc_specialize(ctx, NULL, right, b->children);
    if (accepted && !tc_assignable(accepted, bound ? bound : &tc_prim_unknown)) return 0;
    toad_type_t *param = bound;
    if (!param || param->kind != TOAD_TYPE_LITERAL) {
      param = tc_new(ctx, TOAD_TYPE_PARAMETER, a->name);
      if (!param) return 0;
      param->children = bound;
    }
    left = tc_local_parameter(ctx, left, a->name, param);
    right = tc_local_parameter(ctx, right, b->name, param);
  }
  if (a || b || ctx->failed) return 0;
  toad_type_t contract = *want, actual = *got;
  contract.qualifiers &= ~TOAD_GENERIC_CALLABLE;
  actual.qualifiers &= ~TOAD_GENERIC_CALLABLE;
  toad_type_t *lhs = tc_specialize(ctx, NULL, left, &contract);
  toad_type_t *rhs = tc_specialize(ctx, NULL, right, &actual);
  return !ctx->failed && lhs && rhs && tc_assignable(lhs, rhs);
}

int tc_compare_generics(const toad_type_t *want, const toad_type_t *got,
                                const toad_type_t *required, const toad_type_t *received) {
  if (!tc_signature_parameters(got)) return 0;
  mem_pool_t scratch;
  if (mem_init(&scratch, 0) != 0) return 0;
  tc_t ctx = {.pool = &scratch};
  int ok = tc_generic_compatible(&ctx, want, got, required, received);
  mem_destroy(&scratch);
  return ok;
}

/* A closure and its caller can carry distinct substitutions. Resolve each
 * side against the scope that owns it before comparing the signatures. */
int tc_compare_projections(const toad_type_t *want, const toad_type_t *got,
                                  const toad_type_t *required, const toad_type_t *received) {
  mem_pool_t scratch;
  if (mem_init(&scratch, 0) != 0) return 0;
  tc_t ctx = {.pool = &scratch};
  if (required && tc_dependent(want)) {
    toad_type_t item = *want;
    want = tc_specialize(&ctx, NULL, tc_bound_arguments(&ctx, required), &item);
    required = NULL;
  }
  if (received && tc_dependent(got)) {
    toad_type_t item = *got;
    got = tc_specialize(&ctx, NULL, tc_bound_arguments(&ctx, received), &item);
    received = NULL;
  }
  int ok = !ctx.failed && want && got && tc_assignable_in(want, got, required, received);
  mem_destroy(&scratch);
  return ok;
}

/* A call can forward T, T[] or another generic instance. Only the final
 * concrete tree can escape the caller. Never copy the caller's scope or
 * leave a reference to its AST inside the new object or suspended frame. */
toad_type_t *toad_copy_type_arguments(const toad_type_t *types, toad_env_t *caller,
                                      mem_pool_t *arena) {
  if (!toad_type_needs_bindings(types)) return toad_type_copy(types, arena);
  /* A single forwarded parameter already has an owned, concrete tree.
   * Copy only that argument, never its siblings in the enclosing scope. */
  if (!types->next && types->kind == TOAD_TYPE_PARAMETER) {
    const toad_type_t *source = tc_type_argument(types, toad_env_type_arguments(caller));
    if (!source) return NULL;
    toad_type_t value = *source;
    value.next = NULL;
    value.key = types->key;
    value.optional = types->optional;
    value.qualifiers = (value.qualifiers | types->qualifiers) & ~TOAD_CLASS_PARAMETER;
    return toad_type_copy(&value, arena);
  }
  mem_pool_t scratch;
  if (mem_init(&scratch, 0) != 0) return NULL;
  tc_t ctx = {.pool = &scratch, .syntax = arena};
  tc_generic_t *bindings = tc_bound_arguments(&ctx, toad_env_type_arguments(caller));
  toad_type_t *result = NULL, **tail = &result;
  for (const toad_type_t *p = types; !ctx.failed && p; p = p->next) {
    toad_type_t item = *p;
    item.next = NULL;
    toad_type_t *resolved = tc_specialize(&ctx, NULL, bindings, &item);
    if (!resolved || toad_type_needs_bindings(resolved) ||
        !(*tail = tc_persist(&ctx, NULL, resolved))) {
      ctx.failed = 1;
      break;
    }
    (*tail)->qualifiers &= ~TOAD_CLASS_PARAMETER;
    tail = &(*tail)->next;
  }
  mem_destroy(&scratch);
  return ctx.failed ? NULL : result;
}

static int tc_requires_projection(const toad_type_t *type) {
  if (!type || type->kind == TOAD_TYPE_PARAMETER) return 0;
  if (tc_dependent(type)) return 1;
  for (const toad_type_t *p = type->children; p; p = p->next)
    if (tc_requires_projection(p)) return 1;
  return !toad_type_reference(type) && tc_requires_projection(type->result);
}

/* A single required field or a closed conditional arm already exists
 * in a retained argument or definition. Select it before allocating a
 * scratch specialization tree. A union, capture or dependent arm still
 * requires the full substitution and expansion budgets. */
static const toad_type_t *tc_selected_operand(const toad_type_t *type, toad_env_t *env) {
  if (type->kind != TOAD_TYPE_NAME || !type->children ||
      type->children->kind != TOAD_TYPE_PARAMETER) return NULL;
  const toad_type_t *arguments = toad_env_type_arguments(env);
  const toad_type_t *source = tc_type_argument(type->children, arguments);
  if (!source || source->kind == TOAD_TYPE_UNION || named(source, "any") ||
      named(source, "never")) return NULL;
  const toad_type_t *item;
  if (named(type, "@index")) {
    const toad_type_t *key = type->result;
    if (key && key->kind == TOAD_TYPE_PARAMETER) key = tc_type_argument(key, arguments);
    if (!key || key->kind != TOAD_TYPE_LITERAL) return NULL;
    item = tc_index_item(source, key);
  } else if (named(type, "@conditional") && !type->result) {
    const toad_type_t *test = type->children->next;
    if (tc_free_parameter(test, NULL)) return NULL;
    item = tc_assignable(test, source) ? test->next : test->next->next;
    if (item->kind == TOAD_TYPE_PARAMETER) {
      if (item->qualifiers & TOAD_READONLY_ITEMS) return NULL;
      item = tc_type_argument(item, arguments);
    }
  } else if (named(type, "@conditional") && type->result && !type->result->next &&
             !type->result->children) {
    /* Direct single-field record inference: T extends { k: infer V } ? V : Fallback. */
    const toad_type_t *test = type->children->next;
    const toad_type_t *yes = test ? test->next : NULL;
    const toad_type_t *cap = type->result;
    if (!test || !yes || test->kind != TOAD_TYPE_RECORD || test->result || !test->children ||
        test->children->next || test->children->optional ||
        test->children->kind != TOAD_TYPE_PARAMETER || !test->children->key ||
        !test->children->name || !cap->name || strcmp(test->children->name, cap->name) != 0 ||
        yes->kind != TOAD_TYPE_PARAMETER || !yes->name || strcmp(yes->name, cap->name) != 0 ||
        (yes->qualifiers & TOAD_READONLY_ITEMS))
      return NULL;
    if (source->kind != TOAD_TYPE_RECORD) return NULL;
    const toad_type_t *field = tc_field(source, test->children->key);
    if (!field || field->optional || (field->qualifiers & TOAD_WRITEONLY_FIELD) ||
        (!(test->children->qualifiers & TOAD_READONLY_FIELD) &&
         (field->qualifiers & TOAD_READONLY_FIELD)))
      return NULL;
    item = field;
  } else return NULL;
  if (!item || item->optional || item->kind == TOAD_TYPE_UNION ||
      tc_free_parameter(item, NULL)) return NULL;
  return item;
}

const toad_type_t *tc_bind_dependent_view(const toad_type_t *type, toad_env_t *env,
                                          toad_type_t *view) {
  const toad_type_t *selected = type && view ? tc_selected_operand(type, env) : NULL;
  if (!selected) return NULL;
  *view = *selected;
  view->next = NULL;
  view->key = type->key;
  view->optional = type->optional;
  view->qualifiers &= ~(TC_FIELD_ACCESS | TOAD_CLASS_PARAMETER);
  view->qualifiers |= type->qualifiers & ~(TOAD_DEFERRED_TYPE | TOAD_DISTRIBUTIVE_TYPE);
  return view;
}

/* Bind once in the receiving frame. A suspended generator keeps that
 * frame alive, while an escaping local takes its own copy in store_contract.
 * Ordinary parameters keep their existing borrowed representation. */
const toad_type_t *toad_bind_contract(const toad_type_t *type, toad_env_t *env, mem_pool_t *arena,
                                       toad_type_t *view) {
  if (!type || (type->kind == TOAD_TYPE_NAME && !type->children && !type->result)) return type;
  if (!tc_requires_projection(type)) return type;
  const toad_type_t *selected = tc_selected_operand(type, env);
  toad_type_t single = selected ? *selected : *type;
  single.next = NULL;
  if (!selected) return toad_copy_type_arguments(&single, env, arena);
  single.key = type->key;
  single.optional = type->optional;
  single.qualifiers &= ~(TC_FIELD_ACCESS | TOAD_CLASS_PARAMETER);
  single.qualifiers |= type->qualifiers & ~(TOAD_DEFERRED_TYPE | TOAD_DISTRIBUTIVE_TYPE);
  if (view) {
    *view = single;
    return view;
  }
  return toad_type_copy(&single, arena);
}

toad_type_t *toad_specialize_instance_types(toad_instance_t *instance, const toad_class_t *owner,
                                            toad_type_t *arguments, toad_type_t *declarations,
                                            toad_type_t **parent_arguments, toad_env_t *env) {
  toad_node_t *definition = toad_class_type_definition(owner);
  char message[256] = {0};
  tc_t ctx = {.pool = instance->arena, .env = env, .error = message, .error_size = sizeof(message)};
  tc_generic_t *bindings = tc_bind_class_args(&ctx, definition, arguments);
  if (!ctx.failed) {
    /* The argument copy has no dependency on the construction site's AST.
     * Parameter names are borrowed from the retained class definition. */
    const toad_type_t *param = definition->type_args;
    for (toad_type_t *arg = arguments; arg; arg = arg->next, param = param->next) {
      arg->key = param->name;
      arg->qualifiers |= TOAD_CLASS_PARAMETER;
    }
    toad_type_t *type = tc_specialize(&ctx, definition, bindings, declarations);
    toad_type_t *base = toad_class_base_type(definition);
    if (base && base->children && !ctx.failed) {
      toad_type_t *resolved = tc_specialize(&ctx, definition, bindings, base);
      if (resolved && tc_charge_copy(&ctx, resolved->children, 1))
        *parent_arguments = resolved->children;
      else tc_error(&ctx, definition, "Base class type expansion limit exceeded");
    }
    if (!ctx.failed && type) return type;
  }
  throw_error(env, definition, "%s", *message ? message : "Cannot specialize instance");
  return NULL;
}

static void tc_call_argument(tc_t *ctx, toad_node_t *site, tc_generic_t *bindings,
                             toad_type_t **param, toad_type_t *value) {
  toad_type_t *expected = *param;
  if (!expected) {
    tc_error(ctx, site, "Too many arguments");
    return;
  }
  toad_type_t *want = expected->optional == 2 ? expected->children : expected;
  if (bindings) {
    tc_infer(ctx, site, bindings, want, value);
    want = tc_specialize(ctx, site, bindings, want);
  }
  tc_require(ctx, site, want, value, expected->key ? expected->key : "Argument");
  if (expected->optional != 2) *param = expected->next;
}


/* Resolve omitted parameters after inference, in declaration order.
 * With an explicit type list, omitted trailing defaults are fixed before
 * checking the value arguments. A method can also refer to class types. */
static void tc_default_argument(tc_t *ctx, toad_node_t *node, tc_generic_t *binding,
                                tc_generic_t *receiver, toad_type_t *value) {
  if (!binding->actual) {
    value = tc_specialize(ctx, node, receiver, value);
    binding->actual = tc_specialize(ctx, node, binding->next, value);
  }
  toad_type_t *constraint = tc_specialize(ctx, node, binding->next, binding->constraint);
  tc_require(ctx, node, constraint, binding->actual, "Generic constraint");
}

/* A tuple used through T[K] must retain its positions. A literal used as
 * a template hole must survive until the complete call has been checked.
 * Other inferred mutable arguments retain their usual widening rules. */
static void tc_projection_inputs(tc_generic_t *bindings, const toad_type_t *type) {
  if (!type || type->kind == TOAD_TYPE_PARAMETER) return;
  if ((named(type, "@index") || named(type, "@keyof") || named(type, "@conditional")) &&
      type->children && type->children->kind == TOAD_TYPE_PARAMETER) {
    tc_generic_t *source = tc_generic(bindings, type->children);
    if (source) {
      source->preserve_tuple = 1;
      if (named(type, "@conditional")) source->preserve_literal = 1;
    }
  }
  for (const toad_type_t *p = type->children; p; p = p->next) {
    if (p->kind == TOAD_TYPE_PARAMETER && (named(type, "@template") || tc_case_kind(type))) {
      tc_generic_t *part = tc_generic(bindings, p);
      if (part) part->preserve_literal = 1;
    } else tc_projection_inputs(bindings, p);
  }
  if (!toad_type_reference(type)) tc_projection_inputs(bindings, type->result);
}

static void tc_guard_flow(tc_t *ctx, const toad_node_t *site, const toad_type_t *claim,
                          toad_node_t *const *args, size_t count, int selected);

toad_type_t *tc_check_call(tc_t *ctx, toad_node_t *node, toad_type_t *signature,
                                 toad_node_t *definition, toad_node_t **args, size_t count,
                                 tc_generic_t *receiver, toad_type_t *const *hints) {
  int nullable = signature && signature->kind == TOAD_TYPE_UNION &&
                 tc_assignable(signature, &tc_prim_null);
  if (nullable) {
    if (!node->optional_chain) tc_error(ctx,node,"Cannot call a possibly null value");
    signature = tc_filter(ctx,signature,NULL,&tc_prim_null,NULL,0);
  }
  if (signature && (numeric(signature) || named(signature,"boolean") ||
                    named(signature,"string") || (named(signature,"null") && !node->optional_chain) ||
                    signature->kind == TOAD_TYPE_ARRAY || signature->kind == TOAD_TYPE_TUPLE))
    tc_error(ctx,node,"Type '%s' is not callable",describe_type(signature));
  int constructor = definition && definition->type == TOAD_NODE_CLASS_DEF;
  toad_node_t *body = tc_callable_body(definition);
  toad_type_t *param = constructor ? definition->type_args : tc_signature_parameters(signature);
  if (!param && body) param = body->type_args;
  toad_type_t *given = node->type_args;
  toad_type_t *defaults = NULL;
  if (given && signature && !param) tc_error(ctx, node, "Call does not take type arguments");
  tc_generic_t *bindings = NULL;
  for (; param && !ctx->failed; param = param->next) {
    tc_generic_t *binding = MEM_ALLOC(ctx->pool, tc_generic_t);
    if (!binding) {
      tc_error(ctx, node, "Out of memory inferring type arguments");
      return NULL;
    }
    *binding = (tc_generic_t){.name = param->name, .class_parameter = constructor, .next = bindings};
    binding->constraint = tc_specialize(ctx, node, receiver, param->children);
    if (bindings && given)
      binding->constraint = tc_specialize(ctx, node, bindings, binding->constraint);
    bindings = binding;
    if (given) {
      binding->actual = tc_resolve(ctx, node, given);
      tc_require(ctx, node, binding->constraint, binding->actual, "Generic constraint");
      given = given->next;
    } else if (param->result) {
      if (node->type_args) tc_default_argument(ctx, node, binding, receiver, param->result);
      else if (!defaults) defaults = param;
    } else if (node->type_args) tc_error(ctx, node, "Incorrect number of type arguments");
  }
  if (given && bindings) tc_error(ctx, node, "Incorrect number of type arguments");
  if (bindings && !node->type_args) tc_projection_inputs(bindings, signature);
  toad_type_t *expected =
      signature && signature->kind == TOAD_TYPE_CALLABLE ? signature->children : NULL;
  int typed = signature && signature->kind == TOAD_TYPE_CALLABLE && signature->result;
  for (toad_type_t *p = expected; p; p = p->next)
    if (!named(p, "any")) typed = 1;
  int unknown_length = 0;
  for (size_t i = 0; i < count && !ctx->failed; ++i) {
    if (hints) {
      /* A sequence passes only the callback's declared prefix. Never
       * visit the callback expression again for each synthetic argument. */
      if (!expected) break;
      tc_call_argument(ctx, node, bindings, &expected, hints[i]);
      continue;
    }
    toad_type_t *value = tc_contextual(ctx, args[i], bindings || unknown_length ? NULL : expected);
    if (!typed || (unknown_length && (!expected || expected->optional != 2))) continue;
    if (args[i]->type != TOAD_NODE_SPREAD) {
      tc_call_argument(ctx, args[i], bindings, &expected, value);
    } else if (value && value->kind == TOAD_TYPE_TUPLE) {
      for (toad_type_t *p = value->children; p && !ctx->failed; p = p->next) {
        if (p->optional && expected && !expected->optional && i + 1 == count)
          tc_error(ctx, args[i], "Optional tuple element cannot supply a required argument");
        tc_call_argument(ctx, args[i], bindings, &expected, p);
      }
      if (value->result && !ctx->failed) {
        if (expected && expected->optional == 2)
          tc_call_argument(ctx, args[i], bindings, &expected, toad_tuple_tail(value));
        unknown_length = 1;
      }
    } else {
      toad_type_t *element = tc_spread_element(ctx, args[i], value);
      /* For a source of unknown length, the call frame checks actual arity.
       * A homogeneous rest parameter still constrains every subsequent item. */
      if (expected) {
        toad_type_t *candidate = expected;
        tc_call_argument(ctx, args[i], bindings, &candidate, element);
      }
      unknown_length = 1;
    }
  }
  if (typed && !unknown_length) {
    for (; expected; expected = expected->next)
      if (!expected->optional)
        tc_error(ctx, node, "Missing required argument '%s'", expected->key ? expected->key : "");
  }
  if (bindings && signature && !ctx->failed) {
    for (toad_type_t *p = defaults; p && !ctx->failed; p = p->next) {
      tc_generic_t *binding = tc_generic(bindings, p);
      if (!binding) {
        tc_error(ctx, node, "Missing generic parameter '%s'", p->name);
        return NULL;
      }
      tc_default_argument(ctx, node, binding, receiver, p->result);
    }
    for (tc_generic_t *p = bindings; p; p = p->next)
      if (p->empty_candidate && !p->actual && !p->constraint) p->actual = &tc_prim_never;
    if (constructor)
      for (tc_generic_t *p = bindings; p; p = p->next)
        if (!p->actual && !p->constraint)
          tc_error(ctx, node, "Cannot infer class type parameter '%s'", p->name);
    if (ctx->failed) return NULL;
    toad_type_t invocation = *signature;
    invocation.qualifiers &= ~TOAD_GENERIC_CALLABLE;
    signature = tc_specialize(ctx, node, bindings, &invocation);
    if (ctx->failed || !signature) return NULL;
    if (constructor || node->type_args) {
      node->annotation = tc_persist(ctx, node, signature);
      if (!node->annotation) tc_error(ctx, node, "Out of memory storing a generic call");
    }
    if (!constructor && !ctx->failed) {
      /* Keep the arguments independently of the result. A generic factory
       * may use T only inside its body or inside a returned closure. */
      toad_type_t *concrete = NULL;
      for (tc_generic_t *p = bindings; p; p = p->next) {
        const toad_type_t *actual = p->actual;
        if (!actual) actual = tc_specialize(ctx, node, p->next, p->constraint);
        toad_type_t *type = tc_item(ctx, actual, p->name);
        if (!type) return NULL;
        type->next = concrete;
        concrete = type;
      }
      node->type_args = tc_persist(ctx, node, concrete);
      if (!node->type_args) tc_error(ctx, node, "Cannot retain call type arguments");
    }
  }
  if (toad_ambient_signature(signature) && !node->annotation && !ctx->failed && !hints) {
    node->annotation = tc_persist(ctx, node, tc_item(ctx, signature, NULL));
    if (!node->annotation) tc_error(ctx, node, "Cannot retain a declared function signature");
  }
  toad_type_t *result = signature ? signature->result : NULL;
  if (toad_is_assertion(result)) {
    if (!ctx->failed && !hints && !nullable && !node->optional_chain)
      tc_guard_flow(ctx, node, result, args, count, 1);
    result = &tc_prim_void;
  } else if (!hints && toad_is_predicate(result) && !ctx->failed) {
    if (!node->annotation && !nullable)
      node->annotation = tc_persist(ctx, node, tc_item(ctx, signature, NULL));
    result = &tc_prim_boolean;
  }
  return nullable ? tc_union(ctx,result,&tc_prim_null) : result;
}

toad_type_t *tc_call_bound(tc_t *ctx, toad_node_t *node, toad_type_t *signature,
                                 toad_node_t *definition, toad_node_t **args, size_t count,
                                 tc_generic_t *receiver) {
  return tc_check_call(ctx, node, signature, definition, args, count, receiver, NULL);
}

toad_type_t *tc_call(tc_t *ctx, toad_node_t *node, toad_type_t *signature,
                            toad_node_t *definition, toad_node_t **args, size_t count) {
  return tc_call_bound(ctx, node, signature, definition, args, count, NULL);
}

toad_type_t *tc_union(tc_t *ctx, toad_type_t *a, toad_type_t *b) {
  if (!a || !b) return NULL;
  /* any is assignable both ways. Union order must not narrow it to null
   * (or another concrete type) when it appears in the second branch. */
  if (named(b, "any")) return b;
  if (tc_assignable(a, b)) return a;
  if (tc_assignable(b, a)) return b;
  toad_type_t *out = tc_new(ctx, TOAD_TYPE_UNION, "union");
  if (!out) return NULL;
  out->children = tc_item(ctx, a, NULL);
  if (out->children) out->children->next = tc_item(ctx, b, NULL);
  return out;
}

/* A branch changes the visible symbol only in its own scope. An unknown
 * or non-literal tag can belong to either branch and must not be discarded. */
toad_type_t *tc_filter(tc_t *ctx, toad_type_t *type, const char *key,
                              const toad_type_t *literal, const char *kind, int selected) {
  if (type->kind == TOAD_TYPE_UNION) {
    toad_type_t *out = NULL;
    for (toad_type_t *p = type->children; p; p = p->next) {
      toad_type_t *item = tc_filter(ctx, p, key, literal, kind, selected);
      if (item) out = out ? tc_union(ctx, out, item) : item;
    }
    return out;
  }
  toad_type_t *part = key ? tc_field(type, key) : type;
  if (!part || named(part, "any") || named(part, "unknown")) return type;
  int matches;
  if (kind) {
    matches = named(part, kind);
    if (!strcmp(kind, "bool")) matches = named(part, "boolean");
    if (!strcmp(kind, "number") && named(part, "float")) matches = 1;
    /* A declared number can hold either numeric tag. The opposite
     * branch of a floating point tag check still admits integers. */
    if (part->kind == TOAD_TYPE_NAME && named(part, "number")) {
      if (!strcmp(kind, "int64")) return selected && !key ? &tc_prim_integer : type;
      if (!strcmp(kind, "number")) return !selected && !key ? &tc_prim_integer : type;
    }
  } else if (part->kind == TOAD_TYPE_LITERAL) {
    matches = tc_same_literal(part, literal);
  } else if (named(part, "null") || named(literal, "null")) {
    matches = named(part, "null") && named(literal, "null");
  } else {
    return !selected || tc_assignable(part, literal) ? type : NULL;
  }
  return matches == selected || (!selected && part->optional) ? type : NULL;
}

/* Proving a member is present applies to this binding and branch only.
 * The declared record and any shared recursive target remain unchanged. */
static void tc_present_member(tc_t *ctx, tc_symbol_t *sym, toad_type_t *record, const char *key) {
  toad_type_t *field = tc_field(record, key);
  if (!field || (!field->optional && field->kind != TOAD_TYPE_UNION && !toad_type_reference(field)))
    return;
  toad_type_t *value = tc_shape(ctx, field);
  if (!value || named(value, "null")) return;
  if (value->kind == TOAD_TYPE_UNION)
    value = tc_filter(ctx, value, NULL, &tc_prim_null, NULL, 0);
  else if (!field->optional) return;
  if (!value) return;
  toad_type_t *view = tc_item(ctx, record, NULL);
  if (!view) return;
  toad_type_t **tail = &view->children;
  for (toad_type_t *p = record->children; p; p = p->next) {
    *tail = tc_item(ctx, p == field ? value : p, p->key);
    if (!*tail) return;
    if (p == field) {
      (*tail)->optional = 0;
      (*tail)->qualifiers |= p->qualifiers & TC_FIELD_ACCESS;
    }
    tail = &(*tail)->next;
  }
  tc_flow(ctx, sym, view, 0);
}

/* An assignment to a narrowed field still accepts its full declared
 * type. Discard the proof after the right-hand side has been checked. */
toad_type_t *tc_restore_member(tc_t *ctx, const toad_node_t *receiver,
                                      toad_type_t *visible, const char *key) {
  if (!receiver || receiver->type != TOAD_NODE_VARIABLE || !visible ||
      visible->kind != TOAD_TYPE_RECORD) return visible;
  tc_symbol_t *sym = tc_find(ctx, receiver->data.variable.name, 0);
  if (!sym || !sym->binding || sym->type != visible) return visible;
  toad_type_t *original = tc_shape(ctx, tc_write_type(sym));
  if (!original || original->kind != TOAD_TYPE_RECORD) return visible;
  if (key) {
    toad_type_t *field = tc_field(original, key);
    if (!field || (!field->optional && field->kind != TOAD_TYPE_UNION &&
                   !toad_type_reference(field))) return visible;
  }
  tc_flow(ctx, sym, original, 1);
  return original;
}

void tc_refine(tc_t *ctx, const toad_node_t *left, const toad_type_t *literal, int selected) {
  if (!left || !literal) return;
  const char *name = NULL, *key = NULL, *kind = NULL;
  if (left->type == TOAD_NODE_VARIABLE) {
    name = left->data.variable.name;
  } else if (left->type == TOAD_NODE_MEMBER_ACCESS && left->data.member_access.object &&
             left->data.member_access.object->type == TOAD_NODE_VARIABLE) {
    name = left->data.member_access.object->data.variable.name;
    key = left->data.member_access.member;
  } else if (left->type == TOAD_NODE_INDEX && left->data.index_access.array &&
             left->data.index_access.array->type == TOAD_NODE_VARIABLE &&
             left->data.index_access.index->type == TOAD_NODE_STRING) {
    name = left->data.index_access.array->data.variable.name;
    key = left->data.index_access.index->data.string.value.data;
  } else if (left->type == TOAD_NODE_FUNCTION_CALL && left->data.function.name &&
             !strcmp(left->data.function.name, "typeof") && left->data.function.arg_count == 1 &&
             left->data.function.args[0]->type == TOAD_NODE_VARIABLE && named(literal, "string")) {
    if (memchr(literal->literal.text.data, 0, literal->literal.text.len)) return;
    name = left->data.function.args[0]->data.variable.name;
    kind = literal->literal.text.data;
  }
  tc_symbol_t *sym = tc_find(ctx, name, 0);
  if (!sym || !sym->type) return;
  if (selected && kind && named(sym->type, "unknown")) {
    toad_type_t *match = NULL;
    if (!strcmp(kind, "string")) match = &tc_prim_string;
    else if (!strcmp(kind, "number")) match = &tc_prim_number;
    else if (!strcmp(kind, "int64")) match = &tc_prim_integer;
    else if (!strcmp(kind, "bool")) match = &tc_prim_boolean;
    else if (!strcmp(kind, "null")) match = &tc_prim_null;
    tc_flow(ctx, sym, match, 0);
    return;
  }
  toad_type_t *visible = tc_shape(ctx, sym->type);
  if (key && visible && visible->kind == TOAD_TYPE_RECORD && selected != named(literal, "null")) {
    tc_present_member(ctx, sym, visible, key);
    return;
  }
  if (!visible || visible->kind != TOAD_TYPE_UNION) return;
  toad_type_t *narrow = tc_filter(ctx, visible, key, literal, kind, selected);
  if (narrow) tc_flow(ctx, sym, narrow, 0);
}

void tc_predicate_parts(tc_t *ctx, const toad_node_t *site, tc_variants_t *out,
                               const toad_type_t *type, const toad_type_t *claim, int selected) {
  if (type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = type->children; p && !ctx->failed; p = p->next)
      tc_predicate_parts(ctx, site, out, p, claim, selected);
  } else if (named(type, "unknown") || named(type, "any")) {
    tc_variant(ctx, site, out, selected ? claim : type);
  } else if (tc_assignable(claim, type)) {
    if (selected) tc_variant(ctx, site, out, type);
  } else if (!selected) {
    tc_variant(ctx, site, out, type);
  } else if (tc_assignable(type, claim)) {
    tc_variant(ctx, site, out, claim);
  }
}

static void tc_guard_flow(tc_t *ctx, const toad_node_t *site, const toad_type_t *claim,
                          toad_node_t *const *args, size_t count, int selected) {
  size_t index = (size_t)claim->result->literal.integer;
  if (index >= count || !args || !args[index]) return;
  for (size_t i = 0; i <= index; ++i)
    if (!args[i] || args[i]->type == TOAD_NODE_SPREAD) return;
  /* Later arguments run after the subject was evaluated. Calls, writes
   * or property getters can already have replaced the caller's value. */
  for (size_t i = index + 1; i < count; ++i) {
    if (!args[i]) return;
    switch (args[i]->type) {
    case TOAD_NODE_VARIABLE: case TOAD_NODE_THIS: case TOAD_NODE_NULL:
    case TOAD_NODE_NUMBER: case TOAD_NODE_INTEGER: case TOAD_NODE_STRING: break;
    default: return;
    }
  }
  if (!claim->children) {
    tc_narrow(ctx, args[index], 1);
    return;
  }
  if (args[index]->type != TOAD_NODE_VARIABLE) return;
  tc_symbol_t *sym = tc_find(ctx, args[index]->data.variable.name, 0);
  if (!sym || !sym->type) return;
  tc_variants_t out = {0};
  tc_predicate_parts(ctx, site, &out, sym->type, claim->children, selected);
  tc_flow(ctx, sym, tc_variants(ctx, &out), 0);
}

void tc_narrow(tc_t *ctx, const toad_node_t *condition, int selected) {
  if (!condition) return;
  if (condition->type == TOAD_NODE_FUNCTION_CALL || condition->type == TOAD_NODE_INVOKE ||
      condition->type == TOAD_NODE_MEMBER_CALL) {
    if (!condition->annotation || !toad_is_predicate(condition->annotation->result) ||
        condition->optional_chain) return;
    int member = condition->type == TOAD_NODE_MEMBER_CALL;
    tc_guard_flow(ctx, condition, condition->annotation->result,
                  member ? condition->data.member_call.args : condition->data.function.args,
                  member ? condition->data.member_call.arg_count : condition->data.function.arg_count,
                  selected);
    return;
  }
  if (condition->type == TOAD_NODE_VARIABLE && selected) {
    tc_refine(ctx, condition, &tc_prim_null, 0);
    return;
  }
  if (condition->type == TOAD_NODE_MEMBER_ACCESS || condition->type == TOAD_NODE_INDEX) {
    toad_type_t truth = {.kind = TOAD_TYPE_LITERAL, .name = "boolean", .literal.integer = 1};
    tc_refine(ctx, condition, &truth, selected);
    return;
  }
  if (condition->type != TOAD_NODE_BINARY_OP) return;
  int op = condition->data.binary.op;
  const toad_node_t *left = condition->data.binary.left;
  const toad_node_t *right = condition->data.binary.right;
  if (op == toad_TOKEN_NOT) {
    tc_narrow(ctx, right, !selected);
    return;
  }
  if ((op == toad_TOKEN_AND && selected) || (op == toad_TOKEN_OR && !selected)) {
    tc_narrow(ctx, left, selected);
    tc_narrow(ctx, right, selected);
    return;
  }
  if (op != toad_TOKEN_STRICT_EQ && op != toad_TOKEN_EQ && op != toad_TOKEN_STRICT_NE &&
      op != toad_TOKEN_NE) return;
  if (op == toad_TOKEN_NE || op == toad_TOKEN_STRICT_NE) selected = !selected;
  toad_type_t *literal = tc_literal(ctx, right);
  if (literal) tc_refine(ctx, left, literal, selected);
  else tc_refine(ctx, right, tc_literal(ctx, left), selected);
}

