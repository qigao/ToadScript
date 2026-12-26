#include "tc_internal.h"

static void tc_enum_members(tc_t *ctx, toad_node_t *decl, const char *name,
                            toad_type_t *members) {
  size_t prefix = strlen(name);
  for (toad_type_t *item = members->children; item; item = item->next) {
    size_t length = strlen(item->key), bytes;
    if (!toad_size_add(prefix, length, &bytes) || !toad_size_add(bytes, 2, &bytes)) {
      tc_error(ctx, decl, "Enum member name too long");
      return;
    }
    char *key = mem_alloc(ctx->pool, bytes);
    if (!key) {
      tc_error(ctx, decl, "Out of memory resolving enum member");
      return;
    }
    memcpy(key, name, prefix);
    key[prefix] = '.';
    memcpy(key + prefix + 1, item->key, length + 1);
    tc_bind(ctx, key, item, decl, 1);
  }
}

/* Parameter-only annotations in ordinary classes are runtime overload
 * selectors (including native map/list tags). A declared result or type
 * parameter gives the call site a static contract as well. */
static int tc_method_contract(const toad_node_t *body) {
  return body && (body->type_args || body->annotation ||
                  (body->type == TOAD_NODE_BLOCK && body->data.block.is_generator));
}

int tc_has_class_signatures(const toad_node_t *def) {
  if (def->data.class_def.is_interface) return 0;
  const toad_type_t *base = toad_class_base_type(def);
  if (def->type_args || (base && base->children)) return 1;
  for (size_t i = 0; i < def->data.class_def.method_count; ++i) {
    toad_node_t *item = def->data.class_def.methods[i];
    if (item->type == TOAD_NODE_METHOD && !toad_accessor_kind(item->data.method.name) &&
        (item->type_args || tc_method_contract(item->data.method.body))) return 1;
  }
  return 0;
}

static int tc_static_member(const toad_node_t *item) {
  return item->type == TOAD_NODE_FIELD_DECL ? item->data.field_decl.is_static
                                            : item->data.method.is_static;
}

/* Resolve the signatures before checking callers, even when a factory or
 * another method precedes the class in source order. The class parameters
 * belong to instances. Static members can only use their own parameters. */
static void tc_class_signatures(tc_t *ctx, toad_node_t *def) {
  tc_symbol_t *outer = ctx->symbols;
  tc_parameters(ctx, def, def->type_args, 1, 1);
  toad_type_t *base = toad_class_base_type(def);
  if (base) {
    toad_node_t *parent = tc_class(ctx, base->name);
    toad_type_t *args = tc_resolve_items(ctx, def, base->children);
    if (parent) args = tc_class_arguments(ctx, def, parent, args);
    else if (args) tc_error(ctx, def, "Unknown generic base class '%s'", base->name);
    if (args) {
      base->children = tc_persist(ctx, def, args);
      if (!base->children) tc_error(ctx, def, "Cannot retain base class arguments");
    }
  }
  if (!tc_has_class_signatures(def) || ctx->failed) {
    ctx->symbols = outer;
    return;
  }
  tc_symbol_t *class_scope = ctx->symbols;
  for (size_t i = 0; i < def->data.class_def.method_count && !ctx->failed; ++i) {
    toad_node_t *item = def->data.class_def.methods[i];
    ctx->symbols = tc_static_member(item) ? outer : class_scope;
    if (item->type == TOAD_NODE_METHOD) tc_function(ctx, item, 0);
    else tc_annotation(ctx, item);
  }
  tc_check_properties(ctx, def);
  ctx->symbols = outer;
}

/* Hoist names, then resolve a signature on first use or declaration.
 * Each block publishes its own current lexical scope. A forward reference
 * inside a nested function must not resolve typeof against its locals. */
tc_symbol_t *tc_prepare_named(tc_t *ctx, tc_symbol_t *symbol) {
  if (!symbol || !symbol->pending_scope || ctx->failed) return symbol;
  symbol->declaration_scope = *symbol->pending_scope;
  symbol->pending_scope = NULL;
  /* Alias and interface bodies are instantiated anew for each set of
   * arguments. Resolve their free names in this scope on every use. */
  if (symbol->is_type && symbol->type) return symbol;
  tc_symbol_t *saved = ctx->symbols;
  unsigned checking_alias = ctx->checking_alias;
  ctx->symbols = symbol->declaration_scope;
  ctx->checking_alias = 0;
  if (tc_expand(ctx, symbol->definition, ++ctx->resolving)) {
    if (symbol->is_type) tc_class_signatures(ctx, symbol->definition);
    else if (toad_ambient_declaration(symbol->definition)) {
      int constant = toad_ambient_constant(symbol->definition);
      symbol->type = tc_annotation(ctx, symbol->definition);
      if (constant && symbol->type) {
        /* Keep the marker on this declaration and its reads only. A new
         * local initialized from this value is an ordinary binding. */
        symbol->type->qualifiers |= TOAD_AMBIENT_CONSTANT;
        symbol->type = tc_item(ctx, symbol->type, NULL);
        if (symbol->type) symbol->type->qualifiers &= ~TOAD_AMBIENT_CONSTANT;
      }
    } else symbol->type = tc_function(ctx, symbol->definition, 0);
  }
  --ctx->resolving;
  ctx->checking_alias = checking_alias;
  ctx->symbols = saved;
  return symbol;
}

static toad_type_t *tc_block(tc_t *ctx, toad_node_t *block) {
  tc_symbol_t *saved = ctx->symbols;
  tc_symbol_t **scope = NULL;
  toad_type_t *last = NULL;
  int outer_bindings = ctx->has_erased_bindings;
  if (outer_bindings && block->data.block.has_lexical_declarations &&
      !toad_visit_lexical_names(block, ctx, tc_shadow_erased)) return NULL;
  for (size_t i = 0; i < block->data.block.count && !ctx->failed; ++i) {
    toad_node_t *stmt = block->data.block.statements[i];
    if (!stmt) continue;
    const char *name = NULL;
    toad_type_t *type = NULL;
    if (toad_ambient_declaration(stmt)) continue;
    if (stmt->type == TOAD_NODE_TYPE_ALIAS) {
      name = stmt->data.variable.name;
      type = stmt->annotation;
      if (toad_is_const_enum(stmt)) {
        ctx->has_erased_bindings = 1;
        type = tc_item(ctx, type, NULL);
        toad_type_t *table = tc_new(ctx, TOAD_TYPE_RECORD, "object");
        if (!type || !table) return NULL;
        type->qualifiers &= ~TOAD_CONST_ENUM;
        table->qualifiers |= TOAD_READONLY_ITEMS;
        table->children = type->children;
        tc_bind(ctx, name, table, stmt, 0);
        tc_enum_members(ctx, stmt, name, type);
      }
    } else if (stmt->type == TOAD_NODE_CONSTANT_DECL && stmt->type_args) {
      name = stmt->data.assignment.name;
      type = stmt->type_args;
      tc_enum_members(ctx, stmt, name, type);
    } else if (stmt->type == TOAD_NODE_CLASS_DEF) {
      name = stmt->data.class_def.name;
      if (stmt->data.class_def.is_interface) type = tc_interface(ctx, stmt);
      else if (outer_bindings) tc_shadow_erased(ctx, name);
    }
    if (!name) continue;
    for (tc_symbol_t *p = ctx->symbols; p && p != saved; p = p->next)
      if (p->is_type && strcmp(name, p->name) == 0)
        tc_error(ctx, stmt, "Duplicate type '%s'", name);
    tc_bind(ctx, name, type, stmt, 1);
  }
  for (size_t i = 0; i < block->data.block.count && !ctx->failed; ++i) {
    toad_node_t *stmt = block->data.block.statements[i];
    if (!stmt) continue;
    tc_symbol_t *symbol = NULL;
    if (stmt->type == TOAD_NODE_FUNCTION_DEFINITION || stmt->type == TOAD_NODE_GENERATOR_FUNCTION)
      symbol = tc_bind(ctx, stmt->data.func_def.name, NULL, stmt, 0);
    else if (toad_ambient_declaration(stmt)) {
      ctx->has_erased_bindings = 1;
      symbol = tc_bind(ctx, stmt->data.variable.name, NULL, stmt, 0);
    } else if (stmt->type == TOAD_NODE_TYPE_ALIAS)
      symbol = tc_find(ctx, stmt->data.variable.name, 1);
    else if (stmt->type == TOAD_NODE_CLASS_DEF &&
             (stmt->data.class_def.is_interface || toad_class_base_type(stmt) || tc_has_class_signatures(stmt)))
      symbol = tc_find(ctx, stmt->data.class_def.name, 1);
    if (!symbol) continue;
    if (!scope && !(scope = MEM_ALLOC(ctx->pool, tc_symbol_t *))) {
      tc_error(ctx, stmt, "Cannot retain declaration scope");
      return NULL;
    }
    symbol->pending_scope = scope;
  }
  for (size_t i = 0; i < block->data.block.count && !ctx->failed; ++i) {
    if (scope) *scope = ctx->symbols;
    last = tc_walk(ctx, block->data.block.statements[i]);
  }
  tc_merge_flow(ctx, saved, ctx->symbols, ctx->symbols);
  ctx->has_erased_bindings = outer_bindings;
  return last;
}

static toad_type_t *tc_construct(tc_t *ctx, toad_node_t *node, const char *name,
                                  toad_node_t *def, toad_node_t **args, size_t count) {
  if (def && def->type_args) name = def->data.class_def.name;
  toad_type_t *result = tc_new(ctx, TOAD_TYPE_NAME, name);
  if (!result) return NULL;
  toad_type_t *base = toad_class_base_type(def);
  if (!def || (!def->type_args && !(base && base->children))) {
    if (node->type_args) tc_error(ctx, node, "Class '%s' takes no type arguments", name);
    for (size_t i = 0; i < count && !ctx->failed; ++i) tc_walk(ctx, args[i]);
    return result;
  }
  result->children = def->type_args;
  toad_node_t *owner = def;
  toad_type_t *target = result;
  toad_node_t *ctor = NULL;
  for (unsigned depth = 0; owner && !ctx->failed; ++depth) {
    for (size_t i = 0; i < owner->data.class_def.method_count; ++i) {
      toad_node_t *method = owner->data.class_def.methods[i];
      if (method->type != TOAD_NODE_METHOD || strcmp(method->data.method.name, "constructor")) continue;
      if (!ctor || method->data.method.arg_count == count) ctor = method;
    }
    if (ctor) break;
    target = tc_base(ctx, node, owner, target, depth);
    owner = target ? tc_class(ctx, target->name) : NULL;
  }
  toad_type_t *signature = tc_signature(ctx, ctor ? ctor->data.method.arg_params : NULL,
                                        ctor ? ctor->data.method.arg_count : 0, NULL);
  if (signature && owner && owner != def && target->children)
    signature = tc_specialize(ctx, node, tc_bind_class_args(ctx, owner, target->children), signature);
  if (signature) signature->result = result;
  return tc_call(ctx, node, signature, def, args, count);
}

static toad_type_t *tc_method_signature(tc_t *ctx, const toad_node_t *item) {
  const toad_node_t *body = item->data.method.body;
  toad_type_t *result = body ? body->annotation : item->annotation;
  if (!result && body && body->type == TOAD_NODE_BLOCK && body->data.block.is_generator)
    result = tc_new(ctx, TOAD_TYPE_NAME, body->data.block.is_async_body ? "AsyncGenerator" : "Generator");
  toad_type_t *method = tc_signature(ctx, item->data.method.arg_params, item->data.method.arg_count, result);
  return tc_generic_signature(ctx, method, body ? body->type_args : item->type_args);
}

/* Runtime overload dispatch uses parameter tags and arity. A generic
 * declaration additionally constrains how the parameter and return types
 * relate, including after a derived class substitutes the base arguments. */
static void tc_check_generic_overrides(tc_t *ctx, toad_node_t *def) {
  toad_type_t *base = toad_class_base_type(def);
  for (unsigned depth = 0; base && !ctx->failed; ++depth) {
    toad_node_t *parent = tc_class(ctx, base->name);
    if (!parent) return;
    tc_generic_t *bindings = NULL;
    for (size_t i = 0; i < parent->data.class_def.method_count && !ctx->failed; ++i) {
      toad_node_t *required = parent->data.class_def.methods[i];
      if (required->type != TOAD_NODE_METHOD || !required->data.method.is_abstract ||
          !required->type_args) continue;
      toad_type_t *contract = NULL;
      int matched = 0;
      for (size_t j = 0; j < def->data.class_def.method_count && !ctx->failed; ++j) {
        toad_node_t *impl = def->data.class_def.methods[j];
        if (impl->type != TOAD_NODE_METHOD ||
            impl->data.method.is_static != required->data.method.is_static ||
            impl->data.method.arg_count != required->data.method.arg_count ||
            strcmp(required->data.method.name, impl->data.method.name)) continue;
        if (!contract) {
          if (base->children && !bindings) bindings = tc_bind_class_args(ctx, parent, base->children);
          contract = tc_specialize(ctx, impl, bindings, tc_method_signature(ctx, required));
        }
        if (tc_assignable(contract, tc_method_signature(ctx, impl))) {
          matched = 1;
          break;
        }
      }
      if (contract && !matched)
        tc_error(ctx, def, "Incompatible generic override of '%s.%s'", base->name, required->data.method.name);
    }
    base = tc_base(ctx, def, parent, base, depth);
  }
}

static toad_type_t *tc_class_member(tc_t *ctx, toad_node_t *site, toad_type_t *object,
                                     const char *key, int is_static, toad_node_t **matched,
                                     tc_generic_t **receiver) {
  if (!object || object->kind != TOAD_TYPE_NAME) return NULL;
  for (unsigned depth = 0; object && !ctx->failed; ++depth) {
    toad_node_t *def = tc_class(ctx, object->name);
    if (!def) return NULL;
    toad_type_t *base = toad_class_base_type(def);
    int generic = def->type_args || (base && base->children);
    toad_type_t *overloads = NULL, **tail = &overloads;
    tc_generic_t *bindings = NULL;
    for (size_t i = 0; i < def->data.class_def.method_count; ++i) {
      toad_node_t *item = def->data.class_def.methods[i];
      toad_type_t *type;
      if (item->type == TOAD_NODE_FIELD_DECL) {
        if (!generic || is_static || item->data.field_decl.is_static ||
            strcmp(item->data.field_decl.name, key)) continue;
        type = item->annotation;
      } else if (item->type == TOAD_NODE_METHOD) {
        const char *name = item->data.method.name;
        toad_node_t *body = item->data.method.body;
        if ((!body && !item->type_args) || item->data.method.is_static != is_static) continue;
        toad_accessor_kind_t accessor = toad_accessor_kind(name);
        if (!generic && (accessor || (!item->type_args && !tc_method_contract(body)))) continue;
        if (accessor) name += TOAD_ACCESSOR_PREFIX_SIZE;
        if (strcmp(name, key)) continue;
        if (accessor) {
          int write = site->type == TOAD_NODE_MEMBER_SET || site->type == TOAD_NODE_INDEX_SET;
          if (write != (accessor == TOAD_SETTER)) continue;
          type = write ? item->data.method.arg_params[0]->annotation : body->annotation;
        } else {
          type = tc_method_signature(ctx, item);
        }
      } else continue;
      if (matched) *matched = item;
      if (!is_static && object->children) {
        if (!bindings) bindings = tc_bind_class_args(ctx, def, object->children);
        if (receiver) *receiver = bindings;
        type = tc_specialize(ctx, site, bindings, type);
      }
      if (!type || site->type != TOAD_NODE_MEMBER_CALL || item->type != TOAD_NODE_METHOD ||
          toad_accessor_kind(item->data.method.name) || tc_signature_parameters(type))
        return type;
      type->key = key;
      *tail = type;
      tail = &type->next;
    }
    if (overloads) return overloads;
    object = tc_base(ctx, site, def, object, depth);
  }
  return NULL;
}

static toad_type_t *tc_member(tc_t *ctx, toad_node_t *node, toad_type_t *object, const char *key) {
  object = tc_shape(ctx, object);
  if (!object || !key || named(object, "any")) return NULL;
  if ((node->type == TOAD_NODE_MEMBER_SET || node->type == TOAD_NODE_INDEX_SET) &&
      (object->qualifiers & TOAD_READONLY_ITEMS))
    tc_error(ctx, node, "Cannot assign readonly property '%s'", key);
  if (object->kind == TOAD_TYPE_UNION) {
    toad_type_t *result = NULL;
    for (toad_type_t *part = object->children; part; part = part->next) {
      toad_type_t *t = tc_member(ctx, node, part, key);
      if (t) result = result ? tc_union(ctx, result, t) : t;
    }
    return result;
  }
  if (named(object, "null")) {
    if (!node->optional_chain) tc_error(ctx, node, "Cannot access '%s' on null", key);
    return &tc_prim_null;
  }
  if (object->kind == TOAD_TYPE_RECORD) {
    toad_type_t *field = tc_field(object, key);
    if (!field) field = object->result;
    if (field && (field->qualifiers & TOAD_WRITEONLY_FIELD) &&
        node->type != TOAD_NODE_MEMBER_SET && node->type != TOAD_NODE_INDEX_SET)
      tc_error(ctx, node, "Cannot read write-only property '%s'", key);
    if (field && (field->qualifiers & TOAD_READONLY_FIELD) &&
        (node->type == TOAD_NODE_MEMBER_SET || node->type == TOAD_NODE_INDEX_SET))
      tc_error(ctx, node, "Cannot assign readonly property '%s'", key);
    if (!field && !node->optional_chain)
      tc_error(ctx, node, "Property '%s' does not exist on '%s'", key, describe_type(object));
    if (field && field->optional && node->type != TOAD_NODE_MEMBER_SET &&
        node->type != TOAD_NODE_INDEX_SET)
      return tc_union(ctx, field, &tc_prim_null);
    return field;
  }
  if (object->kind == TOAD_TYPE_NAME && (object->children || !tc_primitive_name(object->name))) {
    toad_type_t *member = tc_class_member(ctx, node, object, key, 0, NULL, NULL);
    if (member) return member;
  }
  if (strcmp(key, "length") == 0) {
    if (numeric(object)) tc_error(ctx, node, "Number has no length");
    return &tc_prim_number;
  }
  return NULL;
}

/* Keep method metadata in a binding, separate from the public callable
 * type. Reading an arbitrary receiver expression twice would also repeat
 * flow analysis of assignments and closures inside that expression. */
static toad_type_t *tc_read_member(tc_t *ctx, toad_node_t *site, toad_node_t **definition,
                                  tc_generic_t **bindings) {
  toad_node_t *receiver = site->data.member_access.object;
  const char *name = site->data.member_access.member;
  toad_type_t *object = tc_walk(ctx, receiver);
  if (!object && receiver->type == TOAD_NODE_VARIABLE &&
      tc_class(ctx, receiver->data.variable.name)) {
    toad_type_t *klass = tc_new(ctx, TOAD_TYPE_NAME, receiver->data.variable.name);
    return tc_class_member(ctx, site, klass, name, 1, definition, bindings);
  }
  if (object && object->kind == TOAD_TYPE_NAME && !tc_primitive_name(object->name)) {
    toad_type_t *member = tc_class_member(ctx, site, object, name, 0, definition, bindings);
    if (member) return member;
  }
  return tc_member(ctx, site, object, name);
}

/* Evaluate argument types once even for an overloaded member. Match
 * positional, optional and rest parameters, preferring an exact tag just
 * like runtime dispatch. Unknown spreads defer arity to the call frame. */
static toad_type_t *tc_member_call(tc_t *ctx, toad_node_t *node, toad_type_t *obj,
                                    toad_type_t *sig) {
  toad_node_t **args = node->data.member_call.args;
  size_t count = node->data.member_call.arg_count;
  const char *key = node->data.member_call.method;
  toad_type_t *first = obj && sig && sig->kind == TOAD_TYPE_CALLABLE && !named(obj, "object")
                           ? obj->children : NULL;
  while (first && first != sig &&
         (first->kind != TOAD_TYPE_CALLABLE || !first->key || strcmp(first->key, key)))
    first = first->next;
  if (!first || first == sig) return tc_call(ctx, node, sig, NULL, args, count);
  toad_type_t *actual = NULL, **tail = &actual;
  int dynamic_spread = 0;
  for (size_t i = 0; i < count && !ctx->failed; ++i) {
    toad_type_t *value = tc_walk(ctx, args[i]);
    int spread = args[i]->type == TOAD_NODE_SPREAD;
    if (spread && (!value || value->kind != TOAD_TYPE_TUPLE || value->result)) {
      tc_spread_element(ctx, args[i], value);
      dynamic_spread = 1;
      continue;
    }
    for (toad_type_t *part = spread ? value->children : (value ? value : &tc_prim_any);
         part; part = spread ? part->next : NULL) {
      *tail = tc_item(ctx, part, NULL);
      if (!*tail) return NULL;
      tail = &(*tail)->next;
    }
  }
  if (dynamic_spread || ctx->failed) return NULL;
  toad_type_t *result = NULL;
  size_t best = 0;
  for (toad_type_t *p = first; p; p = p->next) {
    if (p->kind != TOAD_TYPE_CALLABLE || !p->key || strcmp(key, p->key)) continue;
    size_t score = 1;
    toad_type_t *param = p->children;
    toad_type_t *arg = actual;
    for (; arg && param; arg = arg->next) {
      int rest = param->optional == 2;
      toad_type_t *want = rest ? param->children : param;
      if (!tc_assignable(want, arg)) break;
      if (want && named(arg, want->name)) ++score;
      if (!rest) param = param->next;
    }
    if (arg) continue;
    while (param && param->optional) param = param->next;
    if (param || score < best) continue;
    result = score > best ? p->result : tc_union(ctx, result, p->result);
    best = score;
  }
  if (!best) tc_error(ctx, node, "No overload of '%s' matches these arguments", key);
  return result;
}

static toad_type_t *tc_array(tc_t *ctx, toad_type_t *element) {
  toad_type_t *array = tc_new(ctx, TOAD_TYPE_ARRAY, "Array");
  if (array) array->children = element;
  return array;
}

toad_type_t *tc_sequence_element(tc_t *ctx, toad_type_t *sequence) {
  if (sequence->kind == TOAD_TYPE_ARRAY) return sequence->children;
  if (sequence->kind == TOAD_TYPE_RECORD && sequence->result) return sequence->result;
  toad_type_t *element = toad_tuple_tail(sequence);
  for (toad_type_t *p = sequence->children; p; p = p->next) {
    toad_type_t *item = tc_widen_scalar(p);
    element = element ? tc_union(ctx, element, item) : item;
  }
  return element;
}

/* Widen only inferred mutable values. Explicit literal contracts and
 * discriminants in annotated unions must survive assignment. */
toad_type_t *tc_mutable(tc_t *ctx, toad_type_t *value) {
  if (named(value, "@template") || tc_case_kind(value)) return &tc_prim_string;
  if (value->qualifiers & TOAD_READONLY_ITEMS) return value;
  if (value->kind == TOAD_TYPE_TUPLE) {
    toad_type_t *item = toad_tuple_tail(value);
    for (toad_type_t *p = value->children; p; p = p->next) {
      toad_type_t *next = tc_mutable(ctx, p);
      item = item ? tc_union(ctx, item, next) : next;
    }
    return tc_array(ctx, item);
  }
  if (value->kind != TOAD_TYPE_RECORD) return tc_widen_scalar(value);
  toad_type_t *out = tc_item(ctx, value, NULL);
  if (!out) return NULL;
  out->children = NULL;
  toad_type_t **tail = &out->children;
  for (toad_type_t *p = value->children; p; p = p->next) {
    *tail = tc_item(ctx, tc_mutable(ctx, p), p->key);
    if (!*tail) return NULL;
    (*tail)->optional = p->optional;
    (*tail)->qualifiers |= p->qualifiers & TC_FIELD_ACCESS;
    tail = &(*tail)->next;
  }
  return out;
}

/* done discriminates the yielded and terminal payloads. Keep them
 * separate so a guard on step.done also narrows step.value. */
static toad_type_t *tc_iteration_step(tc_t *ctx, int done, const toad_type_t *value) {
  toad_type_t *record = tc_new(ctx, TOAD_TYPE_RECORD, "IteratorResult");
  if (!record) return NULL;
  toad_type_t *tag = tc_new(ctx, TOAD_TYPE_LITERAL, "boolean");
  if (!tag) return NULL;
  tag->key = "done";
  tag->literal.integer = done;
  tag->next = tc_item(ctx, value, "value");
  record->children = tag;
  return record;
}

toad_type_t *tc_promise(tc_t *ctx, toad_type_t *value) {
  toad_type_t *type = tc_new(ctx, TOAD_TYPE_NAME, "Promise");
  if (type) type->children = tc_item(ctx, value, NULL);
  return type;
}

static toad_type_t *tc_awaited(tc_t *ctx, toad_type_t *type) {
  if (!type) return NULL;
  if (named(type, "Promise")) return type->children;
  if (type->kind != TOAD_TYPE_UNION) return type;
  toad_type_t *out = NULL;
  for (toad_type_t *part = type->children; part; part = part->next) {
    toad_type_t *item = tc_awaited(ctx, part);
    out = out ? tc_union(ctx, out, item) : item;
  }
  return out;
}

/* The two outcomes have different required fields. Keep absent fields
 * optional and null, matching reads from the runtime's result records. */
static toad_type_t *tc_settled_branch(tc_t *ctx, toad_type_t *value, int fulfilled) {
  toad_type_t *record = tc_new(ctx, TOAD_TYPE_RECORD, "PromiseSettledResult");
  toad_type_t *status = tc_new(ctx, TOAD_TYPE_LITERAL, "string");
  toad_type_t *result = tc_item(ctx, fulfilled ? value : &tc_prim_null, "value");
  toad_type_t *reason = tc_item(ctx, fulfilled ? &tc_prim_null : &tc_prim_any, "reason");
  if (!record || !status || !result || !reason) return NULL;
  record->children = status;
  status->key = "status";
  status->literal.text = vstr_from_cstr(fulfilled ? "fulfilled" : "rejected");
  status->next = result;
  result->next = reason;
  result->optional = !fulfilled;
  reason->optional = fulfilled;
  return record;
}

static toad_type_t *tc_settled(tc_t *ctx, toad_type_t *value) {
  toad_type_t *ok = tc_settled_branch(ctx, value, 1);
  return tc_union(ctx, ok, tc_settled_branch(ctx, value, 0));
}

static int tc_builtin_namespace(tc_t *ctx, const char *name) {
  return !tc_find(ctx, name, 0) && !tc_class(ctx, name) &&
         !(ctx->env && (toad_env_has(ctx->env, name) || toad_env_has_func(ctx->env, name)));
}

static int tc_builtin_promise(tc_t *ctx, const char *name) {
  return name && !strcmp(name, "Promise") && tc_builtin_namespace(ctx, name);
}

static toad_type_t *tc_promise_input(tc_t *ctx, toad_type_t *type) {
  return tc_union(ctx, type, tc_promise(ctx, type));
}

/* Both the value and a handle of that value are legal inputs. A tuple
 * argument describes positions, whereas a scalar describes each element. */
static toad_type_t *tc_promise_batch(tc_t *ctx, toad_type_t *type) {
  if (type->kind != TOAD_TYPE_TUPLE)
    return tc_array(ctx, tc_item(ctx, tc_promise_input(ctx, type), NULL));
  toad_type_t *tuple = tc_new(ctx, TOAD_TYPE_TUPLE, "tuple");
  if (!tuple) return NULL;
  toad_type_t **tail = &tuple->children;
  for (toad_type_t *item = type->children; item; item = item->next) {
    *tail = tc_item(ctx, tc_promise_input(ctx, item), item->key);
    if (!*tail) return NULL;
    (*tail)->optional = item->optional;
    tail = &(*tail)->next;
  }
  toad_type_t *rest = toad_tuple_tail(type);
  if (rest) tuple->result = tc_array(ctx, tc_item(ctx, tc_promise_input(ctx, rest), NULL));
  return tuple;
}

static toad_type_t *tc_promise_static(tc_t *ctx, toad_node_t *node) {
  const char *name = node->data.member_call.method;
  size_t count = node->data.member_call.arg_count;
  toad_node_t **args = node->data.member_call.args;
  int spread = count == 1 && args[0]->type == TOAD_NODE_SPREAD;
  int resolve = !strcmp(name, "resolve"), reject = !strcmp(name, "reject");
  int all = !strcmp(name, "all"), settled = !strcmp(name, "allSettled");
  if (!resolve && !reject && !all && !settled && strcmp(name, "any") && strcmp(name, "race")) {
    tc_error(ctx, node, "Unknown Promise method '%s'", name);
    return NULL;
  }
  if (count > 1 || (!count && !resolve && !reject)) {
    tc_error(ctx, node, "Invalid argument count for Promise.%s", name);
    return NULL;
  }
  if (spread && !node->type_args) return tc_call(ctx, node, NULL, NULL, args, count);
  toad_type_t *input = count ? tc_walk(ctx, args[0]) : &tc_prim_null;
  if (node->type_args) {
    if (node->type_args->next) {
      tc_error(ctx, node, "Promise.%s accepts one type argument", name);
      return NULL;
    }
    toad_type_t *value = tc_resolve(ctx, node, node->type_args);
    if (ctx->failed || !value) return NULL;
    if (reject) return tc_promise(ctx, value);
    toad_type_t *domain = resolve ? tc_promise_input(ctx, value) : tc_promise_batch(ctx, value);
    if (!domain) return NULL;
    int batch = !resolve && (named(input, "set") || named(input, "typed_array") ||
                              named(input, "list") || named(input, "vector"));
    if (!resolve) domain->qualifiers |= (unsigned)TOAD_PROMISE_BATCH | TOAD_READONLY_ITEMS;
    if (!spread && !batch && (count || !named(value, "void")))
      tc_require(ctx, node, domain, input, "Promise input");
    toad_type_t signature = {.kind = TOAD_TYPE_CALLABLE, .name = "function",
                             .children = tc_item(ctx, domain, "Promise input")};
    node->annotation = tc_persist(ctx, node, &signature);
    if (!node->annotation) tc_error(ctx, node, "Cannot retain Promise input type");
    if (resolve) return tc_promise(ctx, tc_awaited(ctx, value));
    input = value->kind == TOAD_TYPE_TUPLE ? value : tc_array(ctx, value);
  }
  if (resolve) return tc_promise(ctx, tc_awaited(ctx, input));
  if (reject) return tc_promise(ctx, &tc_prim_never);
  if (!input || named(input, "any") || named(input, "list") || named(input, "set") ||
      named(input, "typed_array") || named(input, "vector"))
    return tc_promise(ctx, all || settled ? tc_array(ctx, &tc_prim_any) : &tc_prim_any);
  if (input->kind != TOAD_TYPE_TUPLE && input->kind != TOAD_TYPE_ARRAY) {
    tc_error(ctx, node, "Promise.%s expects an array or set", name);
    return NULL;
  }
  if (all || settled) {
    toad_type_t *out = tc_new(ctx, input->kind, input->name);
    if (!out) return NULL;
    toad_type_t **tail = &out->children;
    for (toad_type_t *p = input->children; p; p = p->next) {
      toad_type_t *item = tc_awaited(ctx, p);
      *tail = settled ? tc_settled(ctx, item) : tc_item(ctx, item, NULL);
      if (!*tail) return NULL;
      (*tail)->optional = p->optional;
      tail = &(*tail)->next;
    }
    if (toad_tuple_tail(input)) {
      toad_type_t *item = tc_awaited(ctx, toad_tuple_tail(input));
      out->result = tc_array(ctx, settled ? tc_settled(ctx, item) : item);
    }
    return tc_promise(ctx, out);
  }
  toad_type_t *result = toad_tuple_tail(input) ? tc_awaited(ctx, toad_tuple_tail(input)) : &tc_prim_never;
  for (toad_type_t *p = input->children; p; p = p->next)
    result = tc_union(ctx, result, tc_awaited(ctx, p));
  return tc_promise(ctx, result);
}

/* Each layer removes one array boundary. Static work is bounded by the
 * type tree even for a very large requested depth. */
static toad_type_t *tc_flat_item(tc_t *ctx, toad_type_t *type, uint64_t depth) {
  if (!type || !depth) return type;
  if (type->kind == TOAD_TYPE_UNION) {
    toad_type_t *result = NULL;
    for (toad_type_t *p = type->children; p; p = p->next) {
      toad_type_t *part = tc_flat_item(ctx, p, depth);
      if (!part) return NULL;
      result = result ? tc_union(ctx, result, part) : part;
    }
    return result;
  }
  if (type->kind == TOAD_TYPE_ARRAY || type->kind == TOAD_TYPE_TUPLE)
    return tc_flat_item(ctx, tc_sequence_element(ctx, type), depth - 1);
  return type;
}

static toad_type_t *tc_retained_signature(tc_t *ctx, toad_node_t *site, const char *name,
                                           toad_value_t value, const toad_type_t *declared);

static toad_type_t *tc_prior_sequence(tc_t *ctx, const toad_node_t *source) {
  if (!ctx->env || !source || source->type != TOAD_NODE_VARIABLE) return NULL;
  const char *name = source->data.variable.name;
  if (tc_find(ctx, name, 0)) return NULL;
  const toad_type_t *contract = toad_env_annotation(ctx->env, name);
  if (!contract || (contract->kind != TOAD_TYPE_ARRAY && contract->kind != TOAD_TYPE_TUPLE &&
                    !named(contract, "Generator"))) return NULL;
  return tc_item(ctx, contract, NULL);
}

static toad_type_t *tc_callback_signature(tc_t *ctx, toad_node_t *arg, toad_type_t **hints,
                                           size_t available) {
  toad_type_t *signature;
  if (arg->type == TOAD_NODE_FUNCTION_EXPRESSION) {
    tc_function(ctx, arg, 0);
    signature = tc_function_body(ctx, arg, 1, hints, available);
  } else signature = tc_walk(ctx, arg);
  if (!signature && ctx->env && arg->type == TOAD_NODE_VARIABLE) {
    const char *name = arg->data.variable.name;
    if (!tc_find(ctx, name, 0))
      signature = tc_retained_signature(ctx, arg, name, toad_env_get(ctx->env, name),
                                        toad_env_annotation(ctx->env, name));
  }
  return signature;
}

static toad_type_t *tc_callback_result(tc_t *ctx, toad_node_t *node, toad_type_t *signature,
                                       const char *method, toad_type_t **hints, size_t available) {
  toad_type_t *result = NULL;
  if (signature && !named(signature, "any")) {
    if (signature->kind != TOAD_TYPE_CALLABLE) {
      tc_error(ctx, node, "%s expects a callable argument", method);
      return NULL;
    }
    if (tc_signature_parameters(signature))
      return tc_check_call(ctx, node, signature, NULL, NULL, available, NULL, hints);
    size_t pos = 0;
    for (toad_type_t *p = signature->children; p; p = p->next, ++pos) {
      if (p->optional == 2) break;
      if (pos >= available) {
        if (!p->optional) tc_error(ctx, node, "Too many required callback parameters");
        break;
      }
      tc_require(ctx, node, p, hints[pos], "Callback parameter");
    }
    result = signature->result;
  }
  return result;
}

static toad_type_t *tc_callback(tc_t *ctx, toad_node_t *node, toad_node_t *arg,
                                const char *method, toad_type_t **hints, size_t available) {
  toad_type_t *signature = tc_callback_signature(ctx, arg, hints, available);
  return tc_callback_result(ctx, node, signature, method, hints, available);
}

/* The type arguments on then/catch describe the resolved values, not
 * the generic parameters of the callbacks. Infer each callable separately
 * and persist its bindings in the corresponding argument slot. */
static toad_type_t *tc_promise_chain(tc_t *ctx, toad_node_t *node, toad_type_t *value) {
  const char *name = node->data.member_call.method;
  size_t count = node->data.member_call.arg_count;
  toad_node_t **args = node->data.member_call.args;
  int then = !strcmp(name, "then"), cleanup = !strcmp(name, "finally");
  if ((!then && !cleanup && strcmp(name, "catch")) || count > (then ? 2u : 1u)) {
    tc_error(ctx, node, "Invalid Promise continuation '%s'", name);
    return NULL;
  }
  const toad_type_t *given = node->type_args;
  if (given && (cleanup || (given->next && (!then || given->next->next)))) {
    tc_error(ctx, node, "Invalid type argument count for Promise.%s", name);
    return NULL;
  }
  /* A spread may contribute zero, one or two callbacks. Only execution
   * knows which branch a subsequent positional argument will occupy. */
  for (size_t i = 0; i < count; ++i) {
    if (args[i]->type != TOAD_NODE_SPREAD) continue;
    if (given) {
      tc_error(ctx, node, "Typed continuations require individual callbacks");
      return NULL;
    }
    for (size_t j = 0; j < count && !ctx->failed; ++j) tc_walk(ctx, args[j]);
    return tc_promise(ctx, cleanup ? value : &tc_prim_any);
  }
  toad_type_t *out = value;
  toad_type_t *slots = NULL, **tail = &slots;
  int retain = 0;
  for (size_t i = 0; (i < count || given) && !ctx->failed; ++i) {
    int success = then && i == 0;
    toad_type_t *hint = success ? value : &tc_prim_any;
    toad_type_t *expected = given ? tc_resolve(ctx, node, given) : NULL;
    if (given) given = given->next;
    if (ctx->failed) return NULL;
    toad_type_t *signature = i < count ? tc_callback_signature(ctx, args[i], &hint, !cleanup)
                                         : &tc_prim_null;
    if (ctx->failed) return NULL;
    *tail = tc_new(ctx, TOAD_TYPE_CALLABLE, "function");
    if (!*tail) return NULL;
    toad_type_t *slot = *tail;
    tail = &slot->next;
    if (named(signature, "null")) {
      if (success && expected) {
        tc_require(ctx, node, expected, value, "Promise pass-through");
        slot->result = out = expected;
        retain = 1;
      }
      continue;
    }
    toad_node_t call = {.line = node->line, .column = node->column};
    toad_type_t *result = tc_callback_result(ctx, &call, signature, name, &hint, !cleanup);
    if (ctx->failed) return NULL;
    if (toad_is_predicate(result)) result = &tc_prim_boolean;
    result = result ? tc_awaited(ctx, result) : &tc_prim_any;
    if (expected) {
      tc_require(ctx, node, expected, result, "Promise callback result");
      result = expected;
      slot->result = expected;
    }
    slot->children = call.type_args;
    if (slot->children || slot->result) retain = 1;
    if (!cleanup) out = success ? result : tc_union(ctx, out, result);
  }
  if (ctx->failed) return NULL;
  node->type_args = retain ? tc_persist(ctx, node, slots) : NULL;
  if (retain && !node->type_args) tc_error(ctx, node, "Cannot retain Promise callback types");
  return tc_promise(ctx, out);
}

static toad_type_t *tc_promise_resolver(tc_t *ctx, toad_type_t *value, int optional) {
  toad_type_t *fn = tc_new(ctx, TOAD_TYPE_CALLABLE, "function");
  if (!fn) return NULL;
  fn->children = tc_item(ctx, value, "value");
  if (fn->children) fn->children->optional = optional;
  fn->result = &tc_prim_void;
  return fn;
}

static toad_type_t *tc_promise_constructor(tc_t *ctx, toad_node_t *node, toad_type_t *hint) {
  toad_type_t *value = &tc_prim_any;
  if (node->type_args || hint) {
    if (node->type_args && node->type_args->next) {
      tc_error(ctx, node, "Promise accepts one type argument");
      return NULL;
    }
    value = hint ? tc_item(ctx, hint, NULL) : tc_resolve(ctx, node, node->type_args);
    if (ctx->failed || !value) return NULL;
    node->type_args = tc_persist(ctx, node, value);
    if (!node->type_args) {
      tc_error(ctx, node, "Cannot retain Promise result type");
      return NULL;
    }
  }
  if (node->data.new_expr.arg_count != 1) {
    tc_error(ctx, node, "Promise expects one executor");
    return NULL;
  }
  toad_node_t *executor = node->data.new_expr.args[0];
  if (executor->type == TOAD_NODE_SPREAD) tc_walk(ctx, executor->data.spread.child);
  else {
    toad_type_t *result = tc_promise_input(ctx, value);
    toad_type_t *hints[] = {
        tc_promise_resolver(ctx, result, named(value, "void") || named(value, "any")),
        tc_promise_resolver(ctx, &tc_prim_any, 1)};
    /* The type argument belongs to the constructed Promise. */
    toad_node_t call = *node;
    call.type_args = NULL;
    call.annotation = NULL;
    if (executor->type == TOAD_NODE_FUNCTION_EXPRESSION && executor->data.func_def.body &&
        executor->data.func_def.body->type == TOAD_NODE_BLOCK &&
        executor->data.func_def.body->data.block.is_generator)
      tc_error(ctx, executor, "Promise executor cannot be a generator");
    else tc_callback(ctx, &call, executor, "Promise executor", hints, 2);
  }
  return tc_promise(ctx, value);
}

toad_type_t *tc_contextual(tc_t *ctx, toad_node_t *expr, toad_type_t *expected) {
  if (named(expected, "Promise") && expr && expr->type == TOAD_NODE_NEW && !expr->type_args &&
      tc_builtin_promise(ctx, expr->data.new_expr.class_name))
    return tc_promise_constructor(ctx, expr, expected->children);
  return tc_walk(ctx, expr);
}

static toad_type_t *tc_enumeration(tc_t *ctx, toad_type_t *source, toad_sequence_op_t op,
                                    int numeric_keys) {
  toad_type_t *key = numeric_keys ? &tc_prim_integer : &tc_prim_string;
  if (op == TOAD_SEQ_KEYS) return tc_array(ctx, numeric_keys ? &tc_prim_number : key);
  toad_type_t *value = &tc_prim_any;
  if (source && (source->kind == TOAD_TYPE_ARRAY || source->kind == TOAD_TYPE_TUPLE ||
                 source->kind == TOAD_TYPE_RECORD))
    value = tc_sequence_element(ctx, source);
  if (op == TOAD_SEQ_ENTRIES) {
    toad_type_t *pair = tc_new(ctx, TOAD_TYPE_TUPLE, "tuple");
    if (!pair) return NULL;
    pair->children = tc_item(ctx, key, NULL);
    if (pair->children) pair->children->next = tc_item(ctx, value, NULL);
    return tc_array(ctx, pair);
  }
  return tc_array(ctx, value);
}

static toad_type_t *tc_from_entries(tc_t *ctx, toad_node_t *node, toad_type_t *source) {
  if (!source) return NULL;
  if (source->kind != TOAD_TYPE_TUPLE) {
    toad_type_t *item = tc_spread_element(ctx, node, source);
    if (item && (numeric(item) || named(item, "string") || named(item, "boolean") ||
                 named(item, "null")))
      tc_error(ctx, node, "Object.fromEntries expects [key, value] pairs");
    return &tc_prim_any;
  }
  toad_type_t *out = tc_new(ctx, TOAD_TYPE_RECORD, "object");
  if (!out) return NULL;
  toad_type_t **tail = &out->children;
  int dynamic = 0;
  for (toad_type_t *p = source->children; p; p = p->next) {
    if (p->kind != TOAD_TYPE_TUPLE) {
      if (numeric(p) || named(p, "string") || named(p, "boolean") || named(p, "null"))
        tc_error(ctx, node, "Object.fromEntries expects [key, value] pairs");
      dynamic = 1;
      continue;
    }
    toad_type_t *key = p->children;
    if (!key || !key->next || key->next->next) {
      tc_error(ctx, node, "Object.fromEntries expects [key, value] pairs");
      return NULL;
    }
    if (key->kind != TOAD_TYPE_LITERAL || !named(key, "string")) {
      dynamic = 1;
      continue;
    }
    *tail = tc_item(ctx, key->next, key->literal.text.data);
    if (!*tail) return NULL;
    tail = &(*tail)->next;
  }
  return dynamic ? &tc_prim_any : out;
}

/* An explicit element type can be a literal or an exact integer. Validate
 * tuple positions before the default widening used for callback inference. */
static void tc_require_elements(tc_t *ctx, toad_node_t *node, toad_type_t *expected,
                                toad_type_t *source, toad_type_t *item, const char *where) {
  if (!source || source->kind != TOAD_TYPE_TUPLE) {
    tc_require(ctx, node, expected, item, where);
    return;
  }
  for (toad_type_t *p = source->children; p && !ctx->failed; p = p->next)
    tc_require(ctx, node, expected, p, where);
  if (toad_tuple_tail(source)) tc_require(ctx, node, expected, toad_tuple_tail(source), where);
}

static void tc_sequence_contract(tc_t *ctx, toad_node_t *node, toad_type_t *input,
                                 toad_type_t *result) {
  if (ctx->failed) return;
  toad_type_t contract = {.kind = TOAD_TYPE_CALLABLE, .name = "function",
                          .qualifiers = TOAD_SEQUENCE_CONTRACT, .children = input, .result = result};
  node->annotation = tc_persist(ctx, node, &contract);
  if (!node->annotation) tc_error(ctx, node, "Cannot retain array element types");
}

static toad_type_t *tc_collection_static(tc_t *ctx, toad_node_t *node, int array) {
  const char *method = node->data.member_call.method;
  size_t count = node->data.member_call.arg_count;
  toad_node_t **args = node->data.member_call.args;
  toad_sequence_op_t op = toad_sequence_op(method);
  int from = array && !strcmp(method, "from");
  int of = array && !strcmp(method, "of");
  int predicate = !strcmp(method, array ? "isArray" : "hasOwn");
  int entries = !array && !strcmp(method, "fromEntries");
  int enumerate = !array && (op == TOAD_SEQ_KEYS || op == TOAD_SEQ_VALUES || op == TOAD_SEQ_ENTRIES);
  toad_type_t *input = NULL, *output = NULL;
  if (node->type_args) {
    const toad_type_t *given = node->type_args;
    int mapper = from && count == 2;
    if ((!of && !from) || (mapper ? !given->next || given->next->next : given->next != NULL)) {
      tc_error(ctx, node, "Invalid type argument count for %s.%s", array ? "Array" : "Object", method);
      return NULL;
    }
    input = tc_resolve(ctx, node, given);
    output = mapper ? tc_resolve(ctx, node, given->next) : input;
    if (ctx->failed || !input || !output) return NULL;
    node->type_args = NULL;
  }
  if (!(of || from || predicate || entries || enumerate))
    return tc_call(ctx, node, NULL, NULL, args, count);
  if (of) {
    toad_type_t *item = NULL;
    for (size_t i = 0; i < count; ++i) {
      toad_type_t *value = tc_walk(ctx, args[i]);
      toad_type_t *spread = args[i]->type == TOAD_NODE_SPREAD ? value : NULL;
      if (spread) value = tc_spread_element(ctx, args[i], value);
      if (input) tc_require_elements(ctx, node, input, spread, value, "Array.of item");
      else {
        value = value ? tc_widen_scalar(value) : &tc_prim_any;
        item = item ? tc_union(ctx, item, value) : value;
      }
    }
    if (input) {
      toad_type_t *rest = tc_array(ctx, input);
      if (!rest) return NULL;
      rest->optional = 2;
      rest->key = "Array.of item";
      toad_type_t signature = {.kind = TOAD_TYPE_CALLABLE, .name = "function", .children = rest};
      node->annotation = tc_persist(ctx, node, &signature);
      if (!node->annotation) {
        tc_error(ctx, node, "Cannot retain Array.of input type");
        return NULL;
      }
      for (size_t i = 0; i < count; ++i)
        if (args[i]->type == TOAD_NODE_SPREAD) args[i]->annotation = node->annotation->children->children;
      return tc_array(ctx, input);
    }
    return tc_array(ctx, item);
  }
  for (size_t i = 0; i < count; ++i) {
    if (args[i]->type != TOAD_NODE_SPREAD) continue;
    if (input) {
      tc_error(ctx, node, "Typed Array.from requires an individual iterable");
      return NULL;
    }
    return tc_call(ctx, node, NULL, NULL, args, count);
  }
  size_t required = !array && predicate ? 2 : 1;
  if (count != required && !(from && count == 2)) {
    tc_error(ctx, node, "Invalid argument count for %s.%s", array ? "Array" : "Object", method);
    return NULL;
  }
  toad_type_t *source = tc_walk(ctx, args[0]);
  if (from) {
    if (!source && count == 2) source = tc_prior_sequence(ctx, args[0]);
    toad_type_t *value = source && source->kind == TOAD_TYPE_RECORD
                             ? tc_sequence_element(ctx, source) : tc_spread_element(ctx, node, source);
    if (input) tc_require_elements(ctx, node, input, source, value, "Array.from input");
    if (count == 2) {
      toad_type_t *hints[] = {input ? input : value, &tc_prim_integer};
      value = tc_callback(ctx, node, args[1], "Array.from", hints, 2);
      if (toad_is_predicate(value)) value = &tc_prim_boolean;
      if (output) tc_require(ctx, node, output, value, "Array.from result");
    }
    if (input) tc_sequence_contract(ctx, node, input, count == 2 ? output : NULL);
    return tc_array(ctx, output ? output : value);
  }
  if (entries) return tc_from_entries(ctx, node, source);
  if (!array && (numeric(source) || named(source, "string") || named(source, "boolean") ||
                 named(source, "null")))
    tc_error(ctx, node, "Object.%s expects an object or array", method);
  if (predicate) {
    if (!array) {
      toad_type_t *key = tc_walk(ctx, args[1]);
      if (!tc_assignable(&tc_prim_string, key) && !tc_assignable(&tc_prim_number, key))
        tc_error(ctx, node, "Object.hasOwn expects a string or numeric key");
    }
    return &tc_prim_boolean;
  }
  return tc_enumeration(ctx, source, op, 0);
}

static toad_type_t *tc_sorted(tc_t *ctx, toad_node_t *node, toad_type_t *element,
                               size_t count, toad_node_t **args) {
  if (count > 1) {
    tc_error(ctx, node, "Expected at most one comparator");
    return NULL;
  }
  if (count) {
    toad_type_t *hints[] = {element, element};
    toad_type_t *result = tc_callback(ctx, node, args[0], "sort", hints, 2);
    tc_require(ctx, node, &tc_prim_number, result, "Comparator result");
  }
  return tc_array(ctx, element);
}

static toad_type_t *tc_sequence(tc_t *ctx, toad_node_t *node, toad_type_t *object,
                                toad_sequence_op_t op) {
  const char *method = node->data.member_call.method;
  size_t count = node->data.member_call.arg_count;
  toad_node_t **args = node->data.member_call.args;
  toad_type_t *element = tc_sequence_element(ctx, object);
  int reduce = op == TOAD_SEQ_REDUCE || op == TOAD_SEQ_REDUCE_RIGHT;
  toad_type_t *output = NULL;
  if (node->type_args) {
    if (node->type_args->next || (!reduce && op != TOAD_SEQ_MAP && op != TOAD_SEQ_FLAT_MAP)) {
      tc_error(ctx, node, "Invalid type arguments for %s", method);
      return NULL;
    }
    if (reduce && count != 2) {
      tc_error(ctx, node, "Typed %s requires an initial value", method);
      return NULL;
    }
    output = tc_resolve(ctx, node, node->type_args);
    if (!output || ctx->failed) return NULL;
    node->type_args = NULL;
  }
  for (size_t i = 0; i < count; ++i) {
    if (args[i]->type != TOAD_NODE_SPREAD) continue;
    if (output) {
      tc_error(ctx, node, "Typed %s requires individual arguments", method);
      return NULL;
    }
    return tc_call(ctx, node, NULL, NULL, args, count);
  }
  if (op == TOAD_SEQ_ENTRIES || op == TOAD_SEQ_KEYS || op == TOAD_SEQ_VALUES ||
      op == TOAD_SEQ_TO_REVERSED) {
    if (count) tc_error(ctx, node, "%s expects no arguments", method);
    if (op != TOAD_SEQ_TO_REVERSED) return tc_enumeration(ctx, object, op, 1);
    return tc_array(ctx, element);
  }
  if (op == TOAD_SEQ_CONCAT) {
    int dynamic = !element && object->kind != TOAD_TYPE_TUPLE;
    for (size_t i = 0; i < count; ++i) {
      toad_type_t *item = tc_walk(ctx, args[i]);
      if (item && item->kind == TOAD_TYPE_TUPLE && !item->children) continue;
      item = tc_flat_item(ctx, item, 1);
      if (!item) dynamic = 1;
      else element = element ? tc_union(ctx, element, item) : item;
    }
    return tc_array(ctx, dynamic ? NULL : element);
  }
  if (op == TOAD_SEQ_FLAT) {
    if (count > 1) tc_error(ctx, node, "flat expects at most one depth");
    if (!count) return tc_array(ctx, tc_flat_item(ctx, element, 1));
    toad_type_t *depth = tc_walk(ctx, args[0]);
    tc_require(ctx, node, &tc_prim_number, depth, "flat depth");
    if (depth && depth->kind == TOAD_TYPE_LITERAL && named(depth, "int64") &&
        depth->literal.integer >= 0)
      return tc_array(ctx, tc_flat_item(ctx, element, (uint64_t)depth->literal.integer));
    return tc_array(ctx, NULL);
  }
  if (op == TOAD_SEQ_SORT) return tc_sorted(ctx, node, element, count, args);
  int search = op == TOAD_SEQ_INCLUDES || op == TOAD_SEQ_LAST_INDEX_OF || op == TOAD_SEQ_INDEX_OF;
  if (op == TOAD_SEQ_AT || op == TOAD_SEQ_SLICE || op == TOAD_SEQ_JOIN || search) {
    if ((op == TOAD_SEQ_AT && count != 1) || (search && !count) ||
        (op == TOAD_SEQ_JOIN && count > 1) || count > 2)
      tc_error(ctx, node, "Invalid argument count for %s", method);
    for (size_t i = 0; i < count; ++i) {
      toad_type_t *want = op == TOAD_SEQ_JOIN ? &tc_prim_string : search && !i ? element : &tc_prim_number;
      tc_require(ctx, args[i], want, tc_walk(ctx, args[i]), method);
    }
    if (op == TOAD_SEQ_AT) return tc_union(ctx, element, &tc_prim_null);
    if (op == TOAD_SEQ_SLICE) return tc_array(ctx, element);
    if (op == TOAD_SEQ_LAST_INDEX_OF) return &tc_prim_integer;
    if (op == TOAD_SEQ_INDEX_OF) return &tc_prim_number;
    return op == TOAD_SEQ_JOIN ? &tc_prim_string : &tc_prim_boolean;
  }
  if (!count || count > (reduce ? 2u : 1u)) {
    tc_error(ctx, node, "Invalid argument count for %s", method);
    return NULL;
  }
  toad_type_t *acc = count == 2 ? tc_walk(ctx, args[1]) : element;
  if (output && reduce) tc_require(ctx, node, output, acc, "Initial value");
  acc = output && reduce ? output : tc_widen_scalar(acc);
  toad_type_t *types[] = {acc, element, &tc_prim_number, object};
  toad_type_t **hints = types + !reduce;
  size_t available = reduce ? 4 : 3;
  toad_type_t *result = tc_callback(ctx, node, args[0], method, hints, available);
  if (toad_is_predicate(result)) {
    if ((op == TOAD_SEQ_FILTER || op == TOAD_SEQ_FIND || op == TOAD_SEQ_FIND_LAST) &&
        result->result->literal.integer == 0 && element) {
      tc_variants_t matches = {0};
      tc_predicate_parts(ctx, node, &matches, element, result->children, 1);
      element = tc_variants(ctx, &matches);
    }
    result = &tc_prim_boolean;
  }
  if (op == TOAD_SEQ_FLAT_MAP) result = tc_flat_item(ctx, result, 1);
  if (output) {
    tc_require(ctx, node, output, result, reduce ? "Accumulator" : "Array callback result");
    tc_sequence_contract(ctx, node, reduce ? output : NULL, output);
    return reduce ? output : tc_array(ctx, output);
  }
  if (reduce) {
    tc_require(ctx, node, acc, result, "Accumulator");
    return acc;
  }
  if (op == TOAD_SEQ_MAP || op == TOAD_SEQ_FLAT_MAP) return tc_array(ctx, result);
  if (op == TOAD_SEQ_FILTER) return tc_array(ctx, element);
  if (op == TOAD_SEQ_FIND || op == TOAD_SEQ_FIND_LAST) return tc_union(ctx, element, &tc_prim_null);
  if (op == TOAD_SEQ_FIND_INDEX || op == TOAD_SEQ_FIND_LAST_INDEX) return &tc_prim_integer;
  if (op == TOAD_SEQ_FOREACH) return &tc_prim_void;
  return &tc_prim_boolean;
}

static toad_type_t *tc_coalesce(tc_t *ctx, toad_type_t *a, toad_type_t *b) {
  if (named(a, "null")) return b;
  if (!a || a->kind != TOAD_TYPE_UNION || !tc_assignable(a, &tc_prim_null)) return a;
  toad_type_t *nonnull = tc_filter(ctx, a, NULL, &tc_prim_null, NULL, 0);
  return nonnull ? tc_union(ctx, nonnull, b) : b;
}

static toad_type_t *tc_assignment_result(tc_t *ctx, toad_update_t update, toad_type_t *old,
                                         toad_type_t *value) {
  if (!toad_conditional_update(update)) return value;
  if (old && old->optional) old = tc_union(ctx, old, &tc_prim_null);
  if (update == TOAD_UPDATE_NULLISH) return tc_coalesce(ctx, old, value);
  if (update == TOAD_UPDATE_OR) {
    if (old && old->kind == TOAD_TYPE_UNION)
      old = tc_filter(ctx, old, NULL, &tc_prim_null, NULL, 0);
    return named(old, "null") ? value : tc_union(ctx, old, value);
  }
  return named(old, "null") ? old : tc_union(ctx, old, value);
}

static toad_type_t *tc_rhs(tc_t *ctx, const toad_node_t *node, toad_node_t *rhs,
                            toad_type_t *expected) {
  tc_symbol_t *before = ctx->symbols;
  toad_type_t *type = tc_contextual(ctx, rhs, expected);
  if (toad_conditional_update(node->update)) tc_merge_flow(ctx, before, before, ctx->symbols);
  return type;
}

static int types_overlap(const toad_type_t *left, const toad_type_t *right) {
  if (tc_assignable(left, right) || tc_assignable(right, left)) return 1;
  if (left->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = left->children; p; p = p->next)
      if (types_overlap(p, right)) return 1;
  } else if (right->kind == TOAD_TYPE_UNION) return types_overlap(right, left);
  return 0;
}

static void tc_freeze_literal(toad_type_t *type) {
  if (type->kind == TOAD_TYPE_RECORD || type->kind == TOAD_TYPE_ARRAY ||
      type->kind == TOAD_TYPE_TUPLE || type->kind == TOAD_TYPE_UNION) {
    type->qualifiers |= TOAD_READONLY_ITEMS;
    for (toad_type_t *p = type->children; p; p = p->next) tc_freeze_literal(p);
  }
}

static toad_type_t *tc_assertion(tc_t *ctx, toad_node_t *node) {
  toad_node_t *expr = node->data.type_assertion.expression;
  toad_type_t *value = tc_walk(ctx, expr);
  if (node->data.type_assertion.kind == TOAD_ASSERT_CONST) {
    if (!expr || !value || (expr->type != TOAD_NODE_MAP_LITERAL &&
        expr->type != TOAD_NODE_VECTOR && !tc_literal(ctx, expr))) {
      tc_error(ctx, node, "as const requires a literal");
      return NULL;
    }
    toad_type_t single = *value;
    single.next = NULL;
    node->annotation = tc_persist(ctx, node, &single);
    if (!node->annotation) tc_error(ctx, node, "Out of memory storing literal type");
    else tc_freeze_literal(node->annotation);
    return node->annotation;
  }
  if (node->data.type_assertion.kind == TOAD_ASSERT_NON_NULL) {
    if (!value) return NULL;
    toad_type_t *present = tc_filter(ctx, value, NULL, &tc_prim_null, NULL, 0);
    if (!present) tc_error(ctx, node, "Non-null assertion on null");
    return present;
  }
  toad_type_t *expected = tc_annotation(ctx, node);
  if (node->data.type_assertion.kind == TOAD_ASSERT_SATISFIES) {
    tc_require(ctx, node, expected, value, "satisfies");
    return value;
  }
  if (!types_overlap(expected, value)) {
    type_preview_t from = {0}, to = {0};
    tc_preview_type(&from, value, 0);
    tc_preview_type(&to, expected, 0);
    tc_error(ctx, node, "Cannot assert '%s' as '%s'", from.text, to.text);
  }
  return expected;
}

/* Later programs may contain only calls, without any type syntax. Look
 * up script metadata without evaluating an expression or invoking a getter.
 * The borrowed references are valid for this validation pass only. */
typedef struct {
  toad_node_t *body;
  toad_node_t **args;
  size_t count;
  const toad_instance_t *instance;
  const toad_class_t *owner;
} tc_retained_t;

static int tc_retained_function(toad_env_t *env, const char *name, toad_value_t value,
                                tc_retained_t *out) {
  if (value.type == TOAD_VAL_FUNCTION) {
    out->body = value.data.function.body;
    out->args = value.data.function.arg_params;
    out->count = toad_func_arg_count(value);
  } else {
    int bound = value.type == TOAD_VAL_BOUND_METHOD;
    toad_func_t *f = bound ? value.data.bound_method_val.method
                           : toad_registered_function(env, name, 0);
    if (!f || !f->is_script) return 0;
    out->body = f->data.script.body;
    out->args = f->data.script.arg_params;
    out->count = f->data.script.arg_count;
    if (bound) {
      out->instance = value.data.bound_method_val.instance;
      out->owner = f->owner_class;
    }
  }
  return out->body && (out->body->type_args || toad_is_guard(out->body->annotation));
}

static int tc_retained_method(toad_value_t value, const char *name) {
  if (toad_value_is_object_like(&value)) {
    const toad_value_t *slot = toad_map_get_ptr(&value, name);
    if (!slot) return 0;
    if (slot->type == TOAD_VAL_FUNCTION)
      return slot->data.function.body && (slot->data.function.body->type_args ||
                                          toad_is_guard(slot->data.function.body->annotation));
    if (slot->type == TOAD_VAL_BOUND_METHOD) {
      const toad_func_t *method = slot->data.bound_method_val.method;
      return method && method->is_script && method->data.script.body && method->data.script.body->type_args;
    }
    return 0;
  }
  int is_static = value.type == TOAD_VAL_CLASS;
  toad_class_t *klass = is_static ? value.data.class_val.klass :
      value.type == TOAD_VAL_INSTANCE ? value.data.instance_val.instance->klass : NULL;
  if (!klass) return 0;
  const toad_func_t *method = toad_class_lookup_method(klass, name, is_static);
  return method && method->is_script && tc_method_contract(method->data.script.body);
}

static int tc_retained_callback(toad_env_t *env, const toad_node_t *arg) {
  if (!arg || arg->type != TOAD_NODE_VARIABLE) return 0;
  const char *name = arg->data.variable.name;
  tc_retained_t target = {0};
  return tc_retained_function(env, name, toad_env_get(env, name), &target);
}

int toad_calls_retained_generic(toad_env_t *env, const toad_node_t *site) {
  const char *name = NULL;
  switch (site->type) {
  case TOAD_NODE_MEMBER_CALL: {
    const toad_node_t *receiver = site->data.member_call.object;
    const char *method = site->data.member_call.method;
    if (receiver && receiver->type == TOAD_NODE_VARIABLE &&
        tc_retained_method(toad_env_get(env, receiver->data.variable.name), method)) return 1;
    size_t count = site->data.member_call.arg_count;
    if (!count) return 0;
    if (count == 2 && !strcmp(method, "from"))
      return tc_retained_callback(env, site->data.member_call.args[1]);
    return site->data.member_call.args[0]->type == TOAD_NODE_VARIABLE &&
           toad_sequence_op(method) != TOAD_SEQ_NONE &&
           tc_retained_callback(env, site->data.member_call.args[0]);
  }
  case TOAD_NODE_NEW: name = site->data.new_expr.class_name; break;
  case TOAD_NODE_CLASS_DEF: name = site->data.class_def.parent_name; break;
  case TOAD_NODE_FUNCTION_CALL:
    name = site->data.function.name;
    if (name && site->data.function.arg_count == 2 && !strcmp(name, "sort") &&
        tc_retained_callback(env, site->data.function.args[1])) return 1;
    break;
  default: return 0;
  }
  if (!name) return 0;
  toad_value_t value = toad_env_get(env, name);
  if (value.type == TOAD_VAL_CLASS) {
    toad_node_t *def = toad_class_type_definition(value.data.class_val.klass);
    return def && tc_has_class_signatures(def);
  }
  tc_retained_t target = {0};
  return site->type == TOAD_NODE_FUNCTION_CALL && tc_retained_function(env, name, value, &target);
}

static toad_type_t *tc_retained_signature(tc_t *ctx, toad_node_t *site, const char *name,
                                           toad_value_t value, const toad_type_t *declared) {
  if (tc_signature_parameters(declared)) return tc_item(ctx, declared, NULL);
  tc_retained_t target = {0};
  if (!tc_retained_function(ctx->env, name, value, &target)) return NULL;
  tc_generic_t *bindings = NULL;
  if (target.instance) {
    const toad_type_t *actuals = toad_instance_arguments_for(target.instance, target.owner);
    if (actuals)
      bindings = tc_bind_class_args(ctx, toad_class_type_definition(target.owner), actuals);
  }
  toad_type_t *signature = tc_signature(ctx, target.args, target.count, target.body->annotation);
  signature = tc_generic_signature(ctx, signature, target.body->type_args);
  return tc_specialize(ctx, site, bindings, signature);
}

static int tc_retained_call(tc_t *ctx, toad_node_t *site, toad_type_t **result) {
  int member = site->type == TOAD_NODE_MEMBER_CALL;
  const char *name = member ? site->data.member_call.object->data.variable.name : site->data.function.name;
  if (!ctx->env || !name) return 0;
  toad_value_t value = toad_env_get(ctx->env, name);
  const toad_type_t *declared = toad_env_annotation(ctx->env, name);
  toad_node_t **args = member ? site->data.member_call.args : site->data.function.args;
  size_t count = member ? site->data.member_call.arg_count : site->data.function.arg_count;
  if (member) {
    const char *key = site->data.member_call.method;
    declared = declared && declared->kind == TOAD_TYPE_RECORD ? tc_field(declared, key) : NULL;
    const toad_value_t *slot = toad_value_is_object_like(&value) ? toad_map_get_ptr(&value, key) : NULL;
    if (!slot || (slot->type != TOAD_VAL_FUNCTION && slot->type != TOAD_VAL_BOUND_METHOD)) return 0;
    value = *slot;
  }
  toad_type_t *signature = tc_retained_signature(ctx, site, name, value, declared);
  if (!signature) return 0;
  *result = tc_call(ctx, site, signature, NULL, args, count);
  return 1;
}

/* The expression parser stores the raw spans and interpolation blocks.
 * Reconstruct missing empty spans without evaluating any expression twice.
 * Non-scalar values use the evaluator's dynamic string conversion. */
static toad_type_t *tc_template_expression(tc_t *ctx, toad_node_t *node) {
  if (!node->data.template_string.part_count) return &tc_prim_string;
  toad_type_t *head = tc_new(ctx, TOAD_TYPE_LITERAL, "string");
  if (!head) return NULL;
  head->literal.text = vstr_from_cstr("");
  toad_type_t *last = head;
  for (size_t i = 0; i < node->data.template_string.part_count && !ctx->failed; ++i) {
    toad_node_t *part = node->data.template_string.parts[i];
    if (part->type == TOAD_NODE_STRING) {
      if (last->literal.text.len) {
        toad_type_t *joined = tc_text(ctx, node, last->literal.text, part->data.string.value, (vstr){0});
        if (!joined) return NULL;
        last->literal.text = joined->literal.text;
      } else last->literal.text = part->data.string.value;
      continue;
    }
    toad_type_t *value = tc_walk(ctx, part);
    if (ctx->failed) return NULL;
    if (!value || !(value->kind == TOAD_TYPE_LITERAL || value->kind == TOAD_TYPE_PARAMETER ||
        named(value, "string") ||
        named(value, "null") || named(value, "@template") || tc_case_kind(value) ||
        (value->kind == TOAD_TYPE_NAME && numeric(value)))) value = &tc_prim_string;
    last->next = tc_item(ctx, value, NULL);
    if (!last->next) return NULL;
    last = last->next->next = tc_new(ctx, TOAD_TYPE_LITERAL, "string");
    if (!last) return NULL;
    last->literal.text = vstr_from_cstr("");
  }
  return tc_template(ctx, node, head);
}

/* Resolve before class member inference or ordinary index checking.
 * Text points into the same syntax arena as the original declaration.
 * The literal copier takes ownership when a closure outlives that arena. */
static void tc_inline_enum(tc_t *ctx, toad_node_t *site) {
  int dot = site->type == TOAD_NODE_MEMBER_ACCESS;
  toad_node_t *receiver = dot ? site->data.member_access.object : site->data.index_access.array;
  if (!receiver || receiver->type != TOAD_NODE_VARIABLE) return;
  tc_symbol_t *symbol = tc_find(ctx, receiver->data.variable.name, 0);
  if (!symbol || !toad_is_const_enum(symbol->definition)) return;
  toad_node_t *index = dot ? NULL : site->data.index_access.index;
  if (!dot && (!index || index->type != TOAD_NODE_STRING)) {
    tc_error(ctx, site, "Const enum '%s' requires a string literal index", symbol->name);
    return;
  }
  vstr key = dot ? vstr_from_cstr(site->data.member_access.member) : index->data.string.value;
  const toad_type_t *field = symbol->type->children;
  while (field && !vstr_eq(vstr_from_cstr(field->key), key)) field = field->next;
  if (!field) {
    tc_error(ctx, site, "Unknown member of const enum '%s'", symbol->name);
    return;
  }
  memset(&site->data, 0, sizeof(site->data));
  site->optional_chain = 0;
  if (named(field, "string")) {
    site->type = TOAD_NODE_STRING;
    site->data.string.value = field->literal.text;
  } else {
    site->type = TOAD_NODE_INTEGER;
    site->data.integer = field->literal.integer;
  }
}

static toad_type_t *tc_walk_node(tc_t *ctx, toad_node_t *node);

toad_type_t *tc_walk(tc_t *ctx, toad_node_t *node) {
  return tc_shape(ctx, tc_walk_node(ctx, node));
}

static toad_type_t *tc_walk_node(tc_t *ctx, toad_node_t *node) {
  if (!node || ctx->failed) return NULL;
  if (ctx->has_erased_bindings && (node->type == TOAD_NODE_MEMBER_ACCESS || node->type == TOAD_NODE_INDEX)) {
    tc_inline_enum(ctx, node);
    if (ctx->failed) return NULL;
  }
  switch (node->type) {
  case TOAD_NODE_BLOCK:
    return tc_block(ctx, node);
  case TOAD_NODE_NUMBER:
    if (node->inferred_type != TOAD_VAL_BOOL) node->inferred_type = TOAD_VAL_NUMBER;
    return tc_literal(ctx, node);
  case TOAD_NODE_INTEGER:
    node->inferred_type = TOAD_VAL_INTEGER;
    return tc_literal(ctx, node);
  case TOAD_NODE_STRING:
    node->inferred_type = TOAD_VAL_STRING;
    return tc_literal(ctx, node);
  case TOAD_NODE_NULL:
    node->inferred_type = TOAD_VAL_NULL;
    return &tc_prim_null;
  case TOAD_NODE_THIS: {
    if (!ctx->owner || !tc_has_class_signatures(ctx->owner)) return NULL;
    toad_type_t *self = tc_new(ctx, TOAD_TYPE_NAME, ctx->owner->data.class_def.name);
    if (self) self->children = ctx->owner->type_args;
    return self;
  }
  case TOAD_NODE_VARIABLE: {
    const char *name = node->data.variable.name;
    if (name && (!strcmp(name, "true") || !strcmp(name, "false"))) return tc_literal(ctx, node);
    tc_symbol_t *sym = tc_prepare_named(ctx, tc_find(ctx, name, 0));
    if (sym && toad_ambient_constant(sym->definition)) {
      if (!sym->type || ctx->failed) {
        if (!ctx->failed) tc_error(ctx, node, "Unresolved declared constant '%s'", name);
        return NULL;
      }
      /* Flow facts may narrow the visible type. Validate the host value
       * against the declaration, which is stable across all branches. */
      node->annotation = tc_persist(ctx, node, sym->definition->annotation);
      if (!node->annotation) tc_error(ctx, node, "Cannot retain declared constant '%s'", name);
    } else if (tc_erased_binding(ctx, node, sym)) return NULL;
    return sym ? sym->type : NULL;
  }
  case TOAD_NODE_TYPE_ALIAS: {
    int ambient = toad_ambient_declaration(node);
    tc_symbol_t *symbol = tc_prepare_named(ctx, tc_find(ctx, node->data.variable.name, !ambient));
    if (ambient || toad_is_const_enum(node)) {
      if (!symbol || symbol->definition != node)
        tc_error(ctx, node, "%s requires a block declaration", ambient ? "Ambient declaration" : "Const enum");
      return NULL;
    }
    tc_symbol_t *saved = ctx->symbols;
    if (node->type_args) ++ctx->checking_alias;
    tc_open_parameters(ctx, node);
    tc_resolve(ctx, node, node->annotation);
    if (node->type_args) --ctx->checking_alias;
    ctx->symbols = saved;
    return NULL;
  }
  case TOAD_NODE_CONSTANT_DECL:
  case TOAD_NODE_ASSIGNMENT: {
    const char *name = node->data.assignment.name;
    int decl = node->data.assignment.declaration;
    toad_node_t *source = node->data.assignment.value;
    toad_node_t *definition = NULL;
    tc_generic_t *bindings = NULL;
    if (ctx->has_erased_bindings && decl && source && source->type == TOAD_NODE_MEMBER_ACCESS) {
      tc_inline_enum(ctx, source);
      if (ctx->failed) return NULL;
    }
    toad_type_t *type = NULL;
    toad_type_t *hint = NULL;
    if (source && source->type == TOAD_NODE_NEW && !source->type_args &&
        tc_builtin_promise(ctx, source->data.new_expr.class_name)) {
      if (decl) hint = type = tc_annotation(ctx, node);
      else {
        tc_symbol_t *target = tc_find(ctx, name, 0);
        if (target) hint = tc_write_type(target);
      }
    }
    toad_type_t *value = decl && source && source->type == TOAD_NODE_MEMBER_ACCESS
                             ? tc_read_member(ctx, source, &definition, &bindings)
                             : tc_rhs(ctx, node, source, hint);
    if (toad_type_reference(value)) value = tc_shape(ctx, value);
    if (decl && source && source->type == TOAD_NODE_VARIABLE) {
      tc_symbol_t *original = tc_find(ctx, source->data.variable.name, 0);
      if (original && value && value->kind == TOAD_TYPE_CALLABLE &&
          !toad_ambient_constant(original->definition)) {
        definition = original->definition;
        bindings = original->receiver;
      }
    }
    /* A module or function may return classes through an untyped record.
     * The capture pass binds their actual identity when the method is made. */
    if (source && name && !tc_find(ctx, name, 1) &&
        ((source->type == TOAD_NODE_MEMBER_ACCESS && (!value || named(value, "any"))) ||
         (source->type == TOAD_NODE_VARIABLE && tc_find(ctx, source->data.variable.name, 1))))
      tc_bind(ctx, name, NULL, source, 1);
    if (!type) type = tc_annotation(ctx, node);
    if (decl) {
      toad_node_t *init = node->data.assignment.value;
      if (!type && init && init->type == TOAD_NODE_TYPE_ASSERTION &&
          init->data.type_assertion.kind == TOAD_ASSERT_CONST)
        type = node->annotation = init->annotation;
      if (!node->optional_parameter) tc_require(ctx, node, type, value, name);
      if (!type && decl == toad_TOKEN_CONST && value)
        type = value->kind == TOAD_TYPE_LITERAL ? value : tc_mutable(ctx, value);
      if (!type && decl == toad_TOKEN_LET && value && !named(value, "null"))
        type = tc_mutable(ctx, value);
      if (node->data.assignment.value &&
          node->data.assignment.value->type == TOAD_NODE_FUNCTION_EXPRESSION && !type)
        type = value;
      tc_symbol_t *sym = tc_bind(ctx, name, type, definition ? definition : source, 0);
      if (sym) sym->receiver = bindings;
    } else {
      tc_symbol_t *sym = tc_find(ctx, name, 0);
      if (tc_erased_binding(ctx, node, sym)) return NULL;
      if (sym) {
        tc_require(ctx, node, tc_write_type(sym), value, name);
        value = tc_assignment_result(ctx, node->update, sym->type, value);
        tc_written(ctx, sym, value);
      } else if (toad_conditional_update(node->update)) value = NULL;
      else if (tc_call_target(ctx, value)) {
        sym = tc_bind(ctx, name, NULL, NULL, 0);
        tc_flow(ctx, sym, value, 1);
      }
    }
    return type ? type : value;
  }
  case TOAD_NODE_DESTRUCTURING_ASSIGNMENT: {
    toad_type_t *value = tc_walk(ctx, node->data.destructuring.value);
    toad_type_t *type = tc_annotation(ctx, node);
    tc_require(ctx, node, type, value, "Destructuring");
    tc_pattern_bind(ctx, node->data.destructuring.targets, type ? type : value,
                    node->data.destructuring.declaration, type != NULL ||
                    (value && (value->qualifiers & TOAD_READONLY_ITEMS)));
    return value;
  }
  case TOAD_NODE_GENERATOR_FUNCTION:
  case TOAD_NODE_FUNCTION_DEFINITION: {
    tc_symbol_t *sym = tc_prepare_named(ctx, tc_find(ctx, node->data.func_def.name, 0));
    if (!sym || sym->definition != node) tc_function(ctx, node, 0);
    toad_type_t *signature = tc_function(ctx, node, 1);
    if (sym && sym->definition == node && signature) sym->type = signature;
    return signature;
  }
  case TOAD_NODE_FUNCTION_EXPRESSION:
  case TOAD_NODE_METHOD:
    tc_function(ctx, node, 0);
    return tc_function(ctx, node, 1);
  case TOAD_NODE_YIELD: {
    toad_type_t *parts = ctx->generator ? ctx->generator->children : NULL;
    toad_type_t *value = node->data.yield_expr.value ? tc_walk(ctx, node->data.yield_expr.value)
                                                     : &tc_prim_null;
    if (node->data.yield_expr.delegate) {
      if (tc_generator_type(value)) {
        if (!ctx->async_body && named(value, "AsyncGenerator"))
          tc_error(ctx, node, "A synchronous generator cannot delegate to an async generator");
        toad_type_t *yielded = ctx->async_body ? tc_awaited(ctx, value->children) : value->children;
        tc_require(ctx, node, parts, yielded, "Delegated yield");
        toad_type_t *returned = value->children ? value->children->next : NULL;
        return ctx->async_body ? tc_awaited(ctx, returned) : returned;
      }
      if (value && (value->kind == TOAD_TYPE_ARRAY || value->kind == TOAD_TYPE_TUPLE)) {
        toad_type_t *item = tc_sequence_element(ctx, value);
        tc_require(ctx, node, parts, ctx->async_body ? tc_awaited(ctx, item) : item, "Delegated yield");
      } else if (named(value, "string")) tc_require(ctx, node, parts, &tc_prim_string, "Delegated yield");
      else if (numeric(value) || named(value, "boolean") || named(value, "null"))
        tc_error(ctx, node, "yield* expects an iterable");
      return &tc_prim_null;
    }
    tc_require(ctx, node, parts, ctx->async_body ? tc_awaited(ctx, value) : value, "Yield value");
    return parts && parts->next ? parts->next->next : NULL;
  }
  case TOAD_NODE_FUNCTION_CALL: {
    const char *name = node->data.function.name;
    if (name && !strcmp(name, "await") && node->data.function.arg_count == 1) {
      toad_type_t *input = tc_walk(ctx, node->data.function.args[0]);
      toad_type_t *output = tc_awaited(ctx, input);
      if (named(input, "Promise") && output && !named(output, "any") && !named(output, "unknown")) {
        toad_type_t signature = {.kind = TOAD_TYPE_CALLABLE, .name = "function",
                                 .result = tc_item(ctx, output, NULL)};
        node->annotation = tc_persist(ctx, node, &signature);
        if (!node->annotation) tc_error(ctx, node, "Cannot retain awaited result type");
      }
      return output;
    }
    if (name && !strcmp(name, TOAD_ASYNC_SUBMIT_NAME) && node->data.function.arg_count == 1) {
      toad_type_t *callback = tc_walk(ctx, node->data.function.args[0]);
      return tc_promise(ctx, callback ? tc_awaited(ctx, callback->result) : NULL);
    }
    tc_symbol_t *sym = tc_prepare_named(ctx, tc_find(ctx, name, 0));
    if (tc_erased_binding(ctx, node, sym)) return NULL;
    if ((!sym || (!sym->type && sym->definition && sym->definition->type == TOAD_NODE_VARIABLE)) &&
        name) {
      toad_node_t *def = tc_class(ctx, name);
      if (def && (tc_has_class_signatures(def) || node->type_args))
        return tc_construct(ctx, node, name, def, node->data.function.args,
                            node->data.function.arg_count);
    }
    if (!sym) {
      toad_type_t *retained = NULL;
      if (tc_retained_call(ctx, node, &retained)) return retained;
      if (node->type_args) {
        tc_error(ctx, node, "Function '%s' has no known generic signature", name ? name : "");
        return NULL;
      }
    }
    if (!sym && name && !strcmp(name, "sort")) {
      size_t count = node->data.function.arg_count;
      toad_node_t **args = node->data.function.args;
      if (!count) {
        tc_error(ctx, node, "sort expects an array");
        return NULL;
      }
      if (args[0]->type == TOAD_NODE_SPREAD || (count == 2 && args[1]->type == TOAD_NODE_SPREAD))
        return tc_call(ctx, node, NULL, NULL, args, count);
      toad_type_t *source = tc_walk(ctx, args[0]);
      if (!source && count == 2) source = tc_prior_sequence(ctx, args[0]);
      if (numeric(source) || named(source, "null") || named(source, "boolean") ||
          named(source, "string") || (source && source->kind == TOAD_TYPE_RECORD))
        tc_error(ctx, node, "sort expects an array");
      toad_type_t *item = source && (source->kind == TOAD_TYPE_ARRAY || source->kind == TOAD_TYPE_TUPLE)
                            ? tc_sequence_element(ctx, source) : NULL;
      return tc_sorted(ctx, node, item, count - 1, args + 1);
    }
    toad_type_t *signature = sym ? sym->type : NULL;
    if (sym && toad_ambient_constant(sym->definition)) {
      signature = tc_item(ctx, signature, NULL);
      if (!signature) return NULL;
      signature->qualifiers |= TOAD_AMBIENT_FUNCTION;
    }
    toad_type_t *result = tc_call_bound(ctx, node, signature, sym ? sym->definition : NULL,
                                        node->data.function.args, node->data.function.arg_count,
                                        sym ? sym->receiver : NULL);
    if (name && !strcmp(name, "typeof")) return &tc_prim_string;
    return result;
  }
  case TOAD_NODE_INVOKE:
    return tc_call(ctx, node, tc_walk(ctx, node->data.function.callee), NULL,
                   node->data.function.args, node->data.function.arg_count);
  case TOAD_NODE_MEMBER_ACCESS:
    return tc_member(ctx, node, tc_walk(ctx, node->data.member_access.object),
                     node->data.member_access.member);
  case TOAD_NODE_MEMBER_SET: {
    toad_type_t *obj = tc_walk(ctx, node->data.member_set.object);
    toad_type_t *value = tc_rhs(ctx, node, node->data.member_set.value, NULL);
    obj = tc_restore_member(ctx, node->data.member_set.object, obj, node->data.member_set.member);
    toad_type_t *want = tc_member(ctx, node, obj, node->data.member_set.member);
    tc_require(ctx, node, want, value, node->data.member_set.member);
    return tc_assignment_result(ctx, node->update, want, value);
  }
  case TOAD_NODE_MEMBER_CALL: {
    toad_node_t *receiver = node->data.member_call.object;
    if (receiver && receiver->type == TOAD_NODE_VARIABLE) {
      const char *name = receiver->data.variable.name;
      if (tc_builtin_promise(ctx, name)) return tc_promise_static(ctx, node);
      if ((!strcmp(name, "Object") || !strcmp(name, "Array")) && tc_builtin_namespace(ctx, name))
        return tc_collection_static(ctx, node, !strcmp(name, "Array"));
    }
    toad_type_t *obj = tc_walk(ctx, receiver);
    int is_static = !obj && receiver && receiver->type == TOAD_NODE_VARIABLE &&
                    tc_class(ctx, receiver->data.variable.name);
    toad_type_t *target = obj;
    if (is_static) target = tc_new(ctx, TOAD_TYPE_NAME, receiver->data.variable.name);
    if (!target && ctx->env && receiver && receiver->type == TOAD_NODE_VARIABLE &&
        !tc_find(ctx, receiver->data.variable.name, 0)) {
      toad_value_t value = toad_env_get(ctx->env, receiver->data.variable.name);
      if (value.type == TOAD_VAL_ENUM) {
        const toad_type_t *type = toad_env_annotation(ctx->env, receiver->data.variable.name);
        if (named(type, "Promise")) obj = target = tc_item(ctx, type, NULL);
      }
      if (node->data.member_call.arg_count && (value.type == TOAD_VAL_LIST ||
          value.type == TOAD_VAL_VECTOR || value.type == TOAD_VAL_TYPED_ARRAY))
        obj = target = tc_prior_sequence(ctx, receiver);
      if (toad_value_is_object_like(&value)) {
        toad_type_t *retained = NULL;
        if (tc_retained_call(ctx, node, &retained)) return retained;
      }
      if (value.type == TOAD_VAL_INSTANCE &&
          (node->type_args || tc_retained_method(value, node->data.member_call.method))) {
        const toad_instance_t *self = value.data.instance_val.instance;
        target = tc_new(ctx, TOAD_TYPE_NAME, self->klass->name);
        if (!target) return NULL;
        toad_type_t **tail = &target->children;
        for (const toad_type_t *p = toad_instance_type_arguments(self); p; p = p->next) {
          *tail = tc_item(ctx, p, NULL);
          if (!*tail) return NULL;
          tail = &(*tail)->next;
        }
      }
    }
    if (!target && receiver && receiver->type == TOAD_NODE_THIS && ctx->owner) {
      target = tc_new(ctx, TOAD_TYPE_NAME, ctx->owner->data.class_def.name);
      if (target) target->children = ctx->owner->type_args;
    }
    toad_node_t *method = NULL;
    tc_generic_t *bindings = NULL;
    toad_type_t *signature = tc_class_member(ctx, node, target, node->data.member_call.method,
                                            is_static, &method, &bindings);
    if (method && signature && signature->kind == TOAD_TYPE_CALLABLE && signature->next &&
        method->type == TOAD_NODE_METHOD && !toad_accessor_kind(method->data.method.name)) {
      if (node->type_args) tc_error(ctx, node, "Overloaded method takes no type arguments");
      toad_type_t group = {.kind = TOAD_TYPE_RECORD, .name = target->name, .children = signature};
      return tc_member_call(ctx, node, &group, signature->next);
    }
    if (method && signature && signature->kind == TOAD_TYPE_CALLABLE)
      return tc_call_bound(ctx, node, signature, method, node->data.member_call.args,
                           node->data.member_call.arg_count, bindings);
    toad_type_t *sig =
        obj && obj->kind == TOAD_TYPE_RECORD ? tc_field(obj, node->data.member_call.method) : NULL;
    if (tc_signature_parameters(sig))
      return tc_call(ctx, node, sig, NULL, node->data.member_call.args, node->data.member_call.arg_count);
    if (obj && (obj->kind == TOAD_TYPE_ARRAY || obj->kind == TOAD_TYPE_TUPLE)) {
      const char *member = node->data.member_call.method;
      if ((obj->qualifiers & TOAD_READONLY_ITEMS) &&
          (!strcmp(member, "push") || !strcmp(member, "pop")))
        tc_error(ctx, node, "Cannot call %s on a readonly array", member);
      toad_sequence_op_t op = toad_sequence_op(node->data.member_call.method);
      if (op != TOAD_SEQ_NONE) return tc_sequence(ctx, node, obj, op);
    }
    if (named(obj, "Promise")) return tc_promise_chain(ctx, node, obj->children);
    if (node->type_args) {
      tc_error(ctx, node, "Method '%s' has no known generic signature", node->data.member_call.method);
      return NULL;
    }
    if (tc_generator_type(obj)) {
      const char *method = node->data.member_call.method;
      size_t count = node->data.member_call.arg_count;
      toad_type_t *yielded = obj->children;
      toad_type_t *returned = yielded ? yielded->next : NULL;
      toad_type_t *sent = returned ? returned->next : NULL;
      if (count > 1 || (strcmp(method, "next") && strcmp(method, "throw") && strcmp(method, "return")))
        tc_error(ctx, node, "Invalid generator call '%s'", method);
      if (count) {
        toad_type_t *want = !strcmp(method, "next") ? sent : !strcmp(method, "return") ? returned : NULL;
        toad_type_t *input = tc_walk(ctx, node->data.member_call.args[0]);
        if (named(obj, "AsyncGenerator") && !strcmp(method, "return")) input = tc_awaited(ctx, input);
        tc_require(ctx, node, want, input, method);
      }
      toad_type_t *item = tc_iteration_step(ctx, 0, yielded);
      toad_type_t *step = tc_union(ctx, item, tc_iteration_step(ctx, 1, returned));
      return named(obj, "AsyncGenerator") ? tc_promise(ctx, step) : step;
    }
    if (obj && obj->kind == TOAD_TYPE_RECORD && !sig) {
      const char *member = node->data.member_call.method;
      toad_sequence_op_t op = toad_sequence_op(member);
      if (op == TOAD_SEQ_KEYS || op == TOAD_SEQ_VALUES || op == TOAD_SEQ_ENTRIES) {
        if (node->data.member_call.arg_count) tc_error(ctx, node, "%s expects no arguments", member);
        return tc_enumeration(ctx, obj, op, 0);
      }
      if (!strcmp(member, "delete") && node->data.member_call.arg_count == 1) {
        toad_node_t *key = node->data.member_call.args[0];
        if (key->type == TOAD_NODE_STRING) {
          toad_type_t *field = tc_field(obj, key->data.string.value.data);
          if (field && (!field->optional || (obj->qualifiers & TOAD_READONLY_ITEMS) ||
                        (field->qualifiers & TOAD_READONLY_FIELD)))
            tc_error(ctx, node, "Cannot delete required or readonly field '%s'", field->key);
        }
      }
    }
    if (obj && obj->kind == TOAD_TYPE_ARRAY && !strcmp(node->data.member_call.method, "push")) {
      for (size_t i = 0; i < node->data.member_call.arg_count; ++i) {
        toad_node_t *arg = node->data.member_call.args[i];
        toad_type_t *value = tc_walk(ctx, arg);
        if (arg->type == TOAD_NODE_SPREAD) value = tc_spread_element(ctx, arg, value);
        tc_require(ctx, arg, obj->children, value, "push");
      }
      return &tc_prim_number;
    }
    return tc_member_call(ctx, node, obj, sig);
  }
  case TOAD_NODE_BINARY_OP: {
    int op = node->data.binary.op;
    toad_type_t *a = tc_walk(ctx, node->data.binary.left);
    tc_symbol_t *saved = ctx->symbols;
    if (op == toad_TOKEN_AND || op == toad_TOKEN_OR)
      tc_narrow(ctx, node->data.binary.left, op == toad_TOKEN_AND);
    toad_type_t *b = tc_walk(ctx, node->data.binary.right);
    if (op == toad_TOKEN_AND || op == toad_TOKEN_OR || op == toad_TOKEN_NULLISH)
      tc_merge_flow(ctx, saved, saved, ctx->symbols);
    if (op == toad_TOKEN_NOT || op == toad_TOKEN_STRICT_EQ || op == toad_TOKEN_STRICT_NE ||
        op == toad_TOKEN_EQ || op == toad_TOKEN_NE || op == toad_TOKEN_LE || op == toad_TOKEN_LT ||
        op == toad_TOKEN_GE || op == toad_TOKEN_GT || op == toad_TOKEN_AND || op == toad_TOKEN_OR)
      return &tc_prim_boolean;
    if (op == toad_TOKEN_NULLISH) return tc_coalesce(ctx, a, b);
    if (op == toad_TOKEN_PLUS && (named(a, "string") || named(b, "string"))) return &tc_prim_string;
    if ((!a && node->data.binary.left) || !b) return NULL;
    if ((a && a->kind == TOAD_TYPE_UNION && !numeric(a)) ||
        (b->kind == TOAD_TYPE_UNION && !numeric(b)))
      tc_error(ctx, node, "Narrow union operands before arithmetic");
    if (numeric(b) && (!a || numeric(a)))
      return (!a || tc_assignable(&tc_prim_integer,a)) && tc_assignable(&tc_prim_integer,b) && op != toad_TOKEN_DIVIDE &&
                     op != toad_TOKEN_POWER
                 ? &tc_prim_integer
                 : &tc_prim_number;
    return NULL;
  }
  case TOAD_NODE_FLOW: {
    toad_type_t *value = node->data.flow.value
        ? tc_contextual(ctx, node->data.flow.value,
                        node->data.flow.type == toad_TOKEN_RETURN ? ctx->returns : NULL)
        : &tc_prim_void;
    if (node->data.flow.type == toad_TOKEN_RETURN) {
      toad_type_t *ret = ctx->returns;
      if (ctx->async_body) value = tc_awaited(ctx, value);
      if (ctx->getter_body && (!node->data.flow.value || named(value, "void")))
        tc_error(ctx, node, "Getter must return a value");
      tc_require(ctx, node, ret, value, "Return value");
      if (named(ret, "@conditional")) {
        if (!ctx->constant_result) ctx->constant_result = value ? value : &tc_prim_any;
        else if (!tc_same_literal(ctx->constant_result, value)) ctx->constant_result = &tc_prim_any;
      }
    }
    return value;
  }
  case TOAD_NODE_IF: {
    toad_node_t *cond = node->data.if_stmt.condition;
    tc_walk(ctx, cond);
    tc_symbol_t *saved = ctx->symbols;
    tc_narrow(ctx, cond, 1);
    toad_type_t *yes = tc_walk(ctx, node->data.if_stmt.if_branch);
    tc_symbol_t *then_state = ctx->symbols;
    ctx->symbols = saved;
    tc_narrow(ctx, cond, 0);
    toad_type_t *no = tc_walk(ctx, node->data.if_stmt.else_branch);
    tc_symbol_t *else_state = ctx->symbols;
    if (tc_terminates(node->data.if_stmt.if_branch)) then_state = else_state;
    else if (tc_terminates(node->data.if_stmt.else_branch)) else_state = then_state;
    tc_merge_flow(ctx, saved, then_state, else_state);
    return tc_union(ctx, yes, no);
  }
  case TOAD_NODE_VECTOR:
  case TOAD_NODE_MAP_LITERAL: {
    int map = node->type == TOAD_NODE_MAP_LITERAL;
    toad_type_t *type =
        tc_new(ctx, map ? TOAD_TYPE_RECORD : TOAD_TYPE_TUPLE, map ? "object" : "tuple");
    if (!type) return NULL;
    toad_type_t **tail = &type->children;
    size_t n = map ? node->data.map_literal.count : node->data.vector.count;
    int unknown_length = 0;
    for (size_t i = 0; i < n && !ctx->failed; ++i) {
      toad_node_t *item = map ? node->data.map_literal.values[i] : node->data.vector.elements[i];
      const char *key = map ? node->data.map_literal.keys[i] : NULL;
      toad_type_t *value = tc_walk(ctx, item);
      int spread = map ? !key : item->type == TOAD_NODE_SPREAD;
      if (map && spread && (!value || named(value, "any") || named(value, "unknown") ||
                            named(value, "map") || named(value, "object"))) {
        /* Unknown keys may replace earlier fields. Keep subsequent
         * explicit field declarations precise and the remaining keys open. */
        if (!value || value->kind != TOAD_TYPE_RECORD || value->result) {
          toad_type_t *open = value && value->kind == TOAD_TYPE_RECORD ? value->result : &tc_prim_any;
          type->result = tc_item(ctx, open, NULL);
          if (!type->result) return NULL;
          type->result->optional = !named(open, "any");
          for (toad_type_t *p = type->children; p && !ctx->failed; p = p->next) {
            toad_type_t *next = p->next;
            const char *name = p->key;
            toad_type_t *joined = named(open, "any") ? &tc_prim_any : tc_union(ctx, p, open);
            if (!joined) return NULL;
            *p = *joined;
            p->key = name;
            p->next = next;
          }
          if (!value || value->kind != TOAD_TYPE_RECORD) continue;
        }
      }
      if (spread && value && value->kind == type->kind && (map || !value->result || i + 1 == n)) {
        if (!map) type->result = value->result;
        for (toad_type_t *p = value->children; p; p = p->next) {
          *tail = tc_item(ctx, p, map ? p->key : NULL);
          if (!*tail) return NULL;
          tail = &(*tail)->next;
        }
        continue;
      }
      if (spread && !map) {
        unknown_length = 1;
        value = tc_spread_element(ctx, item, value);
      }
      toad_type_t *t = tc_item(ctx, value, key);
      if (!t) return NULL;
      t->optional = 0;
      *tail = t;
      tail = &t->next;
    }
    return unknown_length ? tc_array(ctx, tc_sequence_element(ctx, type)) : type;
  }
  case TOAD_NODE_SLICE: {
    toad_type_t *source = tc_walk(ctx, node->data.slice.array);
    tc_require(ctx, node, &tc_prim_number, tc_walk(ctx, node->data.slice.start), "Slice start");
    tc_require(ctx, node, &tc_prim_number, tc_walk(ctx, node->data.slice.end), "Slice end");
    if (source && source->kind == TOAD_TYPE_TUPLE)
      return tc_array(ctx, tc_sequence_element(ctx, source));
    if (numeric(source) || named(source, "boolean")) tc_error(ctx, node, "Expected a sequence");
    return source;
  }
  case TOAD_NODE_INDEX:
  case TOAD_NODE_INDEX_SET: {
    toad_type_t *obj = tc_walk(ctx, node->data.index_access.array);
    toad_node_t *index = node->data.index_access.index;
    toad_type_t *key = tc_walk(ctx, index);
    toad_type_t *value = tc_rhs(ctx, node, node->data.index_access.value, NULL);
    toad_type_t *item = NULL;
    int write = node->type == TOAD_NODE_INDEX_SET;
    if (write) obj = tc_restore_member(ctx, node->data.index_access.array, obj,
                                      index->type == TOAD_NODE_STRING ? index->data.string.value.data : NULL);
    if (obj && write && (obj->qualifiers & TOAD_READONLY_ITEMS))
      tc_error(ctx, node, "Cannot write to a readonly collection");
    /* A plain subscript on an unconstrained container is a dynamic access.
     * For writes through a fixed key, the bound supplies the writable type.
     * The instantiated contract still guards the actual slot at runtime. */
    if (obj && obj->kind == TOAD_TYPE_PARAMETER && key &&
        key->kind != TOAD_TYPE_PARAMETER && !tc_dependent(key) && (write || !obj->children)) {
      obj = obj->children;
      if (obj && write && (obj->qualifiers & TOAD_READONLY_ITEMS))
        tc_error(ctx, node, "Cannot write to a readonly collection");
    }
    if (obj && key && (obj->kind == TOAD_TYPE_PARAMETER || tc_dependent(obj) ||
                       (obj->kind == TOAD_TYPE_RECORD && key->kind == TOAD_TYPE_PARAMETER))) {
      item = tc_resolve_projection(ctx, node, "@index", obj, key);
    } else if (obj && obj->kind == TOAD_TYPE_ARRAY) {
      tc_require(ctx, node, &tc_prim_number, key, "Array index");
      item = obj->children;
    } else if (obj && obj->kind == TOAD_TYPE_RECORD && index->type == TOAD_NODE_STRING) {
      item = tc_member(ctx, node, obj, index->data.string.value.data);
    } else if (obj && obj->kind == TOAD_TYPE_RECORD && obj->result) {
      tc_require(ctx, node, &tc_prim_string, key, "Record key");
      item = node->type == TOAD_NODE_INDEX_SET ? obj->result : tc_union(ctx, obj->result, &tc_prim_null);
    } else if (obj && obj->kind == TOAD_TYPE_TUPLE) {
      tc_require(ctx, node, &tc_prim_number, key, "Tuple index");
      if (index->type == TOAD_NODE_INTEGER) {
        item = obj->children;
        for (int64_t i = 0; item && i < index->data.integer; ++i)
          item = item->next;
        if (!item) item = toad_tuple_tail(obj);
        if (!item) tc_error(ctx, node, "Tuple index out of range");
      }
      if (node->type == TOAD_NODE_INDEX) {
        toad_type_t *slot = index->type == TOAD_NODE_INTEGER ? item : obj->children;
        while (slot && !slot->optional && index->type != TOAD_NODE_INTEGER) slot = slot->next;
        if (slot && slot->optional) {
          /* A temporary result has no binding from which to recover its shape. */
          node->annotation = tc_persist(ctx, node, tc_item(ctx, obj, NULL));
          if (item) item = tc_union(ctx, item, &tc_prim_null);
        }
      }
    }
    if (node->type == TOAD_NODE_INDEX_SET) {
      tc_require(ctx, node, item, value, "Indexed assignment");
      return tc_assignment_result(ctx, node->update, item, value);
    }
    return item;
  }
  case TOAD_NODE_FOR: {
    tc_symbol_t *saved = ctx->symbols;
    toad_node_t *init = node->data.for_loop.init;
    if (ctx->has_erased_bindings && !toad_visit_lexical_names(init, ctx, tc_shadow_erased))
      return NULL;
    if (init && init->type == TOAD_NODE_BLOCK) {
      /* All declarations remain visible to the test, body and update. */
      for (size_t i = 0; i < init->data.block.count && !ctx->failed; ++i)
        tc_walk(ctx, init->data.block.statements[i]);
    } else tc_walk(ctx, init);
    tc_walk(ctx, node->data.for_loop.condition);
    tc_symbol_t *before = ctx->symbols;
    tc_narrow(ctx, node->data.for_loop.condition, 1);
    tc_walk(ctx, node->data.for_loop.body);
    tc_walk(ctx, node->data.for_loop.post);
    tc_merge_flow(ctx, saved, before, ctx->symbols);
    break;
  }
  case TOAD_NODE_FOR_IN: {
    toad_type_t *collection = tc_walk(ctx, node->data.for_in.collection);
    tc_symbol_t *saved = ctx->symbols;
    toad_type_t *item = NULL;
    int awaiting = node->data.for_in.of_values == TOAD_FOR_AWAIT;
    if (tc_generator_type(collection)) {
      if (!awaiting && named(collection, "AsyncGenerator"))
        tc_error(ctx, node, "An async generator requires for await...of");
      if (!node->data.for_in.of_values) tc_error(ctx, node, "A generator requires for...of");
      item = collection->children;
    } else if (named(collection, "string")) item = &tc_prim_string;
    else if (collection && (collection->kind == TOAD_TYPE_ARRAY ||
                             collection->kind == TOAD_TYPE_TUPLE))
      item = tc_sequence_element(ctx, collection);
    else if (collection && collection->kind == TOAD_TYPE_RECORD)
      item = node->data.for_in.of_values ? tc_sequence_element(ctx, collection) : &tc_prim_string;
    if (ctx->has_erased_bindings && !node->data.for_in.declaration &&
        tc_erased_binding(ctx, node, tc_find(ctx, node->data.for_in.var_name, 0))) return NULL;
    tc_bind(ctx, node->data.for_in.var_name, awaiting ? tc_awaited(ctx, item) : item, NULL, 0);
    tc_walk(ctx, node->data.for_in.body);
    tc_merge_flow(ctx, saved, saved, ctx->symbols);
    break;
  }
  case TOAD_NODE_WHILE: {
    tc_walk(ctx, node->data.while_loop.condition);
    tc_symbol_t *before = ctx->symbols;
    tc_narrow(ctx, node->data.while_loop.condition, 1);
    tc_walk(ctx, node->data.while_loop.body);
    tc_merge_flow(ctx, before, before, ctx->symbols);
    break;
  }
  case TOAD_NODE_DO_WHILE:
    tc_walk(ctx, node->data.do_while.body);
    tc_walk(ctx, node->data.do_while.condition);
    break;
  case TOAD_NODE_TRY_CATCH: {
    tc_symbol_t *before = ctx->symbols;
    tc_walk(ctx, node->data.try_catch.try_body);
    if (node->data.try_catch.catch_body) {
      tc_symbol_t *normal = ctx->symbols;
      /* The try body can fail before an assignment takes place. */
      tc_merge_flow(ctx, before, before, normal);
      tc_bind(ctx, node->data.try_catch.catch_var, NULL, NULL, 0);
      tc_walk(ctx, node->data.try_catch.catch_body);
      tc_symbol_t *caught = ctx->symbols;
      if (tc_terminates(node->data.try_catch.try_body)) normal = caught;
      else if (tc_terminates(node->data.try_catch.catch_body)) caught = normal;
      tc_merge_flow(ctx, before, normal, caught);
    }
    tc_walk(ctx, node->data.try_catch.finally_body);
    break;
  }
  case TOAD_NODE_THROW:
    if (named(ctx->returns, "@conditional")) ctx->constant_result = &tc_prim_any;
    tc_walk(ctx, node->data.throw_stmt.value);
    break;
  case TOAD_NODE_TYPE_ASSERTION:
    return tc_assertion(ctx, node);
  case TOAD_NODE_SPREAD:
    return tc_walk(ctx, node->data.spread.child);
  case TOAD_NODE_SWITCH: {
    toad_node_t *subject = node->data.switch_stmt.value;
    tc_walk(ctx, subject);
    tc_symbol_t *saved = ctx->symbols;
    tc_symbol_t *exits = NULL;
    int reachable = 0;
    for (size_t i = 0; i < node->data.switch_stmt.case_count; ++i) {
      toad_node_t *label = node->data.switch_stmt.cases[i * 2];
      toad_node_t *body = node->data.switch_stmt.cases[i * 2 + 1];
      tc_walk(ctx, label);
      tc_symbol_t *before = ctx->symbols;
      toad_type_t *literal = tc_literal(ctx, label);
      tc_refine(ctx, subject, literal, 1);
      tc_walk(ctx, body);
      if (!tc_terminates(body)) {
        if (reachable) tc_merge_flow(ctx, saved, exits, ctx->symbols);
        exits = ctx->symbols;
        reachable = 1;
      }
      ctx->symbols = before;
      tc_refine(ctx, subject, literal, 0);
    }
    tc_walk(ctx, node->data.switch_stmt.default_case);
    if (!tc_terminates(node->data.switch_stmt.default_case)) {
      if (reachable) tc_merge_flow(ctx, saved, exits, ctx->symbols);
      exits = ctx->symbols;
      reachable = 1;
    }
    if (reachable) tc_merge_flow(ctx, saved, exits, exits);
    else ctx->symbols = saved;
    break;
  }
  case TOAD_NODE_FIELD_DECL: {
    toad_type_t *type = ctx->owner && tc_has_class_signatures(ctx->owner) ? node->annotation
                                                                  : tc_annotation(ctx, node);
    if (type) {
      node->data.field_decl.declared_type = type->kind == TOAD_TYPE_NAME && !type->children
                                             ? (char *)type->name : NULL;
    }
    if (node->data.field_decl.initializer)
      tc_require(ctx, node, type, tc_walk(ctx, node->data.field_decl.initializer),
                 node->data.field_decl.name);
    return type;
  }
  case TOAD_NODE_CLASS_DEF: {
    tc_symbol_t *saved = ctx->symbols;
    toad_node_t *outer = ctx->owner;
    ctx->owner = node;
    tc_symbol_t *symbol = tc_find(ctx, node->data.class_def.name, 1);
    if (symbol && symbol->definition == node) tc_prepare_named(ctx, symbol);
    else if (tc_has_class_signatures(node) || toad_class_base_type(node)) tc_class_signatures(ctx, node);
    int prepared = tc_has_class_signatures(node);
    if (prepared) tc_parameters(ctx, node, node->type_args, 0, 1);
    if (node->data.class_def.is_interface) {
      if (node->type_args) ++ctx->checking_alias;
      tc_open_parameters(ctx, node);
      if (node->type_args) --ctx->checking_alias;
    }
    toad_type_t *base = toad_class_base_type(node);
    toad_type_t **interfaces = base ? &base->next : &node->annotation;
    if (node->data.class_def.is_interface && node->annotation) {
      toad_type_t ref = {.kind = TOAD_TYPE_NAME, .name = node->data.class_def.name,
                         .children = node->type_args};
      tc_resolve(ctx, node, &ref);
    } else if (!node->data.class_def.is_interface && *interfaces &&
               (*interfaces)->kind == TOAD_TYPE_NAME) {
      toad_type_t shape = {.kind = TOAD_TYPE_RECORD, .name = node->data.class_def.name};
      tc_inherit(ctx, node, &shape);
      if (shape.children && !ctx->failed) {
        *interfaces = tc_persist(ctx, node, &shape);
        if (!*interfaces) tc_error(ctx, node, "Out of memory resolving class interfaces");
      } else *interfaces = NULL;
    }
    tc_symbol_t *class_scope = ctx->symbols;
    for (size_t i = 0; i < node->data.class_def.method_count && !ctx->failed; ++i) {
      toad_node_t *member = node->data.class_def.methods[i];
      ctx->symbols = prepared && tc_static_member(member) ? saved : class_scope;
      if (prepared && member->type == TOAD_NODE_METHOD) tc_function(ctx, member, 1);
      else tc_walk(ctx, member);
    }
    if (!prepared) tc_check_properties(ctx, node);
    if (base && !ctx->failed) tc_check_generic_overrides(ctx, node);
    ctx->owner = outer;
    ctx->symbols = saved;
    break;
  }
  case TOAD_NODE_INSTANCEOF:
    tc_walk(ctx, node->data.instanceof_expr.object);
    tc_walk(ctx, node->data.instanceof_expr.class_expr);
    return &tc_prim_boolean;
  case TOAD_NODE_NEW:
    if (ctx->has_erased_bindings &&
        tc_erased_binding(ctx, node, tc_find(ctx, node->data.new_expr.class_name, 0))) return NULL;
    if (tc_builtin_promise(ctx, node->data.new_expr.class_name))
      return tc_promise_constructor(ctx, node, NULL);
    return tc_construct(ctx, node, node->data.new_expr.class_name,
                        tc_class(ctx, node->data.new_expr.class_name),
                        node->data.new_expr.args, node->data.new_expr.arg_count);
  case TOAD_NODE_TEMPLATE_STRING:
    return tc_template_expression(ctx, node);
  default:
    break;
  }
  return NULL;
}

int toad_check_types(toad_node_t *root, toad_env_t *env, mem_pool_t *scratch, char *error,
                     size_t size) {
  tc_t ctx = {
      .pool = scratch, .syntax = root->arena, .env = env, .error = error, .error_size = size};
  tc_walk(&ctx, root);
  return ctx.failed ? -1 : 0;
}

