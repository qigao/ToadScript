#include "lexer.h"
#include <toad/engine.h>
#include <toad/grammar.h>
#include <toad/types.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>

static void toad_record_parse_error(toad_parse_ctx_t *ctx, int fatal, const char *fmt, ...);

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
    if (!ctx || !ctx->arena || (n && !s) || n == SIZE_MAX) {
        toad_record_parse_error(ctx, 1, "Parser input is too large");
        return NULL;
    }
    char *d = (char*)mem_alloc(ctx->arena, n + 1);
    if (!d) {
        toad_record_parse_error(ctx, 1, "Parser out of memory");
        return NULL;
    }
    memcpy(d, s, n);
    d[n] = '\0';
    return d;
}

static vstr toad_unescape_to_arena(toad_parse_ctx_t *ctx, const char *s, size_t n) {
    if (!ctx || !ctx->arena || (n && !s) || n == SIZE_MAX) {
        toad_record_parse_error(ctx, 1, "Parser input is too large");
        return vstr_from_buf(NULL, 0);
    }
    char *d = (char*)mem_alloc(ctx->arena, n + 1);
    size_t len = 0;
    if (!d) {
        toad_record_parse_error(ctx, 1, "Parser out of memory");
        return vstr_from_buf(NULL, 0);
    }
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

static char *toad_unescape_cstr(toad_parse_ctx_t *ctx, const char *s, size_t n) {
    vstr unescaped = toad_unescape_to_arena(ctx, s, n);
    return (char*)unescaped.data;
}

static int toad_arena_push_node(toad_parse_ctx_t *ctx, toad_node_t ***items,
                                size_t *count, toad_node_t *elem) {
    size_t old_count;
    if (!ctx || !items || !count) return 0;
    old_count = *count;
    if (old_count == SIZE_MAX) {
        toad_record_parse_error(ctx, 1, "Parser input is too large");
        return 0;
    }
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
    if (old_count == SIZE_MAX) {
        toad_record_parse_error(ctx, 1, "Parser input is too large");
        return 0;
    }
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
    if (old_count > SIZE_MAX / 2u) {
        toad_record_parse_error(ctx, 1, "Parser input is too large");
        return 0;
    }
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
        if (param_count > SIZE_MAX / sizeof(toad_node_t *)) {
            toad_record_parse_error(ctx, 1, "Parser input is too large");
            return NULL;
        }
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
    if (!node->data.function.name) return NULL;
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
    if (!node || (len && !data) || len == SIZE_MAX) return NULL;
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
    if (token->length == SIZE_MAX) {
        toad_record_parse_error(ctx, 1, "Parser input is too large");
        return NULL;
    }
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

static void toad_set_class_interfaces(toad_parse_ctx_t *ctx,
                                        toad_node_t *node,
                                        toad_node_t *interfaces) {
    if (!ctx || !node || !interfaces || interfaces->type != TOAD_NODE_VECTOR) return;
    size_t count = interfaces->data.vector.count;
    node->data.class_def.interface_names = NULL;
    node->data.class_def.interface_count = 0;
    if (count == 0) return;
    if (count > SIZE_MAX / sizeof(char *)) {
        toad_record_parse_error(ctx, 1, "Parser input is too large");
        return;
    }

    char **names = (char **)mem_alloc(ctx->arena, count * sizeof(char *));
    if (!names) {
        toad_record_parse_error(ctx, 1, "Parser out of memory");
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        toad_node_t *entry = interfaces->data.vector.elements[i];
        names[i] = (entry && entry->type == TOAD_NODE_VARIABLE)
            ? entry->data.variable.name
            : NULL;
    }
    node->data.class_def.interface_names = names;
    node->data.class_def.interface_count = count;
}

typedef struct {
    toad_parse_ctx_t ctx;
    toad_lexer_t lexer;
    toad_token_t tokens[3];
    size_t pending;
    unsigned depth;
} toad_parser_t;

typedef struct {
    toad_node_t **items;
    size_t count;
} node_list_t;

enum {
    PARSER_DEPTH_LIMIT = 512
};

enum {
    PREC_EXPRESSION = 1,
    PREC_ASSIGNMENT,
    PREC_ARROW,
    PREC_TERNARY,
    PREC_CONTROL_BODY,
    PREC_PIPE,
    PREC_NULLISH,
    PREC_OR,
    PREC_AND,
    PREC_EQUALITY,
    PREC_INSTANCEOF,
    PREC_COMPARISON,
    PREC_SUM,
    PREC_PRODUCT,
    PREC_POWER,
    PREC_PREFIX,
    PREC_POSTFIX
};

static toad_node_t *parse_expression(toad_parser_t *parser, int precedence);
static toad_node_t *parse_block(toad_parser_t *parser);

static toad_token_t peek(toad_parser_t *parser, size_t offset) {
    while (parser->pending <= offset) {
        toad_token_t token = {0};
        if (!parser->ctx.error) {
            int status = toad_lexer_next(&parser->lexer, &token);
            if (status < 0) {
                toad_record_parse_error(&parser->ctx, 1, "%s", parser->lexer.error);
            }
        }
        parser->tokens[parser->pending++] = token;
    }
    return parser->tokens[offset];
}

static int current(toad_parser_t *parser) {
    return peek(parser, 0).type;
}

static toad_token_t take(toad_parser_t *parser) {
    toad_token_t token = peek(parser, 0);
    --parser->pending;
    for (size_t i = 0; i < parser->pending; ++i) {
        parser->tokens[i] = parser->tokens[i + 1];
    }
    return token;
}

static int accept(toad_parser_t *parser, int type) {
    if (current(parser) != type || parser->ctx.error) return 0;
    take(parser);
    return 1;
}

static void expected(toad_parser_t *parser, toad_token_t token, const char *what) {
    if (parser->ctx.error) return;
    if (token.type) {
        int length = token.length > 32 ? 32 : (int)token.length;
        toad_record_parse_error(&parser->ctx, 1,
            "Syntax error at line %d, col %d near '%.*s': expected %s",
            token.line, token.column, length, token.start, what);
    } else {
        toad_record_parse_error(&parser->ctx, 1,
            "Syntax error at line %d, col %d at end of input: expected %s",
            token.line, token.column, what);
    }
}

static int expect(toad_parser_t *parser, int type, const char *what) {
    if (accept(parser, type)) return 1;
    expected(parser, peek(parser, 0), what);
    return 0;
}

static int enter_expression(toad_parser_t *parser) {
    if (parser->ctx.error) return 0;
    if (parser->depth >= PARSER_DEPTH_LIMIT) {
        toad_token_t token = peek(parser, 0);
        toad_record_parse_error(&parser->ctx, 1, "Parser nesting limit at line %d, col %d",
                                token.line, token.column);
        return 0;
    }
    ++parser->depth;
    return 1;
}

static int is_identifier(int type) {
    return type == toad_TOKEN_VARIABLE || type == toad_TOKEN_MAP ||
           type == toad_TOKEN_ASYNC;
}

static toad_token_t identifier(toad_parser_t *parser, const char *what) {
    toad_token_t token = peek(parser, 0);
    if (is_identifier(token.type)) return take(parser);
    expected(parser, token, what);
    return (toad_token_t){0};
}

static char *name_from_token(toad_parser_t *parser, toad_token_t token) {
    if (!token.start) return NULL;
    return toad_strdup(&parser->ctx, token.start, token.length);
}

static toad_node_t *make_node(toad_parser_t *parser, toad_node_type_t type,
                              toad_token_t token) {
    toad_node_t *node = toad_node_new(&parser->ctx, type);
    if (!node) toad_record_parse_error(&parser->ctx, 1, "Parser out of memory");
    toad_node_set_pos(node, &token);
    return node;
}

static toad_node_t *make_variable(toad_parser_t *parser, toad_token_t token) {
    toad_node_t *node = make_node(parser, TOAD_NODE_VARIABLE, token);
    if (node) node->data.variable.name = name_from_token(parser, token);
    return node;
}

static toad_node_t *parse_expr(toad_parser_t *parser) {
    return parse_expression(parser, PREC_EXPRESSION);
}

static int push(toad_parser_t *parser, node_list_t *list, toad_node_t *node) {
    return node && toad_arena_push_node(&parser->ctx, &list->items, &list->count, node);
}

static int parse_list(toad_parser_t *parser, int close, const char *closing,
                      node_list_t *list, toad_node_t *(*parse_item)(toad_parser_t *)) {
    if (accept(parser, close)) return 1;
    do {
        if (!push(parser, list, parse_item(parser))) return 0;
    } while (accept(parser, toad_TOKEN_COMMA));
    return expect(parser, close, closing);
}

static int parse_args(toad_parser_t *parser, node_list_t *args) {
    return expect(parser, toad_TOKEN_LPAREN, "'('") &&
           parse_list(parser, toad_TOKEN_RPAREN, "')' after arguments", args, parse_expr);
}

static toad_node_t *parse_block_contents(toad_parser_t *parser, int switch_body) {
    toad_node_t *block = toad_node_new(&parser->ctx, TOAD_NODE_BLOCK);
    if (!block) return NULL;
    while (!parser->ctx.error) {
        int type = current(parser);
        if (type == 0 || type == toad_TOKEN_RBRACE ||
            (switch_body && (type == toad_TOKEN_CASE || type == toad_TOKEN_DEFAULT))) {
            break;
        }
        if (type == toad_TOKEN_SEMICOLON) {
            toad_token_t semicolon = take(parser);
            if (!block->line) toad_node_set_pos(block, &semicolon);
            continue;
        }
        toad_node_t *statement = parse_expr(parser);
        if (!statement) return NULL;
        if (!block->line) toad_node_copy_pos(block, statement);
        if ((statement->type != TOAD_NODE_BLOCK || statement->data.block.count) &&
            !toad_arena_push_node(&parser->ctx, &block->data.block.statements,
                                  &block->data.block.count, statement)) {
            return NULL;
        }
        accept(parser, toad_TOKEN_SEMICOLON);
    }
    return block;
}

static toad_node_t *parse_block(toad_parser_t *parser) {
    if (!expect(parser, toad_TOKEN_LBRACE, "'{' to start a block")) return NULL;
    toad_node_t *node = parse_block_contents(parser, 0);
    return node && expect(parser, toad_TOKEN_RBRACE, "'}' to close the block") ? node : NULL;
}

static toad_node_t *parse_parenthesized(toad_parser_t *parser, const char *closing) {
    if (!expect(parser, toad_TOKEN_LPAREN, "'('")) return NULL;
    toad_node_t *expr = parse_expr(parser);
    return expr && expect(parser, toad_TOKEN_RPAREN, closing) ? expr : NULL;
}

static toad_node_t *parse_if(toad_parser_t *parser, toad_token_t op) {
    toad_node_t *condition = parse_parenthesized(parser, "')' after the condition");
    if (!condition) return NULL;
    toad_node_t *then_branch = parse_expression(parser, PREC_CONTROL_BODY);
    if (!then_branch) return NULL;

    toad_node_t *else_branch = NULL;
    if (accept(parser, toad_TOKEN_ELSE)) {
        else_branch = parse_expr(parser);
        if (!else_branch) return NULL;
    }
    toad_node_t *node = toad_fold_if(&parser->ctx, condition, then_branch, else_branch);
    toad_node_set_pos(node, &op);
    return node;
}

static toad_node_t *parse_for(toad_parser_t *parser, toad_token_t op) {
    if (!expect(parser, toad_TOKEN_LPAREN, "'(' after for")) return NULL;
    int var = current(parser) == toad_TOKEN_VAR;
    if (is_identifier(peek(parser, var).type) && peek(parser, var + 1).type == toad_TOKEN_IN) {
        if (var) take(parser);
        toad_token_t name = take(parser);
        take(parser);
        toad_node_t *collection = parse_expr(parser);
        if (!collection || !expect(parser, toad_TOKEN_RPAREN, "')' after the collection")) return NULL;
        toad_node_t *body = parse_expr(parser);
        if (!body) return NULL;
        toad_node_t *node = make_node(parser, TOAD_NODE_FOR_IN, op);
        if (node) {
            node->data.for_in.var_name = name_from_token(parser, name);
            node->data.for_in.collection = collection;
            node->data.for_in.body = body;
        }
        return node;
    }

    toad_node_t *init = current(parser) == toad_TOKEN_SEMICOLON ? NULL : parse_expr(parser);
    if (!expect(parser, toad_TOKEN_SEMICOLON, "';' after the for initializer")) return NULL;
    toad_node_t *cond = current(parser) == toad_TOKEN_SEMICOLON ? NULL : parse_expr(parser);
    if (!expect(parser, toad_TOKEN_SEMICOLON, "';' after the for condition")) return NULL;
    toad_node_t *post = current(parser) == toad_TOKEN_RPAREN ? NULL : parse_expr(parser);
    if (!expect(parser, toad_TOKEN_RPAREN, "')' after the for expression")) return NULL;
    toad_node_t *body = parse_expr(parser);
    if (!body) return NULL;
    toad_node_t *node = make_node(parser, TOAD_NODE_FOR, op);
    if (node) {
        node->data.for_loop.init = init;
        node->data.for_loop.condition = cond;
        node->data.for_loop.post = post;
        node->data.for_loop.body = body;
    }
    return node;
}

static toad_node_t *parse_switch(toad_parser_t *parser, toad_token_t op) {
    toad_node_t *value = parse_parenthesized(parser, "')' after the switch value");
    if (!value || !expect(parser, toad_TOKEN_LBRACE, "'{' after the switch value")) return NULL;
    toad_node_t *node = make_node(parser, TOAD_NODE_SWITCH, op);
    if (!node) return NULL;
    node->data.switch_stmt.value = value;
    while (current(parser) != toad_TOKEN_RBRACE && !parser->ctx.error) {
        int is_default = accept(parser, toad_TOKEN_DEFAULT);
        toad_node_t *case_value = NULL;
        if (!is_default) {
            if (!expect(parser, toad_TOKEN_CASE, "case, default, or '}'")) return NULL;
            case_value = parse_expr(parser);
            if (!case_value) return NULL;
        }
        if (!expect(parser, toad_TOKEN_COLON, "':' after the switch label")) return NULL;
        toad_node_t *body = parse_block_contents(parser, 1);
        if (!body) return NULL;
        if (is_default) {
            node->data.switch_stmt.default_case = body;
        } else if (!toad_arena_push_switch_case(&parser->ctx, node, case_value, body)) {
            return NULL;
        }
    }
    return expect(parser, toad_TOKEN_RBRACE, "'}' after switch cases") ? node : NULL;
}

static toad_node_t *parse_try(toad_parser_t *parser, toad_token_t op) {
    toad_node_t *body = parse_block(parser);
    if (!body || !expect(parser, toad_TOKEN_CATCH, "catch after the try block")) return NULL;
    char *name = NULL;
    if (accept(parser, toad_TOKEN_LPAREN)) {
        name = name_from_token(parser, identifier(parser, "a catch variable"));
        if (!name || !expect(parser, toad_TOKEN_RPAREN, "')' after the catch variable")) return NULL;
    }
    toad_node_t *handler = parse_block(parser);
    if (!handler) return NULL;
    toad_node_t *node = make_node(parser, TOAD_NODE_TRY_CATCH, op);
    if (node) {
        node->data.try_catch.try_body = body;
        node->data.try_catch.catch_var = name;
        node->data.try_catch.catch_body = handler;
    }
    return node;
}

static toad_node_t *parse_map(toad_parser_t *parser, toad_token_t open, int bare, int empty_allowed) {
    toad_node_t *node = make_node(parser, TOAD_NODE_MAP_LITERAL, open);
    if (!node) return NULL;
    if (empty_allowed && accept(parser, toad_TOKEN_RBRACE)) return node;
    do {
        toad_token_t key = peek(parser, 0);
        char *name = NULL;
        toad_node_t *value;
        if (accept(parser, toad_TOKEN_SPREAD)) {
            value = parse_expr(parser);
        } else if (accept(parser, toad_TOKEN_STRING)) {
            name = toad_unescape_cstr(&parser->ctx, key.start + 1, key.length - 2);
            if (!name || !expect(parser, toad_TOKEN_COLON, "':' after the map key")) return NULL;
            value = parse_expr(parser);
        } else {
            key = identifier(parser, "a map key or spread");
            if (!key.type) return NULL;
            name = name_from_token(parser, key);
            if (!name) return NULL;
            if (accept(parser, toad_TOKEN_COLON)) {
                value = parse_expr(parser);
            } else {
                value = make_variable(parser, key);
            }
        }
        if (!value || !toad_arena_push_map_entry(&parser->ctx, node, name, value)) return NULL;
        if (bare && node->data.map_literal.count == 1) toad_node_set_pos(node, &key);
    } while (accept(parser, toad_TOKEN_COMMA));
    return expect(parser, toad_TOKEN_RBRACE, "'}' after map entries") ? node : NULL;
}

static toad_node_t *parse_vector(toad_parser_t *parser, toad_token_t op, int empty_allowed) {
    node_list_t list = {0};
    if (!empty_allowed && current(parser) == toad_TOKEN_RBRACKET) {
        expected(parser, peek(parser, 0), "a destructuring target");
        return NULL;
    }
    if (!parse_list(parser, toad_TOKEN_RBRACKET, "']' after vector elements", &list, parse_expr)) {
        return NULL;
    }
    toad_node_t *node = make_node(parser, TOAD_NODE_VECTOR, op);
    if (node) {
        node->data.vector.elements = list.items;
        node->data.vector.count = list.count;
        if (list.count) toad_node_copy_pos(node, list.items[0]);
    }
    return node;
}

static toad_node_t *parse_function(toad_parser_t *parser, toad_token_t op) {
    int is_async = op.type == toad_TOKEN_ASYNC;
    if (is_async) take(parser); /* The caller recognized 'async function'. */
    char *name = NULL;
    if (is_identifier(current(parser))) name = name_from_token(parser, take(parser));
    node_list_t args = {0};
    if (!parse_args(parser, &args) ||
        !toad_validate_param_list(&parser->ctx, args.items, args.count,
                                  "Invalid function parameter pattern")) {
        return NULL;
    }
    toad_node_t *body = parse_block(parser);
    if (!body) return NULL;
    if (is_async) {
        toad_node_t *callback = toad_make_function_node(&parser->ctx,
            TOAD_NODE_FUNCTION_EXPRESSION, NULL, NULL, 0, body, &op, 0, 0);
        body = toad_make_unary_call(&parser->ctx, TOAD_ASYNC_SUBMIT_NAME, callback, &op);
        if (!body) return NULL;
    }
    return toad_make_function_node(&parser->ctx,
        name ? TOAD_NODE_FUNCTION_DEFINITION : TOAD_NODE_FUNCTION_EXPRESSION,
        name, args.items, args.count, body, &op, is_async, toad_TOKEN_RETURN);
}

static char *parse_type_name(toad_parser_t *parser) {
    toad_token_t token = peek(parser, 0);
    switch (token.type) {
        case toad_TOKEN_FUNC:
            take(parser);
            return toad_strdup(&parser->ctx, "function", 8);
        case toad_TOKEN_NULL:
            take(parser);
            return toad_strdup(&parser->ctx, "null", 4);
        case toad_TOKEN_CLASS:
            take(parser);
            return name_from_token(parser, token);
        default:
            return name_from_token(parser, identifier(parser, "a type name"));
    }
}

static toad_node_t *parse_method_param(toad_parser_t *parser) {
    toad_token_t name = identifier(parser, "a parameter name");
    if (!name.type) return NULL;
    toad_node_t *variable = make_variable(parser, name);
    if (!variable || !accept(parser, toad_TOKEN_COLON)) return variable;
    char *type = parse_type_name(parser);
    if (!type) return NULL;
    toad_node_t *parameter = make_node(parser, TOAD_NODE_MEMBER_ACCESS, name);
    if (parameter) {
        parameter->data.member_access.object = variable;
        parameter->data.member_access.member = type;
    }
    return parameter;
}

static toad_node_t *parse_class_member(toad_parser_t *parser, int is_interface) {
    toad_token_t start = peek(parser, 0);
    toad_token_t name;
    int access = -1;
    int is_abstract = 0;
    int is_static = 0;
    int is_override = 0;
    int is_final = 0;
    while (!parser->ctx.error) {
        int kind = current(parser);
        switch (kind) {
            case toad_TOKEN_PUBLIC:
            case toad_TOKEN_PROTECTED:
            case toad_TOKEN_PRIVATE: {
                int level = kind == toad_TOKEN_PUBLIC ? TOAD_ACCESS_PUBLIC :
                    (kind == toad_TOKEN_PROTECTED ? TOAD_ACCESS_PROTECTED : TOAD_ACCESS_PRIVATE);
                toad_apply_access_modifier(&parser->ctx, &access, level);
                break;
            }
            case toad_TOKEN_ABSTRACT:
                toad_apply_flag_modifier(&parser->ctx, &is_abstract, "abstract");
                break;
            case toad_TOKEN_STATIC:
                toad_apply_flag_modifier(&parser->ctx, &is_static, "static");
                break;
            case toad_TOKEN_OVERRIDE:
                toad_apply_flag_modifier(&parser->ctx, &is_override, "override");
                break;
            case toad_TOKEN_FINAL:
                toad_apply_flag_modifier(&parser->ctx, &is_final, "final");
                break;
            default:
                goto modifiers_done;
        }
        if (is_interface && kind != toad_TOKEN_PUBLIC && kind != toad_TOKEN_STATIC) {
            expected(parser, peek(parser, 0), "a public or static interface method");
            return NULL;
        }
        take(parser);
    }
modifiers_done:
    if (parser->ctx.error) return NULL;
    int constructor = current(parser) == toad_TOKEN_CONSTRUCTOR;
    name = constructor ? take(parser) : identifier(parser, "a member name");
    if (!name.type) return NULL;
    if (accept(parser, toad_TOKEN_LPAREN)) {
        node_list_t args = {0};
        if (constructor && (is_static || is_abstract || is_interface)) {
            expected(parser, name, "an instance constructor");
            return NULL;
        }
        if (!parse_list(parser, toad_TOKEN_RPAREN, "')' after parameters", &args, parse_method_param)) {
            return NULL;
        }
        toad_node_t *body = NULL;
        if (is_interface || is_abstract) {
            if (!expect(parser, toad_TOKEN_SEMICOLON, "';' after the method signature")) return NULL;
        } else {
            body = parse_block(parser);
            if (!body) return NULL;
        }
        toad_node_t *method = make_node(parser, TOAD_NODE_METHOD, start);
        if (method) {
            method->data.method.name = name_from_token(parser, name);
            method->data.method.arg_params = args.items;
            method->data.method.arg_count = args.count;
            method->data.method.body = body;
            method->data.method.is_static = is_static;
            method->data.method.is_abstract = is_interface || is_abstract;
            method->data.method.access_level = access;
            method->data.method.is_override = is_override;
            method->data.method.is_final = is_final;
            toad_finalize_member_access(method);
        }
        return method;
    }
    if (is_interface || constructor || is_abstract || is_override || is_final) {
        expected(parser, peek(parser, 0), "'(' after the method name");
        return NULL;
    }
    char *type = NULL;
    if (accept(parser, toad_TOKEN_COLON)) {
        type = parse_type_name(parser);
        if (!type) return NULL;
    }
    toad_node_t *initializer = NULL;
    if (accept(parser, toad_TOKEN_EQUAL)) {
        initializer = parse_expr(parser);
        if (!initializer) return NULL;
    }
    if (!expect(parser, toad_TOKEN_SEMICOLON, "';' after the field declaration")) return NULL;
    toad_node_t *field = make_node(parser, TOAD_NODE_FIELD_DECL, start);
    if (field) {
        field->data.field_decl.name = name_from_token(parser, name);
        field->data.field_decl.declared_type = type;
        field->data.field_decl.initializer = initializer;
        field->data.field_decl.is_static = is_static;
        field->data.field_decl.access_level = access;
        toad_finalize_member_access(field);
    }
    return field;
}

static toad_node_t *parse_class(toad_parser_t *parser, toad_token_t op) {
    const int is_interface = op.type == toad_TOKEN_INTERFACE;
    if ((op.type == toad_TOKEN_FINAL || op.type == toad_TOKEN_ABSTRACT) &&
        !expect(parser, toad_TOKEN_CLASS, "class after the modifier")) return NULL;

    toad_token_t name = identifier(parser, "a class or interface name");
    if (!name.type) return NULL;
    toad_node_t *node = make_node(parser, TOAD_NODE_CLASS_DEF, op);
    if (!node) return NULL;
    node->data.class_def.name = name_from_token(parser, name);
    node->data.class_def.is_abstract = is_interface || op.type == toad_TOKEN_ABSTRACT;
    node->data.class_def.is_interface = is_interface;
    node->data.class_def.is_final = op.type == toad_TOKEN_FINAL;
    int extends = accept(parser, toad_TOKEN_EXTENDS);
    if (!is_interface && extends) {
        node->data.class_def.parent_name =
            name_from_token(parser, identifier(parser, "a parent class name"));
        if (!node->data.class_def.parent_name) return NULL;
    }
    if (is_interface ? extends : accept(parser, toad_TOKEN_IMPLEMENTS)) {
        toad_node_t *interfaces = toad_node_new(&parser->ctx, TOAD_NODE_VECTOR);
        if (!interfaces) return NULL;
        do {
            toad_token_t entry = identifier(parser, "an interface name");
            if (!entry.type ||
                !toad_arena_push_node(&parser->ctx, &interfaces->data.vector.elements,
                    &interfaces->data.vector.count, make_variable(parser, entry))) {
                return NULL;
            }
        } while (accept(parser, toad_TOKEN_COMMA));
        toad_set_class_interfaces(&parser->ctx, node, interfaces);
    }
    if (!expect(parser, toad_TOKEN_LBRACE, "'{' before the member declarations")) return NULL;
    while (current(parser) != toad_TOKEN_RBRACE && !parser->ctx.error) {
        toad_node_t *member = parse_class_member(parser, is_interface);
        if (!member || !toad_arena_push_node(&parser->ctx, &node->data.class_def.methods,
                                             &node->data.class_def.method_count, member)) {
            return NULL;
        }
    }
    return expect(parser, toad_TOKEN_RBRACE, "'}' after the member declarations") ? node : NULL;
}

static toad_node_t *make_assignment(toad_parser_t *parser, toad_node_t *target,
                                   toad_node_t *value, toad_token_t op, int constant) {
    if (!target || !value) return NULL;
    toad_node_t *node;
    switch (target->type) {
        case TOAD_NODE_VARIABLE:
            node = make_node(parser, constant ? TOAD_NODE_CONSTANT_DECL : TOAD_NODE_ASSIGNMENT, op);
            if (node) {
                node->data.assignment.name = target->data.variable.name;
                node->data.assignment.value = value;
            }
            return node;
        case TOAD_NODE_VECTOR:
        case TOAD_NODE_MAP_LITERAL:
            node = make_node(parser, TOAD_NODE_DESTRUCTURING_ASSIGNMENT, op);
            if (node) {
                node->data.destructuring.targets = target;
                node->data.destructuring.value = value;
                node->data.destructuring.is_constant = constant;
            }
            return node;
        case TOAD_NODE_MEMBER_ACCESS:
        case TOAD_NODE_SUPER:
            if (target->type == TOAD_NODE_MEMBER_ACCESS ?
                !target->data.member_access.optional :
                target->data.super_expr.member && !target->data.super_expr.is_call) {
                node = make_node(parser, TOAD_NODE_MEMBER_SET, op);
                if (node) {
                    if (target->type == TOAD_NODE_MEMBER_ACCESS) {
                        node->data.member_set.object = target->data.member_access.object;
                        node->data.member_set.member = target->data.member_access.member;
                    } else {
                        node->data.member_set.object = target;
                        node->data.member_set.member = target->data.super_expr.member;
                    }
                    node->data.member_set.value = value;
                }
                return node;
            }
            break;
        case TOAD_NODE_FUNCTION_CALL:
            for (size_t i = 0; i < target->data.function.arg_count; ++i) {
                toad_node_type_t type = target->data.function.args[i]->type;
                if (type != TOAD_NODE_VARIABLE && type != TOAD_NODE_VECTOR &&
                    type != TOAD_NODE_MAP_LITERAL) {
                    toad_record_parse_error(&parser->ctx, 1,
                        "Invalid function parameter pattern at line %d, col %d", op.line, op.column);
                    return NULL;
                }
            }
            return toad_make_function_node(&parser->ctx, TOAD_NODE_FUNCTION_DEFINITION,
                target->data.function.name, target->data.function.args,
                target->data.function.arg_count, value, &op, 0, 0);
        default:
            break;
    }
    toad_record_parse_error(&parser->ctx, 1,
        "Invalid l-value for assignment at line %d, col %d", op.line, op.column);
    return NULL;
}

static toad_node_t *parse_declaration(toad_parser_t *parser, toad_token_t op) {
    toad_node_t *target;
    if (current(parser) == toad_TOKEN_LBRACKET) {
        target = parse_vector(parser, take(parser), 0);
    } else if (current(parser) == toad_TOKEN_MAP && peek(parser, 1).type == toad_TOKEN_LBRACE) {
        toad_token_t map = take(parser);
        take(parser);
        target = parse_map(parser, map, 0, 0);
    } else {
        toad_token_t name = identifier(parser, "a variable name or a destructuring pattern");
        if (!name.type) return NULL;
        target = make_variable(parser, name);
    }
    if (!target || !expect(parser, toad_TOKEN_EQUAL, "'=' after the declaration target")) return NULL;
    return make_assignment(parser, target, parse_expression(parser, PREC_ASSIGNMENT), op,
                           op.type == toad_TOKEN_CONST);
}

static toad_node_t *parse_arrow(toad_parser_t *parser, node_list_t params, toad_token_t op) {
    if (!toad_validate_param_list(&parser->ctx, params.items, params.count,
                                  "Invalid arrow function parameter pattern")) return NULL;
    toad_node_t *body = parse_expression(parser, PREC_ARROW);
    if (!body) return NULL;
    return toad_make_function_node(&parser->ctx, TOAD_NODE_FUNCTION_EXPRESSION,
            NULL, params.items, params.count, body, &op, 1, toad_TOKEN_RETURN);
}

static toad_node_t *parse_group(toad_parser_t *parser) {
    if (current(parser) != toad_TOKEN_RPAREN) {
        toad_node_t *first = parse_expr(parser);
        if (!first) return NULL;
        if (!accept(parser, toad_TOKEN_COMMA)) {
            return expect(parser, toad_TOKEN_RPAREN, "')' after the expression") ? first : NULL;
        }
        node_list_t params = {0};
        if (!push(parser, &params, first)) return NULL;
        do {
            if (!push(parser, &params, parse_expr(parser))) return NULL;
        } while (accept(parser, toad_TOKEN_COMMA));
        if (!expect(parser, toad_TOKEN_RPAREN, "')' after arrow parameters")) return NULL;
        toad_token_t arrow = peek(parser, 0);
        return expect(parser, toad_TOKEN_ARROW, "'=>' after arrow parameters") ?
            parse_arrow(parser, params, arrow) : NULL;
    }
    take(parser);
    toad_token_t arrow = peek(parser, 0);
    return expect(parser, toad_TOKEN_ARROW, "'=>' after '()'") ?
        parse_arrow(parser, (node_list_t){0}, arrow) : NULL;
}

static toad_node_t *parse_super(toad_parser_t *parser, toad_token_t op) {
    char *member = NULL;
    if (accept(parser, toad_TOKEN_DOT)) {
        member = name_from_token(parser, identifier(parser, "a super member name"));
        if (!member) return NULL;
    }
    int is_call = current(parser) == toad_TOKEN_LPAREN;
    node_list_t args = {0};
    if (is_call) {
        if (!parse_args(parser, &args)) return NULL;
    } else if (!member) {
        expected(parser, peek(parser, 0), "'(' or '.' after super");
        return NULL;
    }
    toad_node_t *node = make_node(parser, TOAD_NODE_SUPER, op);
    if (node) {
        node->data.super_expr.member = member;
        node->data.super_expr.args = args.items;
        node->data.super_expr.arg_count = args.count;
        node->data.super_expr.is_call = is_call;
    }
    return node;
}

static toad_node_t *parse_new(toad_parser_t *parser, toad_token_t op) {
    char *name = name_from_token(parser, identifier(parser, "a class name after new"));
    node_list_t args = {0};
    if (!name || !parse_args(parser, &args)) return NULL;
    toad_node_t *node = make_node(parser, TOAD_NODE_NEW, op);
    if (node) {
        node->data.new_expr.class_name = name;
        node->data.new_expr.args = args.items;
        node->data.new_expr.arg_count = args.count;
    }
    return node;
}

static toad_node_t *parse_loop(toad_parser_t *parser, toad_token_t op) {
    toad_node_t *condition;
    toad_node_t *body;
    if (op.type == toad_TOKEN_WHILE) {
        condition = parse_parenthesized(parser, "')' after the while condition");
        if (!condition) return NULL;
        body = parse_expr(parser);
        if (!body) return NULL;
        toad_node_t *node = make_node(parser, TOAD_NODE_WHILE, op);
        if (node) {
            node->data.while_loop.condition = condition;
            node->data.while_loop.body = body;
        }
        return node;
    }
    body = parse_expr(parser);
    if (!body || !expect(parser, toad_TOKEN_WHILE, "while after the do body")) return NULL;
    condition = parse_parenthesized(parser, "')' after the do-while condition");
    if (!condition) return NULL;
    toad_node_t *node = make_node(parser, TOAD_NODE_DO_WHILE, op);
    if (node) {
        node->data.do_while.condition = condition;
        node->data.do_while.body = body;
    }
    return node;
}

static toad_node_t *parse_flow(toad_parser_t *parser, toad_token_t op) {
    toad_node_t *value = NULL;
    if (op.type == toad_TOKEN_THROW ||
        (op.type == toad_TOKEN_RETURN && current(parser) != toad_TOKEN_SEMICOLON)) {
        value = parse_expression(parser, PREC_ASSIGNMENT);
        if (!value) return NULL;
    }
    toad_node_t *node = make_node(parser,
        op.type == toad_TOKEN_THROW ? TOAD_NODE_THROW : TOAD_NODE_FLOW, op);
    if (node) {
        if (op.type == toad_TOKEN_THROW) {
            node->data.throw_stmt.value = value;
        } else {
            node->data.flow.type = op.type;
            node->data.flow.value = value;
        }
    }
    return node;
}


static toad_node_t *parse_template(toad_parser_t *parser, toad_token_t open) {
    node_list_t parts = {0};
    toad_template_boundary_t boundary;
    do {
        toad_token_t text;
        boundary = toad_lexer_template_text(&parser->lexer, &text);
        if (boundary == TOAD_TEMPLATE_UNTERMINATED) {
            toad_record_parse_error(&parser->ctx, 1,
                "Unterminated template literal at line %d, col %d", open.line, open.column);
            return NULL;
        }
        if (text.length || !parts.count) {
            toad_node_t *literal = toad_make_raw_string_node(&parser->ctx, text.start,
                                                            text.length, &text);
            if (!push(parser, &parts, literal)) return NULL;
        }
        if (boundary == TOAD_TEMPLATE_EXPRESSION) {
            if (current(parser) == toad_TOKEN_RBRACE &&
                peek(parser, 0).start == text.start + text.length + 2) {
                // An empty interpolation has historically contributed no text.
                take(parser);
                continue;
            }
            toad_node_t *block = parse_block_contents(parser, 0);
            if (!block || !expect(parser, toad_TOKEN_RBRACE, "'}' to close the template interpolation") ||
                !push(parser, &parts, block)) return NULL;
        }
    } while (boundary != TOAD_TEMPLATE_END);

    toad_node_t *node = make_node(parser, TOAD_NODE_TEMPLATE_STRING, open);
    if (node) {
        ++open.start;
        open.length = (size_t)(parser->lexer.cursor - 1 - open.start);
        node->data.template_string.template_str = name_from_token(parser, open);
        node->data.template_string.len = open.length;
        node->data.template_string.parts = parts.items;
        node->data.template_string.part_count = parts.count;
    }
    return node;
}

static toad_node_t *parse_prefix(toad_parser_t *parser) {
    toad_token_t op = take(parser);
    toad_node_t *node;
    switch (op.type) {
        case toad_TOKEN_NUMBER:
            node = make_node(parser, TOAD_NODE_NUMBER, op);
            if (node) node->data.number = op.num_value;
            return node;
        case toad_TOKEN_INTEGER:
            node = make_node(parser, TOAD_NODE_INTEGER, op);
            if (node) node->data.integer = op.int_value;
            return node;
        case toad_TOKEN_STRING:
            node = make_node(parser, TOAD_NODE_STRING, op);
            if (node) {
                node->data.string.value = toad_unescape_to_arena(&parser->ctx,
                                                               op.start + 1, op.length - 2);
            }
            return node;
        case toad_TOKEN_TEMPLATE:
            return parse_template(parser, op);
        case toad_TOKEN_REGEX:
            return toad_make_regex_literal(&parser->ctx, &op);
        case toad_TOKEN_NULL:
            return make_node(parser, TOAD_NODE_NULL, op);
        case toad_TOKEN_THIS:
            return make_node(parser, TOAD_NODE_THIS, op);
        case toad_TOKEN_SUPER:
            return parse_super(parser, op);
        case toad_TOKEN_NEW:
            return parse_new(parser, op);
        case toad_TOKEN_ASYNC:
            if (current(parser) == toad_TOKEN_FUNC) return parse_function(parser, op);
            return make_variable(parser, op);
        case toad_TOKEN_MAP:
            if (accept(parser, toad_TOKEN_LBRACE)) return parse_map(parser, op, 0, 1);
            return make_variable(parser, op);
        case toad_TOKEN_VARIABLE:
            return make_variable(parser, op);
        case toad_TOKEN_LPAREN:
            return parse_group(parser);
        case toad_TOKEN_LBRACKET:
            return parse_vector(parser, op, 1);
        case toad_TOKEN_LBRACE:
            if ((is_identifier(current(parser)) || current(parser) == toad_TOKEN_STRING) &&
                peek(parser, 1).type == toad_TOKEN_COLON) {
                return parse_map(parser, op, 1, 0);
            }
            node = parse_block_contents(parser, 0);
            return node && expect(parser, toad_TOKEN_RBRACE, "'}' after the block") ? node : NULL;
        case toad_TOKEN_NOT:
        case toad_TOKEN_MINUS:
        case toad_TOKEN_PLUS:
        case toad_TOKEN_AWAIT:
        case toad_TOKEN_SPREAD: {
            toad_node_t *operand = parse_expression(parser, PREC_PREFIX);
            if (!operand) return NULL;
            if (op.type == toad_TOKEN_AWAIT) {
                return toad_make_unary_call(&parser->ctx, "await", operand, &op);
            }
            if (op.type == toad_TOKEN_SPREAD) {
                node = make_node(parser, TOAD_NODE_SPREAD, op);
                if (node) node->data.spread.child = operand;
                return node;
            }
            node = toad_fold_unary(&parser->ctx, op.type, operand);
            toad_node_set_pos(node, &op);
            return node;
        }
        case toad_TOKEN_VAR:
        case toad_TOKEN_CONST:
            return parse_declaration(parser, op);
        case toad_TOKEN_FUNC:
            return parse_function(parser, op);
        case toad_TOKEN_IF:
            return parse_if(parser, op);
        case toad_TOKEN_FOR:
            return parse_for(parser, op);
        case toad_TOKEN_WHILE:
        case toad_TOKEN_DO:
            return parse_loop(parser, op);
        case toad_TOKEN_SWITCH:
            return parse_switch(parser, op);
        case toad_TOKEN_TRY:
            return parse_try(parser, op);
        case toad_TOKEN_BREAK:
        case toad_TOKEN_CONTINUE:
        case toad_TOKEN_RETURN:
        case toad_TOKEN_THROW:
            return parse_flow(parser, op);
        case toad_TOKEN_CLASS:
        case toad_TOKEN_INTERFACE:
        case toad_TOKEN_ABSTRACT:
        case toad_TOKEN_FINAL:
            return parse_class(parser, op);
        default:
            expected(parser, op, "an expression");
            return NULL;
    }
}

static int infix_precedence(int type) {
    switch (type) {
        case toad_TOKEN_EQUAL:
        case toad_TOKEN_ASSIGN_ADD:
        case toad_TOKEN_ASSIGN_SUB:
        case toad_TOKEN_ASSIGN_MUL:
        case toad_TOKEN_ASSIGN_DIV:
            return PREC_ASSIGNMENT;
        case toad_TOKEN_ARROW: return PREC_ARROW;
        case toad_TOKEN_QUESTION: return PREC_TERNARY;
        case toad_TOKEN_PIPE: return PREC_PIPE;
        case toad_TOKEN_NULLISH: return PREC_NULLISH;
        case toad_TOKEN_OR: return PREC_OR;
        case toad_TOKEN_AND: return PREC_AND;
        case toad_TOKEN_EQ:
        case toad_TOKEN_NE:
            return PREC_EQUALITY;
        case toad_TOKEN_INSTANCEOF: return PREC_INSTANCEOF;
        case toad_TOKEN_LT:
        case toad_TOKEN_LE:
        case toad_TOKEN_GT:
        case toad_TOKEN_GE:
            return PREC_COMPARISON;
        case toad_TOKEN_PLUS:
        case toad_TOKEN_MINUS:
            return PREC_SUM;
        case toad_TOKEN_MULTIPLY:
        case toad_TOKEN_DIVIDE:
        case toad_TOKEN_MOD:
            return PREC_PRODUCT;
        case toad_TOKEN_POWER: return PREC_POWER;
        case toad_TOKEN_LPAREN:
        case toad_TOKEN_DOT:
        case toad_TOKEN_QUESTION_DOT:
        case toad_TOKEN_LBRACKET:
            return PREC_POSTFIX;
        default:
            return 0;
    }
}

static toad_node_t *parse_call(toad_parser_t *parser, toad_node_t *callee, toad_token_t op) {
    if (callee->type != TOAD_NODE_VARIABLE) {
        toad_record_parse_error(&parser->ctx, 1, "Invalid function call at line %d, col %d",
                                op.line, op.column);
        return NULL;
    }
    node_list_t args = {0};
    if (!parse_list(parser, toad_TOKEN_RPAREN, "')' after call arguments", &args, parse_expr)) {
        return NULL;
    }
    toad_node_t *node = make_node(parser, TOAD_NODE_FUNCTION_CALL, op);
    if (node) {
        node->data.function.name = callee->data.variable.name;
        node->data.function.args = args.items;
        node->data.function.arg_count = args.count;
        toad_node_copy_pos(node, callee);
    }
    return node;
}

static toad_node_t *parse_member(toad_parser_t *parser, toad_node_t *receiver, toad_token_t op) {
    toad_token_t member = identifier(parser, "a member name after '.'");
    if (!member.type) return NULL;
    if (op.type == toad_TOKEN_DOT && accept(parser, toad_TOKEN_LPAREN)) {
        node_list_t args = {0};
        if (!parse_list(parser, toad_TOKEN_RPAREN, "')' after call arguments", &args, parse_expr)) {
            return NULL;
        }
        toad_node_t *node = make_node(parser, TOAD_NODE_MEMBER_CALL, op);
        if (node) {
            node->data.member_call.object = receiver;
            node->data.member_call.method = name_from_token(parser, member);
            node->data.member_call.args = args.items;
            node->data.member_call.arg_count = args.count;
        }
        return node;
    }
    toad_node_t *node = make_node(parser, TOAD_NODE_MEMBER_ACCESS, op);
    if (node) {
        node->data.member_access.object = receiver;
        node->data.member_access.member = name_from_token(parser, member);
        node->data.member_access.optional = op.type == toad_TOKEN_QUESTION_DOT;
    }
    return node;
}

static toad_node_t *parse_index(toad_parser_t *parser, toad_node_t *array, toad_token_t op) {
    toad_node_t *index = parse_expr(parser);
    if (!index) return NULL;
    if (accept(parser, toad_TOKEN_DOTDOT)) {
        toad_node_t *end = parse_expr(parser);
        if (!end || !expect(parser, toad_TOKEN_RBRACKET, "']' after the slice")) return NULL;
        toad_node_t *node = make_node(parser, TOAD_NODE_SLICE, op);
        if (node) {
            node->data.slice.array = array;
            node->data.slice.start = index;
            node->data.slice.end = end;
        }
        return node;
    }
    if (!expect(parser, toad_TOKEN_RBRACKET, "']' after the index")) return NULL;
    toad_node_t *node = make_node(parser, TOAD_NODE_INDEX, op);
    if (node) {
        node->data.index_access.array = array;
        node->data.index_access.index = index;
    }
    return node;
}

static toad_node_t *make_pipe(toad_parser_t *parser, toad_node_t *left,
                              toad_node_t *right, toad_token_t op) {
    toad_node_t ***args;
    size_t *count;
    if (right->type == TOAD_NODE_FUNCTION_CALL) {
        args = &right->data.function.args;
        count = &right->data.function.arg_count;
    } else if (right->type == TOAD_NODE_MEMBER_CALL) {
        args = &right->data.member_call.args;
        count = &right->data.member_call.arg_count;
    } else {
        toad_record_parse_error(&parser->ctx, 1,
            "Pipe operator requires a function call on the right side at line %d, col %d",
            op.line, op.column);
        return NULL;
    }
    if (!toad_arena_push_node(&parser->ctx, args, count, left)) return NULL;
    memmove(*args + 1, *args, (*count - 1) * sizeof(**args));
    (*args)[0] = left;
    toad_node_set_pos(right, &op);
    return right;
}

static toad_node_t *parse_infix(toad_parser_t *parser, toad_node_t *left,
                                toad_token_t op, int precedence) {
    switch (op.type) {
        case toad_TOKEN_LPAREN: return parse_call(parser, left, op);
        case toad_TOKEN_LBRACKET: return parse_index(parser, left, op);
        case toad_TOKEN_DOT:
        case toad_TOKEN_QUESTION_DOT:
            return parse_member(parser, left, op);
        case toad_TOKEN_ARROW: {
            node_list_t params = {&left, 1};
            return parse_arrow(parser, params, op);
        }
        case toad_TOKEN_QUESTION: {
            toad_node_t *then_branch = parse_expr(parser);
            if (!then_branch || !expect(parser, toad_TOKEN_COLON, "':' in the conditional expression")) {
                return NULL;
            }
            toad_node_t *otherwise = parse_expression(parser, PREC_TERNARY);
            if (!otherwise) return NULL;
            toad_node_t *node = toad_fold_if(&parser->ctx, left, then_branch, otherwise);
            toad_node_set_pos(node, &op);
            return node;
        }
        default:
            break;
    }

    int right_precedence = precedence +
        (precedence != PREC_ASSIGNMENT && precedence != PREC_POWER);
    toad_node_t *right = parse_expression(parser, right_precedence);
    if (!right) return NULL;
    switch (op.type) {
        case toad_TOKEN_EQUAL:
            return make_assignment(parser, left, right, op, 0);
        case toad_TOKEN_ASSIGN_ADD:
            return toad_make_compound_assign(&parser->ctx, left, toad_TOKEN_PLUS, right, &op);
        case toad_TOKEN_ASSIGN_SUB:
            return toad_make_compound_assign(&parser->ctx, left, toad_TOKEN_MINUS, right, &op);
        case toad_TOKEN_ASSIGN_MUL:
            return toad_make_compound_assign(&parser->ctx, left, toad_TOKEN_MULTIPLY, right, &op);
        case toad_TOKEN_ASSIGN_DIV:
            return toad_make_compound_assign(&parser->ctx, left, toad_TOKEN_DIVIDE, right, &op);
        case toad_TOKEN_PIPE:
            return make_pipe(parser, left, right, op);
        case toad_TOKEN_INSTANCEOF: {
            toad_node_t *node = make_node(parser, TOAD_NODE_INSTANCEOF, op);
            if (node) {
                node->data.instanceof_expr.object = left;
                node->data.instanceof_expr.class_expr = right;
                if (right->type == TOAD_NODE_VARIABLE) {
                    node->data.instanceof_expr.class_name = right->data.variable.name;
                }
            }
            return node;
        }
        default: {
            toad_node_t *node = toad_fold_binary(&parser->ctx, op.type, left, right);
            toad_node_set_pos(node, &op);
            return node;
        }
    }
}

static toad_node_t *parse_expression(toad_parser_t *parser, int precedence) {
    if (!enter_expression(parser)) return NULL;
    toad_node_t *node = parse_prefix(parser);
    while (node && !parser->ctx.error) {
        if (current(parser) == toad_TOKEN_LBRACE &&
            node->type == TOAD_NODE_VARIABLE &&
            node->data.variable.name &&
            strcmp(node->data.variable.name, "struct") == 0) {
            toad_token_t token = peek(parser, 0);
            toad_record_parse_error(&parser->ctx, 1,
                "Removed literal 'struct{...}' at line %d, col %d; use 'map{...}'",
                token.line, token.column);
            break;
        }
        int binding = infix_precedence(current(parser));
        if (binding < precedence) break;
        toad_token_t op = take(parser);
        node = parse_infix(parser, node, op, binding);
    }
    --parser->depth;
    if (!node && !parser->ctx.error) {
        toad_record_parse_error(&parser->ctx, 1, "Parser out of memory");
    }
    return parser->ctx.error ? NULL : node;
}

void toad_parse_source(const char *input, size_t length, toad_parse_ctx_t *ctx) {
    toad_parser_t parser = {0};
    parser.ctx.arena = ctx->arena;
    toad_lexer_init(&parser.lexer, input, length);
    toad_node_t *root = parse_block_contents(&parser, 0);
    if (root && expect(&parser, 0, "end of input")) parser.ctx.root = root;
    if (!parser.ctx.root && !parser.ctx.error) {
        toad_record_parse_error(&parser.ctx, 1, "Parser out of memory");
    }
    *ctx = parser.ctx;
}
