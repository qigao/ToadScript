/**
 * @file resolve.c
 * @brief Static lexical slot resolution for functions, methods, and lexical blocks
 */

#include "internal.h"
#include "grammar/accessor.h"
#include <toad/detail/grammar_gen.h>
#include <string.h>

typedef struct slot_scope_s {
    struct slot_scope_s *parent;
    const char *names[TOAD_FRAME_SLOTS];
    uint16_t count;
    int has_slots;
    int is_function;
    int sealed;
    int blocks_outer;
} slot_scope_t;

static int scope_find_local(const slot_scope_t *scope, const char *name) {
    for (uint16_t i = 0; i < scope->count; ++i) {
        if (scope->names[i] && strcmp(scope->names[i], name) == 0)
            return (int)i;
    }
    return -1;
}

static void scope_add_binding(slot_scope_t *scope, const char *name) {
    if (!scope || !name || !*name) {
        if (scope) {
            scope->sealed = 1;
            scope->blocks_outer = 1;
        }
        return;
    }
    if (scope_find_local(scope, name) >= 0) return;
    if (!scope->sealed && scope->count < TOAD_FRAME_SLOTS &&
        strlen(name) < TOAD_FRAME_NAME_BYTES) {
        scope->names[scope->count++] = name;
        return;
    }
    scope->sealed = 1;
    scope->blocks_outer = 1;
}

static int scope_add_visitor(void *context, const char *name) {
    scope_add_binding((slot_scope_t *)context, name);
    return 1;
}

static void resolve_name(const slot_scope_t *scope, const char *name,
                         uint16_t *out_depth, uint16_t *out_index) {
    *out_depth = 0;
    *out_index = 0;
    if (!scope || !name || !*name) return;
    uint32_t depth = 1;
    for (const slot_scope_t *s = scope; s && depth <= UINT16_MAX; s = s->parent, ++depth) {
        int idx = scope_find_local(s, name);
        if (idx >= 0) {
            if (s->has_slots && idx < TOAD_FRAME_SLOTS) {
                *out_depth = (uint16_t)depth;
                *out_index = (uint16_t)idx;
            }
            return;
        }
        if (s->is_function || s->blocks_outer) return;
    }
}

static void resolve_node(toad_node_t *node, slot_scope_t *scope);

static int is_lexical_for_init(const toad_node_t *init) {
    if (!init) return 0;
    if (init->type == TOAD_NODE_BLOCK)
        init = init->data.block.count ? init->data.block.statements[0] : NULL;
    if (!init) return 0;
    int decl = toad_declaration_kind(init);
    return decl == toad_TOKEN_LET || decl == toad_TOKEN_CONST;
}

static int is_readonly_expr(const toad_node_t *node, const char *self_name, int *has_self_call) {
    if (!node) return 1;
    switch (node->type) {
        case TOAD_NODE_NUMBER:
        case TOAD_NODE_INTEGER:
        case TOAD_NODE_STRING:
        case TOAD_NODE_NULL:
            return 1;
        case TOAD_NODE_VARIABLE:
            return !toad_ambient_read(node) && node->slot_depth == 1;
        case TOAD_NODE_TYPE_ASSERTION:
            return is_readonly_expr(node->data.type_assertion.expression, self_name, has_self_call);
        case TOAD_NODE_BINARY_OP:
            return is_readonly_expr(node->data.binary.left, self_name, has_self_call) &&
                   is_readonly_expr(node->data.binary.right, self_name, has_self_call);
        case TOAD_NODE_IF:
            return is_readonly_expr(node->data.if_stmt.condition, self_name, has_self_call) &&
                   is_readonly_expr(node->data.if_stmt.if_branch, self_name, has_self_call) &&
                   is_readonly_expr(node->data.if_stmt.else_branch, self_name, has_self_call);
        case TOAD_NODE_BLOCK:
            if (node->data.block.has_var || node->data.block.has_lexical_declarations ||
                node->data.block.has_named_functions || node->data.block.is_generator ||
                node->data.block.is_async_body)
                return 0;
            for (size_t i = 0; i < node->data.block.count; ++i)
                if (!is_readonly_expr(node->data.block.statements[i], self_name, has_self_call))
                    return 0;
            return 1;
        case TOAD_NODE_FLOW:
            return node->data.flow.type == toad_TOKEN_RETURN &&
                   is_readonly_expr(node->data.flow.value, self_name, has_self_call);
        case TOAD_NODE_MEMBER_ACCESS:
            return node->data.member_access.object &&
                   node->data.member_access.object->type == TOAD_NODE_VARIABLE &&
                   !toad_ambient_read(node->data.member_access.object) &&
                   node->data.member_access.object->slot_depth == 1;
        case TOAD_NODE_INDEX:
            return node->data.index_access.array &&
                   node->data.index_access.array->type == TOAD_NODE_VARIABLE &&
                   !toad_ambient_read(node->data.index_access.array) &&
                   node->data.index_access.array->slot_depth == 1 &&
                   is_readonly_expr(node->data.index_access.index, self_name, has_self_call);
        case TOAD_NODE_FUNCTION_CALL:
            if (!self_name || node->data.function.callee || !node->data.function.name ||
                strcmp(node->data.function.name, self_name) != 0)
                return 0;
            for (size_t i = 0; i < node->data.function.arg_count; ++i)
                if (!is_readonly_expr(node->data.function.args[i], self_name, has_self_call))
                    return 0;
            *has_self_call = 1;
            return 1;
        default:
            return 0;
    }
}

static void resolve_function(toad_node_t **params, size_t arg_count, toad_node_t *body,
                             const char *self_name, int has_this, int is_generator,
                             slot_scope_t *parent) {
    slot_scope_t fn_scope = {
        .parent = parent,
        .has_slots = !is_generator,
        .is_function = 1,
        .sealed = is_generator,
        .blocks_outer = 1
    };

    int simple_params = !is_generator && !has_this;
    if (!is_generator) {
        if (has_this) scope_add_binding(&fn_scope, "this");
        for (size_t i = 0; i < arg_count; ++i) {
            toad_node_t *p = params ? params[i] : NULL;
            if (!p) continue;
            if (p->type == TOAD_NODE_VARIABLE) {
                scope_add_binding(&fn_scope, p->data.variable.name);
            } else if (p->type == TOAD_NODE_ASSIGNMENT) {
                simple_params = 0;
                resolve_node(p->data.assignment.value, &fn_scope);
                scope_add_binding(&fn_scope, p->data.assignment.name);
            } else if (p->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT) {
                simple_params = 0;
                resolve_node(p->data.destructuring.value, &fn_scope);
                fn_scope.sealed = 1;
                fn_scope.blocks_outer = 1;
            } else {
                simple_params = 0;
                fn_scope.sealed = 1;
                fn_scope.blocks_outer = 1;
            }
        }
        if (body && body->type == TOAD_NODE_BLOCK && body->data.block.has_var) {
            toad_visit_var_names(body, &fn_scope, scope_add_visitor);
        }
    } else {
        for (size_t i = 0; i < arg_count; ++i) {
            toad_node_t *p = params ? params[i] : NULL;
            if (!p) continue;
            if (p->type == TOAD_NODE_ASSIGNMENT)
                resolve_node(p->data.assignment.value, &fn_scope);
            else if (p->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT)
                resolve_node(p->data.destructuring.value, &fn_scope);
        }
    }

    resolve_node(body, &fn_scope);

    if (simple_params && !fn_scope.sealed && body && body->type == TOAD_NODE_BLOCK) {
        int has_self_call = 0;
        if (is_readonly_expr(body, self_name, &has_self_call)) {
            body->data.block.is_readonly_body = has_self_call ? 2 : 1;
        }
    }
}

static void resolve_node(toad_node_t *node, slot_scope_t *scope) {
    if (!node) return;

    switch (node->type) {
        case TOAD_NODE_NUMBER:
        case TOAD_NODE_INTEGER:
        case TOAD_NODE_STRING:
        case TOAD_NODE_NULL:
        case TOAD_NODE_TYPE_ALIAS:
        case TOAD_NODE_REST_PARAMETER:
            break;

        case TOAD_NODE_VARIABLE:
            if (!toad_ambient_read(node)) {
                resolve_name(scope, node->data.variable.name,
                             &node->slot_depth, &node->slot_index);
            }
            break;

        case TOAD_NODE_THIS:
            resolve_name(scope, "this", &node->slot_depth, &node->slot_index);
            break;

        case TOAD_NODE_SUPER:
            resolve_name(scope, "this", &node->slot_depth, &node->slot_index);
            for (size_t i = 0; i < node->data.super_expr.arg_count; ++i)
                resolve_node(node->data.super_expr.args[i], scope);
            break;

        case TOAD_NODE_TYPE_ASSERTION:
            resolve_node(node->data.type_assertion.expression, scope);
            break;

        case TOAD_NODE_BINARY_OP:
            resolve_node(node->data.binary.left, scope);
            resolve_node(node->data.binary.right, scope);
            break;

        case TOAD_NODE_ASSIGNMENT:
            resolve_node(node->data.assignment.value, scope);
            if (!node->data.assignment.declaration) {
                resolve_name(scope, node->data.assignment.name,
                             &node->slot_depth, &node->slot_index);
            }
            break;

        case TOAD_NODE_CONSTANT_DECL:
            resolve_node(node->data.assignment.value, scope);
            break;

        case TOAD_NODE_DESTRUCTURING_ASSIGNMENT:
            resolve_node(node->data.destructuring.value, scope);
            resolve_node(node->data.destructuring.targets, scope);
            break;

        case TOAD_NODE_SPREAD:
            resolve_node(node->data.spread.child, scope);
            break;

        case TOAD_NODE_INVOKE:
        case TOAD_NODE_FUNCTION_CALL:
            resolve_node(node->data.function.callee, scope);
            for (size_t i = 0; i < node->data.function.arg_count; ++i)
                resolve_node(node->data.function.args[i], scope);
            break;

        case TOAD_NODE_MEMBER_CALL:
            resolve_node(node->data.member_call.object, scope);
            for (size_t i = 0; i < node->data.member_call.arg_count; ++i)
                resolve_node(node->data.member_call.args[i], scope);
            break;

        case TOAD_NODE_MEMBER_ACCESS:
            resolve_node(node->data.member_access.object, scope);
            break;

        case TOAD_NODE_MEMBER_SET:
            resolve_node(node->data.member_set.object, scope);
            resolve_node(node->data.member_set.value, scope);
            break;

        case TOAD_NODE_INDEX:
            resolve_node(node->data.index_access.array, scope);
            resolve_node(node->data.index_access.index, scope);
            break;

        case TOAD_NODE_INDEX_SET:
            resolve_node(node->data.index_access.array, scope);
            resolve_node(node->data.index_access.index, scope);
            resolve_node(node->data.index_access.value, scope);
            break;

        case TOAD_NODE_SLICE:
            resolve_node(node->data.slice.array, scope);
            resolve_node(node->data.slice.start, scope);
            resolve_node(node->data.slice.end, scope);
            break;

        case TOAD_NODE_VECTOR:
            for (size_t i = 0; i < node->data.vector.count; ++i)
                resolve_node(node->data.vector.elements[i], scope);
            break;

        case TOAD_NODE_MAP_LITERAL:
            for (size_t i = 0; i < node->data.map_literal.count; ++i)
                resolve_node(node->data.map_literal.values[i], scope);
            break;

        case TOAD_NODE_TEMPLATE_STRING:
            for (size_t i = 0; i < node->data.template_string.part_count; ++i)
                resolve_node(node->data.template_string.parts[i], scope);
            break;

        case TOAD_NODE_IF:
            resolve_node(node->data.if_stmt.condition, scope);
            resolve_node(node->data.if_stmt.if_branch, scope);
            resolve_node(node->data.if_stmt.else_branch, scope);
            break;

        case TOAD_NODE_WHILE:
            resolve_node(node->data.while_loop.condition, scope);
            resolve_node(node->data.while_loop.body, scope);
            break;

        case TOAD_NODE_DO_WHILE:
            resolve_node(node->data.do_while.body, scope);
            resolve_node(node->data.do_while.condition, scope);
            break;

        case TOAD_NODE_FOR: {
            toad_node_t *init = node->data.for_loop.init;
            if (is_lexical_for_init(init)) {
                slot_scope_t loop_scope = {
                    .parent = scope,
                    .has_slots = 1,
                    .is_function = 0
                };
                if (init->type == TOAD_NODE_ASSIGNMENT ||
                    init->type == TOAD_NODE_CONSTANT_DECL) {
                    scope_add_binding(&loop_scope, init->data.assignment.name);
                } else {
                    toad_visit_lexical_names(init, &loop_scope, scope_add_visitor);
                }
                resolve_node(init, &loop_scope);
                resolve_node(node->data.for_loop.condition, &loop_scope);
                resolve_node(node->data.for_loop.post, &loop_scope);
                resolve_node(node->data.for_loop.body, &loop_scope);
            } else {
                resolve_node(init, scope);
                resolve_node(node->data.for_loop.condition, scope);
                resolve_node(node->data.for_loop.post, scope);
                resolve_node(node->data.for_loop.body, scope);
            }
            break;
        }

        case TOAD_NODE_FOR_IN: {
            resolve_node(node->data.for_in.collection, scope);
            int decl = node->data.for_in.declaration;
            if (decl == toad_TOKEN_LET || decl == toad_TOKEN_CONST) {
                slot_scope_t loop_scope = {
                    .parent = scope,
                    .has_slots = 1,
                    .is_function = 0
                };
                scope_add_binding(&loop_scope, node->data.for_in.var_name);
                resolve_node(node->data.for_in.body, &loop_scope);
            } else {
                resolve_node(node->data.for_in.body, scope);
            }
            break;
        }

        case TOAD_NODE_BLOCK: {
            /* Mirror eval_block(): a non-program block pushes a child scope
             * iff it has lexical declarations or (when nested) named functions. */
            int in_child = scope && scope->parent != NULL;
            if (!node->data.block.is_program &&
                (node->data.block.has_lexical_declarations ||
                 (in_child && node->data.block.has_named_functions))) {
                slot_scope_t block_scope = {
                    .parent = scope,
                    .has_slots = 1,
                    .is_function = 0
                };
                if (node->data.block.has_lexical_declarations)
                    toad_visit_lexical_names(node, &block_scope, scope_add_visitor);
                if (node->data.block.has_named_functions) {
                    block_scope.sealed = 1;
                    block_scope.blocks_outer = 1;
                }
                for (size_t i = 0; i < node->data.block.count; ++i)
                    resolve_node(node->data.block.statements[i], &block_scope);
            } else {
                for (size_t i = 0; i < node->data.block.count; ++i)
                    resolve_node(node->data.block.statements[i], scope);
            }
            break;
        }

        case TOAD_NODE_FLOW:
            resolve_node(node->data.flow.value, scope);
            break;

        case TOAD_NODE_THROW:
            resolve_node(node->data.throw_stmt.value, scope);
            break;

        case TOAD_NODE_YIELD:
            resolve_node(node->data.yield_expr.value, scope);
            break;

        case TOAD_NODE_SWITCH:
            resolve_node(node->data.switch_stmt.value, scope);
            for (size_t i = 0; i < node->data.switch_stmt.case_count * 2; ++i)
                resolve_node(node->data.switch_stmt.cases[i], scope);
            resolve_node(node->data.switch_stmt.default_case, scope);
            break;

        case TOAD_NODE_TRY_CATCH: {
            resolve_node(node->data.try_catch.try_body, scope);
            if (node->data.try_catch.catch_body) {
                /* eval_control_node uses eval_begin_scope (non-slot scope). */
                slot_scope_t catch_scope = {
                    .parent = scope,
                    .has_slots = 0,
                    .is_function = 0
                };
                if (node->data.try_catch.catch_var)
                    scope_add_binding(&catch_scope, node->data.try_catch.catch_var);
                resolve_node(node->data.try_catch.catch_body, &catch_scope);
            }
            resolve_node(node->data.try_catch.finally_body, scope);
            break;
        }

        case TOAD_NODE_FUNCTION_DEFINITION:
        case TOAD_NODE_FUNCTION_EXPRESSION: {
            int is_gen = node->data.func_def.body &&
                         node->data.func_def.body->type == TOAD_NODE_BLOCK &&
                         node->data.func_def.body->data.block.is_generator;
            const char *self_name = node->type == TOAD_NODE_FUNCTION_DEFINITION
                ? node->data.func_def.name : NULL;
            resolve_function(node->data.func_def.arg_params,
                             node->data.func_def.arg_count,
                             node->data.func_def.body,
                             self_name, 0, is_gen, scope);
            break;
        }

        case TOAD_NODE_GENERATOR_FUNCTION:
            resolve_function(node->data.generator_def.arg_params,
                             node->data.generator_def.arg_count,
                             node->data.generator_def.body,
                             NULL, 0, 1, scope);
            break;

        case TOAD_NODE_CLASS_DEF: {
            toad_node_t *ctor = node->data.class_def.constructor;
            if (ctor && ctor->type == TOAD_NODE_FUNCTION_DEFINITION) {
                resolve_function(ctor->data.func_def.arg_params,
                                 ctor->data.func_def.arg_count,
                                 ctor->data.func_def.body,
                                 NULL, 1, 0, scope);
            } else {
                resolve_node(ctor, scope);
            }
            for (size_t i = 0; i < node->data.class_def.method_count; ++i)
                resolve_node(node->data.class_def.methods[i], scope);
            for (size_t i = 0; i < node->data.class_def.static_method_count; ++i)
                resolve_node(node->data.class_def.static_methods[i], scope);
            break;
        }

        case TOAD_NODE_METHOD: {
            int is_gen = node->data.method.body &&
                         node->data.method.body->type == TOAD_NODE_BLOCK &&
                         node->data.method.body->data.block.is_generator;
            resolve_function(node->data.method.arg_params,
                             node->data.method.arg_count,
                             node->data.method.body,
                             NULL, !node->data.method.is_static, is_gen, scope);
            break;
        }

        case TOAD_NODE_FIELD_DECL: {
            slot_scope_t init_scope = {
                .parent = scope,
                .has_slots = 0,
                .is_function = 1,
                .sealed = 1,
                .blocks_outer = 1
            };
            resolve_node(node->data.field_decl.initializer, &init_scope);
            break;
        }

        case TOAD_NODE_NEW:
            for (size_t i = 0; i < node->data.new_expr.arg_count; ++i)
                resolve_node(node->data.new_expr.args[i], scope);
            break;

        case TOAD_NODE_INSTANCEOF:
            resolve_node(node->data.instanceof_expr.object, scope);
            resolve_node(node->data.instanceof_expr.class_expr, scope);
            break;
    }
}

void toad_resolve_slots(toad_node_t *root) {
    if (!root) return;
    slot_scope_t root_scope = {
        .parent = NULL,
        .has_slots = 0,
        .is_function = 1,
        .sealed = 1,
        .blocks_outer = 1
    };
    resolve_node(root, &root_scope);
    toad_vm_compile_tree(root);
}
