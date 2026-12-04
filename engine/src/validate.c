#include <toad/engine.h>
#include <toad/detail/grammar_gen.h>
#include <stdbool.h>
#include <stdarg.h>
#include <string.h>
#include <stdio.h>

typedef struct validate_ctx_s {
    toad_parse_ctx_t *p_ctx;
    toad_env_t *env;
    mem_pool_t scratch;
    int loop_depth;
    int switch_depth;
    struct scope_s {
        char **vars;
        size_t count;
        size_t cap;
        struct scope_s *parent;
    } *scope;
} validate_ctx_t;

static void scope_push(validate_ctx_t *ctx) {
    struct scope_s *s = MEM_ALLOC(&ctx->scratch, struct scope_s);
    if (!s) return;
    s->vars = NULL;
    s->count = 0;
    s->cap = 0;
    s->parent = ctx->scope;
    ctx->scope = s;
}

static void scope_pop(validate_ctx_t *ctx) {
    if (!ctx->scope) return;
    struct scope_s *s = ctx->scope;
    ctx->scope = s->parent;
}

static char *safe_strdup(validate_ctx_t *ctx, const char *s) {
    if (!s) return NULL;
    size_t len = strlen(s);
    char *res = (char *)mem_alloc(&ctx->scratch, len + 1);
    if (res) memcpy(res, s, len + 1);
    return res;
}

static void scope_add(validate_ctx_t *ctx, const char *name) {
    if (!ctx || !ctx->scope || !name) return;
    struct scope_s *s = ctx->scope;
    for (size_t i = 0; i < s->count; ++i) {
        if (s->vars[i] && strcmp(s->vars[i], name) == 0) return; // Already in this scope
    }
    if (s->count >= s->cap) {
        size_t new_cap = s->cap == 0 ? 8 : s->cap * 2;
        char **new_vars = MEM_ALLOC_ARRAY(&ctx->scratch, char *, new_cap);
        if (!new_vars) return;
        if (s->vars && s->count > 0) {
            memcpy(new_vars, s->vars, s->count * sizeof(char *));
        }
        s->vars = new_vars;
        s->cap = new_cap;
    }
    s->vars[s->count++] = safe_strdup(ctx, name);
}

static bool scope_has(validate_ctx_t *ctx, const char *name) {
    if (!ctx || !name) return false;
    // 1. Check current scope stack
    struct scope_s *s = ctx->scope;
    while (s) {
        for (size_t i = 0; i < s->count; ++i) {
            if (s->vars[i] && strcmp(s->vars[i], name) == 0) return true;
        }
        s = s->parent;
    }
    // 2. Check environment (pre-defined global vars via hash table)
    if (ctx->env) {
        toad_env_t *e = ctx->env;
        while (e) {
            if (toad_env_has(e, name)) return true;
            // Also check functions
            toad_func_t *f = e->funcs;
            while (f) {
                if (f->name && strcmp(f->name, name) == 0) return true;
                f = f->next;
            }
            e = e->parent;
        }
    }
    return false;
}

static bool is_module_prefix(validate_ctx_t *ctx, const char *name) {
    if (!ctx || !ctx->env || !name) return false;
    /* Check env->modules for a matching module_name */
    toad_env_t *e = ctx->env;
    while (e) {
        for (size_t m = 0; m < e->module_count; ++m) {
            if (e->modules[m]->module_name &&
                strcmp(e->modules[m]->module_name, name) == 0)
                return true;
            /* Also check if any entry starts with "name." (e.g. "ta.sma") */
            size_t nlen = strlen(name);
            for (size_t i = 0; i < e->modules[m]->count; ++i) {
                const char *fn_name = e->modules[m]->entries[i].name;
                if (strncmp(fn_name, name, nlen) == 0 && fn_name[nlen] == '.')
                    return true;
            }
        }
        e = e->parent;
    }
    /* Also check if it's a known variable in scope (e.g. bound by import) */
    return scope_has(ctx, name);
}

static void report_error(validate_ctx_t *ctx, toad_node_t *node, const char *fmt, ...) {
    if (ctx->p_ctx->error) return;
    ctx->p_ctx->error = 1;
    va_list args;
    va_start(args, fmt);
    char msg[128];
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);
    snprintf(ctx->p_ctx->error_msg, sizeof(ctx->p_ctx->error_msg),
             "Validation error at line %d, col %d: %s", node->line, node->column, msg);
}

static void validate_node(validate_ctx_t *ctx, toad_node_t *node);

static void validate_bind_param_name(validate_ctx_t *ctx, toad_node_t *site, const char *name) {
    if (!ctx || !ctx->scope || !name) return;
    struct scope_s *s = ctx->scope;
    for (size_t j = 0; j < s->count; ++j) {
        if (s->vars[j] && strcmp(s->vars[j], name) == 0) {
            report_error(ctx, site, "Duplicate parameter '%s'", name);
            return;
        }
    }
    scope_add(ctx, name);
}

static void validate_param_pattern(validate_ctx_t *ctx, toad_node_t *arg) {
    if (!arg || ctx->p_ctx->error) return;
    switch (arg->type) {
        case TOAD_NODE_VARIABLE:
            validate_bind_param_name(ctx, arg, arg->data.variable.name);
            break;
        case TOAD_NODE_ASSIGNMENT:
            validate_node(ctx, arg->data.assignment.value);
            validate_bind_param_name(ctx, arg, arg->data.assignment.name);
            break;
        case TOAD_NODE_SPREAD:
            if (arg->data.spread.child && arg->data.spread.child->type == TOAD_NODE_VARIABLE) {
                validate_bind_param_name(ctx, arg, arg->data.spread.child->data.variable.name);
            } else {
                report_error(ctx, arg, "Rest parameter must be a variable name");
            }
            break;
        case TOAD_NODE_MEMBER_ACCESS:
            // Typed method parameter: name: Type
            if (arg->data.member_access.object &&
                arg->data.member_access.object->type == TOAD_NODE_VARIABLE) {
                validate_bind_param_name(ctx, arg,
                    arg->data.member_access.object->data.variable.name);
            }
            break;
        case TOAD_NODE_VECTOR:
            for (size_t i = 0; i < arg->data.vector.count; ++i) {
                toad_node_t *elem = arg->data.vector.elements[i];
                if (elem && elem->type == TOAD_NODE_NULL) continue;
                validate_param_pattern(ctx, elem);
            }
            break;
        case TOAD_NODE_MAP_LITERAL:
            for (size_t i = 0; i < arg->data.map_literal.count; ++i) {
                if (!arg->data.map_literal.keys[i]) {
                    toad_node_t *rest = arg->data.map_literal.values[i];
                    if (i + 1 != arg->data.map_literal.count ||
                        !rest || rest->type != TOAD_NODE_VARIABLE) {
                        report_error(ctx, arg, "Map rest pattern must be the last variable binding");
                        return;
                    }
                    validate_bind_param_name(ctx, rest, rest->data.variable.name);
                    continue;
                }
                validate_param_pattern(ctx, arg->data.map_literal.values[i]);
            }
            break;
        default:
            break;
    }
}

static void validate_destructuring_target(validate_ctx_t *ctx, toad_node_t *target) {
    if (!target || ctx->p_ctx->error) return;
    if (target->type == TOAD_NODE_VARIABLE) {
        scope_add(ctx, target->data.variable.name);
        return;
    }
    if (target->type == TOAD_NODE_NULL) {
        // Ignored slot in array destructuring: [a, null, ...rest]
        return;
    }
    if (target->type == TOAD_NODE_VECTOR) {
        for (size_t i = 0; i < target->data.vector.count; ++i) {
            toad_node_t *elem = target->data.vector.elements[i];
            if (!elem || elem->type == TOAD_NODE_NULL) continue;
            if (elem->type == TOAD_NODE_SPREAD) {
                if (i + 1 != target->data.vector.count) {
                    report_error(ctx, elem, "Rest element must be last in destructuring pattern");
                    return;
                }
                if (!elem->data.spread.child ||
                    elem->data.spread.child->type != TOAD_NODE_VARIABLE) {
                    report_error(ctx, elem, "Rest target must be a variable name");
                    return;
                }
                scope_add(ctx, elem->data.spread.child->data.variable.name);
            } else {
                validate_destructuring_target(ctx, elem);
            }
        }
        return;
    }
    if (target->type == TOAD_NODE_MAP_LITERAL) {
        for (size_t i = 0; i < target->data.map_literal.count; ++i) {
            toad_node_t *val = target->data.map_literal.values[i];
            if (!target->data.map_literal.keys[i]) {
                if (i + 1 != target->data.map_literal.count) {
                    report_error(ctx, target, "Rest element must be last in map destructuring target");
                    return;
                }
                if (!val || val->type != TOAD_NODE_VARIABLE) {
                    report_error(ctx, target, "Map rest target must be a variable name");
                    return;
                }
                scope_add(ctx, val->data.variable.name);
                continue;
            }
            if (!val) {
                report_error(ctx, target, "Invalid map destructuring target");
                return;
            }
            if (val->type == TOAD_NODE_ASSIGNMENT) {
                validate_node(ctx, val->data.assignment.value);
                scope_add(ctx, val->data.assignment.name);
            } else {
                validate_destructuring_target(ctx, val);
            }
        }
        return;
    }
    report_error(ctx, target, "Invalid destructuring assignment target");
}

static void validate_node(validate_ctx_t *ctx, toad_node_t *node) {
    if (!node || ctx->p_ctx->error) return;

    switch (node->type) {
        case TOAD_NODE_NUMBER:
        case TOAD_NODE_INTEGER:
        case TOAD_NODE_STRING:
        case TOAD_NODE_NULL:
        case TOAD_NODE_THIS:
        case TOAD_NODE_REST_PARAMETER:
            break;

        case TOAD_NODE_VARIABLE:
            if (!scope_has(ctx, node->data.variable.name)) {
                // Skip undefined variable errors to allow dynamic bindings
            }
            break;

        case TOAD_NODE_ASSIGNMENT:
        case TOAD_NODE_CONSTANT_DECL:
            validate_node(ctx, node->data.assignment.value);
            scope_add(ctx, node->data.assignment.name);
            break;

        case TOAD_NODE_DESTRUCTURING_ASSIGNMENT:
            validate_node(ctx, node->data.destructuring.value);
            validate_destructuring_target(ctx, node->data.destructuring.targets);
            break;

        case TOAD_NODE_BINARY_OP:
            validate_node(ctx, node->data.binary.left);
            validate_node(ctx, node->data.binary.right);
            if (node->data.binary.op == toad_TOKEN_PLUS ||
                node->data.binary.op == toad_TOKEN_MINUS ||
                node->data.binary.op == toad_TOKEN_MULTIPLY ||
                node->data.binary.op == toad_TOKEN_DIVIDE) {
                if ((node->data.binary.left && node->data.binary.left->type == TOAD_NODE_MAP_LITERAL) ||
                    (node->data.binary.right && node->data.binary.right->type == TOAD_NODE_MAP_LITERAL)) {
                    report_error(ctx, node, "Invalid operation on Map type");
                }
            }
            break;

        case TOAD_NODE_FUNCTION_EXPRESSION:
        case TOAD_NODE_FUNCTION_DEFINITION: {
            int saved_loop = ctx->loop_depth;
            int saved_switch = ctx->switch_depth;
            ctx->loop_depth = 0;
            ctx->switch_depth = 0;
            scope_push(ctx);
            for (size_t i = 0; i < node->data.func_def.arg_count; ++i) {
                validate_param_pattern(ctx, node->data.func_def.arg_params[i]);
            }
            validate_node(ctx, node->data.func_def.body);
            scope_pop(ctx);
            ctx->loop_depth = saved_loop;
            ctx->switch_depth = saved_switch;
            if (node->data.func_def.name) scope_add(ctx, node->data.func_def.name);
            break;
        }

        case TOAD_NODE_GENERATOR_FUNCTION: {
            int saved_loop = ctx->loop_depth;
            int saved_switch = ctx->switch_depth;
            ctx->loop_depth = 0;
            ctx->switch_depth = 0;
            scope_push(ctx);
            for (size_t i = 0; i < node->data.generator_def.arg_count; ++i) {
                validate_param_pattern(ctx, node->data.generator_def.arg_params[i]);
            }
            validate_node(ctx, node->data.generator_def.body);
            scope_pop(ctx);
            ctx->loop_depth = saved_loop;
            ctx->switch_depth = saved_switch;
            if (node->data.generator_def.name) scope_add(ctx, node->data.generator_def.name);
            break;
        }

        case TOAD_NODE_BLOCK:
            for (size_t i = 0; i < node->data.block.count; ++i) {
                validate_node(ctx, node->data.block.statements[i]);
            }
            break;

        case TOAD_NODE_IF:
            validate_node(ctx, node->data.if_stmt.condition);
            validate_node(ctx, node->data.if_stmt.if_branch);
            validate_node(ctx, node->data.if_stmt.else_branch);
            break;

        case TOAD_NODE_WHILE:
            validate_node(ctx, node->data.while_loop.condition);
            ctx->loop_depth++;
            validate_node(ctx, node->data.while_loop.body);
            ctx->loop_depth--;
            break;

        case TOAD_NODE_DO_WHILE:
            ctx->loop_depth++;
            validate_node(ctx, node->data.do_while.body);
            ctx->loop_depth--;
            validate_node(ctx, node->data.do_while.condition);
            break;

        case TOAD_NODE_FOR:
            scope_push(ctx);
            validate_node(ctx, node->data.for_loop.init);
            validate_node(ctx, node->data.for_loop.condition);
            validate_node(ctx, node->data.for_loop.post);
            ctx->loop_depth++;
            validate_node(ctx, node->data.for_loop.body);
            ctx->loop_depth--;
            scope_pop(ctx);
            break;

        case TOAD_NODE_FOR_IN:
            scope_push(ctx);
            validate_node(ctx, node->data.for_in.collection);
            scope_add(ctx, node->data.for_in.var_name);
            ctx->loop_depth++;
            validate_node(ctx, node->data.for_in.body);
            ctx->loop_depth--;
            scope_pop(ctx);
            break;

        case TOAD_NODE_SWITCH:
            validate_node(ctx, node->data.switch_stmt.value);
            ctx->switch_depth++;
            for (size_t i = 0; i < node->data.switch_stmt.case_count; ++i) {
                validate_node(ctx, node->data.switch_stmt.cases[i * 2]);
                validate_node(ctx, node->data.switch_stmt.cases[i * 2 + 1]);
            }
            validate_node(ctx, node->data.switch_stmt.default_case);
            ctx->switch_depth--;
            break;

        case TOAD_NODE_FLOW:
            if (node->data.flow.type == toad_TOKEN_BREAK) {
                if (ctx->loop_depth == 0 && ctx->switch_depth == 0) {
                    report_error(ctx, node, "'break' statement outside of loop or switch");
                }
            } else if (node->data.flow.type == toad_TOKEN_CONTINUE) {
                if (ctx->loop_depth == 0) {
                    report_error(ctx, node, "'continue' statement outside of loop");
                }
            } else if (node->data.flow.value) {
                validate_node(ctx, node->data.flow.value);
            }
            break;

        case TOAD_NODE_TRY_CATCH:
            validate_node(ctx, node->data.try_catch.try_body);
            scope_push(ctx);
            if (node->data.try_catch.catch_var) scope_add(ctx, node->data.try_catch.catch_var);
            validate_node(ctx, node->data.try_catch.catch_body);
            scope_pop(ctx);
            break;

        case TOAD_NODE_THROW:
            validate_node(ctx, node->data.throw_stmt.value);
            break;

        case TOAD_NODE_YIELD:
            validate_node(ctx, node->data.yield_expr.value);
            break;

        case TOAD_NODE_FUNCTION_CALL:
            for (size_t i = 0; i < node->data.function.arg_count; ++i) {
                validate_node(ctx, node->data.function.args[i]);
            }

            if (node->data.function.name && strcmp(node->data.function.name, "import") == 0 && node->data.function.arg_count == 1) {
                toad_node_t *arg = node->data.function.args[0];
                if (arg && arg->type == TOAD_NODE_STRING) {
                    char mod_name[64];
                    size_t mod_len = arg->data.string.value.len < 63 ? arg->data.string.value.len : 63;
                    memcpy(mod_name, arg->data.string.value.data, mod_len);
                    mod_name[mod_len] = '\0';
                    scope_add(ctx, mod_name);

                    if (ctx->env) {
                        toad_env_t *e = ctx->env;
                        while (e) {
                            for (size_t m = 0; m < e->module_count; ++m) {
                                for (size_t fi = 0; fi < e->modules[m]->count; ++fi) {
                                    const char *fn = e->modules[m]->entries[fi].name;
                                    const char *dot = strchr(fn, '.');
                                    if (dot) {
                                        char prefix[64];
                                        size_t plen = (size_t)(dot - fn);
                                        if (plen < 64) {
                                            memcpy(prefix, fn, plen);
                                            prefix[plen] = '\0';
                                            scope_add(ctx, prefix);
                                        }
                                    }
                                }
                            }
                            e = e->parent;
                        }
                    }
                }
            }
            break;

        case TOAD_NODE_MEMBER_CALL:
            if (node->data.member_call.object && node->data.member_call.object->type == TOAD_NODE_VARIABLE) {
                const char *obj_name = node->data.member_call.object->data.variable.name;
                if (!is_module_prefix(ctx, obj_name)) {
                    validate_node(ctx, node->data.member_call.object);
                }
            } else {
                validate_node(ctx, node->data.member_call.object);
            }
            for (size_t i = 0; i < node->data.member_call.arg_count; ++i) {
                validate_node(ctx, node->data.member_call.args[i]);
            }
            break;

        case TOAD_NODE_MEMBER_ACCESS:
            validate_node(ctx, node->data.member_access.object);
            break;

        case TOAD_NODE_MEMBER_SET:
            validate_node(ctx, node->data.member_set.object);
            validate_node(ctx, node->data.member_set.value);
            break;

        case TOAD_NODE_INDEX:
            validate_node(ctx, node->data.index_access.array);
            validate_node(ctx, node->data.index_access.index);
            break;

        case TOAD_NODE_SLICE:
            validate_node(ctx, node->data.slice.array);
            validate_node(ctx, node->data.slice.start);
            validate_node(ctx, node->data.slice.end);
            break;

        case TOAD_NODE_SPREAD:
            validate_node(ctx, node->data.spread.child);
            break;

        case TOAD_NODE_TEMPLATE_STRING:
            for (size_t i = 0; i < node->data.template_string.part_count; ++i) {
                validate_node(ctx, node->data.template_string.parts[i]);
            }
            break;

        case TOAD_NODE_VECTOR:
            for (size_t i = 0; i < node->data.vector.count; ++i) {
                validate_node(ctx, node->data.vector.elements[i]);
            }
            break;

        case TOAD_NODE_MAP_LITERAL:
            for (size_t i = 0; i < node->data.map_literal.count; ++i) {
                validate_node(ctx, node->data.map_literal.values[i]);
            }
            break;

        case TOAD_NODE_CLASS_DEF:
            if (node->data.class_def.name) scope_add(ctx, node->data.class_def.name);
            validate_node(ctx, node->data.class_def.constructor);
            for (size_t i = 0; i < node->data.class_def.method_count; ++i) {
                validate_node(ctx, node->data.class_def.methods[i]);
            }
            for (size_t i = 0; i < node->data.class_def.static_method_count; ++i) {
                validate_node(ctx, node->data.class_def.static_methods[i]);
            }
            break;

        case TOAD_NODE_METHOD: {
            int saved_loop = ctx->loop_depth;
            int saved_switch = ctx->switch_depth;
            ctx->loop_depth = 0;
            ctx->switch_depth = 0;
            scope_push(ctx);
            for (size_t i = 0; i < node->data.method.arg_count; ++i) {
                validate_param_pattern(ctx, node->data.method.arg_params[i]);
            }
            validate_node(ctx, node->data.method.body);
            scope_pop(ctx);
            ctx->loop_depth = saved_loop;
            ctx->switch_depth = saved_switch;
            break;
        }

        case TOAD_NODE_FIELD_DECL:
            validate_node(ctx, node->data.field_decl.initializer);
            break;

        case TOAD_NODE_NEW:
            for (size_t i = 0; i < node->data.new_expr.arg_count; ++i) {
                validate_node(ctx, node->data.new_expr.args[i]);
            }
            break;

        case TOAD_NODE_SUPER:
            for (size_t i = 0; i < node->data.super_expr.arg_count; ++i) {
                validate_node(ctx, node->data.super_expr.args[i]);
            }
            break;

        case TOAD_NODE_INSTANCEOF:
            validate_node(ctx, node->data.instanceof_expr.object);
            validate_node(ctx, node->data.instanceof_expr.class_expr);
            break;
    }
}

int toad_validate(toad_node_t *root, toad_env_t *env, char *error_msg, size_t msg_len) {
    if (!root) return 0;

    toad_parse_ctx_t p_ctx;
    memset(&p_ctx, 0, sizeof(p_ctx));

    validate_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.p_ctx = &p_ctx;
    ctx.env = env;
    ctx.scope = NULL;
    if (mem_init(&ctx.scratch, 4096) != 0) {
        if (error_msg && msg_len > 0) {
            snprintf(error_msg, msg_len, "Validation error: out of memory");
        }
        return 1;
    }

    scope_push(&ctx);
    validate_node(&ctx, root);
    scope_pop(&ctx);

    if (p_ctx.error) {
        if (error_msg && msg_len > 0) {
            size_t copy_len = strlen(p_ctx.error_msg);
            if (copy_len >= msg_len) copy_len = msg_len - 1;
            memcpy(error_msg, p_ctx.error_msg, copy_len);
            error_msg[copy_len] = '\0';
        }
        mem_destroy(&ctx.scratch);
        return 1;
    }
    mem_destroy(&ctx.scratch);
    return 0;
}
