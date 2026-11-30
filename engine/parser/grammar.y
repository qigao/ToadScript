/**
 * @file grammar.y
 * @brief engine-like Expression Parser Grammar (Lemon)
 */

%name toadParse
%token_prefix toad_TOKEN_
%token_type {toad_token_t}
%default_type {toad_node_t*}
%stack_size 1024

%extra_argument {toad_parse_ctx_t *ctx}

%include {
#include "lexer.h"
#include <toad/engine.h>
#include <toad/types.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>

static toad_node_t *toad_node_new(toad_parse_ctx_t *ctx, toad_node_type_t type) {
    return toad_node_create(ctx->arena, type);
}

static void toad_node_set_pos(toad_node_t *node, const toad_token_t *token) {
    if (node && token) {
        node->line = token->line;
        node->column = token->column;
    }
}

static void toad_node_copy_pos(toad_node_t *dst, const toad_node_t *src) {
    if (dst && src) {
        dst->line = src->line;
        dst->column = src->column;
    }
}

static char *toad_strdup(toad_parse_ctx_t *ctx, const char *s, size_t n) {
    char *d = (char*)mem_alloc(ctx->arena, n + 1);
    if (d) {
        memcpy(d, s, n);
        d[n] = '\0';
    }
    return d;
}

static char *toad_prefixed_name(toad_parse_ctx_t *ctx, const char *prefix,
                                  size_t prefix_len, const toad_token_t *name) {
    size_t len;
    char *d;
    if (!ctx || !prefix || !name) return NULL;
    len = prefix_len + 1 + name->length;
    d = (char*)mem_alloc(ctx->arena, len + 1);
    if (!d) return NULL;
    memcpy(d, prefix, prefix_len);
    d[prefix_len] = '.';
    memcpy(d + prefix_len + 1, name->start, name->length);
    d[len] = '\0';
    return d;
}

static vstr toad_unescape_to_arena(toad_parse_ctx_t *ctx, const char *s, size_t n) {
    char *d = (char*)mem_alloc(ctx->arena, n + 1);
    size_t len = 0;
    if (!d) return vstr_from_buf(NULL, 0);
    for (size_t i = 0; i < n; ++i) {
        if (s[i] == '\\' && i + 1 < n) {
            i++;
            switch (s[i]) {
                case 'n': d[len++] = '\n'; break;
                case 'r': d[len++] = '\r'; break;
                case 't': d[len++] = '\t'; break;
                case 'b': d[len++] = '\b'; break;
                case 'f': d[len++] = '\f'; break;
                case 'v': d[len++] = '\v'; break;
                case '\\': d[len++] = '\\'; break;
                case '"': d[len++] = '"'; break;
                case '\'': d[len++] = '\''; break;
                case '0': d[len++] = '\0'; break;
                default: d[len++] = s[i]; break;
            }
        } else {
            d[len++] = s[i];
        }
    }
    d[len] = '\0';
    return vstr_from_buf(d, len);
}

static void toad_record_parse_error(toad_parse_ctx_t *ctx, int fatal, const char *fmt, ...);

static char *toad_unescape_cstr(toad_parse_ctx_t *ctx, const char *s, size_t n) {
    vstr unescaped = toad_unescape_to_arena(ctx, s, n);
    return (char*)unescaped.data;
}

static int toad_arena_push_node(toad_parse_ctx_t *ctx, toad_node_t ***items,
                                size_t *count, toad_node_t *elem) {
    size_t old_count;
    if (!ctx || !items || !count) return 0;
    old_count = *count;
    if (old_count == 0) {
        toad_node_t **buf = (toad_node_t**)mem_alloc(ctx->arena, 4 * sizeof(toad_node_t*));
        if (!buf) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            return 0;
        }
        buf[0] = elem;
        *items = buf;
        *count = 1;
        return 1;
    }
    if (old_count >= 4 && (old_count & (old_count - 1)) == 0) {
        size_t new_cap = old_count * 2;
        if (new_cap < old_count || new_cap > SIZE_MAX / sizeof(toad_node_t*)) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            return 0;
        }
        toad_node_t **buf = (toad_node_t**)mem_alloc(ctx->arena, new_cap * sizeof(toad_node_t*));
        if (!buf) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            return 0;
        }
        if (*items) memcpy(buf, *items, old_count * sizeof(toad_node_t*));
        *items = buf;
    }
    (*items)[old_count] = elem;
    *count = old_count + 1;
    return 1;
}

static int toad_arena_push_map_entry(toad_parse_ctx_t *ctx, toad_node_t *map_node,
                                     char *key, toad_node_t *value) {
    size_t old_count;
    if (!ctx || !map_node) return 0;
    old_count = map_node->data.map_literal.count;
    if (old_count == 0) {
        char **keys = (char**)mem_alloc(ctx->arena, 4 * sizeof(char*));
        toad_node_t **vals = (toad_node_t**)mem_alloc(ctx->arena, 4 * sizeof(toad_node_t*));
        if (!keys || !vals) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            return 0;
        }
        keys[0] = key;
        vals[0] = value;
        map_node->data.map_literal.keys = keys;
        map_node->data.map_literal.values = vals;
        map_node->data.map_literal.count = 1;
        return 1;
    }
    if (old_count >= 4 && (old_count & (old_count - 1)) == 0) {
        size_t new_cap = old_count * 2;
        if (new_cap < old_count || new_cap > SIZE_MAX / sizeof(toad_node_t*)) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            return 0;
        }
        char **keys = (char**)mem_alloc(ctx->arena, new_cap * sizeof(char*));
        toad_node_t **vals = (toad_node_t**)mem_alloc(ctx->arena, new_cap * sizeof(toad_node_t*));
        if (!keys || !vals) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            return 0;
        }
        if (map_node->data.map_literal.keys) {
            memcpy(keys, map_node->data.map_literal.keys, old_count * sizeof(char*));
        }
        if (map_node->data.map_literal.values) {
            memcpy(vals, map_node->data.map_literal.values, old_count * sizeof(toad_node_t*));
        }
        map_node->data.map_literal.keys = keys;
        map_node->data.map_literal.values = vals;
    }
    map_node->data.map_literal.keys[old_count] = key;
    map_node->data.map_literal.values[old_count] = value;
    map_node->data.map_literal.count = old_count + 1;
    return 1;
}

static int toad_arena_push_switch_case(toad_parse_ctx_t *ctx, toad_node_t *sw,
                                       toad_node_t *case_val, toad_node_t *case_body) {
    size_t old_count;
    if (!ctx || !sw) return 0;
    old_count = sw->data.switch_stmt.case_count;
    if (old_count == 0) {
        toad_node_t **buf = (toad_node_t**)mem_alloc(ctx->arena, 8 * sizeof(toad_node_t*));
        if (!buf) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            return 0;
        }
        buf[0] = case_val;
        buf[1] = case_body;
        sw->data.switch_stmt.cases = buf;
        sw->data.switch_stmt.case_count = 1;
        return 1;
    }
    if (old_count >= 4 && (old_count & (old_count - 1)) == 0) {
        size_t new_cap = old_count * 2;
        if (new_cap < old_count || new_cap > SIZE_MAX / (2 * sizeof(toad_node_t*))) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            return 0;
        }
        toad_node_t **buf =
            (toad_node_t**)mem_alloc(ctx->arena, new_cap * 2 * sizeof(toad_node_t*));
        if (!buf) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            return 0;
        }
        if (sw->data.switch_stmt.cases) {
            memcpy(buf, sw->data.switch_stmt.cases, old_count * 2 * sizeof(toad_node_t*));
        }
        sw->data.switch_stmt.cases = buf;
    }
    sw->data.switch_stmt.cases[old_count * 2] = case_val;
    sw->data.switch_stmt.cases[old_count * 2 + 1] = case_body;
    sw->data.switch_stmt.case_count = old_count + 1;
    return 1;
}

static void toad_record_parse_error(toad_parse_ctx_t *ctx, int fatal, const char *fmt, ...) {
    va_list args;

    if (!ctx) return;

    ctx->error = 1;
    if (fatal) ctx->fatal_error = 1;
    if (ctx->error_msg[0] != '\0') return;

    va_start(args, fmt);
    vsnprintf(ctx->error_msg, sizeof(ctx->error_msg), fmt, args);
    va_end(args);
}

static toad_node_t *toad_make_empty_block(toad_parse_ctx_t *ctx, const toad_token_t *token) {
    toad_node_t *block = toad_node_new(ctx, TOAD_NODE_BLOCK);
    if (!block) return NULL;
    block->data.block.count = 0;
    block->data.block.statements = NULL;
    toad_node_set_pos(block, token);
    return block;
}

toad_node_t *toad_fold_binary(toad_parse_ctx_t *ctx, int op, toad_node_t *left, toad_node_t *right);
toad_node_t *toad_fold_unary(toad_parse_ctx_t *ctx, int op, toad_node_t *child);
toad_node_t *toad_fold_if(toad_parse_ctx_t *ctx, toad_node_t *cond, toad_node_t *if_branch, toad_node_t *else_branch);

static int toad_is_valid_param_node(const toad_node_t *node) {
    if (!node) return 0;
    return node->type == TOAD_NODE_VARIABLE ||
           node->type == TOAD_NODE_VECTOR ||
           node->type == TOAD_NODE_MAP_LITERAL ||
           node->type == TOAD_NODE_SPREAD ||
           node->type == TOAD_NODE_ASSIGNMENT;
}

static int toad_validate_param_list(toad_parse_ctx_t *ctx, toad_node_t **params,
                                      size_t count, const char *error_msg) {
    for (size_t i = 0; i < count; ++i) {
        toad_node_t *param = params[i];
        if (!toad_is_valid_param_node(param)) {
            toad_record_parse_error(ctx, 1, "%s", error_msg);
            return 0;
        }
        if (param->type == TOAD_NODE_SPREAD && i + 1 != count) {
            toad_record_parse_error(ctx, 1, "%s", error_msg);
            return 0;
        }
    }
    return 1;
}

static toad_node_t *toad_wrap_implicit_return(toad_parse_ctx_t *ctx, toad_node_t *body,
                                                  int flow_type) {
    if (!body || body->type == TOAD_NODE_BLOCK) return body;

    toad_node_t *ret = toad_node_new(ctx, TOAD_NODE_FLOW);
    toad_node_t *blk = toad_node_new(ctx, TOAD_NODE_BLOCK);
    if (!ret || !blk) return NULL;

    ret->data.flow.type = flow_type;
    ret->data.flow.value = body;
    toad_node_copy_pos(ret, body);

    blk->data.block.count = 1;
    blk->data.block.statements = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
    if (!blk->data.block.statements) return NULL;
    blk->data.block.statements[0] = ret;
    toad_node_copy_pos(blk, body);
    return blk;
}

static toad_node_t *toad_make_function_node(toad_parse_ctx_t *ctx, toad_node_type_t type,
                                                char *name, toad_node_t **params,
                                                size_t param_count, toad_node_t *body,
                                                const toad_token_t *token,
                                                int wrap_implicit_return,
                                                int implicit_return_flow_type) {
    toad_node_t *node = toad_node_new(ctx, type);
    if (!node) return NULL;

    node->data.func_def.name = name;
    node->data.func_def.arg_count = param_count;
    node->data.func_def.arg_params = NULL;
    if (param_count > 0) {
        node->data.func_def.arg_params =
            (toad_node_t**)mem_alloc(ctx->arena, param_count * sizeof(toad_node_t*));
        if (!node->data.func_def.arg_params) return NULL;
        for (size_t i = 0; i < param_count; ++i) {
            node->data.func_def.arg_params[i] = params[i];
        }
    }

    node->data.func_def.body =
        wrap_implicit_return ? toad_wrap_implicit_return(ctx, body, implicit_return_flow_type)
                             : body;
    if (!node->data.func_def.body) return NULL;
    toad_node_set_pos(node, token);
    return node;
}

static toad_node_t *toad_make_unary_call(toad_parse_ctx_t *ctx, const char *name,
                                             toad_node_t *arg,
                                             const toad_token_t *token) {
    toad_node_t *node = toad_node_new(ctx, TOAD_NODE_FUNCTION_CALL);
    if (!node || !name || !arg) return NULL;

    node->data.function.name = toad_strdup(ctx, name, strlen(name));
    node->data.function.arg_count = 1;
    node->data.function.args = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
    if (!node->data.function.args) return NULL;
    node->data.function.args[0] = arg;
    toad_node_set_pos(node, token);
    return node;
}

static toad_node_t *toad_make_raw_string_node(toad_parse_ctx_t *ctx, const char *data,
                                                  size_t len, const toad_token_t *token) {
    toad_node_t *node = toad_node_new(ctx, TOAD_NODE_STRING);
    char *buf;
    if (!node) return NULL;
    buf = (char*)mem_alloc(ctx->arena, len + 1);
    if (!buf) return NULL;
    if (len > 0 && data) memcpy(buf, data, len);
    buf[len] = '\0';
    node->data.string.value = vstr_from_buf(buf, len);
    toad_node_set_pos(node, token);
    return node;
}

static toad_node_t *toad_make_regex_literal(toad_parse_ctx_t *ctx,
                                                const toad_token_t *token) {
    const char *p;
    const char *body_start;
    const char *body_end = NULL;
    char *pattern = NULL;
    size_t pattern_len = 0;
    size_t pattern_cap;
    toad_node_t *call;
    toad_node_t *pattern_arg;
    toad_node_t *flags_arg;
    size_t argc = 1;
    int in_class = 0;

    if (!ctx || !token || !token->start || token->length < 2) return NULL;

    body_start = token->start + 1;
    p = body_start;
    pattern_cap = token->length + 1;
    pattern = (char*)mem_alloc(ctx->arena, pattern_cap);
    if (!pattern) return NULL;

    while (p < token->start + token->length) {
        char c = *p;
        if (c == '\\' && p + 1 < token->start + token->length) {
            if (p[1] == '/') {
                pattern[pattern_len++] = '/';
                p += 2;
                continue;
            }
            pattern[pattern_len++] = *p++;
            pattern[pattern_len++] = *p++;
            continue;
        }
        if (c == '[') {
            in_class = 1;
            pattern[pattern_len++] = *p++;
            continue;
        }
        if (c == ']' && in_class) {
            in_class = 0;
            pattern[pattern_len++] = *p++;
            continue;
        }
        if (c == '/' && !in_class) {
            body_end = p;
            ++p;
            break;
        }
        pattern[pattern_len++] = *p++;
    }
    if (!body_end) {
        toad_record_parse_error(ctx, 1, "Invalid regex literal");
        return NULL;
    }
    pattern[pattern_len] = '\0';

    pattern_arg = toad_make_raw_string_node(ctx, pattern, pattern_len, token);
    if (!pattern_arg) return NULL;

    call = toad_node_new(ctx, TOAD_NODE_FUNCTION_CALL);
    if (!call) return NULL;
    call->data.function.name = toad_strdup(ctx, "RegExp", 6);

    if ((size_t)(token->start + token->length - p) > 0) argc = 2;
    call->data.function.arg_count = argc;
    call->data.function.args =
        (toad_node_t**)mem_alloc(ctx->arena, argc * sizeof(toad_node_t*));
    if (!call->data.function.args) return NULL;
    call->data.function.args[0] = pattern_arg;

    if (argc == 2) {
        flags_arg = toad_make_raw_string_node(ctx, p,
            (size_t)(token->start + token->length - p), token);
        if (!flags_arg) return NULL;
        call->data.function.args[1] = flags_arg;
    }

    toad_node_set_pos(call, token);
    return call;
}

static toad_node_t *toad_copy_variable(toad_parse_ctx_t *ctx, const toad_node_t *node) {
    toad_node_t *copy = toad_node_new(ctx, TOAD_NODE_VARIABLE);
    if (!copy || !node || !node->data.variable.name) return NULL;
    copy->data.variable.name =
        toad_strdup(ctx, node->data.variable.name, strlen(node->data.variable.name));
    toad_node_copy_pos(copy, node);
    return copy;
}

static toad_node_t *toad_make_type_name(toad_parse_ctx_t *ctx, const char *name,
                                            size_t len, const toad_token_t *token) {
    toad_node_t *node = toad_node_new(ctx, TOAD_NODE_VARIABLE);
    if (!node || !name) return NULL;
    node->data.variable.name = toad_strdup(ctx, name, len);
    toad_node_set_pos(node, token);
    return node;
}

static toad_node_t *toad_copy_compound_receiver(toad_parse_ctx_t *ctx, const toad_node_t *node) {
    if (!ctx || !node) return NULL;
    if (node->type == TOAD_NODE_VARIABLE) {
        return toad_copy_variable(ctx, node);
    }
    if (node->type == TOAD_NODE_THIS) {
        toad_node_t *copy = toad_node_new(ctx, TOAD_NODE_THIS);
        if (copy) toad_node_copy_pos(copy, node);
        return copy;
    }
    return NULL;
}

static toad_node_t *toad_make_compound_assign(toad_parse_ctx_t *ctx, toad_node_t *target,
                                                  int op, toad_node_t *value,
                                                  const toad_token_t *token) {
    toad_node_t *expr = NULL;
    toad_node_t *assign = NULL;

    if (!target || !value) {
        toad_record_parse_error(ctx, 1, "Invalid assignment target");
        return NULL;
    }

    if (target->type == TOAD_NODE_VARIABLE) {
        toad_node_t *lhs_copy = toad_copy_variable(ctx, target);
        if (!lhs_copy) return NULL;

        expr = toad_node_new(ctx, TOAD_NODE_BINARY_OP);
        if (!expr) return NULL;
        expr->data.binary.op = op;
        expr->data.binary.left = lhs_copy;
        expr->data.binary.right = value;
        toad_node_set_pos(expr, token);

        assign = toad_node_new(ctx, TOAD_NODE_ASSIGNMENT);
        if (!assign) return NULL;
        assign->data.assignment.name =
            toad_strdup(ctx, target->data.variable.name, strlen(target->data.variable.name));
        assign->data.assignment.value = expr;
        toad_node_set_pos(assign, token);
        return assign;
    }

    if (target->type == TOAD_NODE_MEMBER_ACCESS &&
        !target->data.member_access.optional &&
        target->data.member_access.object &&
        target->data.member_access.member) {
        toad_node_t *recv_copy = toad_copy_compound_receiver(ctx, target->data.member_access.object);
        if (!recv_copy) {
            toad_record_parse_error(ctx, 1, "Invalid compound assignment receiver");
            return NULL;
        }
        toad_node_t *read_member = toad_node_new(ctx, TOAD_NODE_MEMBER_ACCESS);
        if (!read_member) return NULL;
        read_member->data.member_access.object = recv_copy;
        read_member->data.member_access.member =
            toad_strdup(ctx, target->data.member_access.member,
                        strlen(target->data.member_access.member));
        read_member->data.member_access.optional = 0;
        toad_node_copy_pos(read_member, target);

        expr = toad_node_new(ctx, TOAD_NODE_BINARY_OP);
        if (!expr) return NULL;
        expr->data.binary.op = op;
        expr->data.binary.left = read_member;
        expr->data.binary.right = value;
        toad_node_set_pos(expr, token);

        assign = toad_node_new(ctx, TOAD_NODE_MEMBER_SET);
        if (!assign) return NULL;
        assign->data.member_set.object = target->data.member_access.object;
        assign->data.member_set.member =
            toad_strdup(ctx, target->data.member_access.member,
                        strlen(target->data.member_access.member));
        assign->data.member_set.value = expr;
        toad_node_set_pos(assign, token);
        return assign;
    }

    toad_record_parse_error(ctx, 1, "Invalid assignment target");
    return NULL;
}

static int toad_apply_access_modifier(toad_parse_ctx_t *ctx, int *slot, int level) {
    if (!slot) return 0;
    if (*slot != -1) {
        toad_record_parse_error(ctx, 1, "Duplicate or conflicting access modifier");
        return 0;
    }
    *slot = level;
    return 1;
}

static int toad_apply_flag_modifier(toad_parse_ctx_t *ctx, int *slot, const char *name) {
    if (!slot) return 0;
    if (*slot != 0) {
        toad_record_parse_error(ctx, 1, "Duplicate '%s' modifier", name);
        return 0;
    }
    *slot = 1;
    return 1;
}

static void toad_finalize_member_access(toad_node_t *member) {
    if (!member) return;
    if (member->type == TOAD_NODE_METHOD && member->data.method.access_level < 0) {
        member->data.method.access_level = TOAD_ACCESS_PUBLIC;
    } else if (member->type == TOAD_NODE_FIELD_DECL && member->data.field_decl.access_level < 0) {
        member->data.field_decl.access_level = TOAD_ACCESS_PUBLIC;
    }
}

static void toad_init_class_def(toad_node_t *node) {
    if (!node) return;
    node->data.class_def.name = NULL;
    node->data.class_def.parent_name = NULL;
    node->data.class_def.interface_names = NULL;
    node->data.class_def.interface_count = 0;
    node->data.class_def.is_abstract = 0;
    node->data.class_def.is_interface = 0;
    node->data.class_def.is_final = 0;
}

static void toad_set_class_interfaces(toad_parse_ctx_t *ctx,
                                        toad_node_t *node,
                                        toad_node_t *interfaces) {
    if (!ctx || !node || !interfaces || interfaces->type != TOAD_NODE_VECTOR) return;
    size_t count = interfaces->data.vector.count;
    node->data.class_def.interface_names = NULL;
    node->data.class_def.interface_count = 0;
    if (count == 0) return;

    char **names = (char **)mem_alloc(ctx->arena, count * sizeof(char *));
    if (!names) return;
    for (size_t i = 0; i < count; ++i) {
        toad_node_t *entry = interfaces->data.vector.elements[i];
        names[i] = (entry && entry->type == TOAD_NODE_VARIABLE)
            ? entry->data.variable.name
            : NULL;
    }
    node->data.class_def.interface_names = names;
    node->data.class_def.interface_count = count;
}

}

%token SPREAD.
%token ASYNC.
%token AWAIT.
%token REGEX.
%token STRUCT.
// TODO: 协程语法暂时禁用，存在 16 个解析冲突
// %token YIELD.
// %token FUNC_GENERATOR.

// OOP tokens
%token CLASS.
%token CONSTRUCTOR.
%token THIS.
%token STATIC.
%token EXTENDS.
%token IMPLEMENTS.
%token INTERFACE.
%token SUPER.
%token NEW.
%token INSTANCEOF.
%token ABSTRACT.
%token OVERRIDE.
%token FINAL.
%token PUBLIC.
%token PROTECTED.
%token PRIVATE.

// Precedence (lowest to highest)
%left SEMICOLON.
%left RETURN BREAK CONTINUE FUNC MAP STRUCT TRY CATCH THROW. // Low precedence for flow control
%right EQUAL ASSIGN_ADD ASSIGN_SUB ASSIGN_MUL ASSIGN_DIV.
%right ARROW.
%right QUESTION. // Ternary operator
%nonassoc LOWER_THAN_ELSE.
%nonassoc ELSE ELIF.
%left PIPE. // Pipe operator |> (lower than logical/comparison/arithmetic, above assignment)
%left OR.
%left AND.
%left EQ NE.
%left INSTANCEOF. // instanceof operator (same level as equality)
%left LT LE GT GE.
%left PLUS MINUS.
%left MULTIPLY DIVIDE MOD.
%right POWER.
%right NOT AWAIT.
%left MEMBER_PREC. // Between NOT and LPAREN: lets MEMBER_ACCESS reduce for operators but shift for LPAREN
%left LPAREN LBRACKET DOT QUESTION_DOT. // High precedence for function calls, indexing, and member access

%start_symbol start

// Start Symbol
start ::= block_content(E). {
    ctx->root = E;
}

// Block Content (Handles optional trailing semicolon and empty blocks)
block_content(A) ::= . {
    A = toad_node_new(ctx, TOAD_NODE_BLOCK);
    if (A) {
        A->data.block.count = 0;
        A->data.block.statements = NULL;
    }
}

block_content(A) ::= stmts(S). {
    A = S;
}

// Statements and Blocks
stmt(A) ::= expr(E) SEMICOLON. { A = E; }
stmt(A) ::= expr(E). [LOWER_THAN_ELSE] { A = E; }
stmt(A) ::= SEMICOLON(OP). {
    A = toad_make_empty_block(ctx, &OP);
}
stmt(A) ::= error SEMICOLON(OP). {
    A = toad_make_empty_block(ctx, &OP);
}

block(A) ::= LBRACE block_content(B) RBRACE. {
    A = B;
}

block(A) ::= LBRACE error RBRACE(OP). {
    A = toad_make_empty_block(ctx, &OP);
}

stmts(A) ::= stmt(S). {
    if (!S) {
        A = NULL;
    } else {
        A = toad_node_new(ctx, TOAD_NODE_BLOCK);
        if (A) {
            A->data.block.count = 0;
            A->data.block.statements = NULL;
            if (!(S->type == TOAD_NODE_BLOCK && S->data.block.count == 0)) {
                if (!toad_arena_push_node(ctx, &A->data.block.statements, &A->data.block.count, S)) {
                    A = NULL;
                }
            }
            toad_node_copy_pos(A, S);
        }
    }
}

stmts(A) ::= stmts(L) stmt(R). {
    A = L;
    if (!L || !R) {
        A = NULL;
    } else if (R->type == TOAD_NODE_BLOCK && R->data.block.count == 0) {
        // Skip empty statement
    } else if (!toad_arena_push_node(ctx, &A->data.block.statements, &A->data.block.count, R)) {
        A = NULL;
    }
}

// Control Flow
expr(A) ::= block(B). {
    A = B;
}

expr(A) ::= IF(OP) LPAREN expr(C) RPAREN expr(T) ELSE expr(E). {
    A = toad_fold_if(ctx, C, T, E);
    toad_node_set_pos(A, &OP);
}

expr(A) ::= IF(OP) LPAREN expr(C) RPAREN expr(T). [LOWER_THAN_ELSE] {
    A = toad_fold_if(ctx, C, T, NULL);
    toad_node_set_pos(A, &OP);
}

expr(A) ::= IF(OP) LPAREN expr(C) RPAREN expr(T) elif_clause(E). {
    A = toad_fold_if(ctx, C, T, E);
    toad_node_set_pos(A, &OP);
}

elif_clause(A) ::= ELIF(OP) LPAREN expr(C) RPAREN expr(T). {
    A = toad_fold_if(ctx, C, T, NULL);
    toad_node_set_pos(A, &OP);
}
elif_clause(A) ::= ELIF(OP) LPAREN expr(C) RPAREN expr(T) ELSE expr(E). {
    A = toad_fold_if(ctx, C, T, E);
    toad_node_set_pos(A, &OP);
}
elif_clause(A) ::= ELIF(OP) LPAREN expr(C) RPAREN expr(T) elif_clause(E). {
    A = toad_fold_if(ctx, C, T, E);
    toad_node_set_pos(A, &OP);
}

// Ternary operator: cond ? then : else
expr(A) ::= expr(C) QUESTION(OP) expr(T) COLON expr(E). [QUESTION] {
    A = toad_fold_if(ctx, C, T, E);
    toad_node_set_pos(A, &OP);
}

expr(A) ::= WHILE(OP) LPAREN expr(C) RPAREN expr(B). {
    A = toad_node_new(ctx, TOAD_NODE_WHILE);
    if (A) {
        A->data.while_loop.condition = C;
        A->data.while_loop.body = B;
        toad_node_set_pos(A, &OP);
    }
}

for_expr_opt(A) ::= . { A = NULL; }
for_expr_opt(A) ::= expr(E). { A = E; }

expr(A) ::= FOR(OP) LPAREN for_expr_opt(I) SEMICOLON for_expr_opt(C) SEMICOLON for_expr_opt(P) RPAREN expr(B). {
    A = toad_node_new(ctx, TOAD_NODE_FOR);
    if (A) {
        A->data.for_loop.init = I;
        A->data.for_loop.condition = C;
        A->data.for_loop.post = P;
        A->data.for_loop.body = B;
        toad_node_set_pos(A, &OP);
    }
}

// For-in loop: for (x in collection) { ... } and for (var x in collection) { ... }
expr(A) ::= FOR(OP) LPAREN VARIABLE(V) IN expr(C) RPAREN expr(B). {
    A = toad_node_new(ctx, TOAD_NODE_FOR_IN);
    if (A) {
        A->data.for_in.var_name = toad_strdup(ctx, V.start, V.length);
        A->data.for_in.collection = C;
        A->data.for_in.body = B;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= FOR(OP) LPAREN VAR VARIABLE(V) IN expr(C) RPAREN expr(B). {
    A = toad_node_new(ctx, TOAD_NODE_FOR_IN);
    if (A) {
        A->data.for_in.var_name = toad_strdup(ctx, V.start, V.length);
        A->data.for_in.collection = C;
        A->data.for_in.body = B;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= DO(OP) expr(B) WHILE LPAREN expr(C) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_DO_WHILE);
    if (A) {
        A->data.do_while.body = B;
        A->data.do_while.condition = C;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= SWITCH(OP) LPAREN expr(V) RPAREN LBRACE switch_cases(C) RBRACE. {
    A = toad_node_new(ctx, TOAD_NODE_SWITCH);
    if (A && C) {
        A->data.switch_stmt.value = V;
        A->data.switch_stmt.cases = C->data.switch_stmt.cases;
        A->data.switch_stmt.case_count = C->data.switch_stmt.case_count;
        A->data.switch_stmt.default_case = C->data.switch_stmt.default_case;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

switch_cases(A) ::= . {
    A = toad_node_new(ctx, TOAD_NODE_SWITCH);
    if (A) {
        A->data.switch_stmt.cases = NULL;
        A->data.switch_stmt.case_count = 0;
        A->data.switch_stmt.default_case = NULL;
    }
}

switch_cases(A) ::= switch_cases(L) CASE expr(V) COLON block_content(B). {
    A = L;
    if (!A || !toad_arena_push_switch_case(ctx, A, V, B)) {
        A = NULL;
    }
}

switch_cases(A) ::= switch_cases(L) DEFAULT COLON block_content(B). {
    A = L;
    if (A) {
        A->data.switch_stmt.default_case = B;
    }
}

expr(A) ::= BREAK(OP). {
    A = toad_node_new(ctx, TOAD_NODE_FLOW);
    if (A) {
        A->data.flow.type = toad_TOKEN_BREAK;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= CONTINUE(OP). {
    A = toad_node_new(ctx, TOAD_NODE_FLOW);
    if (A) {
        A->data.flow.type = toad_TOKEN_CONTINUE;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= RETURN(OP) expr(V). {
    A = toad_node_new(ctx, TOAD_NODE_FLOW);
    if (A) {
        A->data.flow.type = toad_TOKEN_RETURN;
        A->data.flow.value = V;
        toad_node_set_pos(A, &OP);
    }
}

stmt(A) ::= RETURN(OP) SEMICOLON. {
    A = toad_node_new(ctx, TOAD_NODE_FLOW);
    if (A) {
        A->data.flow.type = toad_TOKEN_RETURN;
        A->data.flow.value = NULL;
        toad_node_set_pos(A, &OP);
    }
}

// throw expression
expr(A) ::= THROW(OP) expr(V). {
    A = toad_node_new(ctx, TOAD_NODE_THROW);
    if (A) {
        A->data.throw_stmt.value = V;
        toad_node_set_pos(A, &OP);
    }
}

// try { ... } catch (e) { ... }
expr(A) ::= TRY(OP) block(T) CATCH LPAREN VARIABLE(V) RPAREN block(C). {
    A = toad_node_new(ctx, TOAD_NODE_TRY_CATCH);
    if (A) {
        A->data.try_catch.try_body = T;
        A->data.try_catch.catch_var = toad_strdup(ctx, V.start, V.length);
        A->data.try_catch.catch_body = C;
        toad_node_set_pos(A, &OP);
    }
}

// try { ... } catch { ... } (no variable binding)
expr(A) ::= TRY(OP) block(T) CATCH block(C). {
    A = toad_node_new(ctx, TOAD_NODE_TRY_CATCH);
    if (A) {
        A->data.try_catch.try_body = T;
        A->data.try_catch.catch_var = NULL;
        A->data.try_catch.catch_body = C;
        toad_node_set_pos(A, &OP);
    }
}

// Function Definition (Go-like)
async_opt ::= .
async_opt ::= ASYNC.

func_def(A) ::= async_opt FUNC(OP) VARIABLE(Name) LPAREN expr(Arg) RPAREN block(Body). {
    toad_node_t *params[1] = {Arg};
    if (!toad_validate_param_list(ctx, params, 1, "Invalid function parameter pattern")) {
        A = NULL;
    } else {
        A = toad_make_function_node(ctx, TOAD_NODE_FUNCTION_DEFINITION,
                                      toad_strdup(ctx, Name.start, Name.length),
                                      params, 1, Body, &OP, 0, 0);
    }
}

func_def(A) ::= async_opt FUNC(OP) VARIABLE(Name) LPAREN expr_list_2plus(Args) RPAREN block(Body). {
    if (!toad_validate_param_list(ctx, Args->data.function.args, Args->data.function.arg_count,
                                    "Invalid function parameter pattern")) {
        A = NULL;
    } else {
        A = toad_make_function_node(ctx, TOAD_NODE_FUNCTION_DEFINITION,
                                      toad_strdup(ctx, Name.start, Name.length),
                                      Args->data.function.args, Args->data.function.arg_count,
                                      Body, &OP, 0, 0);
    }
}

func_def(A) ::= async_opt FUNC(OP) VARIABLE(Name) LPAREN RPAREN block(Body). {
    A = toad_make_function_node(ctx, TOAD_NODE_FUNCTION_DEFINITION,
                                  toad_strdup(ctx, Name.start, Name.length),
                                  NULL, 0, Body, &OP, 0, 0);
}

// Anonymous function expressions: func(params) { body }  (no name → first-class value)
expr(A) ::= async_opt FUNC(OP) LPAREN RPAREN block(Body). {
    A = toad_make_function_node(ctx, TOAD_NODE_FUNCTION_EXPRESSION,
                                  NULL, NULL, 0, Body, &OP, 0, 0);
}

expr(A) ::= async_opt FUNC(OP) LPAREN expr(Arg) RPAREN block(Body). {
    toad_node_t *params[1] = {Arg};
    if (!toad_validate_param_list(ctx, params, 1, "Invalid function parameter pattern")) {
        A = NULL;
    } else {
        A = toad_make_function_node(ctx, TOAD_NODE_FUNCTION_EXPRESSION,
                                      NULL, params, 1, Body, &OP, 0, 0);
    }
}

expr(A) ::= async_opt FUNC(OP) LPAREN expr_list_2plus(Args) RPAREN block(Body). {
    if (!toad_validate_param_list(ctx, Args->data.function.args, Args->data.function.arg_count,
                                    "Invalid function parameter pattern")) {
        A = NULL;
    } else {
        A = toad_make_function_node(ctx, TOAD_NODE_FUNCTION_EXPRESSION,
                                      NULL, Args->data.function.args,
                                      Args->data.function.arg_count, Body, &OP, 0, 0);
    }
}

// Arrow functions
expr(A) ::= expr(E) ARROW(OP) expr(B). {
    toad_node_t *params[1] = {E};
    if (!B || !toad_validate_param_list(ctx, params, 1, "Invalid arrow function parameter pattern")) {
        A = NULL;
    } else {
        A = toad_make_function_node(ctx, TOAD_NODE_FUNCTION_EXPRESSION,
                                      NULL, params, 1, B, &OP, 1, toad_TOKEN_RETURN);
    }
}

expr(A) ::= LPAREN expr_list_2plus(Args) RPAREN ARROW(OP) expr(B). [ARROW] {
    if (!Args || !B) {
        A = NULL;
    } else if (!toad_validate_param_list(ctx, Args->data.function.args,
                                           Args->data.function.arg_count,
                                           "Invalid arrow function parameter pattern")) {
        A = NULL;
    } else {
        A = toad_make_function_node(ctx, TOAD_NODE_FUNCTION_EXPRESSION,
                                      NULL, Args->data.function.args,
                                      Args->data.function.arg_count, B, &OP, 1, toad_TOKEN_RETURN);
    }
}

expr(A) ::= LPAREN RPAREN ARROW(OP) expr(B). [ARROW] {
    if (!B) {
        A = NULL;
    } else {
        A = toad_make_function_node(ctx, TOAD_NODE_FUNCTION_EXPRESSION,
                                      NULL, NULL, 0, B, &OP, 1, toad_TOKEN_RETURN);
    }
}

expr(A) ::= func_def(F). { A = F; }

// TODO: 协程语法规则暂时禁用，存在解析冲突需要解决
/*
// Generator Function Definition: func* name(params) { ... }
func_def(A) ::= FUNC_GENERATOR(OP) VARIABLE(Name) LPAREN expr(Arg) RPAREN block(Body). {
    toad_node_t *params[1] = {Arg};
    if (!toad_validate_param_list(ctx, params, 1, "Invalid generator parameter pattern")) {
        A = NULL;
    } else {
        A = toad_node_new(ctx, TOAD_NODE_GENERATOR_FUNCTION);
        if (A) {
            A->data.generator_def.name = toad_strdup(ctx, Name.start, Name.length);
            A->data.generator_def.arg_params = mem_alloc(ctx->arena, sizeof(toad_node_t*));
            if (A->data.generator_def.arg_params) {
                A->data.generator_def.arg_params[0] = params[0];
            }
            A->data.generator_def.arg_count = 1;
            A->data.generator_def.body = Body;
            toad_node_set_pos(A, &OP);
        }
    }
}

func_def(A) ::= FUNC_GENERATOR(OP) VARIABLE(Name) LPAREN expr_list_2plus(Args) RPAREN block(Body). {
    if (!toad_validate_param_list(ctx, Args->data.function.args, Args->data.function.arg_count,
                                    "Invalid generator parameter pattern")) {
        A = NULL;
    } else {
        A = toad_node_new(ctx, TOAD_NODE_GENERATOR_FUNCTION);
        if (A) {
            A->data.generator_def.name = toad_strdup(ctx, Name.start, Name.length);
            A->data.generator_def.arg_params = Args->data.function.args;
            A->data.generator_def.arg_count = Args->data.function.arg_count;
            A->data.generator_def.body = Body;
            toad_node_set_pos(A, &OP);
        }
    }
}

func_def(A) ::= FUNC_GENERATOR(OP) VARIABLE(Name) LPAREN RPAREN block(Body). {
    A = toad_node_new(ctx, TOAD_NODE_GENERATOR_FUNCTION);
    if (A) {
        A->data.generator_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.generator_def.arg_params = NULL;
        A->data.generator_def.arg_count = 0;
        A->data.generator_def.body = Body;
        toad_node_set_pos(A, &OP);
    }
}

// yield expression: yield value
expr(A) ::= YIELD(OP) expr(V). {
    A = toad_node_new(ctx, TOAD_NODE_YIELD);
    if (A) {
        A->data.yield_expr.value = V;
        toad_node_set_pos(A, &OP);
    }
}

// yield without value: yield
expr(A) ::= YIELD(OP). {
    A = toad_node_new(ctx, TOAD_NODE_YIELD);
    if (A) {
        A->data.yield_expr.value = NULL;
        toad_node_set_pos(A, &OP);
    }
}
*/



// Support JS-style assignment: x = 10 or f(x) = ...
expr(A) ::= expr(B) EQUAL(OP) expr(C). {
    if (!B || !C) {
        A = NULL;
    } else if (B->type == TOAD_NODE_VARIABLE) {
        A = toad_node_new(ctx, TOAD_NODE_ASSIGNMENT);
        if (A) {
            A->data.assignment.name = toad_strdup(ctx, B->data.variable.name, strlen(B->data.variable.name));
            A->data.assignment.value = C;
            toad_node_set_pos(A, &OP);
        }
    } else if (B->type == TOAD_NODE_MEMBER_ACCESS) {
        if (B->data.member_access.optional) {
            toad_record_parse_error(ctx, 1, "Invalid l-value for assignment");
            A = NULL;
        } else {
            // Member assignment: obj.key = val
            A = toad_node_new(ctx, TOAD_NODE_MEMBER_SET);
            if (A) {
                A->data.member_set.object = B->data.member_access.object;
                A->data.member_set.member = toad_strdup(ctx, B->data.member_access.member, strlen(B->data.member_access.member));
                A->data.member_set.value = C;
                toad_node_set_pos(A, &OP);
            }
        }
    } else if (B->type == TOAD_NODE_SUPER &&
               B->data.super_expr.member != NULL &&
               !B->data.super_expr.is_call) {
        // Static super field assignment: super.key = val
        A = toad_node_new(ctx, TOAD_NODE_MEMBER_SET);
        if (A) {
            A->data.member_set.object = B;
            A->data.member_set.member = toad_strdup(ctx, B->data.super_expr.member, strlen(B->data.super_expr.member));
            A->data.member_set.value = C;
            toad_node_set_pos(A, &OP);
        }
    } else if (B->type == TOAD_NODE_VECTOR || B->type == TOAD_NODE_MAP_LITERAL) {
        // Destructuring assignment: [a, b] = [1, 2] or map{a, b} = m
        A = toad_node_new(ctx, TOAD_NODE_DESTRUCTURING_ASSIGNMENT);
        if (A) {
            A->data.destructuring.targets = B;
            A->data.destructuring.value = C;
            A->data.destructuring.is_constant = 0;
            toad_node_set_pos(A, &OP);
        }
    } else if (B->type == TOAD_NODE_FUNCTION_CALL) {
        // Function Definition: f(x, y) = ...
        int valid = 1;
        for (size_t i = 0; i < B->data.function.arg_count; ++i) {
            toad_node_t *arg = B->data.function.args[i];
            if (!arg || (arg->type != TOAD_NODE_VARIABLE &&
                         arg->type != TOAD_NODE_VECTOR &&
                         arg->type != TOAD_NODE_MAP_LITERAL)) {
                valid = 0;
                break;
            }
        }
        if (!valid) {
            toad_record_parse_error(ctx, 1, "Invalid function parameter pattern");
            A = NULL;
        } else {
            A = toad_node_new(ctx, TOAD_NODE_FUNCTION_DEFINITION);
            if (A) {
                A->data.func_def.name = toad_strdup(ctx, B->data.function.name, strlen(B->data.function.name));
                A->data.func_def.arg_count = B->data.function.arg_count;
                A->data.func_def.arg_params = NULL;
                if (A->data.func_def.arg_count > 0) {
                    A->data.func_def.arg_params = (toad_node_t**)mem_alloc(ctx->arena, A->data.func_def.arg_count * sizeof(toad_node_t*));
                    if (!A->data.func_def.arg_params) {
                        toad_record_parse_error(ctx, 1, "Parser out of memory");
                        A = NULL;
                    } else {
                        for (size_t i = 0; i < A->data.func_def.arg_count; ++i) {
                            A->data.func_def.arg_params[i] = B->data.function.args[i];
                        }
                    }
                }
                if (A) {
                    A->data.func_def.body = C;
                    toad_node_set_pos(A, &OP);
                }
            }
        }
    } else {
        toad_record_parse_error(ctx, 1, "Invalid l-value for assignment");
        A = NULL;
    }
}

expr(A) ::= VAR(OP) VARIABLE(V) EQUAL expr(C). {
    A = toad_node_new(ctx, TOAD_NODE_ASSIGNMENT);
    if (A) {
        A->data.assignment.name = toad_strdup(ctx, V.start, V.length);
        A->data.assignment.value = C;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= VAR(OP) LBRACKET vector_elements(V) RBRACKET EQUAL expr(C). {
    toad_node_t *lhs = toad_node_new(ctx, TOAD_NODE_VECTOR);
    A = toad_node_new(ctx, TOAD_NODE_DESTRUCTURING_ASSIGNMENT);
    if (A && lhs && V) {
        lhs->data.vector.elements = V->data.vector.elements;
        lhs->data.vector.count = V->data.vector.count;
        A->data.destructuring.targets = lhs;
        A->data.destructuring.value = C;
        A->data.destructuring.is_constant = 0;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

expr(A) ::= VAR(OP) MAP LBRACE map_entries(E) RBRACE EQUAL expr(C). {
    A = toad_node_new(ctx, TOAD_NODE_DESTRUCTURING_ASSIGNMENT);
    if (A && E) {
        A->data.destructuring.targets = E;
        A->data.destructuring.value = C;
        A->data.destructuring.is_constant = 0;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

expr(A) ::= CONST(OP) VARIABLE(V) EQUAL expr(C). {
    A = toad_node_new(ctx, TOAD_NODE_CONSTANT_DECL);
    if (A) {
        A->data.assignment.name = toad_strdup(ctx, V.start, V.length);
        A->data.assignment.value = C;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= CONST(OP) LBRACKET vector_elements(V) RBRACKET EQUAL expr(C). {
    toad_node_t *lhs = toad_node_new(ctx, TOAD_NODE_VECTOR);
    A = toad_node_new(ctx, TOAD_NODE_DESTRUCTURING_ASSIGNMENT);
    if (A && lhs && V) {
        lhs->data.vector.elements = V->data.vector.elements;
        lhs->data.vector.count = V->data.vector.count;
        A->data.destructuring.targets = lhs;
        A->data.destructuring.value = C;
        A->data.destructuring.is_constant = 1;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

expr(A) ::= CONST(OP) MAP LBRACE map_entries(E) RBRACE EQUAL expr(C). {
    A = toad_node_new(ctx, TOAD_NODE_DESTRUCTURING_ASSIGNMENT);
    if (A && E) {
        A->data.destructuring.targets = E;
        A->data.destructuring.value = C;
        A->data.destructuring.is_constant = 1;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

// Assignment - Compound (e.g. +=) maps to x := x + c
// For simplicity, let's treat them as regular assignments in the AST or expand them.
// Expanding them in AST is better for the evaluator.
// x += 1  =>  x := x + 1
// But we need to duplicate B (variable).
// Or we can add specific AST node types for compound assignment.
// For Phase 1, let's just implement basic ASSIGN := and map += to it if possible or just parse them and error/ignore for now to fix build?
// User asked for +=.
// Let's create `TOAD_NODE_ASSIGNMENT` with an extra field `op`?
// Or just handle in evaluator. Evaluator currently has `TOAD_NODE_ASSIGNMENT` with `value`.
// If I change evaluator I need to update struct.
// Let's just implement `ASSIGN` first to fix conflicts/warnings, and add `ASSIGN_ADD` etc later or now.
// I will implement `ASSIGN_ADD` by constructing `x = x + c` semantic tree.
expr(A) ::= expr(B) ASSIGN_ADD(OP) expr(C). {
     A = toad_make_compound_assign(ctx, B, toad_TOKEN_PLUS, C, &OP);
}
// Repeat for other compound assignments or leave them for now to pass build?
// I'll leave others for now to minimize code size in this turn, focus on fixing build.
// Actually I should at least define the rules so they parse (even if I error/nop).
// But I defined precedence for them, so I should use them.
// I'll just do ASSIGN_SUB for completeness.
expr(A) ::= expr(B) ASSIGN_SUB(OP) expr(C). {
     A = toad_make_compound_assign(ctx, B, toad_TOKEN_MINUS, C, &OP);
}

expr(A) ::= expr(B) ASSIGN_MUL(OP) expr(C). {
     A = toad_make_compound_assign(ctx, B, toad_TOKEN_MULTIPLY, C, &OP);
}

expr(A) ::= expr(B) ASSIGN_DIV(OP) expr(C). {
     A = toad_make_compound_assign(ctx, B, toad_TOKEN_DIVIDE, C, &OP);
}
// Skip MUL/DIV for now to keep it short.

// Binary Operations
// Comparison Operations
expr(A) ::= expr(B) EQ(OP) expr(C). { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }
expr(A) ::= expr(B) NE(OP) expr(C). { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }
expr(A) ::= expr(B) LT(OP) expr(C). { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }
expr(A) ::= expr(B) LE(OP) expr(C). { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }
expr(A) ::= expr(B) GT(OP) expr(C). { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }
expr(A) ::= expr(B) GE(OP) expr(C). { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }

// Logical Operations
expr(A) ::= expr(B) AND(OP) expr(C). { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }
expr(A) ::= expr(B) OR(OP) expr(C).  { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }

// Arithmetic Operations
expr(A) ::= expr(B) PLUS(OP) expr(C).     { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }
expr(A) ::= expr(B) MINUS(OP) expr(C).    { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }
expr(A) ::= expr(B) MULTIPLY(OP) expr(C). { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }
expr(A) ::= expr(B) DIVIDE(OP) expr(C).   { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }
expr(A) ::= expr(B) MOD(OP) expr(C).      { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }
expr(A) ::= expr(B) POWER(OP) expr(C).    { A = toad_fold_binary(ctx, OP.type, B, C); toad_node_set_pos(A, &OP); }

expr(A) ::= MINUS(OP) expr(B). [NOT] {
    A = toad_fold_unary(ctx, toad_TOKEN_MINUS, B);
    toad_node_set_pos(A, &OP);
}

expr(A) ::= PLUS(OP) expr(B). [NOT] {
    A = toad_fold_unary(ctx, toad_TOKEN_PLUS, B);
    toad_node_set_pos(A, &OP);
}

expr(A) ::= NOT(OP) expr(B). {
    A = toad_fold_unary(ctx, toad_TOKEN_NOT, B);
    toad_node_set_pos(A, &OP);
}

expr(A) ::= AWAIT(OP) expr(B). [AWAIT] {
    A = toad_make_unary_call(ctx, "await", B, &OP);
}

expr(A) ::= SPREAD(OP) expr(B). [NOT] {
    A = toad_node_new(ctx, TOAD_NODE_SPREAD);
    if (A) {
        A->data.spread.child = B;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= LPAREN expr(B) RPAREN. {
    A = B;
}

expr(A) ::= NUMBER(N). {
    A = toad_node_new(ctx, TOAD_NODE_NUMBER);
    if (A) {
        A->data.number = N.num_value;
        toad_node_set_pos(A, &N);
    }
}

expr(A) ::= INTEGER(N). {
    A = toad_node_new(ctx, TOAD_NODE_INTEGER);
    if (A) {
        A->data.integer = N.int_value;
        toad_node_set_pos(A, &N);
    }
}

expr(A) ::= STRING(S). {
    A = toad_node_new(ctx, TOAD_NODE_STRING);
    if (A) {
        A->data.string.value = toad_unescape_to_arena(ctx, S.start + 1, S.length - 2);
        toad_node_set_pos(A, &S);
    }
}

expr(A) ::= REGEX(R). {
    A = toad_make_regex_literal(ctx, &R);
}

expr(A) ::= TEMPLATE(S). {
    A = toad_node_new(ctx, TOAD_NODE_TEMPLATE_STRING);
    if (A) {
        A->data.template_string.template_str = toad_strdup(ctx, S.start + 1, S.length - 2);
        A->data.template_string.len = S.length - 2;
        toad_node_set_pos(A, &S);
    }
}

expr(A) ::= NULL(N). {
    A = toad_node_new(ctx, TOAD_NODE_NULL);
    toad_node_set_pos(A, &N);
}

expr(A) ::= VARIABLE(V). {
    A = toad_node_new(ctx, TOAD_NODE_VARIABLE);
    if (A) {
        A->data.variable.name = toad_strdup(ctx, V.start, V.length);
        toad_node_set_pos(A, &V);
    }
}

expr(A) ::= expr(F) LPAREN expr(E) RPAREN. {
    if (!F || F->type != TOAD_NODE_VARIABLE) {
        toad_record_parse_error(ctx, 1, "Invalid function call");
        A = NULL;
    } else {
        A = toad_node_new(ctx, TOAD_NODE_FUNCTION_CALL);
        if (A) {
            A->data.function.name = toad_strdup(ctx, F->data.variable.name, strlen(F->data.variable.name));
            A->data.function.arg_count = 1;
            A->data.function.args = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
            if (!A->data.function.args) {
                toad_record_parse_error(ctx, 1, "Parser out of memory");
                A = NULL;
            } else {
                A->data.function.args[0] = E;
                toad_node_copy_pos(A, F);
            }
        }
    }
}

expr(A) ::= expr(F) LPAREN expr_list_2plus(L) RPAREN. {
    if (!F || !L || F->type != TOAD_NODE_VARIABLE) {
        toad_record_parse_error(ctx, 1, "Invalid function call");
        A = NULL;
    } else {
        A = toad_node_new(ctx, TOAD_NODE_FUNCTION_CALL);
        if (A) {
            A->data.function.name = toad_strdup(ctx, F->data.variable.name, strlen(F->data.variable.name));
            A->data.function.args = L->data.function.args;
            A->data.function.arg_count = L->data.function.arg_count;
            toad_node_copy_pos(A, F);
        }
    }
}

expr(A) ::= expr(F) LPAREN RPAREN. {
    if (!F || F->type != TOAD_NODE_VARIABLE) {
        toad_record_parse_error(ctx, 1, "Invalid function call");
        A = NULL;
    } else {
        A = toad_node_new(ctx, TOAD_NODE_FUNCTION_CALL);
        if (A) {
            A->data.function.name = toad_strdup(ctx, F->data.variable.name, strlen(F->data.variable.name));
            A->data.function.args = NULL;
            A->data.function.arg_count = 0;
            toad_node_copy_pos(A, F);
        }
    }
}

expr(A) ::= MAP(OP) LPAREN expr(E) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_FUNCTION_CALL);
    if (A) {
        A->data.function.name = toad_strdup(ctx, "map", 3);
        A->data.function.arg_count = 1;
        A->data.function.args = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
        if (!A->data.function.args) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            A->data.function.args[0] = E;
            toad_node_set_pos(A, &OP);
        }
    }
}

expr(A) ::= MAP(OP) LPAREN expr_list_2plus(L) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_FUNCTION_CALL);
    if (A && L) {
        A->data.function.name = toad_strdup(ctx, "map", 3);
        A->data.function.args = L->data.function.args;
        A->data.function.arg_count = L->data.function.arg_count;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

expr(A) ::= MAP(OP) LPAREN RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_FUNCTION_CALL);
    if (A) {
        A->data.function.name = toad_strdup(ctx, "map", 3);
        A->data.function.args = NULL;
        A->data.function.arg_count = 0;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= MAP(OP) DOT VARIABLE(V) LPAREN expr(E) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_FUNCTION_CALL);
    if (A) {
        A->data.function.name = toad_prefixed_name(ctx, "map", 3, &V);
        A->data.function.arg_count = 1;
        A->data.function.args = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
        if (!A->data.function.args) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            A->data.function.args[0] = E;
            toad_node_set_pos(A, &OP);
        }
    }
}

expr(A) ::= MAP(OP) DOT VARIABLE(V) LPAREN expr_list_2plus(L) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_FUNCTION_CALL);
    if (A && L) {
        A->data.function.name = toad_prefixed_name(ctx, "map", 3, &V);
        A->data.function.args = L->data.function.args;
        A->data.function.arg_count = L->data.function.arg_count;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

expr(A) ::= MAP(OP) DOT VARIABLE(V) LPAREN RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_FUNCTION_CALL);
    if (A) {
        A->data.function.name = toad_prefixed_name(ctx, "map", 3, &V);
        A->data.function.args = NULL;
        A->data.function.arg_count = 0;
        toad_node_set_pos(A, &OP);
    }
}

// Explicit instantiation: new ClassName(args)
expr(A) ::= NEW(OP) VARIABLE(Name) LPAREN RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_NEW);
    if (A) {
        A->data.new_expr.class_name = toad_strdup(ctx, Name.start, Name.length);
        A->data.new_expr.args = NULL;
        A->data.new_expr.arg_count = 0;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= NEW(OP) VARIABLE(Name) LPAREN expr(E) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_NEW);
    if (A) {
        A->data.new_expr.class_name = toad_strdup(ctx, Name.start, Name.length);
        A->data.new_expr.args = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
        if (!A->data.new_expr.args) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            A->data.new_expr.args[0] = E;
            A->data.new_expr.arg_count = 1;
            toad_node_set_pos(A, &OP);
        }
    }
}

expr(A) ::= NEW(OP) VARIABLE(Name) LPAREN expr_list_2plus(L) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_NEW);
    if (A && L) {
        A->data.new_expr.class_name = toad_strdup(ctx, Name.start, Name.length);
        A->data.new_expr.args = L->data.function.args;
        A->data.new_expr.arg_count = L->data.function.arg_count;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

// Member call: obj.method(args) and obj.method()
expr(A) ::= expr(B) DOT(OP) VARIABLE(V) LPAREN expr(E) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_MEMBER_CALL);
    if (A) {
        A->data.member_call.object = B;
        A->data.member_call.method = toad_strdup(ctx, V.start, V.length);
        A->data.member_call.arg_count = 1;
        A->data.member_call.args = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
        if (!A->data.member_call.args) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            A->data.member_call.args[0] = E;
            toad_node_set_pos(A, &OP);
        }
    }
}

expr(A) ::= expr(B) DOT(OP) MAP LPAREN expr(E) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_MEMBER_CALL);
    if (A) {
        A->data.member_call.object = B;
        A->data.member_call.method = toad_strdup(ctx, "map", 3);
        A->data.member_call.arg_count = 1;
        A->data.member_call.args = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
        if (!A->data.member_call.args) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            A->data.member_call.args[0] = E;
            toad_node_set_pos(A, &OP);
        }
    }
}

expr(A) ::= expr(B) DOT(OP) MAP LPAREN expr_list_2plus(L) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_MEMBER_CALL);
    if (A && L) {
        A->data.member_call.object = B;
        A->data.member_call.method = toad_strdup(ctx, "map", 3);
        A->data.member_call.args = L->data.function.args;
        A->data.member_call.arg_count = L->data.function.arg_count;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

expr(A) ::= expr(B) DOT(OP) MAP LPAREN RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_MEMBER_CALL);
    if (A) {
        A->data.member_call.object = B;
        A->data.member_call.method = toad_strdup(ctx, "map", 3);
        A->data.member_call.args = NULL;
        A->data.member_call.arg_count = 0;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= expr(B) DOT(OP) VARIABLE(V) LPAREN expr_list_2plus(L) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_MEMBER_CALL);
    if (A) {
        A->data.member_call.object = B;
        A->data.member_call.method = toad_strdup(ctx, V.start, V.length);
        A->data.member_call.args = L->data.function.args;
        A->data.member_call.arg_count = L->data.function.arg_count;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= expr(B) DOT(OP) VARIABLE(V) LPAREN RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_MEMBER_CALL);
    if (A) {
        A->data.member_call.object = B;
        A->data.member_call.method = toad_strdup(ctx, V.start, V.length);
        A->data.member_call.args = NULL;
        A->data.member_call.arg_count = 0;
        toad_node_set_pos(A, &OP);
    }
}

// Member access: obj.key (property read). Uses MEMBER_PREC so LPAREN can shift for member calls.
expr(A) ::= expr(B) DOT(OP) VARIABLE(V). [MEMBER_PREC] {
    A = toad_node_new(ctx, TOAD_NODE_MEMBER_ACCESS);
    if (A) {
        A->data.member_access.object = B;
        A->data.member_access.member = toad_strdup(ctx, V.start, V.length);
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= expr(B) DOT(OP) MAP. [MEMBER_PREC] {
    A = toad_node_new(ctx, TOAD_NODE_MEMBER_ACCESS);
    if (A) {
        A->data.member_access.object = B;
        A->data.member_access.member = toad_strdup(ctx, "map", 3);
        toad_node_set_pos(A, &OP);
    }
}

// Optional chaining: obj?.key (evaluates obj exactly once in backend)
expr(A) ::= expr(B) QUESTION_DOT(OP) VARIABLE(V). [MEMBER_PREC] {
    A = toad_node_new(ctx, TOAD_NODE_MEMBER_ACCESS);
    if (A) {
        A->data.member_access.object = B;
        A->data.member_access.member = toad_strdup(ctx, V.start, V.length);
        A->data.member_access.optional = 1;
        toad_node_set_pos(A, &OP);
    }
}

// Pipe operator: expr |> f(args) → f(expr, args) and expr |> mod.f(args) → mod.f(expr, args)
expr(A) ::= expr(B) PIPE(OP) expr(C). {
    if (!B || !C) {
        A = NULL;
    } else if (C->type == TOAD_NODE_FUNCTION_CALL) {
        size_t new_count = C->data.function.arg_count + 1;
        toad_node_t **new_args = (toad_node_t**)mem_alloc(ctx->arena, new_count * sizeof(toad_node_t*));
        if (!new_args) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            new_args[0] = B;
            for (size_t i = 0; i < C->data.function.arg_count; ++i) {
                new_args[i + 1] = C->data.function.args[i];
            }
            C->data.function.args = new_args;
            C->data.function.arg_count = new_count;
            A = C;
            toad_node_set_pos(A, &OP);
        }
    } else if (C->type == TOAD_NODE_MEMBER_CALL) {
        size_t new_count = C->data.member_call.arg_count + 1;
        toad_node_t **new_args = (toad_node_t**)mem_alloc(ctx->arena, new_count * sizeof(toad_node_t*));
        if (!new_args) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            new_args[0] = B;
            for (size_t i = 0; i < C->data.member_call.arg_count; ++i) {
                new_args[i + 1] = C->data.member_call.args[i];
            }
            C->data.member_call.args = new_args;
            C->data.member_call.arg_count = new_count;
            A = C;
            toad_node_set_pos(A, &OP);
        }
    } else {
        toad_record_parse_error(ctx, 1, "Pipe operator requires a function call on the right side");
        A = NULL;
    }
}

// Map literal: map{key: val, ...}, struct{key: val, ...}, and bare {key: val, ...}
expr(A) ::= MAP LBRACE map_entries(E) RBRACE. {
    A = E;
}

expr(A) ::= MAP(OP) LBRACE RBRACE. {
    A = toad_node_new(ctx, TOAD_NODE_MAP_LITERAL);
    if (A) {
        A->data.map_literal.keys = NULL;
        A->data.map_literal.values = NULL;
        A->data.map_literal.count = 0;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= STRUCT LBRACE map_entries(E) RBRACE. {
    A = E;
}

expr(A) ::= STRUCT(OP) LBRACE RBRACE. {
    A = toad_node_new(ctx, TOAD_NODE_MAP_LITERAL);
    if (A) {
        A->data.map_literal.keys = NULL;
        A->data.map_literal.values = NULL;
        A->data.map_literal.count = 0;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= LBRACE bare_map_entries(E) RBRACE. {
    A = E;
}

bare_map_entries(A) ::= VARIABLE(K) COLON expr(V). {
    A = toad_node_new(ctx, TOAD_NODE_MAP_LITERAL);
    if (A) {
        if (!toad_arena_push_map_entry(ctx, A, toad_strdup(ctx, K.start, K.length), V)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &K);
        }
    }
}

bare_map_entries(A) ::= STRING(K) COLON expr(V). {
    A = toad_node_new(ctx, TOAD_NODE_MAP_LITERAL);
    if (A) {
        char *key = toad_unescape_cstr(ctx, K.start + 1, K.length - 2);
        if (!key || !toad_arena_push_map_entry(ctx, A, key, V)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &K);
        }
    }
}

bare_map_entries(A) ::= bare_map_entries(L) COMMA VARIABLE(K). {
    A = L;
    toad_node_t *v = toad_node_new(ctx, TOAD_NODE_VARIABLE);
    if (A && v) {
        v->data.variable.name = toad_strdup(ctx, K.start, K.length);
        toad_node_set_pos(v, &K);
        if (!toad_arena_push_map_entry(ctx, A, toad_strdup(ctx, K.start, K.length), v)) {
            A = NULL;
        }
    } else {
        A = NULL;
    }
}

bare_map_entries(A) ::= bare_map_entries(L) COMMA VARIABLE(K) COLON expr(V). {
    A = L;
    if (!A || !toad_arena_push_map_entry(ctx, A, toad_strdup(ctx, K.start, K.length), V)) {
        A = NULL;
    }
}

bare_map_entries(A) ::= bare_map_entries(L) COMMA STRING(K) COLON expr(V). {
    A = L;
    char *key = toad_unescape_cstr(ctx, K.start + 1, K.length - 2);
    if (!A || !key || !toad_arena_push_map_entry(ctx, A, key, V)) {
        A = NULL;
    }
}

bare_map_entries(A) ::= bare_map_entries(L) COMMA SPREAD(OP) expr(E). {
    A = L;
    if (!A || !toad_arena_push_map_entry(ctx, A, NULL, E)) {
        A = NULL;
    }
    (void)OP;
}

map_entries(A) ::= VARIABLE(K). {
    A = toad_node_new(ctx, TOAD_NODE_MAP_LITERAL);
    toad_node_t *v = toad_node_new(ctx, TOAD_NODE_VARIABLE);
    if (A && v) {
        v->data.variable.name = toad_strdup(ctx, K.start, K.length);
        toad_node_set_pos(v, &K);
        if (!toad_arena_push_map_entry(ctx, A, toad_strdup(ctx, K.start, K.length), v)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &K);
        }
    } else {
        A = NULL;
    }
}

map_entries(A) ::= VARIABLE(K) COLON expr(V). {
    A = toad_node_new(ctx, TOAD_NODE_MAP_LITERAL);
    if (A) {
        if (!toad_arena_push_map_entry(ctx, A, toad_strdup(ctx, K.start, K.length), V)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &K);
        }
    }
}

map_entries(A) ::= STRING(K) COLON expr(V). {
    A = toad_node_new(ctx, TOAD_NODE_MAP_LITERAL);
    if (A) {
        char *key = toad_unescape_cstr(ctx, K.start + 1, K.length - 2);
        if (!key || !toad_arena_push_map_entry(ctx, A, key, V)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &K);
        }
    }
}

map_entries(A) ::= SPREAD(OP) expr(E). {
    A = toad_node_new(ctx, TOAD_NODE_MAP_LITERAL);
    if (A) {
        if (!toad_arena_push_map_entry(ctx, A, NULL, E)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &OP);
        }
    }
}

map_entries(A) ::= map_entries(L) COMMA VARIABLE(K). {
    A = L;
    toad_node_t *v = toad_node_new(ctx, TOAD_NODE_VARIABLE);
    if (A && v) {
        v->data.variable.name = toad_strdup(ctx, K.start, K.length);
        toad_node_set_pos(v, &K);
        if (!toad_arena_push_map_entry(ctx, A, toad_strdup(ctx, K.start, K.length), v)) {
            A = NULL;
        }
    } else {
        A = NULL;
    }
}

map_entries(A) ::= map_entries(L) COMMA VARIABLE(K) COLON expr(V). {
    A = L;
    if (!A || !toad_arena_push_map_entry(ctx, A, toad_strdup(ctx, K.start, K.length), V)) {
        A = NULL;
    }
}

map_entries(A) ::= map_entries(L) COMMA STRING(K) COLON expr(V). {
    A = L;
    char *key = toad_unescape_cstr(ctx, K.start + 1, K.length - 2);
    if (!A || !key || !toad_arena_push_map_entry(ctx, A, key, V)) {
        A = NULL;
    }
}

map_entries(A) ::= map_entries(L) COMMA SPREAD(OP) expr(E). {
    A = L;
    if (!A || !toad_arena_push_map_entry(ctx, A, NULL, E)) {
        A = NULL;
    }
    (void)OP;
}

expr_list_2plus(A) ::= expr(E1) COMMA(OP) expr(E2). {
    A = toad_node_new(ctx, TOAD_NODE_FUNCTION_CALL);
    if (A) {
        A->data.function.arg_count = 0;
        A->data.function.args = NULL;
        if (!toad_arena_push_node(ctx, &A->data.function.args, &A->data.function.arg_count, E1) ||
            !toad_arena_push_node(ctx, &A->data.function.args, &A->data.function.arg_count, E2)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &OP);
        }
    }
}

expr_list_2plus(A) ::= expr_list_2plus(L) COMMA expr(E). {
    A = L;
    if (!A || !toad_arena_push_node(ctx, &A->data.function.args, &A->data.function.arg_count, E)) {
        A = NULL;
    }
}



expr(A) ::= LBRACKET vector_content(B) RBRACKET. {
    A = B;
}

expr(A) ::= expr(B) LBRACKET(OP) expr(C) RBRACKET. {
    A = toad_node_new(ctx, TOAD_NODE_INDEX);
    if (A) {
        A->data.index_access.array = B;
        A->data.index_access.index = C;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= expr(B) LBRACKET(OP) expr(S) DOTDOT expr(E) RBRACKET. {
    A = toad_node_new(ctx, TOAD_NODE_SLICE);
    if (A) {
        A->data.slice.array = B;
        A->data.slice.start = S;
        A->data.slice.end = E;
        toad_node_set_pos(A, &OP);
    }
}

vector_content(A) ::= . {
    A = toad_node_new(ctx, TOAD_NODE_VECTOR);
    if (A) {
        A->data.vector.count = 0;
        A->data.vector.elements = NULL;
    }
}

vector_content(A) ::= vector_elements(E). {
    A = E;
}

vector_elements(A) ::= expr(E). {
    A = toad_node_new(ctx, TOAD_NODE_VECTOR);
    if (A) {
        A->data.vector.count = 0;
        A->data.vector.elements = NULL;
        if (!toad_arena_push_node(ctx, &A->data.vector.elements, &A->data.vector.count, E)) {
            A = NULL;
        } else {
            toad_node_copy_pos(A, E);
        }
    }
}

vector_elements(A) ::= vector_elements(L) COMMA expr(R). {
    A = L;
    if (!A || !toad_arena_push_node(ctx, &A->data.vector.elements, &A->data.vector.count, R)) {
        A = NULL;
    }
}

%syntax_error {
    ctx->error = 1;
    if (TOKEN.start && TOKEN.length > 0) {
        toad_record_parse_error(ctx, 0, "Syntax error at line %d, col %d near '%.*s'",
                                  TOKEN.line, TOKEN.column, (int)TOKEN.length, TOKEN.start);
    } else {
        toad_record_parse_error(ctx, 0, "Syntax error at line %d, col %d",
                                  TOKEN.line, TOKEN.column);
    }
}

%stack_overflow {
    toad_record_parse_error(ctx, 1, "Parser stack overflow (expression nested too deeply)");
}

%parse_failure {
    ctx->error = 1;
    ctx->fatal_error = 1;
    if (ctx->error_msg[0] == '\0') {
        snprintf(ctx->error_msg, sizeof(ctx->error_msg), "Parse failure");
    }
}



// ============================================================================
// OOP (Object-Oriented Programming) Grammar Rules
// ============================================================================

// Class definition: class ClassName { constructor(...) { ... } method1(...) { ... } }
expr(A) ::= CLASS(OP) VARIABLE(Name) LBRACE class_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = NULL;
        A->data.class_def.is_abstract = 0;
        A->data.class_def.is_interface = 0;
        toad_node_set_pos(A, &OP);
    }
}

// Final class definition: final class ClassName { ... }
expr(A) ::= FINAL(Final) CLASS(OP) VARIABLE(Name) LBRACE class_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = NULL;
        A->data.class_def.is_abstract = 0;
        A->data.class_def.is_interface = 0;
        A->data.class_def.is_final = 1;
        toad_node_set_pos(A, &Final);
        (void)OP;
    }
}

// Class with inheritance: class ClassName extends ParentName { ... }
expr(A) ::= CLASS(OP) VARIABLE(Name) EXTENDS VARIABLE(Parent) LBRACE class_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = toad_strdup(ctx, Parent.start, Parent.length);
        A->data.class_def.is_abstract = 0;
        A->data.class_def.is_interface = 0;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= FINAL(Final) CLASS(OP) VARIABLE(Name) EXTENDS VARIABLE(Parent) LBRACE class_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = toad_strdup(ctx, Parent.start, Parent.length);
        A->data.class_def.is_abstract = 0;
        A->data.class_def.is_interface = 0;
        A->data.class_def.is_final = 1;
        toad_node_set_pos(A, &Final);
        (void)OP;
    }
}

// Class with interface requirements: class ClassName implements InterfaceName { ... }
expr(A) ::= CLASS(OP) VARIABLE(Name) IMPLEMENTS interface_name_list(Interfaces) LBRACE class_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = NULL;
        A->data.class_def.is_abstract = 0;
        A->data.class_def.is_interface = 0;
        toad_set_class_interfaces(ctx, A, Interfaces);
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= FINAL(Final) CLASS(OP) VARIABLE(Name) IMPLEMENTS interface_name_list(Interfaces) LBRACE class_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = NULL;
        A->data.class_def.is_abstract = 0;
        A->data.class_def.is_interface = 0;
        A->data.class_def.is_final = 1;
        toad_set_class_interfaces(ctx, A, Interfaces);
        toad_node_set_pos(A, &Final);
        (void)OP;
    }
}

// Class with inheritance and interface requirements.
expr(A) ::= CLASS(OP) VARIABLE(Name) EXTENDS VARIABLE(Parent) IMPLEMENTS interface_name_list(Interfaces) LBRACE class_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = toad_strdup(ctx, Parent.start, Parent.length);
        A->data.class_def.is_abstract = 0;
        A->data.class_def.is_interface = 0;
        toad_set_class_interfaces(ctx, A, Interfaces);
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= FINAL(Final) CLASS(OP) VARIABLE(Name) EXTENDS VARIABLE(Parent) IMPLEMENTS interface_name_list(Interfaces) LBRACE class_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = toad_strdup(ctx, Parent.start, Parent.length);
        A->data.class_def.is_abstract = 0;
        A->data.class_def.is_interface = 0;
        A->data.class_def.is_final = 1;
        toad_set_class_interfaces(ctx, A, Interfaces);
        toad_node_set_pos(A, &Final);
        (void)OP;
    }
}

// Abstract class definition: abstract class ClassName { ... }
expr(A) ::= ABSTRACT(OP) CLASS VARIABLE(Name) LBRACE class_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = NULL;
        A->data.class_def.is_abstract = 1;
        A->data.class_def.is_interface = 0;
        toad_node_set_pos(A, &OP);
    }
}

// Abstract class with inheritance: abstract class ClassName extends ParentName { ... }
expr(A) ::= ABSTRACT(OP) CLASS VARIABLE(Name) EXTENDS VARIABLE(Parent) LBRACE class_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = toad_strdup(ctx, Parent.start, Parent.length);
        A->data.class_def.is_abstract = 1;
        A->data.class_def.is_interface = 0;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= ABSTRACT(OP) CLASS VARIABLE(Name) IMPLEMENTS interface_name_list(Interfaces) LBRACE class_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = NULL;
        A->data.class_def.is_abstract = 1;
        A->data.class_def.is_interface = 0;
        toad_set_class_interfaces(ctx, A, Interfaces);
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= ABSTRACT(OP) CLASS VARIABLE(Name) EXTENDS VARIABLE(Parent) IMPLEMENTS interface_name_list(Interfaces) LBRACE class_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = toad_strdup(ctx, Parent.start, Parent.length);
        A->data.class_def.is_abstract = 1;
        A->data.class_def.is_interface = 0;
        toad_set_class_interfaces(ctx, A, Interfaces);
        toad_node_set_pos(A, &OP);
    }
}

// Interface definition: interface InterfaceName { method(...); }
expr(A) ::= INTERFACE(OP) VARIABLE(Name) LBRACE interface_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = NULL;
        A->data.class_def.is_abstract = 1;
        A->data.class_def.is_interface = 1;
        toad_node_set_pos(A, &OP);
    }
}

// Interface inheritance: interface Child extends Parent { method(...); }
expr(A) ::= INTERFACE(OP) VARIABLE(Name) EXTENDS interface_name_list(Interfaces) LBRACE interface_body(Body) RBRACE. {
    A = Body;
    if (A) {
        A->data.class_def.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.class_def.parent_name = NULL;
        A->data.class_def.is_abstract = 1;
        A->data.class_def.is_interface = 1;
        toad_set_class_interfaces(ctx, A, Interfaces);
        toad_node_set_pos(A, &OP);
    }
}

// Class body. Constructors are represented as method nodes named "constructor",
// so overloads and modifiers use the same path as other methods.
class_body(A) ::= method_list(Methods). {
    A = toad_node_new(ctx, TOAD_NODE_CLASS_DEF);
    if (A && Methods) {
        toad_init_class_def(A);
        A->data.class_def.constructor = NULL;
        A->data.class_def.methods = Methods->data.vector.elements;
        A->data.class_def.method_count = Methods->data.vector.count;
        A->data.class_def.static_methods = NULL;
        A->data.class_def.static_method_count = 0;
    } else {
        A = NULL;
    }
}

interface_name_list(A) ::= VARIABLE(Name). {
    A = toad_node_new(ctx, TOAD_NODE_VECTOR);
    toad_node_t *entry = toad_node_new(ctx, TOAD_NODE_VARIABLE);
    if (A && entry) {
        entry->data.variable.name = toad_strdup(ctx, Name.start, Name.length);
        toad_node_set_pos(entry, &Name);
        A->data.vector.count = 0;
        A->data.vector.elements = NULL;
        if (!toad_arena_push_node(ctx, &A->data.vector.elements, &A->data.vector.count, entry)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &Name);
        }
    } else {
        A = NULL;
    }
}

interface_name_list(A) ::= interface_name_list(L) COMMA VARIABLE(Name). {
    A = L;
    toad_node_t *entry = toad_node_new(ctx, TOAD_NODE_VARIABLE);
    if (A && entry) {
        entry->data.variable.name = toad_strdup(ctx, Name.start, Name.length);
        toad_node_set_pos(entry, &Name);
        if (!toad_arena_push_node(ctx, &A->data.vector.elements, &A->data.vector.count, entry)) {
            A = NULL;
        }
    } else {
        A = NULL;
    }
}

interface_body(A) ::= interface_method_list(Methods). {
    A = toad_node_new(ctx, TOAD_NODE_CLASS_DEF);
    if (A && Methods) {
        toad_init_class_def(A);
        A->data.class_def.constructor = NULL;
        A->data.class_def.methods = Methods->data.vector.elements;
        A->data.class_def.method_count = Methods->data.vector.count;
        A->data.class_def.static_methods = NULL;
        A->data.class_def.static_method_count = 0;
    } else {
        A = NULL;
    }
}

interface_method_list(A) ::= . {
    A = toad_node_new(ctx, TOAD_NODE_VECTOR);
    if (A) {
        A->data.vector.count = 0;
        A->data.vector.elements = NULL;
    }
}

interface_method_list(A) ::= interface_method_list(L) interface_method_def(M). {
    A = L;
    if (A && M) {
        toad_finalize_member_access(M);
        if (!toad_arena_push_node(ctx, &A->data.vector.elements, &A->data.vector.count, M)) {
            A = NULL;
        }
    } else {
        A = NULL;
    }
}

interface_method_def(A) ::= PUBLIC(OP) interface_method_def(M). {
    A = M;
    if (A) {
        if (!toad_apply_access_modifier(ctx, &A->data.method.access_level, TOAD_ACCESS_PUBLIC)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &OP);
        }
    }
}

interface_method_def(A) ::= STATIC(OP) interface_method_def(M). {
    A = M;
    if (A) {
        if (!toad_apply_flag_modifier(ctx, &A->data.method.is_static, "static")) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &OP);
        }
    }
}

interface_method_def(A) ::= VARIABLE(Name) LPAREN RPAREN SEMICOLON. {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A) {
        A->data.method.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.method.arg_params = NULL;
        A->data.method.arg_count = 0;
        A->data.method.body = NULL;
        A->data.method.is_static = 0;
        A->data.method.is_abstract = 1;
        A->data.method.access_level = -1;
        A->data.method.is_override = 0;
        A->data.method.is_final = 0;
        toad_node_set_pos(A, &Name);
    }
}

interface_method_def(A) ::= VARIABLE(Name) LPAREN method_param(Param) RPAREN SEMICOLON. {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A) {
        A->data.method.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.method.arg_params = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
        if (!A->data.method.arg_params) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            A->data.method.arg_params[0] = Param;
            A->data.method.arg_count = 1;
            A->data.method.body = NULL;
            A->data.method.is_static = 0;
            A->data.method.is_abstract = 1;
            A->data.method.access_level = -1;
            A->data.method.is_override = 0;
            A->data.method.is_final = 0;
            toad_node_set_pos(A, &Name);
        }
    }
}

interface_method_def(A) ::= VARIABLE(Name) LPAREN method_param_list_2plus(Params) RPAREN SEMICOLON. {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A && Params) {
        A->data.method.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.method.arg_params = Params->data.function.args;
        A->data.method.arg_count = Params->data.function.arg_count;
        A->data.method.body = NULL;
        A->data.method.is_static = 0;
        A->data.method.is_abstract = 1;
        A->data.method.access_level = -1;
        A->data.method.is_override = 0;
        A->data.method.is_final = 0;
        toad_node_set_pos(A, &Name);
    } else {
        A = NULL;
    }
}

// Method list
method_list(A) ::= . {
    A = toad_node_new(ctx, TOAD_NODE_VECTOR);
    if (A) {
        A->data.vector.count = 0;
        A->data.vector.elements = NULL;
    }
}

method_list(A) ::= method_list(L) method_def(M). {
    A = L;
    if (A && M) {
        toad_finalize_member_access(M);
        if (!toad_arena_push_node(ctx, &A->data.vector.elements, &A->data.vector.count, M)) {
            A = NULL;
        }
    } else {
        A = NULL;
    }
}

method_list(A) ::= method_list(L) field_def(F). {
    A = L;
    if (A && F) {
        toad_finalize_member_access(F);
        if (!toad_arena_push_node(ctx, &A->data.vector.elements, &A->data.vector.count, F)) {
            A = NULL;
        }
    } else {
        A = NULL;
    }
}

field_def(A) ::= PUBLIC(OP) field_def(F). {
    A = F;
    if (A) {
        if (!toad_apply_access_modifier(ctx, &A->data.field_decl.access_level, TOAD_ACCESS_PUBLIC)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &OP);
        }
    }
}

field_def(A) ::= PROTECTED(OP) field_def(F). {
    A = F;
    if (A) {
        if (!toad_apply_access_modifier(ctx, &A->data.field_decl.access_level, TOAD_ACCESS_PROTECTED)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &OP);
        }
    }
}

field_def(A) ::= PRIVATE(OP) field_def(F). {
    A = F;
    if (A) {
        if (!toad_apply_access_modifier(ctx, &A->data.field_decl.access_level, TOAD_ACCESS_PRIVATE)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &OP);
        }
    }
}

field_def(A) ::= STATIC(OP) field_def(F). {
    A = F;
    if (A) {
        if (!toad_apply_flag_modifier(ctx, &A->data.field_decl.is_static, "static")) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &OP);
        }
    }
}

field_def(A) ::= VARIABLE(Name) SEMICOLON. {
    A = toad_node_new(ctx, TOAD_NODE_FIELD_DECL);
    if (A) {
        A->data.field_decl.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.field_decl.declared_type = NULL;
        A->data.field_decl.initializer = NULL;
        A->data.field_decl.is_static = 0;
        A->data.field_decl.access_level = -1;
        toad_node_set_pos(A, &Name);
    }
}

field_def(A) ::= VARIABLE(Name) EQUAL expr(Init) SEMICOLON. {
    A = toad_node_new(ctx, TOAD_NODE_FIELD_DECL);
    if (A) {
        A->data.field_decl.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.field_decl.declared_type = NULL;
        A->data.field_decl.initializer = Init;
        A->data.field_decl.is_static = 0;
        A->data.field_decl.access_level = -1;
        toad_node_set_pos(A, &Name);
    }
}

field_def(A) ::= VARIABLE(Name) COLON method_type_name(Type) SEMICOLON. {
    A = toad_node_new(ctx, TOAD_NODE_FIELD_DECL);
    if (A && Type) {
        A->data.field_decl.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.field_decl.declared_type = toad_strdup(ctx,
            Type->data.variable.name, strlen(Type->data.variable.name));
        A->data.field_decl.initializer = NULL;
        A->data.field_decl.is_static = 0;
        A->data.field_decl.access_level = -1;
        toad_node_set_pos(A, &Name);
    } else {
        A = NULL;
    }
}

field_def(A) ::= VARIABLE(Name) COLON method_type_name(Type) EQUAL expr(Init) SEMICOLON. {
    A = toad_node_new(ctx, TOAD_NODE_FIELD_DECL);
    if (A && Type) {
        A->data.field_decl.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.field_decl.declared_type = toad_strdup(ctx,
            Type->data.variable.name, strlen(Type->data.variable.name));
        A->data.field_decl.initializer = Init;
        A->data.field_decl.is_static = 0;
        A->data.field_decl.access_level = -1;
        toad_node_set_pos(A, &Name);
    } else {
        A = NULL;
    }
}

method_param(A) ::= VARIABLE(Name). {
    A = toad_node_new(ctx, TOAD_NODE_VARIABLE);
    if (A) {
        A->data.variable.name = toad_strdup(ctx, Name.start, Name.length);
        toad_node_set_pos(A, &Name);
    }
}

method_type_name(A) ::= VARIABLE(Type). {
    A = toad_make_type_name(ctx, Type.start, Type.length, &Type);
}

method_type_name(A) ::= MAP(Type). {
    A = toad_make_type_name(ctx, "map", 3, &Type);
}

method_type_name(A) ::= CLASS(Type). {
    A = toad_make_type_name(ctx, "class", 5, &Type);
}

method_type_name(A) ::= FUNC(Type). {
    A = toad_make_type_name(ctx, "function", 8, &Type);
}

method_type_name(A) ::= NULL(Type). {
    A = toad_make_type_name(ctx, "null", 4, &Type);
}

method_param(A) ::= VARIABLE(Name) COLON method_type_name(Type). {
    toad_node_t *name_node = toad_node_new(ctx, TOAD_NODE_VARIABLE);
    A = toad_node_new(ctx, TOAD_NODE_MEMBER_ACCESS);
    if (A && name_node && Type) {
        name_node->data.variable.name = toad_strdup(ctx, Name.start, Name.length);
        toad_node_set_pos(name_node, &Name);
        A->data.member_access.object = name_node;
        A->data.member_access.member =
            toad_strdup(ctx, Type->data.variable.name, strlen(Type->data.variable.name));
        toad_node_set_pos(A, &Name);
    } else {
        A = NULL;
    }
}

method_param_list_2plus(A) ::= method_param(P) COMMA method_param(Q). {
    A = toad_node_new(ctx, TOAD_NODE_FUNCTION_CALL);
    if (A) {
        A->data.function.name = NULL;
        A->data.function.arg_count = 0;
        A->data.function.args = NULL;
        if (!toad_arena_push_node(ctx, &A->data.function.args, &A->data.function.arg_count, P) ||
            !toad_arena_push_node(ctx, &A->data.function.args, &A->data.function.arg_count, Q)) {
            A = NULL;
        }
    }
}

method_param_list_2plus(A) ::= method_param_list_2plus(L) COMMA method_param(P). {
    A = L;
    if (!A || !toad_arena_push_node(ctx, &A->data.function.args, &A->data.function.arg_count, P)) {
        A = NULL;
    }
}

// Instance method definition
method_def(A) ::= PUBLIC(OP) method_def(M). {
    A = M;
    if (A) {
        if (!toad_apply_access_modifier(ctx, &A->data.method.access_level, TOAD_ACCESS_PUBLIC)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &OP);
        }
    }
}

method_def(A) ::= PROTECTED(OP) method_def(M). {
    A = M;
    if (A) {
        if (!toad_apply_access_modifier(ctx, &A->data.method.access_level, TOAD_ACCESS_PROTECTED)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &OP);
        }
    }
}

method_def(A) ::= PRIVATE(OP) method_def(M). {
    A = M;
    if (A) {
        if (!toad_apply_access_modifier(ctx, &A->data.method.access_level, TOAD_ACCESS_PRIVATE)) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &OP);
        }
    }
}

method_def(A) ::= OVERRIDE(OP) method_def(M). {
    A = M;
    if (A) {
        if (!toad_apply_flag_modifier(ctx, &A->data.method.is_override, "override")) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &OP);
        }
    }
}

method_def(A) ::= FINAL(OP) method_def(M). {
    A = M;
    if (A) {
        if (!toad_apply_flag_modifier(ctx, &A->data.method.is_final, "final")) {
            A = NULL;
        } else {
            toad_node_set_pos(A, &OP);
        }
    }
}

method_def(A) ::= ABSTRACT(OP) VARIABLE(Name) LPAREN RPAREN SEMICOLON. {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A) {
        A->data.method.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.method.arg_params = NULL;
        A->data.method.arg_count = 0;
        A->data.method.body = NULL;
        A->data.method.is_static = 0;
        A->data.method.is_abstract = 1;
        A->data.method.access_level = -1;
        A->data.method.is_override = 0;
        A->data.method.is_final = 0;
        toad_node_set_pos(A, &OP);
    }
}

method_def(A) ::= ABSTRACT(OP) VARIABLE(Name) LPAREN method_param(Param) RPAREN SEMICOLON. {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A) {
        A->data.method.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.method.arg_params = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
        if (!A->data.method.arg_params) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            A->data.method.arg_params[0] = Param;
            A->data.method.arg_count = 1;
            A->data.method.body = NULL;
            A->data.method.is_static = 0;
            A->data.method.is_abstract = 1;
            A->data.method.access_level = -1;
            A->data.method.is_override = 0;
            A->data.method.is_final = 0;
            toad_node_set_pos(A, &OP);
        }
    }
}

method_def(A) ::= ABSTRACT(OP) VARIABLE(Name) LPAREN method_param_list_2plus(Params) RPAREN SEMICOLON. {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A && Params) {
        A->data.method.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.method.arg_params = Params->data.function.args;
        A->data.method.arg_count = Params->data.function.arg_count;
        A->data.method.body = NULL;
        A->data.method.is_static = 0;
        A->data.method.is_abstract = 1;
        A->data.method.access_level = -1;
        A->data.method.is_override = 0;
        A->data.method.is_final = 0;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

method_def(A) ::= CONSTRUCTOR(OP) LPAREN RPAREN block(Body). {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A) {
        A->data.method.name = toad_strdup(ctx, "constructor", 11);
        A->data.method.arg_params = NULL;
        A->data.method.arg_count = 0;
        A->data.method.body = Body;
        A->data.method.is_static = 0;
        A->data.method.is_abstract = 0;
        A->data.method.access_level = -1;
        A->data.method.is_override = 0;
        A->data.method.is_final = 0;
        toad_node_set_pos(A, &OP);
    }
}

method_def(A) ::= CONSTRUCTOR(OP) LPAREN method_param(Param) RPAREN block(Body). {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A) {
        A->data.method.name = toad_strdup(ctx, "constructor", 11);
        A->data.method.arg_params = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
        if (!A->data.method.arg_params) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            A->data.method.arg_params[0] = Param;
            A->data.method.arg_count = 1;
            A->data.method.body = Body;
            A->data.method.is_static = 0;
            A->data.method.is_abstract = 0;
            A->data.method.access_level = -1;
            A->data.method.is_override = 0;
            A->data.method.is_final = 0;
            toad_node_set_pos(A, &OP);
        }
    }
}

method_def(A) ::= CONSTRUCTOR(OP) LPAREN method_param_list_2plus(Params) RPAREN block(Body). {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A && Params) {
        A->data.method.name = toad_strdup(ctx, "constructor", 11);
        A->data.method.arg_params = Params->data.function.args;
        A->data.method.arg_count = Params->data.function.arg_count;
        A->data.method.body = Body;
        A->data.method.is_static = 0;
        A->data.method.is_abstract = 0;
        A->data.method.access_level = -1;
        A->data.method.is_override = 0;
        A->data.method.is_final = 0;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

method_def(A) ::= VARIABLE(Name) LPAREN RPAREN block(Body). {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A) {
        A->data.method.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.method.arg_params = NULL;
        A->data.method.arg_count = 0;
        A->data.method.body = Body;
        A->data.method.is_static = 0;
        A->data.method.is_abstract = 0;
        A->data.method.access_level = -1;
        A->data.method.is_override = 0;
        A->data.method.is_final = 0;
        toad_node_set_pos(A, &Name);
    }
}

method_def(A) ::= VARIABLE(Name) LPAREN method_param(Param) RPAREN block(Body). {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A) {
        A->data.method.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.method.arg_params = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
        if (!A->data.method.arg_params) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            A->data.method.arg_params[0] = Param;
            A->data.method.arg_count = 1;
            A->data.method.body = Body;
            A->data.method.is_static = 0;
            A->data.method.is_abstract = 0;
            A->data.method.access_level = -1;
            A->data.method.is_override = 0;
            A->data.method.is_final = 0;
            toad_node_set_pos(A, &Name);
        }
    }
}

method_def(A) ::= VARIABLE(Name) LPAREN method_param_list_2plus(Params) RPAREN block(Body). {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A && Params) {
        A->data.method.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.method.arg_params = Params->data.function.args;
        A->data.method.arg_count = Params->data.function.arg_count;
        A->data.method.body = Body;
        A->data.method.is_static = 0;
        A->data.method.is_abstract = 0;
        A->data.method.access_level = -1;
        A->data.method.is_override = 0;
        A->data.method.is_final = 0;
        toad_node_set_pos(A, &Name);
    } else {
        A = NULL;
    }
}

// Static method definition
method_def(A) ::= STATIC(OP) VARIABLE(Name) LPAREN RPAREN block(Body). {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A) {
        A->data.method.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.method.arg_params = NULL;
        A->data.method.arg_count = 0;
        A->data.method.body = Body;
        A->data.method.is_static = 1;
        A->data.method.is_abstract = 0;
        A->data.method.access_level = -1;
        A->data.method.is_override = 0;
        A->data.method.is_final = 0;
        toad_node_set_pos(A, &OP);
    }
}

method_def(A) ::= STATIC(OP) VARIABLE(Name) LPAREN method_param(Param) RPAREN block(Body). {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A) {
        A->data.method.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.method.arg_params = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
        if (!A->data.method.arg_params) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            A->data.method.arg_params[0] = Param;
            A->data.method.arg_count = 1;
            A->data.method.body = Body;
            A->data.method.is_static = 1;
            A->data.method.is_abstract = 0;
            A->data.method.access_level = -1;
            A->data.method.is_override = 0;
            A->data.method.is_final = 0;
            toad_node_set_pos(A, &OP);
        }
    }
}

method_def(A) ::= STATIC(OP) VARIABLE(Name) LPAREN method_param_list_2plus(Params) RPAREN block(Body). {
    A = toad_node_new(ctx, TOAD_NODE_METHOD);
    if (A && Params) {
        A->data.method.name = toad_strdup(ctx, Name.start, Name.length);
        A->data.method.arg_params = Params->data.function.args;
        A->data.method.arg_count = Params->data.function.arg_count;
        A->data.method.body = Body;
        A->data.method.is_static = 1;
        A->data.method.is_abstract = 0;
        A->data.method.access_level = -1;
        A->data.method.is_override = 0;
        A->data.method.is_final = 0;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

// Instantiation: ClassName(args)
// Note: This uses the same syntax as function calls, disambiguated at eval time
// We handle this in the evaluator by checking if the identifier refers to a class

// 'this' keyword
expr(A) ::= THIS(OP). {
    A = toad_node_new(ctx, TOAD_NODE_THIS);
    toad_node_set_pos(A, &OP);
}

// 'super' constructor call: super(args)
expr(A) ::= SUPER(OP) LPAREN RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_SUPER);
    if (A) {
        A->data.super_expr.member = NULL;  // NULL means super() constructor
        A->data.super_expr.args = NULL;
        A->data.super_expr.arg_count = 0;
        A->data.super_expr.is_call = 1;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= SUPER(OP) LPAREN expr(Arg) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_SUPER);
    if (A) {
        A->data.super_expr.member = NULL;
        A->data.super_expr.args = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
        if (!A->data.super_expr.args) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            A->data.super_expr.args[0] = Arg;
            A->data.super_expr.arg_count = 1;
            A->data.super_expr.is_call = 1;
            toad_node_set_pos(A, &OP);
        }
    }
}

expr(A) ::= SUPER(OP) LPAREN expr_list_2plus(Args) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_SUPER);
    if (A && Args) {
        A->data.super_expr.member = NULL;
        A->data.super_expr.args = Args->data.function.args;
        A->data.super_expr.arg_count = Args->data.function.arg_count;
        A->data.super_expr.is_call = 1;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

// 'super' member access: super.method
expr(A) ::= SUPER(OP) DOT VARIABLE(Member). [MEMBER_PREC] {
    A = toad_node_new(ctx, TOAD_NODE_SUPER);
    if (A) {
        A->data.super_expr.member = toad_strdup(ctx, Member.start, Member.length);
        A->data.super_expr.args = NULL;
        A->data.super_expr.arg_count = 0;
        A->data.super_expr.is_call = 0;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= SUPER(OP) DOT VARIABLE(Member) LPAREN RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_SUPER);
    if (A) {
        A->data.super_expr.member = toad_strdup(ctx, Member.start, Member.length);
        A->data.super_expr.args = NULL;
        A->data.super_expr.arg_count = 0;
        A->data.super_expr.is_call = 1;
        toad_node_set_pos(A, &OP);
    }
}

expr(A) ::= SUPER(OP) DOT VARIABLE(Member) LPAREN expr(Arg) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_SUPER);
    if (A) {
        A->data.super_expr.member = toad_strdup(ctx, Member.start, Member.length);
        A->data.super_expr.args = (toad_node_t**)mem_alloc(ctx->arena, sizeof(toad_node_t*));
        if (!A->data.super_expr.args) {
            toad_record_parse_error(ctx, 1, "Parser out of memory");
            A = NULL;
        } else {
            A->data.super_expr.args[0] = Arg;
            A->data.super_expr.arg_count = 1;
            A->data.super_expr.is_call = 1;
            toad_node_set_pos(A, &OP);
        }
    }
}

expr(A) ::= SUPER(OP) DOT VARIABLE(Member) LPAREN expr_list_2plus(Args) RPAREN. {
    A = toad_node_new(ctx, TOAD_NODE_SUPER);
    if (A && Args) {
        A->data.super_expr.member = toad_strdup(ctx, Member.start, Member.length);
        A->data.super_expr.args = Args->data.function.args;
        A->data.super_expr.arg_count = Args->data.function.arg_count;
        A->data.super_expr.is_call = 1;
        toad_node_set_pos(A, &OP);
    } else {
        A = NULL;
    }
}

// 'instanceof' operator with class value expression: obj instanceof ClassName/bundle.Class
expr(A) ::= expr(Obj) INSTANCEOF(OP) expr(ClassExpr). [INSTANCEOF] {
    A = toad_node_new(ctx, TOAD_NODE_INSTANCEOF);
    if (A) {
        A->data.instanceof_expr.object = Obj;
        A->data.instanceof_expr.class_name =
            (ClassExpr && ClassExpr->type == TOAD_NODE_VARIABLE)
                ? ClassExpr->data.variable.name
                : NULL;
        A->data.instanceof_expr.class_expr = ClassExpr;
        toad_node_set_pos(A, &OP);
    }
}
