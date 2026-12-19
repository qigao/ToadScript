#include "lexer.h"
#include "accessor.h"
#include "binding.h"
#include "core/tstr.h"
#include <limits.h>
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

static int literal_hex(const char *s, size_t n, size_t *cursor, unsigned digits, uint32_t *out) {
    if (*cursor > n || n - *cursor < digits) return 0;
    uint32_t value = 0;
    for (unsigned j = 0; j < digits; ++j) {
        unsigned char c = (unsigned char)s[(*cursor)++];
        unsigned digit;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
        else return 0;
        value = value * 16u + digit;
    }
    *out = value;
    return 1;
}

/* Decode to Unicode scalar values. A surrogate pair is one character and a
 * lone surrogate has no UTF-8 encoding. Escapes never grow the source buffer. */
static int literal_codepoint(const char *s, size_t n, size_t *i, uint32_t *out) {
    size_t cursor = *i + 1;
    uint32_t cp;
    if (s[*i] == 'x') {
        if (!literal_hex(s, n, &cursor, 2, &cp)) return 0;
    } else if (cursor < n && s[cursor] == '{') {
        size_t start = ++cursor;
        while (cursor < n && s[cursor] != '}' && cursor - start <= 6) ++cursor;
        if (cursor == n || cursor == start || cursor - start > 6 || s[cursor] != '}') return 0;
        if (!literal_hex(s, n, &start, (unsigned)(cursor - start), &cp)) return 0;
        ++cursor;
    } else {
        if (!literal_hex(s, n, &cursor, 4, &cp)) return 0;
        if (cp >= 0xd800u && cp <= 0xdbffu) {
            uint32_t low;
            if (n - cursor < 6 || s[cursor] != '\\' || s[cursor + 1] != 'u') return 0;
            cursor += 2;
            if (!literal_hex(s, n, &cursor, 4, &low) || low < 0xdc00u || low > 0xdfffu) return 0;
            cp = 0x10000u + ((cp - 0xd800u) << 10) + (low - 0xdc00u);
        }
    }
    if (cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfffu)) return 0;
    *i = cursor - 1;
    *out = cp;
    return 1;
}

static void literal_error(toad_parse_ctx_t *ctx, const toad_token_t *token, size_t offset) {
    int line = token->line;
    int col = token->column;
    for (size_t i = 0; i <= offset; ++i) {
        if (token->start[i] == '\n') {
            if (line < INT_MAX) ++line;
            col = 1;
        } else if (col < INT_MAX) ++col;
    }
    toad_record_parse_error(ctx, 1, "Invalid character escape at line %d, col %d", line, col);
}

static vstr toad_unescape_to_arena(toad_parse_ctx_t *ctx, const toad_token_t *token) {
    const char *s = token->start + 1;
    size_t n = token->length - 2;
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
                case '\r':
                    if (i + 1 < n && s[i + 1] == '\n') ++i;
                    break;
                case '\n': break;
                case 'x':
                case 'u': {
                    size_t slash = i - 1;
                    uint32_t cp;
                    if (!literal_codepoint(s, n, &i, &cp)) {
                        literal_error(ctx, token, slash);
                        return vstr_from_buf(NULL, 0);
                    }
                    if (cp <= 0x7fu) d[len++] = (char)cp;
                    else {
                        tstr encoded = tstr_utf8_from_cp(cp);
                        if (!encoded || !tstr_len(encoded) || tstr_len(encoded) > n - len) {
                            tstr_free(encoded);
                            toad_record_parse_error(ctx, 1, "Cannot encode character escape");
                            return vstr_from_buf(NULL, 0);
                        }
                        memcpy(d + len, encoded, tstr_len(encoded));
                        len += tstr_len(encoded);
                        tstr_free(encoded);
                    }
                    break;
                }
                default: d[len++] = s[i]; break;
            }
        } else {
            d[len++] = s[i];
        }
    }
    d[len] = '\0';
    return vstr_from_buf(d, len);
}

static char *toad_unescape_key(toad_parse_ctx_t *ctx, const toad_token_t *token) {
    vstr unescaped = toad_unescape_to_arena(ctx, token);
    if (unescaped.len && memchr(unescaped.data, 0, unescaped.len)) {
        toad_record_parse_error(ctx, 1, "NUL in property name at line %d, col %d",
                                token->line, token->column);
        return NULL;
    }
    return (char *)unescaped.data;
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
           node->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT ||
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
                                                const toad_token_t *token) {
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

    node->data.func_def.body = body;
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

static int assignable_super(const toad_node_t *node) {
    return node && node->type == TOAD_NODE_SUPER && node->data.super_expr.member &&
           !node->data.super_expr.is_call;
}

static int assignable_path(const toad_node_t *node) {
    while (node && !node->optional_chain) {
        if (node->type == TOAD_NODE_MEMBER_ACCESS && !node->data.member_access.optional)
            node = node->data.member_access.object;
        else if (node->type == TOAD_NODE_INDEX) node = node->data.index_access.array;
        else return node->type == TOAD_NODE_VARIABLE || node->type == TOAD_NODE_THIS;
    }
    return 0;
}

/* A nested property write uses the same single-evaluation path as a
 * computed index. Simple variable and this fields keep their direct nodes. */
static toad_node_t *nested_property_set(toad_parse_ctx_t *ctx, toad_node_t *target,
                                        int op, toad_node_t *value) {
    toad_node_t *key = toad_node_new(ctx, TOAD_NODE_STRING);
    if (!key) return NULL;
    toad_node_copy_pos(key, target);
    key->data.string.value = vstr_from_cstr(target->data.member_access.member);
    toad_node_t *parent = target->data.member_access.object;
    target->type = TOAD_NODE_INDEX_SET;
    target->data.index_access.array = parent;
    target->data.index_access.index = key;
    target->data.index_access.value = value;
    target->data.index_access.op = op;
    return target;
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

    if (target->type == TOAD_NODE_INDEX && assignable_path(target)) {
        target->type = TOAD_NODE_INDEX_SET;
        target->data.index_access.value = value;
        target->data.index_access.op = op;
        return target;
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

    int super = assignable_super(target);
    if (super || (target->type == TOAD_NODE_MEMBER_ACCESS &&
                  !target->optional_chain && !target->data.member_access.optional &&
                  target->data.member_access.object && target->data.member_access.member)) {
        toad_node_t *receiver = super ? target : target->data.member_access.object;
        char *member = super ? target->data.super_expr.member : target->data.member_access.member;
        if ((receiver->type == TOAD_NODE_INDEX || receiver->type == TOAD_NODE_MEMBER_ACCESS) &&
            assignable_path(receiver)) return nested_property_set(ctx, target, op, value);
        toad_node_t *read_member = toad_node_new(ctx, target->type);
        if (!read_member) return NULL;
        if (super) {
            read_member->data.super_expr.member = member;
        } else {
            read_member->data.member_access.object = toad_copy_compound_receiver(ctx, receiver);
            if (!read_member->data.member_access.object) {
                toad_record_parse_error(ctx, 1, "Invalid compound assignment receiver");
                return NULL;
            }
            read_member->data.member_access.member = member;
        }
        toad_node_copy_pos(read_member, target);

        expr = toad_node_new(ctx, TOAD_NODE_BINARY_OP);
        if (!expr) return NULL;
        expr->data.binary.op = op;
        expr->data.binary.left = read_member;
        expr->data.binary.right = value;
        toad_node_set_pos(expr, token);

        assign = toad_node_new(ctx, TOAD_NODE_MEMBER_SET);
        if (!assign) return NULL;
        assign->data.member_set.object = receiver;
        assign->data.member_set.member = member;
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

typedef struct jump_label_s {
    toad_token_t name;
    unsigned depth;
    int is_switch;
    const struct jump_label_s *outer;
} jump_label_t;

typedef struct {
    toad_parse_ctx_t ctx;
    toad_lexer_t lexer;
    toad_token_t tokens[3];
    size_t pending;
    unsigned depth;
    unsigned jump_depth;
    const jump_label_t *labels;
    int last_line;
    int check_types;
    size_t var_count;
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
    parser->last_line = token.line;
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

static int jump_target(int type) {
    return type == toad_TOKEN_FOR || type == toad_TOKEN_WHILE || type == toad_TOKEN_DO ||
           type == toad_TOKEN_SWITCH;
}

static const jump_label_t *find_label(const toad_parser_t *parser, toad_token_t name) {
    for (const jump_label_t *p = parser->labels; p; p = p->outer)
        if (p->name.length == name.length && !memcmp(p->name.start, name.start, name.length))
            return p;
    return NULL;
}

/* At a statement boundary {a: b: for ...} starts a block whereas
 * {a: value} is an object. Scan the label chain once before consuming
 * anything so even the first property of an object stays unambiguous. */
static int labelled_target(const toad_parser_t *parser, int braced) {
    toad_parser_t cursor = *parser;
    if (braced) take(&cursor);
    do {
        take(&cursor);
        take(&cursor);
    } while (is_identifier(current(&cursor)) && peek(&cursor, 1).type == toad_TOKEN_COLON);
    int target = current(&cursor);
    return jump_target(target) ? target : 0;
}

static toad_node_t *parse_labelled_statement(toad_parser_t *parser, int target) {
    if (!enter_expression(parser)) return NULL;
    toad_token_t name = take(parser);
    take(parser); /* colon */
    toad_node_t *statement = NULL;
    if (find_label(parser, name)) {
        expected(parser, name, "a unique active label");
    } else {
        jump_label_t label = {name, parser->jump_depth + 1, target == toad_TOKEN_SWITCH,
                              parser->labels};
        parser->labels = &label;
        statement = is_identifier(current(parser)) ? parse_labelled_statement(parser, target)
                                                   : parse_expr(parser);
        parser->labels = label.outer;
    }
    --parser->depth;
    return statement;
}

static toad_node_t *parse_statement(toad_parser_t *parser) {
    if (current(parser) != toad_TOKEN_LBRACE) {
        if (is_identifier(current(parser)) && peek(parser, 1).type == toad_TOKEN_COLON) {
            int target = labelled_target(parser, 0);
            if (target) return parse_labelled_statement(parser, target);
        }
        return parse_expr(parser);
    }
    int first = peek(parser, 1).type;
    if ((is_identifier(first) || first == toad_TOKEN_STRING) &&
        peek(parser, 2).type == toad_TOKEN_COLON &&
        (first == toad_TOKEN_STRING || !labelled_target(parser, 1)))
        return parse_expr(parser);
    if (!enter_expression(parser)) return NULL;
    toad_node_t *body = parse_block(parser);
    --parser->depth;
    return body;
}

/* Active labels are lexical. A nested function may reuse a name but
 * cannot jump to any statement in the frame that created it. */
static toad_node_t *parse_callable_body(toad_parser_t *parser, int arrow) {
    const jump_label_t *outer = parser->labels;
    parser->labels = NULL;
    toad_node_t *body = arrow ? parse_statement(parser) : parse_block(parser);
    parser->labels = outer;
    return body;
}

static toad_node_t *parse_loop_body(toad_parser_t *parser) {
    ++parser->jump_depth;
    toad_node_t *body = parse_statement(parser);
    --parser->jump_depth;
    return body;
}

static int push(toad_parser_t *parser, node_list_t *list, toad_node_t *node) {
    return node && toad_arena_push_node(&parser->ctx, &list->items, &list->count, node);
}

static int parse_list(toad_parser_t *parser, int close, const char *closing,
                      node_list_t *list, toad_node_t *(*parse_item)(toad_parser_t *)) {
    if (accept(parser, close)) return 1;
    do {
        if (!push(parser, list, parse_item(parser))) return 0;
    } while (accept(parser, toad_TOKEN_COMMA) && current(parser) != close);
    return expect(parser, close, closing);
}

static int parse_args(toad_parser_t *parser, node_list_t *args) {
    return expect(parser, toad_TOKEN_LPAREN, "'('") &&
           parse_list(parser, toad_TOKEN_RPAREN, "')' after arguments", args, parse_expr);
}

static int token_word(toad_token_t token, const char *word);
static int parse_module_import(toad_parser_t *parser, node_list_t *imports);
static int parse_module_export(toad_parser_t *parser, node_list_t *body, node_list_t *exports);

static toad_node_t *parse_declaration(toad_parser_t *parser, toad_token_t op);
static toad_node_t *parse_ambient_declaration(toad_parser_t *parser, toad_token_t op, int constant);

static int declaration_keyword(int kind) {
    return kind == toad_TOKEN_VAR || kind == toad_TOKEN_LET || kind == toad_TOKEN_CONST;
}

/* Keep ordinary declarations as siblings. This preserves block reservation,
 * var hoisting and diagnostics at the actual declarator, including exports. */
static int declaration_tail(toad_parser_t *parser, node_list_t *list, int keyword) {
    while (accept(parser, toad_TOKEN_COMMA)) {
        toad_token_t op = peek(parser, 0);
        op.type = keyword;
        if (!push(parser, list, parse_declaration(parser, op))) return 0;
    }
    return 1;
}

static int end_statement(toad_parser_t *parser, int switch_body) {
    if (accept(parser, toad_TOKEN_SEMICOLON)) return 1;
    toad_token_t token = peek(parser, 0);
    if (!token.type || token.type == toad_TOKEN_RBRACE || token.line > parser->last_line ||
        (switch_body && (token.type == toad_TOKEN_CASE || token.type == toad_TOKEN_DEFAULT)))
        return 1;
    expected(parser, token, "';' or a line break after the statement");
    return 0;
}

static int self_delimited(const toad_node_t *stmt) {
    if ((stmt->type == TOAD_NODE_CONSTANT_DECL && stmt->type_args) || toad_is_const_enum(stmt)) return 1;
    switch (stmt->type) {
        case TOAD_NODE_FUNCTION_DEFINITION:
        case TOAD_NODE_GENERATOR_FUNCTION:
        case TOAD_NODE_CLASS_DEF:
        case TOAD_NODE_IF:
        case TOAD_NODE_BLOCK:
        case TOAD_NODE_FOR:
        case TOAD_NODE_FOR_IN:
        case TOAD_NODE_WHILE:
        case TOAD_NODE_DO_WHILE:
        case TOAD_NODE_SWITCH:
        case TOAD_NODE_TRY_CATCH:
            return 1;
        default: return 0;
    }
}

static int append_statements(toad_parser_t *parser, node_list_t *list, node_list_t more) {
    for (size_t i = 0; i < more.count; ++i)
        if (!push(parser, list, more.items[i])) return 0;
    return 1;
}

static toad_node_t *parse_block_contents(toad_parser_t *parser, int switch_body) {
    size_t var_start = parser->var_count;
    node_list_t body = {0}, imports = {0}, exports = {0};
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
        toad_token_t first = peek(parser, 0);
        if (type == toad_TOKEN_VARIABLE &&
            (token_word(first, "import") || token_word(first, "export")) &&
            peek(parser, 1).type != toad_TOKEN_LPAREN) {
            if (parser->depth != 0 || switch_body) {
                expected(parser, first, "a top-level module declaration");
                return NULL;
            }
            if (!block->line) toad_node_set_pos(block, &first);
            if (token_word(first, "import")) {
                if (!parse_module_import(parser, &imports)) return NULL;
            } else if (!parse_module_export(parser, &body, &exports)) return NULL;
            continue;
        }
        toad_node_t *statement = parse_statement(parser);
        if (!statement) return NULL;
        if (!block->line) toad_node_copy_pos(block, statement);
        if ((statement->type != TOAD_NODE_BLOCK || statement->data.block.count) &&
            !push(parser, &body, statement)) return NULL;
        if (declaration_keyword(type) && toad_declaration_kind(statement) &&
            !self_delimited(statement) && !declaration_tail(parser, &body, type)) return NULL;
        if (toad_ambient_constant(statement)) {
            while (accept(parser, toad_TOKEN_COMMA)) {
                toad_token_t name = peek(parser, 0);
                if (!push(parser, &body, parse_ambient_declaration(parser, name, 1))) return NULL;
            }
        }
        if (!self_delimited(statement) && !end_statement(parser, switch_body)) return NULL;
    }
    if (imports.count) {
        if (!append_statements(parser, &imports, body)) return NULL;
        body = imports;
    }
    if (!append_statements(parser, &body, exports)) return NULL;
    block->data.block.statements = body.items;
    block->data.block.count = body.count;
    block->data.block.has_var = parser->var_count != var_start;
    for (size_t i = 0; i < body.count; ++i) {
        toad_node_t *statement = body.items[i];
        if (statement->type == TOAD_NODE_FUNCTION_DEFINITION ||
            statement->type == TOAD_NODE_GENERATOR_FUNCTION) {
            block->data.block.has_named_functions = 1;
        }
        if (toad_lexical_binding(statement) || toad_erased_binding(statement)) {
            block->data.block.has_lexical_declarations = 1;
        }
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
    toad_node_t *then_branch = parse_statement(parser);
    if (!then_branch) return NULL;

    toad_node_t *else_branch = NULL;
    if (then_branch->type != TOAD_NODE_BLOCK && current(parser) == toad_TOKEN_SEMICOLON &&
        peek(parser, 1).type == toad_TOKEN_ELSE) take(parser);
    if (accept(parser, toad_TOKEN_ELSE)) {
        else_branch = parse_statement(parser);
        if (!else_branch) return NULL;
    }
    toad_node_t *node = toad_fold_if(&parser->ctx, condition, then_branch, else_branch);
    toad_node_set_pos(node, &op);
    return node;
}

/* Lookahead consumes a whole template as one token, including nested
 * substitutions. Its raw text may contain punctuation that would otherwise
 * close a parameter list or change a comparison into a call. */
static int scan_kind(toad_parser_t *cursor, unsigned depth) {
    int kind = take(cursor).type;
    if (kind != toad_TOKEN_TEMPLATE) return kind;
    if (depth >= PARSER_DEPTH_LIMIT) return 0;
    for (;;) {
        toad_token_t text;
        toad_template_boundary_t boundary = toad_lexer_template_text(&cursor->lexer, &text);
        if (boundary == TOAD_TEMPLATE_END) return kind;
        if (boundary == TOAD_TEMPLATE_UNTERMINATED) return 0;
        unsigned braces = 1;
        do {
            int token = scan_kind(cursor, depth + 1);
            if (!token || cursor->ctx.error) return 0;
            if (token == toad_TOKEN_LBRACE) {
                if (braces >= PARSER_DEPTH_LIMIT) return 0;
                ++braces;
            } else if (token == toad_TOKEN_RBRACE) --braces;
        } while (braces);
    }
}

static int is_for_pattern(toad_parser_t *parser, int declaration) {
    toad_parser_t cursor = *parser;
    if (declaration) take(&cursor);
    if (current(&cursor) != toad_TOKEN_LBRACKET && current(&cursor) != toad_TOKEN_LBRACE)
        return 0;
    unsigned depth = 0;
    do {
        int token = scan_kind(&cursor, 0);
        if (!token || cursor.ctx.error) return 0;
        if (token == toad_TOKEN_LBRACKET || token == toad_TOKEN_LBRACE) {
            if (depth == PARSER_DEPTH_LIMIT) return 0;
            ++depth;
        } else if (token == toad_TOKEN_RBRACKET || token == toad_TOKEN_RBRACE) --depth;
    } while (depth);
    return token_word(peek(&cursor, 0), "of");
}

/* A pattern receives a fresh lexical item on each step, including resumed
 * generators. Use the same destructuring node as ordinary declarations. */
static toad_node_t *iteration_pattern_body(toad_parser_t *parser, toad_node_t *target,
                                           int keyword, toad_node_t *body, toad_token_t op) {
    toad_node_t *item = make_node(parser, TOAD_NODE_VARIABLE, op);
    toad_node_t *assignment = make_node(parser, TOAD_NODE_DESTRUCTURING_ASSIGNMENT, op);
    toad_node_t *block = make_node(parser, TOAD_NODE_BLOCK, op);
    if (!item || !assignment || !block) return NULL;
    item->data.variable.name = "@item";
    assignment->data.destructuring.targets = target;
    assignment->data.destructuring.value = item;
    assignment->data.destructuring.declaration = keyword;
    assignment->data.destructuring.is_constant = keyword == toad_TOKEN_CONST;
    node_list_t statements = {0};
    if (!push(parser, &statements, assignment) || !push(parser, &statements, body)) return NULL;
    block->data.block.statements = statements.items;
    block->data.block.count = statements.count;
    block->data.block.has_lexical_declarations = keyword == toad_TOKEN_LET || keyword == toad_TOKEN_CONST;
    block->data.block.has_var = 1;
    return block;
}

/* Commas delimit initializer or update expressions only in the header.
 * A multi-item clause is a sequence with no child scope. The loop owns
 * its lexical bindings until the last condition, update or abrupt exit. */
static toad_node_t *parse_for_clause(toad_parser_t *parser, int initializer) {
    toad_token_t op = peek(parser, 0);
    int declaration = declaration_keyword(op.type);
    if (declaration && !initializer) {
        expected(parser, op, "an update expression");
        return NULL;
    }
    toad_node_t *first = parse_expr(parser);
    if (!first || current(parser) != toad_TOKEN_COMMA) return first;
    node_list_t items = {0};
    if (!push(parser, &items, first)) return NULL;
    if (declaration) {
        if (!declaration_tail(parser, &items, op.type)) return NULL;
    } else {
        while (accept(parser, toad_TOKEN_COMMA)) {
            if (declaration_keyword(current(parser))) {
                expected(parser, peek(parser, 0), "an expression after ','");
                return NULL;
            }
            if (!push(parser, &items, parse_expr(parser))) return NULL;
        }
    }
    toad_node_t *clause = make_node(parser, TOAD_NODE_BLOCK, op);
    if (!clause) return NULL;
    clause->data.block.statements = items.items;
    clause->data.block.count = items.count;
    clause->data.block.has_var = op.type == toad_TOKEN_VAR;
    return clause;
}

static toad_node_t *parse_for(toad_parser_t *parser, toad_token_t op) {
    int awaited = accept(parser, toad_TOKEN_AWAIT);
    if (!expect(parser, toad_TOKEN_LPAREN, "'(' after for")) return NULL;
    int keyword = current(parser);
    int var = declaration_keyword(keyword);
    toad_token_t separator = peek(parser, var + 1);
    int of_values = separator.type == toad_TOKEN_VARIABLE && separator.length == 2 &&
                    memcmp(separator.start, "of", 2) == 0;
    int pattern = is_for_pattern(parser, var);
    if (awaited && !pattern && (!of_values || !is_identifier(peek(parser, var).type))) {
        expected(parser, peek(parser, 0), "a for await...of binding");
        return NULL;
    }
    if (pattern || (is_identifier(peek(parser, var).type) &&
                    (separator.type == toad_TOKEN_IN || of_values))) {
        if (var) take(parser);
        if (keyword == toad_TOKEN_VAR) ++parser->var_count;
        toad_token_t name = peek(parser, 0);
        toad_node_t *target = NULL;
        if (pattern) {
            target = parse_expression(parser, PREC_ARROW);
            if (!target || !token_word(peek(parser, 0), "of")) {
                expected(parser, peek(parser, 0), "'of' after the pattern");
                return NULL;
            }
        } else take(parser);
        take(parser);
        toad_node_t *collection = parse_expr(parser);
        if (!collection || !expect(parser, toad_TOKEN_RPAREN, "')' after the collection")) return NULL;
        toad_node_t *body = parse_loop_body(parser);
        if (!body) return NULL;
        toad_node_t *node = make_node(parser, TOAD_NODE_FOR_IN, op);
        if (node) {
            if (pattern) {
                body = iteration_pattern_body(parser, target, var ? keyword : 0, body, op);
                if (!body) return NULL;
            }
            node->data.for_in.var_name = pattern ? "@item" : name_from_token(parser, name);
            node->data.for_in.declaration = pattern ? toad_TOKEN_CONST : var ? keyword : 0;
            node->data.for_in.of_values = awaited ? TOAD_FOR_AWAIT : (pattern || of_values);
            node->data.for_in.collection = collection;
            node->data.for_in.body = body;
        }
        return node;
    }

    toad_node_t *init = current(parser) == toad_TOKEN_SEMICOLON ? NULL : parse_for_clause(parser, 1);
    if (!expect(parser, toad_TOKEN_SEMICOLON, "';' after the for initializer")) return NULL;
    toad_node_t *cond = current(parser) == toad_TOKEN_SEMICOLON ? NULL : parse_expr(parser);
    if (!expect(parser, toad_TOKEN_SEMICOLON, "';' after the for condition")) return NULL;
    toad_node_t *post = current(parser) == toad_TOKEN_RPAREN ? NULL : parse_for_clause(parser, 0);
    if (!expect(parser, toad_TOKEN_RPAREN, "')' after the for expression")) return NULL;
    toad_node_t *body = parse_loop_body(parser);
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
        ++parser->jump_depth;
        toad_node_t *body = parse_block_contents(parser, 1);
        --parser->jump_depth;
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
    if (!body) return NULL;
    char *name = NULL;
    toad_node_t *handler = NULL, *cleanup = NULL;
    if (accept(parser, toad_TOKEN_CATCH)) {
        if (accept(parser, toad_TOKEN_LPAREN)) {
            name = name_from_token(parser, identifier(parser, "a catch variable"));
            if (!name || !expect(parser, toad_TOKEN_RPAREN, "')' after the catch variable")) return NULL;
        }
        handler = parse_block(parser);
        if (!handler) return NULL;
    }
    if (accept(parser, toad_TOKEN_FINALLY)) {
        cleanup = parse_block(parser);
        if (!cleanup) return NULL;
    }
    if (!handler && !cleanup) {
        expected(parser, peek(parser, 0), "catch or finally after the try block");
        return NULL;
    }
    toad_node_t *node = make_node(parser, TOAD_NODE_TRY_CATCH, op);
    if (node) {
        node->data.try_catch.try_body = body;
        node->data.try_catch.catch_var = name;
        node->data.try_catch.catch_body = handler;
        node->data.try_catch.finally_body = cleanup;
    }
    return node;
}

static toad_node_t *parse_function_tail(toad_parser_t *parser, toad_token_t op, char *name,
                                        int is_async, int generator);

/* async() declares a method named "async". A modifier must precede a
 * method name or generator star on the same line. */
static int async_method_prefix(toad_parser_t *parser) {
    if (current(parser) != toad_TOKEN_ASYNC) return 0;
    toad_token_t next = peek(parser, 1);
    if (next.line != peek(parser, 0).line ||
        (!is_identifier(next.type) && next.type != toad_TOKEN_STRING &&
         next.type != toad_TOKEN_MULTIPLY && next.type != toad_TOKEN_CONSTRUCTOR)) return 0;
    take(parser);
    return 1;
}

static toad_node_t *parse_map(toad_parser_t *parser, toad_token_t open, int bare) {
    toad_node_t *node = make_node(parser, TOAD_NODE_MAP_LITERAL, open);
    if (!node) return NULL;
    if (accept(parser, toad_TOKEN_RBRACE)) return node;
    do {
        int is_async = async_method_prefix(parser);
        int generator = accept(parser, toad_TOKEN_MULTIPLY);
        toad_token_t key = peek(parser, 0);
        char *name = NULL;
        toad_node_t *value;
        if (!is_async && !generator && accept(parser, toad_TOKEN_SPREAD)) {
            value = parse_expr(parser);
        } else {
            int quoted = accept(parser, toad_TOKEN_STRING);
            if (!quoted && !identifier(parser, "a map key or spread").type) return NULL;
            name = quoted ? toad_unescape_key(&parser->ctx, &key) : name_from_token(parser, key);
            if (!name) return NULL;
            if (is_async || generator || current(parser) == toad_TOKEN_LPAREN ||
                current(parser) == toad_TOKEN_LT) {
                value = parse_function_tail(parser, key, NULL, is_async, generator);
            } else if (quoted || current(parser) == toad_TOKEN_COLON) {
                if (!expect(parser, toad_TOKEN_COLON, "':' after the map key")) return NULL;
                value = parse_expr(parser);
            } else if (accept(parser, toad_TOKEN_EQUAL)) {
                value = make_node(parser, TOAD_NODE_ASSIGNMENT, key);
                if (!value) return NULL;
                value->data.assignment.name = name;
                value->data.assignment.value = parse_expr(parser);
                if (!value->data.assignment.value) return NULL;
                node->data.map_literal.has_binding_default = 1;
            } else {
                value = make_variable(parser, key);
            }
        }
        if (!value || !toad_arena_push_map_entry(&parser->ctx, node, name, value)) return NULL;
        if (bare && node->data.map_literal.count == 1) toad_node_set_pos(node, &key);
    } while (accept(parser, toad_TOKEN_COMMA) && current(parser) != toad_TOKEN_RBRACE);
    return expect(parser, toad_TOKEN_RBRACE, "'}' after map entries") ? node : NULL;
}

static toad_node_t *parse_vector(toad_parser_t *parser, toad_token_t op) {
    node_list_t list = {0};
    while (current(parser) != toad_TOKEN_RBRACKET) {
        toad_token_t element = peek(parser, 0);
        toad_node_t *value = element.type == toad_TOKEN_COMMA
            ? make_node(parser, TOAD_NODE_NULL, element) : parse_expr(parser);
        if (!push(parser, &list, value)) return NULL;
        if (!accept(parser, toad_TOKEN_COMMA)) break;
    }
    if (!expect(parser, toad_TOKEN_RBRACKET, "']' after vector elements")) return NULL;
    toad_node_t *node = make_node(parser, TOAD_NODE_VECTOR, op);
    if (node) {
        node->data.vector.elements = list.items;
        node->data.vector.count = list.count;
        if (list.count) toad_node_copy_pos(node, list.items[0]);
    }
    return node;
}

static int token_word(toad_token_t token, const char *word) {
    return token.start && token.length == strlen(word) &&
           memcmp(token.start, word, token.length) == 0;
}

static toad_type_t *type_new(toad_parser_t *parser, toad_type_kind_t kind, const char *name) {
    toad_type_t *type = MEM_ALLOC(parser->ctx.arena, toad_type_t);
    if (!type) {
        toad_record_parse_error(&parser->ctx, 1, "Parser out of memory");
        return NULL;
    }
    *type = (toad_type_t){.kind = kind, .name = name};
    return type;
}

static toad_type_t *parse_type(toad_parser_t *parser);
static toad_type_t *parse_type_list(toad_parser_t *parser, int intersection);

static int type_close(toad_parser_t *parser) {
    if (current(parser) == toad_TOKEN_GE) {
        /* The scanner saw >= in a declaration such as let xs:Array<T>=... */
        parser->tokens[0].type = toad_TOKEN_EQUAL;
        ++parser->tokens[0].start;
        ++parser->tokens[0].column;
        --parser->tokens[0].length;
        return 1;
    }
    return expect(parser, toad_TOKEN_GT, "'>' after type arguments");
}

static toad_type_t *read_type_arguments(toad_parser_t *parser, int parameters) {
    parser->check_types = 1;
    toad_type_t *list = NULL, **tail = &list;
    int saw_default = 0;
    do {
        toad_type_t *item;
        if (parameters) {
            toad_token_t token = identifier(parser, "a type parameter");
            if (!token.type) return NULL;
            item = type_new(parser, TOAD_TYPE_PARAMETER, name_from_token(parser, token));
            if (!item || !item->name) return NULL;
            for (toad_type_t *old = list; old; old = old->next) {
                if (strcmp(old->name, item->name) == 0) {
                    expected(parser, token, "a unique type parameter");
                    return NULL;
                }
            }
            if (accept(parser, toad_TOKEN_EXTENDS)) {
                item->children = parse_type(parser);
                if (!item->children) return NULL;
            }
            if (accept(parser, toad_TOKEN_EQUAL)) {
                item->result = parse_type(parser);
                if (!item->result) return NULL;
                saw_default = 1;
            } else if (saw_default) {
                expected(parser, token, "a default for each trailing type parameter");
                return NULL;
            }
        } else item = parse_type(parser);
        if (!item) return NULL;
        *tail = item;
        tail = &item->next;
    } while (accept(parser, toad_TOKEN_COMMA));
    return type_close(parser) ? list : NULL;
}

static toad_type_t *type_arguments(toad_parser_t *parser, int parameters) {
    if (!expect(parser, toad_TOKEN_LT, "'<' before type arguments")) return NULL;
    return read_type_arguments(parser, parameters);
}

/* A mapped field owns its key binding, domain and value expression.
 * Keep modifiers on that binding, since the enclosing type can itself
 * be an optional or readonly property of another record. */
static toad_type_t *mapped_record(toad_parser_t *parser) {
    unsigned modifier = 0;
    if (current(parser) != toad_TOKEN_LBRACKET) {
        int remove = accept(parser, toad_TOKEN_MINUS);
        if (!remove) accept(parser, toad_TOKEN_PLUS);
        if (!token_word(peek(parser, 0), "readonly")) {
            expected(parser, peek(parser, 0), "readonly before the mapped field");
            return NULL;
        }
        take(parser);
        modifier = remove ? TOAD_REMOVE_READONLY : TOAD_READONLY_FIELD;
    }
    if (!expect(parser, toad_TOKEN_LBRACKET, "'[' before a key parameter")) return NULL;
    toad_token_t key = identifier(parser, "a key parameter");
    if (!key.type) return NULL;
    int index = accept(parser, toad_TOKEN_COLON);
    if (!index && !expect(parser, toad_TOKEN_IN, "'in' before the mapped keys")) return NULL;
    toad_type_t *domain = parse_type(parser);
    if (!domain) return NULL;
    if (!index && token_word(peek(parser, 0), "as")) {
        take(parser);
        /* Resolve this expression with K bound to the original key. */
        domain->next = parse_type(parser);
        if (!domain->next) return NULL;
    }
    if (!expect(parser, toad_TOKEN_RBRACKET, "']' after the property keys")) return NULL;
    int optional = 0;
    if (!index) {
        if (current(parser) == toad_TOKEN_MINUS || current(parser) == toad_TOKEN_PLUS) {
            optional = take(parser).type == toad_TOKEN_MINUS ? -1 : 1;
            if (!expect(parser, toad_TOKEN_QUESTION, "'?' after the mapped modifier")) return NULL;
        } else optional = accept(parser, toad_TOKEN_QUESTION);
    }
    if (!expect(parser, toad_TOKEN_COLON, "':' before the property type")) return NULL;
    toad_type_t *value = parse_type(parser);
    if (!value) return NULL;
    if (!accept(parser, toad_TOKEN_SEMICOLON)) accept(parser, toad_TOKEN_COMMA);
    if (!expect(parser, toad_TOKEN_RBRACE, "'}' after the mapped field")) return NULL;
    if (index) {
        if (modifier == TOAD_REMOVE_READONLY || domain->kind != TOAD_TYPE_NAME ||
            strcmp(domain->name, "string") || domain->children) {
            expected(parser, key, "a string index signature");
            return NULL;
        }
        toad_type_t *record = type_new(parser, TOAD_TYPE_NAME, "@dictionary");
        if (!record) return NULL;
        record->children = domain;
        domain->next = value;
        if (modifier) record->qualifiers |= TOAD_READONLY_ITEMS;
        return record;
    }
    toad_type_t *record = type_new(parser, TOAD_TYPE_NAME, "@mapped");
    toad_type_t *param = type_new(parser, TOAD_TYPE_PARAMETER, name_from_token(parser, key));
    if (!record || !param || !param->name) return NULL;
    record->children = param;
    param->children = domain;
    param->result = value;
    param->optional = optional;
    param->qualifiers = modifier;
    return record;
}

/* Keep the empty spans too. The type checker needs the boundary between
 * adjacent captures even when the delimiter has zero length. */
static toad_type_t *parse_template_type(toad_parser_t *parser, toad_token_t open) {
    toad_type_t *type = type_new(parser, TOAD_TYPE_NAME, "@template");
    if (!type) return NULL;
    toad_type_t **tail = &type->children;
    for (;;) {
        toad_token_t text;
        toad_template_boundary_t boundary = toad_lexer_template_text(&parser->lexer, &text);
        if (boundary == TOAD_TEMPLATE_UNTERMINATED) {
            toad_record_parse_error(&parser->ctx, 1,
                "Unterminated template literal type at line %d, col %d", open.line, open.column);
            return NULL;
        }
        *tail = type_new(parser, TOAD_TYPE_LITERAL, "string");
        const char *bytes = toad_strdup(&parser->ctx, text.start, text.length);
        if (!*tail || !bytes) return NULL;
        (*tail)->literal.text = vstr_from_buf(bytes, text.length);
        if (boundary == TOAD_TEMPLATE_END) return type;
        tail = &(*tail)->next;
        *tail = parse_type(parser);
        if (!*tail || !expect(parser, toad_TOKEN_RBRACE, "'}' to close template type")) return NULL;
        tail = &(*tail)->next;
    }
}

/* Use the argument position as the identity of a guard. A structural
 * implementation may use a different parameter name than the signature. */
static toad_type_t *parse_result_type(toad_parser_t *parser, const node_list_t *params,
                                      const toad_type_t *types) {
    toad_token_t subject = peek(parser, 0);
    int assertion = token_word(subject, "asserts") && is_identifier(peek(parser, 1).type) &&
                    !token_word(peek(parser, 1), "is");
    if (assertion) {
        take(parser);
        subject = peek(parser, 0);
    }
    int has_type = is_identifier(subject.type) && token_word(peek(parser, 1), "is");
    if (!assertion && !has_type) return parse_type(parser);
    take(parser);
    if (has_type) take(parser);
    size_t index = 0;
    for (; params ? index < params->count : types != NULL; ++index) {
        const char *name = NULL;
        if (params) {
            const toad_node_t *param = params->items[index];
            if (param->type == TOAD_NODE_VARIABLE) name = param->data.variable.name;
            if (param->type == TOAD_NODE_ASSIGNMENT) name = param->data.assignment.name;
        } else if (types->optional != 2) name = types->key;
        if (name && token_word(subject, name)) {
            toad_type_t *guard = type_new(parser, TOAD_TYPE_NAME, assertion ? "void" : "boolean");
            if (!guard) return NULL;
            guard->qualifiers |= assertion ? TOAD_TYPE_ASSERTS : TOAD_TYPE_PREDICATE;
            guard->result = type_new(parser, TOAD_TYPE_LITERAL, "int64");
            if (!guard->result) return NULL;
            guard->result->key = name;
            guard->result->literal.integer = (int64_t)index;
            if (!has_type) return guard;
            guard->children = parse_type(parser);
            return guard->children ? guard : NULL;
        }
        if (types) types = types->next;
    }
    expected(parser, subject, assertion ? "a named non-rest parameter for an assertion"
                                        : "a named non-rest parameter for a type predicate");
    return NULL;
}

static toad_type_t *parse_callable_type(toad_parser_t *parser, toad_type_t *parameters, int method) {
    toad_type_t *type = type_new(parser, TOAD_TYPE_CALLABLE, "function");
    if (!type) return NULL;
    toad_type_t **tail = &type->children;
    int saw_optional = 0;
    if (current(parser) != toad_TOKEN_RPAREN) do {
        int rest = accept(parser, toad_TOKEN_SPREAD);
        toad_token_t param = identifier(parser, "a parameter name");
        int optional = accept(parser, toad_TOKEN_QUESTION);
        if ((rest && optional) || (!optional && !rest && saw_optional)) {
            expected(parser, param, rest ? "a required rest parameter" : "an optional parameter");
            return NULL;
        }
        saw_optional |= optional;
        if (!param.type || !expect(parser, toad_TOKEN_COLON, "':' before the parameter type"))
            return NULL;
        toad_type_t *item = parse_type(parser);
        if (!item || !(item->key = name_from_token(parser, param))) return NULL;
        for (toad_type_t *prior = type->children; prior; prior = prior->next)
            if (!strcmp(prior->key, item->key)) {
                expected(parser, param, "a unique parameter name");
                return NULL;
            }
        item->optional = rest ? 2 : optional;
        *tail = item;
        tail = &item->next;
        if (rest) break;
    } while (accept(parser, toad_TOKEN_COMMA) && current(parser) != toad_TOKEN_RPAREN);
    if (!expect(parser, toad_TOKEN_RPAREN, "')' after function parameters") ||
        !expect(parser, method ? toad_TOKEN_COLON : toad_TOKEN_ARROW,
                method ? "':' before the method return type" : "'=>' before the return type")) return NULL;
    type->result = parse_result_type(parser, NULL, type->children);
    if (!type->result) return NULL;
    if (parameters) {
        type->qualifiers |= TOAD_GENERIC_CALLABLE;
        type->result->next = parameters;
    }
    return type;
}

static toad_type_t *parse_type_primary(toad_parser_t *parser) {
    toad_type_t *type = NULL;
    int readonly = token_word(peek(parser, 0), "readonly");
    if (readonly) take(parser);
    toad_token_t token = peek(parser, 0);
    if (accept(parser, toad_TOKEN_TEMPLATE)) {
        type = parse_template_type(parser, token);
        if (!type) return NULL;
    } else if (token_word(token, "infer") && is_identifier(peek(parser, 1).type)) {
        take(parser);
        toad_token_t parameter = take(parser);
        type = type_new(parser, TOAD_TYPE_NAME, "@infer");
        if (!type) return NULL;
        type->children = type_new(parser, TOAD_TYPE_NAME, name_from_token(parser, parameter));
        if (!type->children || !type->children->name) return NULL;
        if (accept(parser, toad_TOKEN_EXTENDS)) {
            if (!enter_expression(parser)) return NULL;
            type->result = parse_type_list(parser, 0);
            --parser->depth;
            if (!type->result) return NULL;
        }
    } else if (token_word(token, "keyof")) {
        take(parser);
        if (!enter_expression(parser)) return NULL;
        toad_type_t *target = parse_type_primary(parser);
        --parser->depth;
        if (!target || !(type = type_new(parser, TOAD_TYPE_NAME, "@keyof"))) return NULL;
        type->children = target;
    } else if (token_word(token, "typeof")) {
        take(parser);
        toad_token_t value = identifier(parser, "a binding after typeof");
        if (!value.type || !(type = type_new(parser, TOAD_TYPE_NAME, "@typeof"))) return NULL;
        type->children = type_new(parser, TOAD_TYPE_NAME, name_from_token(parser, value));
        if (!type->children || !type->children->name) return NULL;
    } else if (current(parser) == toad_TOKEN_LBRACE &&
               (peek(parser, 1).type == toad_TOKEN_LBRACKET ||
                peek(parser, 1).type == toad_TOKEN_PLUS || peek(parser, 1).type == toad_TOKEN_MINUS ||
                (token_word(peek(parser, 1), "readonly") && peek(parser, 2).type == toad_TOKEN_LBRACKET))) {
        take(parser);
        if (!(type = mapped_record(parser))) return NULL;
    } else if (accept(parser, toad_TOKEN_LBRACE)) {
        type = type_new(parser, TOAD_TYPE_RECORD, "object");
        if (!type) return NULL;
        toad_type_t **tail = &type->children;
        while (current(parser) != toad_TOKEN_RBRACE) {
            int readonly_field = token_word(peek(parser, 0), "readonly") &&
                                 is_identifier(peek(parser, 1).type);
            if (readonly_field) take(parser);
            toad_token_t key = identifier(parser, "a property name");
            int optional = accept(parser, toad_TOKEN_QUESTION);
            if (!key.type) return NULL;
            toad_type_t *item;
            if (current(parser) == toad_TOKEN_LT || current(parser) == toad_TOKEN_LPAREN) {
                toad_type_t *parameters = NULL;
                if (current(parser) == toad_TOKEN_LT && !(parameters = type_arguments(parser, 1))) return NULL;
                if (!expect(parser, toad_TOKEN_LPAREN, "'(' before a method signature")) return NULL;
                item = parse_callable_type(parser, parameters, 1);
            } else {
                if (!expect(parser, toad_TOKEN_COLON, "':' before the property type")) return NULL;
                item = parse_type(parser);
            }
            if (!item || !(item->key = name_from_token(parser, key))) return NULL;
            item->optional = optional;
            if (readonly_field) item->qualifiers |= TOAD_READONLY_FIELD;
            *tail = item;
            tail = &item->next;
            if (!accept(parser, toad_TOKEN_SEMICOLON) && !accept(parser, toad_TOKEN_COMMA) &&
                current(parser) != toad_TOKEN_RBRACE && peek(parser, 0).line == key.line) {
                expected(parser, peek(parser, 0), "a property separator");
                return NULL;
            }
        }
        take(parser);
    } else if (accept(parser, toad_TOKEN_LBRACKET)) {
        type = type_new(parser, TOAD_TYPE_TUPLE, "tuple");
        if (!type) return NULL;
        toad_type_t **tail = &type->children;
        int saw_optional = 0;
        if (current(parser) != toad_TOKEN_RBRACKET) do {
            toad_token_t start = peek(parser, 0);
            int rest = accept(parser, toad_TOKEN_SPREAD);
            const char *label = NULL;
            int optional = 0;
            if (is_identifier(current(parser)) &&
                (peek(parser, 1).type == toad_TOKEN_COLON ||
                 (peek(parser, 1).type == toad_TOKEN_QUESTION &&
                  peek(parser, 2).type == toad_TOKEN_COLON))) {
                label = name_from_token(parser, take(parser));
                if (!label) return NULL;
                optional = accept(parser, toad_TOKEN_QUESTION);
                take(parser);
            }
            toad_type_t *item = parse_type(parser);
            if (!item) return NULL;
            if (!label) optional = accept(parser, toad_TOKEN_QUESTION);
            if (rest && optional) {
                expected(parser, start, "a non-optional tuple rest element");
                return NULL;
            }
            if (saw_optional && !optional && !rest) {
                expected(parser, start, "an optional tuple element after an optional element");
                return NULL;
            }
            saw_optional |= optional;
            item->key = label;
            item->optional = optional;
            if (rest) {
                type->result = item;
                break;
            }
            *tail = item;
            tail = &item->next;
        } while (accept(parser, toad_TOKEN_COMMA) && current(parser) != toad_TOKEN_RBRACKET);
        if (!expect(parser, toad_TOKEN_RBRACKET, "']' after a tuple type")) return NULL;
    } else if (token.type == toad_TOKEN_LT || token.type == toad_TOKEN_LPAREN) {
        toad_type_t *parameters = NULL;
        if (token.type == toad_TOKEN_LT && !(parameters = type_arguments(parser, 1))) return NULL;
        if (!expect(parser, toad_TOKEN_LPAREN, "'(' before a callable type")) return NULL;
        if (parameters || current(parser) == toad_TOKEN_RPAREN || current(parser) == toad_TOKEN_SPREAD ||
            (is_identifier(current(parser)) &&
             (peek(parser, 1).type == toad_TOKEN_COLON || peek(parser, 1).type == toad_TOKEN_QUESTION))) {
            type = parse_callable_type(parser, parameters, 0);
            if (!type) return NULL;
        } else {
            type = parse_type(parser);
            if (!type || !expect(parser, toad_TOKEN_RPAREN, "')' after a type")) return NULL;
        }
    } else if (accept(parser, toad_TOKEN_STRING)) {
        type = type_new(parser, TOAD_TYPE_LITERAL, "string");
        if (!type) return NULL;
        type->literal.text = toad_unescape_to_arena(&parser->ctx, &token);
        if (!type->literal.text.data) return NULL;
    } else if (token_word(token, "true") || token_word(token, "false")) {
        take(parser);
        type = type_new(parser, TOAD_TYPE_LITERAL, "boolean");
        if (!type) return NULL;
        type->literal.integer = token_word(token, "true");
    } else if (token.type == toad_TOKEN_MINUS || token.type == toad_TOKEN_INTEGER ||
               token.type == toad_TOKEN_NUMBER) {
        int negative = accept(parser, toad_TOKEN_MINUS);
        toad_token_t n = peek(parser, 0);
        if (accept(parser, toad_TOKEN_INTEGER)) {
            if (n.int_value == INT64_MIN && !negative) {
                toad_record_parse_error(&parser->ctx, 1,
                    "Integer literal overflow at line %d, col %d", n.line, n.column);
                return NULL;
            }
            type = type_new(parser, TOAD_TYPE_LITERAL, "int64");
            if (!type) return NULL;
            type->literal.integer = negative && n.int_value != INT64_MIN ? -n.int_value : n.int_value;
        } else if (accept(parser, toad_TOKEN_NUMBER)) {
            type = type_new(parser, TOAD_TYPE_LITERAL, "number");
            if (!type) return NULL;
            type->literal.number = negative ? -n.num_value : n.num_value;
        } else {
            expected(parser, n, "a numeric literal after '-'");
            return NULL;
        }
    } else {
        if (!is_identifier(token.type) && token.type != toad_TOKEN_NULL &&
            token.type != toad_TOKEN_CLASS && token.type != toad_TOKEN_FUNC) {
            expected(parser, token, "a type name");
            return NULL;
        }
        take(parser);
        const char *name = name_from_token(parser, token);
        if (!name) return NULL;
        if (accept(parser, toad_TOKEN_DOT)) {
            toad_token_t member = identifier(parser, "an enum member type");
            if (!member.type) return NULL;
            size_t n = strlen(name);
            if (n > SIZE_MAX - 2 || member.length > SIZE_MAX - n - 2) {
                toad_record_parse_error(&parser->ctx, 1, "Qualified type name too long");
                return NULL;
            }
            char *full = mem_alloc(parser->ctx.arena, n + member.length + 2);
            if (!full) {
                toad_record_parse_error(&parser->ctx, 1, "Parser out of memory");
                return NULL;
            }
            memcpy(full, name, n);
            full[n] = '.';
            memcpy(full + n + 1, member.start, member.length);
            full[n + 1 + member.length] = 0;
            name = full;
        }
        type = type_new(parser, TOAD_TYPE_NAME, name);
        if (!type) return NULL;
        if (current(parser) == toad_TOKEN_LT) {
            type->children = type_arguments(parser, 0);
            if (!type->children) return NULL;
            if (!strcmp(name, "Array") || !strcmp(name, "ReadonlyArray")) {
                type->kind = TOAD_TYPE_ARRAY;
                if (!strcmp(name, "ReadonlyArray")) type->qualifiers |= TOAD_READONLY_ITEMS;
            }
        }
    }
    unsigned rank = 0;
    while (accept(parser, toad_TOKEN_LBRACKET)) {
        if (++rank > 64) {
            expected(parser, token, "at most 64 array dimensions");
            return NULL;
        }
        if (accept(parser, toad_TOKEN_RBRACKET)) {
            toad_type_t *array = type_new(parser, TOAD_TYPE_ARRAY, "Array");
            if (!array) return NULL;
            array->children = type;
            type = array;
        } else {
            toad_type_t *index = type_new(parser, TOAD_TYPE_NAME, "@index");
            if (!index || !(index->result = parse_type(parser)) ||
                !expect(parser, toad_TOKEN_RBRACKET, "']' after an indexed access type")) return NULL;
            index->children = type;
            type = index;
        }
    }
    if (readonly && type) {
        if (type->kind != TOAD_TYPE_ARRAY && type->kind != TOAD_TYPE_TUPLE) {
            expected(parser, token, "an array or tuple after readonly");
            return NULL;
        }
        type->qualifiers |= TOAD_READONLY_ITEMS;
    }
    return type;
}

/* Intersection binds more tightly than union. Keep a flat operand list
 * at each precedence so long chains do not consume parser stack frames. */
static toad_type_t *parse_type_list(toad_parser_t *parser, int intersection) {
    toad_type_t *first = intersection ? parse_type_primary(parser) : parse_type_list(parser, 1);
    int op = intersection ? toad_TOKEN_INTERSECTION : toad_TOKEN_UNION;
    if (!first || current(parser) != op) return first;
    toad_type_t *type = intersection ? type_new(parser, TOAD_TYPE_NAME, "@intersection")
                                     : type_new(parser, TOAD_TYPE_UNION, "union");
    if (!type) return NULL;
    type->children = first;
    toad_type_t *tail = first;
    while (accept(parser, op)) {
        tail->next = intersection ? parse_type_primary(parser) : parse_type_list(parser, 1);
        if (!tail->next) return NULL;
        tail = tail->next;
    }
    return type;
}

static toad_type_t *parse_type(toad_parser_t *parser) {
    parser->check_types = 1;
    if (!enter_expression(parser)) return NULL;
    toad_type_t *type = parse_type_list(parser, 0);
    if (type && accept(parser, toad_TOKEN_EXTENDS)) {
        /* The conditional has lower precedence than a union. Each branch
         * can be another conditional, including the right-hand fallback. */
        toad_type_t *test = parse_type_list(parser, 0), *yes = NULL, *no = NULL;
        if (test && expect(parser, toad_TOKEN_QUESTION, "'?' in a conditional type") &&
            (yes = parse_type(parser)) &&
            expect(parser, toad_TOKEN_COLON, "':' in a conditional type"))
            no = parse_type(parser);
        toad_type_t *result = no ? type_new(parser, TOAD_TYPE_NAME, "@conditional") : NULL;
        if (result) {
            result->children = type;
            type->next = test;
            test->next = yes;
            yes->next = no;
        }
        type = result;
    }
    --parser->depth;
    return type;
}

static int add_reverse_member(toad_parser_t *parser, toad_node_t *table, toad_token_t member,
                              const char *name, int64_t number) {
    char digits[32];
    int n = snprintf(digits, sizeof(digits), "%lld", (long long)number);
    if (n <= 0 || (size_t)n >= sizeof(digits)) {
        toad_record_parse_error(&parser->ctx, 1, "Invalid enum value");
        return 0;
    }
    toad_node_t *reverse = toad_make_raw_string_node(&parser->ctx, name, strlen(name), &member);
    if (!reverse) return 0;
    for (size_t i = 0; i < table->data.map_literal.count; ++i) {
        if (!strcmp(table->data.map_literal.keys[i], digits)) {
            table->data.map_literal.values[i] = reverse;
            return 1;
        }
    }
    char *index = toad_strdup(&parser->ctx, digits, (size_t)n);
    return index && toad_arena_push_map_entry(&parser->ctx, table, index, reverse);
}

static toad_type_t *parse_enum_value(toad_parser_t *parser, toad_type_t *members) {
    toad_token_t token = peek(parser, 0);
    if (token.type == toad_TOKEN_STRING || token.type == toad_TOKEN_INTEGER ||
        token.type == toad_TOKEN_MINUS) {
        toad_type_t *literal = parse_type_primary(parser);
        if (!literal) return NULL;
        if (literal->kind == TOAD_TYPE_LITERAL &&
            (!strcmp(literal->name, "int64") || !strcmp(literal->name, "string"))) return literal;
    } else if (is_identifier(token.type)) {
        take(parser);
        for (toad_type_t *p = members; p; p = p->next) {
            if (!token_word(token, p->key)) continue;
            toad_type_t *copy = type_new(parser, TOAD_TYPE_LITERAL, p->name);
            if (copy) copy->literal = p->literal;
            return copy;
        }
    }
    expected(parser, token, "an integer, string or earlier enum member");
    return NULL;
}

/* Ordinary enums expose a frozen table. A const enum needs only the
 * keyed union used by validation to replace member reads with literals. */
static toad_node_t *parse_enum(toad_parser_t *parser, toad_token_t op, int erased) {
    parser->check_types = 1;
    toad_token_t id = identifier(parser, "an enum name");
    if (!id.type || !expect(parser, toad_TOKEN_LBRACE, "'{' before enum members")) return NULL;
    toad_node_t *decl = make_node(parser, erased ? TOAD_NODE_TYPE_ALIAS : TOAD_NODE_CONSTANT_DECL, op);
    toad_type_t *members = type_new(parser, TOAD_TYPE_UNION, "union");
    char *name = name_from_token(parser, id);
    if (!decl || !members || !name) return NULL;
    toad_node_t *table = NULL;
    if (erased) {
        decl->data.variable.name = name;
        decl->annotation = members;
        members->qualifiers |= TOAD_CONST_ENUM;
    } else {
        table = make_node(parser, TOAD_NODE_MAP_LITERAL, op);
        toad_node_t *frozen = make_node(parser, TOAD_NODE_TYPE_ASSERTION, op);
        if (!table || !frozen) return NULL;
        decl->data.assignment.declaration = toad_TOKEN_CONST;
        decl->data.assignment.name = name;
        decl->data.assignment.value = frozen;
        frozen->data.type_assertion.kind = TOAD_ASSERT_CONST;
        frozen->data.type_assertion.expression = table;
        decl->type_args = members;
    }
    toad_type_t **tail = &members->children;
    int64_t next = 0;
    int automatic = 1;
    do {
        toad_token_t member = identifier(parser, "an enum member");
        if (!member.type) return NULL;
        char *key = name_from_token(parser, member);
        if (!key) return NULL;
        for (toad_type_t *old = members->children; old; old = old->next)
            if (!strcmp(old->key, key)) {
                toad_record_parse_error(&parser->ctx, 1, "Duplicate enum member '%s' at line %d, col %d",
                                        key, member.line, member.column);
                return NULL;
            }
        toad_type_t *literal;
        if (accept(parser, toad_TOKEN_EQUAL)) {
            literal = parse_enum_value(parser, members->children);
            if (!literal) return NULL;
        } else {
            if (!automatic) {
                expected(parser, member, "an explicit initializer after a string or maximum integer");
                return NULL;
            }
            literal = type_new(parser, TOAD_TYPE_LITERAL, "int64");
            if (!literal) return NULL;
            literal->literal.integer = next;
        }
        literal->key = key;
        *tail = literal;
        tail = &literal->next;
        int integer = !strcmp(literal->name, "int64");
        automatic = integer && literal->literal.integer != INT64_MAX;
        if (automatic) next = literal->literal.integer + 1;
        if (erased) continue;
        toad_node_t *value = make_node(parser, integer ? TOAD_NODE_INTEGER : TOAD_NODE_STRING, member);
        if (!value) return NULL;
        if (integer) value->data.integer = literal->literal.integer;
        else value->data.string.value = literal->literal.text;
        if (!toad_arena_push_map_entry(&parser->ctx, table, key, value)) return NULL;
        if (integer && !add_reverse_member(parser, table, member, key, value->data.integer)) return NULL;
    } while (accept(parser, toad_TOKEN_COMMA) && current(parser) != toad_TOKEN_RBRACE);
    return expect(parser, toad_TOKEN_RBRACE, "'}' after enum members") ? decl : NULL;
}

/* Erased declarations supply types for existing bindings. They must
 * never install a new variable or replace a registered function. */
static toad_node_t *parse_ambient_declaration(toad_parser_t *parser, toad_token_t op, int constant) {
    parser->check_types = 1;
    toad_token_t name = identifier(parser, constant ? "a declared constant name" :
                                                   "a declared function name");
    if (!name.type) return NULL;
    toad_node_t *node = make_node(parser, TOAD_NODE_TYPE_ALIAS, op);
    if (!node || !(node->data.variable.name = name_from_token(parser, name))) return NULL;
    if (constant) {
        if (!expect(parser, toad_TOKEN_COLON, "a type annotation for a declared constant"))
            return NULL;
        node->annotation = parse_type(parser);
        if (!node->annotation) return NULL;
        if (current(parser) == toad_TOKEN_EQUAL) {
            expected(parser, peek(parser, 0), "a declaration without an initializer");
            return NULL;
        }
        node->annotation->qualifiers |= TOAD_AMBIENT_CONSTANT;
        return node;
    }
    toad_type_t *parameters = NULL;
    if (current(parser) == toad_TOKEN_LT && !(parameters = type_arguments(parser, 1))) return NULL;
    if (!expect(parser, toad_TOKEN_LPAREN, "'(' after function name")) return NULL;
    toad_type_t *signature = parse_callable_type(parser, parameters, 1);
    if (!signature) return NULL;
    if (current(parser) == toad_TOKEN_LBRACE) {
        expected(parser, peek(parser, 0), "a declaration without a function body");
        return NULL;
    }
    signature->qualifiers |= TOAD_AMBIENT_FUNCTION;
    node->annotation = signature;
    return node;
}

static toad_node_t *parse_alias(toad_parser_t *parser, toad_token_t op) {
    toad_token_t name = identifier(parser, "a type alias name");
    if (!name.type) return NULL;
    toad_node_t *node = make_node(parser, TOAD_NODE_TYPE_ALIAS, op);
    if (!node || !(node->data.variable.name = name_from_token(parser, name))) return NULL;
    if (current(parser) == toad_TOKEN_LT && !(node->type_args = type_arguments(parser, 1)))
        return NULL;
    if (!expect(parser, toad_TOKEN_EQUAL, "'=' in a type alias")) return NULL;
    node->annotation = parse_type(parser);
    return node->annotation ? node : NULL;
}

/* Scan with an independent token cursor. Do not commit to a type argument
 * list for ordinary comparison expressions such as a < b && b > c. */
static int follows_type_arguments(const toad_parser_t *parser) {
    toad_parser_t cursor = *parser;
    unsigned depth = 0;
    do {
        int kind = scan_kind(&cursor, 0);
        if (kind == toad_TOKEN_LT) ++depth;
        else if (kind == toad_TOKEN_GT) --depth;
        else if (!kind || kind == toad_TOKEN_SEMICOLON || kind == toad_TOKEN_EQUAL ||
                 kind == toad_TOKEN_AND || kind == toad_TOKEN_OR || cursor.ctx.error)
            return 0;
    } while (depth);
    return current(&cursor) == toad_TOKEN_LPAREN;
}

static toad_node_t *parse_parameter(toad_parser_t *parser) {
    toad_token_t start = peek(parser, 0);
    int rest = accept(parser, toad_TOKEN_SPREAD);
    toad_node_t *param;
    if (accept(parser, toad_TOKEN_LBRACE)) param = parse_map(parser, start, 0);
    else if (accept(parser, toad_TOKEN_LBRACKET)) param = parse_vector(parser, start);
    else if (current(parser) == toad_TOKEN_MAP && peek(parser, 1).type == toad_TOKEN_LBRACE) {
        take(parser);
        take(parser);
        param = parse_map(parser, start, 0);
    } else {
        toad_token_t name = identifier(parser, "a parameter name");
        if (!name.type) return NULL;
        param = make_variable(parser, name);
    }
    if (!param) return NULL;
    if (rest) {
        toad_node_t *spread = make_node(parser, TOAD_NODE_SPREAD, start);
        if (!spread) return NULL;
        spread->data.spread.child = param;
        param = spread;
    }
    int optional = !rest && accept(parser, toad_TOKEN_QUESTION);
    toad_type_t *annotation = NULL;
    if (accept(parser, toad_TOKEN_COLON) && !(annotation = parse_type(parser))) return NULL;
    if (accept(parser, toad_TOKEN_EQUAL)) {
        if (optional || rest) {
            expected(parser, start, "a required parameter before a default");
            return NULL;
        }
        int pattern = param->type != TOAD_NODE_VARIABLE;
        toad_node_t *assignment = make_node(parser, pattern ? TOAD_NODE_DESTRUCTURING_ASSIGNMENT
                                                           : TOAD_NODE_ASSIGNMENT, start);
        if (!assignment) return NULL;
        toad_node_t *value = parse_expr(parser);
        if (!value) return NULL;
        if (pattern) {
            assignment->data.destructuring.targets = param;
            assignment->data.destructuring.value = value;
        } else {
            assignment->data.assignment.name = param->data.variable.name;
            assignment->data.assignment.value = value;
        }
        param = assignment;
    }
    param->annotation = annotation;
    param->optional_parameter = (unsigned char)optional;
    return param;
}

/* Plain async functions schedule the whole body on call. Async generators
 * retain their body and schedule individual resumptions on demand. */
static toad_node_t *function_body(toad_parser_t *parser, toad_node_t *body, toad_token_t op,
                                  toad_type_t *returns, toad_type_t *generics,
                                  int is_async, int generator) {
    if (!body) return NULL;
    body->annotation = returns;
    body->type_args = generics;
    body->data.block.is_generator = generator;
    body->data.block.is_async_body = is_async;
    if (is_async && !generator) {
        toad_node_t *callback = toad_make_function_node(&parser->ctx,
            TOAD_NODE_FUNCTION_EXPRESSION, NULL, NULL, 0, body, &op);
        body = toad_make_unary_call(&parser->ctx, TOAD_ASYNC_SUBMIT_NAME, callback, &op);
        body = toad_wrap_implicit_return(&parser->ctx, body, toad_TOKEN_RETURN);
        if (!body) return NULL;
        body->type_args = generics;
        body->annotation = returns;
    }
    return body;
}

static toad_node_t *parse_function(toad_parser_t *parser, toad_token_t op) {
    int is_async = op.type == toad_TOKEN_ASYNC;
    if (is_async) take(parser); /* The caller recognized 'async function'. */
    int generator = accept(parser, toad_TOKEN_MULTIPLY);
    char *name = NULL;
    if (is_identifier(current(parser))) name = name_from_token(parser, take(parser));
    return parse_function_tail(parser, op, name, is_async, generator);
}

static toad_node_t *parse_function_tail(toad_parser_t *parser, toad_token_t op, char *name,
                                        int is_async, int generator) {
    toad_type_t *generics = NULL;
    if (current(parser) == toad_TOKEN_LT && !(generics = type_arguments(parser, 1))) return NULL;
    node_list_t args = {0};
    if (!expect(parser, toad_TOKEN_LPAREN, "'(' before parameters") ||
        !parse_list(parser, toad_TOKEN_RPAREN, "')' after parameters", &args, parse_parameter) ||
        !toad_validate_param_list(&parser->ctx, args.items, args.count,
                                  "Invalid function parameter pattern")) {
        return NULL;
    }
    toad_type_t *returns = NULL;
    if (accept(parser, toad_TOKEN_COLON) && !(returns = parse_result_type(parser, &args, NULL))) return NULL;
    toad_node_t *body = function_body(parser, parse_callable_body(parser, 0), op, returns, generics,
                                      is_async, generator);
    if (!body) return NULL;
    toad_node_t *fn = toad_make_function_node(&parser->ctx,
        name ? (generator ? TOAD_NODE_GENERATOR_FUNCTION : TOAD_NODE_FUNCTION_DEFINITION)
             : TOAD_NODE_FUNCTION_EXPRESSION,
        name, args.items, args.count, body, &op);
    if (fn) body->data.block.bind_receiver = 1;
    return fn;
}

static int add_class_member(toad_parser_t *parser, toad_node_t *owner, toad_node_t *member) {
    if (!member) return 0;
    int field = member->type == TOAD_NODE_FIELD_DECL;
    const char *name = field ? member->data.field_decl.name : member->data.method.name;
    int is_static = field ? member->data.field_decl.is_static : member->data.method.is_static;
    if (!name) return 0;
    toad_accessor_kind_t kind = toad_accessor_kind(name);
    if (kind) name += TOAD_ACCESSOR_PREFIX_SIZE;
    for (size_t i = 0; i < owner->data.class_def.method_count; ++i) {
        toad_node_t *prev = owner->data.class_def.methods[i];
        int was_field = prev->type == TOAD_NODE_FIELD_DECL;
        if ((was_field ? prev->data.field_decl.is_static : prev->data.method.is_static) != is_static)
            continue;
        const char *old = was_field ? prev->data.field_decl.name : prev->data.method.name;
        toad_accessor_kind_t other = toad_accessor_kind(old);
        if (other) old += TOAD_ACCESSOR_PREFIX_SIZE;
        if (!kind && !other && !(field && was_field)) continue;
        if (kind && other && kind != other) continue;
        if (!strcmp(name, old)) {
            toad_record_parse_error(&parser->ctx, 1, "Duplicate %s '%s' at line %d, col %d",
                                    kind || other ? "property" : "field", name,
                                    member->line, member->column);
            return 0;
        }
    }
    return toad_arena_push_node(&parser->ctx, &owner->data.class_def.methods,
                                &owner->data.class_def.method_count, member);
}

/* Lower parameter properties before analysis so the normal field layout,
 * access checks, assignment order and closure copying all apply. */
static int parse_constructor_args(toad_parser_t *parser, toad_node_t *owner, node_list_t *args,
                                  node_list_t *initializers) {
    if (accept(parser, toad_TOKEN_RPAREN)) return 1;
    do {
        int access = -1, readonly = 0;
        toad_token_t start = peek(parser, 0);
        if (accept(parser, toad_TOKEN_PUBLIC)) access = TOAD_ACCESS_PUBLIC;
        else if (accept(parser, toad_TOKEN_PRIVATE)) access = TOAD_ACCESS_PRIVATE;
        else if (accept(parser, toad_TOKEN_PROTECTED)) access = TOAD_ACCESS_PROTECTED;
        if (token_word(peek(parser, 0), "readonly") && is_identifier(peek(parser, 1).type)) {
            take(parser);
            readonly = 1;
            if (access < 0) access = TOAD_ACCESS_PUBLIC;
        }
        if (access >= 0 && !is_identifier(current(parser))) {
            expected(parser, peek(parser, 0), "a parameter property name");
            return 0;
        }
        toad_node_t *arg = parse_parameter(parser);
        if (!push(parser, args, arg)) return 0;
        if (access < 0) continue;
        char *name = arg->type == TOAD_NODE_ASSIGNMENT ? arg->data.assignment.name
                                                       : arg->data.variable.name;
        toad_node_t *field = make_node(parser, TOAD_NODE_FIELD_DECL, start);
        toad_node_t *write = make_node(parser, TOAD_NODE_MEMBER_SET, start);
        toad_node_t *value = make_node(parser, TOAD_NODE_VARIABLE, start);
        toad_node_t *self = make_node(parser, TOAD_NODE_THIS, start);
        if (!field || !write || !value || !self) return 0;
        field->data.field_decl.name = name;
        field->data.field_decl.access_level = access;
        field->optional_parameter = arg->optional_parameter;
        field->annotation = arg->annotation;
        if (readonly) {
            field->annotation = type_new(parser, TOAD_TYPE_NAME, "any");
            if (!field->annotation) return 0;
            if (arg->annotation) *field->annotation = *arg->annotation;
            field->annotation->qualifiers |= TOAD_READONLY_FIELD;
            parser->check_types = 1;
        }
        if (field->annotation && field->annotation->kind == TOAD_TYPE_NAME)
            field->data.field_decl.declared_type = (char *)field->annotation->name;
        value->data.variable.name = name;
        write->data.member_set.object = self;
        write->data.member_set.member = name;
        write->data.member_set.value = value;
        if (!add_class_member(parser, owner, field) || !push(parser, initializers, write)) return 0;
    } while (accept(parser, toad_TOKEN_COMMA) && current(parser) != toad_TOKEN_RPAREN);
    return expect(parser, toad_TOKEN_RPAREN, "')' after constructor parameters");
}

static int initialize_properties(toad_parser_t *parser, toad_node_t *body, node_list_t *initializers) {
    if (!initializers->count) return 1;
    node_list_t result = {0};
    toad_node_t **stmts = body->data.block.statements;
    size_t count = body->data.block.count;
    size_t i = 0;
    if (count && stmts[0]->type == TOAD_NODE_SUPER && stmts[0]->data.super_expr.is_call &&
        !stmts[0]->data.super_expr.member && !push(parser, &result, stmts[i++])) return 0;
    for (size_t j = 0; j < initializers->count; ++j)
        if (!push(parser, &result, initializers->items[j])) return 0;
    for (; i < count; ++i)
        if (!push(parser, &result, stmts[i])) return 0;
    body->data.block.statements = result.items;
    body->data.block.count = result.count;
    return 1;
}

static toad_node_t *parse_class_member(toad_parser_t *parser, toad_node_t *owner) {
    int is_interface = owner->data.class_def.is_interface;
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
    int readonly_field = token_word(peek(parser, 0), "readonly") &&
                         is_identifier(peek(parser, 1).type);
    if (readonly_field) take(parser);
    int is_async = async_method_prefix(parser);
    int generator = accept(parser, toad_TOKEN_MULTIPLY);
    toad_accessor_kind_t property = TOAD_PLAIN_METHOD;
    if (is_identifier(peek(parser, 1).type)) {
        if (token_word(peek(parser, 0), "get")) property = TOAD_GETTER;
        if (token_word(peek(parser, 0), "set")) property = TOAD_SETTER;
        if (property) {
            take(parser);
            parser->check_types = 1;
        }
    }
    int constructor = current(parser) == toad_TOKEN_CONSTRUCTOR;
    name = constructor ? take(parser) : identifier(parser, "a member name");
    if (!name.type) return NULL;
    if ((is_async || generator) && (is_interface || is_abstract || property || constructor)) {
        expected(parser, name, "a concrete method for async or generator syntax");
        return NULL;
    }
    int optional_field = is_interface && accept(parser, toad_TOKEN_QUESTION);
    if (property && (optional_field || constructor || current(parser) != toad_TOKEN_LPAREN)) {
        expected(parser, name, "a property accessor signature");
        return NULL;
    }
    toad_type_t *generics = NULL;
    if (current(parser) == toad_TOKEN_LT) {
        if (constructor || property) {
            expected(parser, name, "a regular method for method type parameters");
            return NULL;
        }
        generics = type_arguments(parser, 1);
        if (!generics || current(parser) != toad_TOKEN_LPAREN) {
            expected(parser, peek(parser, 0), "'(' after the method type parameters");
            return NULL;
        }
    }
    if (accept(parser, toad_TOKEN_LPAREN)) {
        node_list_t args = {0};
        if (readonly_field) {
            expected(parser, name, "a readonly property declaration");
            return NULL;
        }
        if (constructor && (is_static || is_abstract || is_interface)) {
            expected(parser, name, "an instance constructor");
            return NULL;
        }
        node_list_t initializers = {0};
        int valid = constructor
            ? parse_constructor_args(parser, owner, &args, &initializers)
            : parse_list(parser, toad_TOKEN_RPAREN, "')' after parameters", &args, parse_parameter);
        if (!valid || !toad_validate_param_list(&parser->ctx, args.items, args.count,
                                                 "Invalid method parameter pattern")) return NULL;
        toad_type_t *returns = NULL;
        if (accept(parser, toad_TOKEN_COLON) && !(returns = parse_result_type(parser, &args, NULL))) return NULL;
        if (property == TOAD_GETTER && (args.count ||
                (returns && returns->kind == TOAD_TYPE_NAME && !strcmp(returns->name, "void")))) {
            expected(parser, name, "a getter with no parameters and a value result");
            return NULL;
        }
        if (property == TOAD_SETTER) {
            if (args.count != 1 || args.items[0]->type != TOAD_NODE_VARIABLE ||
                args.items[0]->optional_parameter ||
                (returns && (returns->kind != TOAD_TYPE_NAME || strcmp(returns->name, "void")))) {
                expected(parser, name, "a setter with one required parameter and no value result");
                return NULL;
            }
            if (!returns && !(returns = type_new(parser, TOAD_TYPE_NAME, "void"))) return NULL;
        }
        toad_node_t *body = NULL;
        if (is_interface || is_abstract) {
            if (!expect(parser, toad_TOKEN_SEMICOLON, "';' after the method signature")) return NULL;
        } else {
            body = parse_callable_body(parser, 0);
            if (!body || !initialize_properties(parser, body, &initializers)) return NULL;
            body = function_body(parser, body, start, returns, generics, is_async, generator);
            if (!body) return NULL;
        }
        toad_node_t *method = make_node(parser, TOAD_NODE_METHOD, start);
        if (method) {
            if (property) {
                size_t prefix = TOAD_ACCESSOR_PREFIX_SIZE;
                if (name.length > SIZE_MAX - prefix - 1) {
                    toad_record_parse_error(&parser->ctx, 1, "Property name is too long");
                    return NULL;
                }
                char *key = mem_alloc(parser->ctx.arena, prefix + name.length + 1);
                if (!key) {
                    toad_record_parse_error(&parser->ctx, 1, "Parser out of memory");
                    return NULL;
                }
                memcpy(key, property == TOAD_GETTER ? TOAD_GET_PREFIX : TOAD_SET_PREFIX, prefix);
                memcpy(key + prefix, name.start, name.length);
                key[prefix + name.length] = 0;
                method->data.method.name = key;
            } else method->data.method.name = name_from_token(parser, name);
            method->data.method.arg_params = args.items;
            method->data.method.arg_count = args.count;
            method->data.method.body = body;
            if (!body) {
                method->annotation = returns;
                method->type_args = generics;
            }
            method->data.method.is_static = is_static;
            method->data.method.is_abstract = is_interface || is_abstract;
            method->optional_parameter = optional_field;
            method->data.method.access_level = access;
            method->data.method.is_override = is_override;
            method->data.method.is_final = is_final;
            toad_finalize_member_access(method);
        }
        return method;
    }
    if (constructor || is_abstract || is_override || is_final || is_async || generator) {
        expected(parser, peek(parser, 0), "'(' after the method name");
        return NULL;
    }
    char *type = NULL;
    toad_type_t *annotation = NULL;
    if (accept(parser, toad_TOKEN_COLON)) {
        annotation = parse_type(parser);
        if (!annotation) return NULL;
        if (is_interface || annotation->kind == TOAD_TYPE_NAME) type = (char *)annotation->name;
    }
    if (readonly_field) {
        if (!annotation) annotation = type_new(parser, TOAD_TYPE_NAME, "any");
        if (!annotation) return NULL;
        annotation->qualifiers |= TOAD_READONLY_FIELD;
        parser->check_types = 1;
    }
    if (is_interface && (!type || current(parser) == toad_TOKEN_EQUAL)) {
        expected(parser, peek(parser, 0), "a typed interface property without an initializer");
        return NULL;
    }
    toad_node_t *initializer = NULL;
    if (accept(parser, toad_TOKEN_EQUAL)) {
        initializer = parse_expr(parser);
        if (!initializer) return NULL;
    }
    if (current(parser) != toad_TOKEN_RBRACE && !(is_interface && accept(parser, toad_TOKEN_COMMA)) &&
        peek(parser, 0).line <= parser->last_line &&
        !expect(parser, toad_TOKEN_SEMICOLON, "';' after the field declaration")) return NULL;
    toad_node_t *field = make_node(parser, TOAD_NODE_FIELD_DECL, start);
    if (field) {
        field->annotation = annotation;
        field->optional_parameter = (unsigned char)optional_field;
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
    if (is_interface) parser->check_types = 1;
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
    if (current(parser) == toad_TOKEN_LT &&
        !(node->type_args = type_arguments(parser, 1))) return NULL;
    int extends = accept(parser, toad_TOKEN_EXTENDS);
    if (!is_interface && extends) {
        node->data.class_def.parent_name =
            name_from_token(parser, identifier(parser, "a parent class name"));
        if (!node->data.class_def.parent_name) return NULL;
        /* The first reference of a derived class is its concrete base.
         * Any implements entries follow it in declaration order. */
        node->annotation = type_new(parser, TOAD_TYPE_NAME, node->data.class_def.parent_name);
        if (!node->annotation) return NULL;
        if (current(parser) == toad_TOKEN_LT &&
            !(node->annotation->children = type_arguments(parser, 0))) return NULL;
    }
    if (is_interface ? extends : accept(parser, toad_TOKEN_IMPLEMENTS)) {
        toad_node_t *interfaces = toad_node_new(&parser->ctx, TOAD_NODE_VECTOR);
        if (!interfaces) return NULL;
        /* Keep the nominal class names used by dispatch. The class annotation
         * records type arguments in that same order for structural checks. */
        toad_type_t **tail = node->annotation ? &node->annotation->next : &node->annotation;
        do {
            toad_token_t entry = identifier(parser, "an interface name");
            if (!entry.type) return NULL;
            toad_node_t *base = make_variable(parser, entry);
            if (!base || !toad_arena_push_node(&parser->ctx, &interfaces->data.vector.elements,
                    &interfaces->data.vector.count, base)) return NULL;
            toad_type_t *ref = type_new(parser, TOAD_TYPE_NAME, base->data.variable.name);
            if (!ref) return NULL;
            if (current(parser) == toad_TOKEN_LT && !(ref->children = type_arguments(parser, 0)))
                return NULL;
            *tail = ref;
            tail = &ref->next;
        } while (accept(parser, toad_TOKEN_COMMA));
        toad_set_class_interfaces(&parser->ctx, node, interfaces);
    }
    if (!expect(parser, toad_TOKEN_LBRACE, "'{' before the member declarations")) return NULL;
    while (current(parser) != toad_TOKEN_RBRACE && !parser->ctx.error) {
        toad_node_t *member = parse_class_member(parser, node);
        if (!add_class_member(parser, node, member)) return NULL;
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
        case TOAD_NODE_INDEX:
            if (!assignable_path(target)) break;
            target->type = TOAD_NODE_INDEX_SET;
            target->data.index_access.value = value;
            return target;
        case TOAD_NODE_MEMBER_ACCESS:
        case TOAD_NODE_SUPER:
            if (target->type == TOAD_NODE_MEMBER_ACCESS ?
                (!target->optional_chain && !target->data.member_access.optional) :
                assignable_super(target)) {
                if (target->type == TOAD_NODE_MEMBER_ACCESS) {
                    toad_node_t *receiver = target->data.member_access.object;
                    if (receiver->type == TOAD_NODE_INDEX || receiver->type == TOAD_NODE_MEMBER_ACCESS) {
                        if (!assignable_path(receiver)) break;
                        return nested_property_set(&parser->ctx, target, 0, value);
                    }
                }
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
                target->data.function.arg_count, value, &op);
        default:
            break;
    }
    toad_record_parse_error(&parser->ctx, 1,
        "Invalid l-value for assignment at line %d, col %d", op.line, op.column);
    return NULL;
}

static toad_node_t *parse_declaration(toad_parser_t *parser, toad_token_t op) {
    if (op.type == toad_TOKEN_LET) parser->check_types = 1;
    if (op.type == toad_TOKEN_VAR) ++parser->var_count;
    toad_node_t *target;
    if (current(parser) == toad_TOKEN_LBRACE) {
        target = parse_map(parser, take(parser), 0);
    } else if (current(parser) == toad_TOKEN_LBRACKET) {
        target = parse_vector(parser, take(parser));
    } else if (current(parser) == toad_TOKEN_MAP && peek(parser, 1).type == toad_TOKEN_LBRACE) {
        toad_token_t map = take(parser);
        take(parser);
        target = parse_map(parser, map, 0);
    } else {
        toad_token_t name = identifier(parser, "a variable name or a destructuring pattern");
        if (!name.type) return NULL;
        target = make_variable(parser, name);
    }
    if (!target) return NULL;
    toad_type_t *annotation = NULL;
    if (accept(parser, toad_TOKEN_COLON) && !(annotation = parse_type(parser))) return NULL;
    toad_node_t *value;
    int uninitialized = 0;
    if (accept(parser, toad_TOKEN_EQUAL)) {
        value = parse_expression(parser, PREC_ASSIGNMENT);
    } else if (op.type != toad_TOKEN_CONST && target->type == TOAD_NODE_VARIABLE &&
               (current(parser) == toad_TOKEN_SEMICOLON || current(parser) == toad_TOKEN_RBRACE ||
                current(parser) == toad_TOKEN_COMMA || current(parser) == 0 ||
                peek(parser, 0).line > parser->last_line)) {
        value = make_node(parser, TOAD_NODE_NULL, op);
        uninitialized = 1;
    } else {
        expected(parser, peek(parser, 0), "'=' after the declaration target");
        return NULL;
    }
    toad_node_t *node = make_assignment(parser, target, value, op, op.type == toad_TOKEN_CONST);
    if (node) {
        node->annotation = annotation;
        node->optional_parameter = (unsigned char)uninitialized;
        if (node->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT)
            node->data.destructuring.declaration = op.type;
        else
            node->data.assignment.declaration = op.type;
    }
    return node;
}

static toad_node_t *parse_arrow(toad_parser_t *parser, node_list_t params, toad_token_t op,
                                toad_type_t *returns, toad_type_t *generics, int async) {
    if (!toad_validate_param_list(&parser->ctx, params.items, params.count,
                                  "Invalid arrow function parameter pattern")) return NULL;
    toad_node_t *body = parse_callable_body(parser, 1);
    if (!body) return NULL;
    body = toad_wrap_implicit_return(&parser->ctx, body, toad_TOKEN_RETURN);
    body = function_body(parser, body, op, returns, generics, async, 0);
    if (!body) return NULL;
    return toad_make_function_node(&parser->ctx, TOAD_NODE_FUNCTION_EXPRESSION,
        NULL, params.items, params.count, body, &op);
}

static int arrow_parameters(const toad_parser_t *parser) {
    toad_parser_t cursor = *parser;
    unsigned depth = 1;
    while (depth) {
        int kind = scan_kind(&cursor, 0);
        if (!kind || cursor.ctx.error) return 0;
        if (kind == toad_TOKEN_LPAREN) ++depth;
        if (kind == toad_TOKEN_RPAREN) --depth;
    }
    if (current(&cursor) == toad_TOKEN_ARROW) return 1;
    if (!accept(&cursor, toad_TOKEN_COLON)) return 0;
    while (!cursor.ctx.error) {
        int kind = scan_kind(&cursor, 0);
        if (kind == toad_TOKEN_ARROW) return 1;
        if (!kind || kind == toad_TOKEN_SEMICOLON || kind == toad_TOKEN_EQUAL ||
            kind == toad_TOKEN_RPAREN || kind == toad_TOKEN_RBRACE || kind == toad_TOKEN_COMMA)
            return 0;
    }
    return 0;
}

static toad_node_t *parse_arrow_parameters(toad_parser_t *parser, int async, toad_type_t *generics) {
    node_list_t params = {0};
    if (!parse_list(parser, toad_TOKEN_RPAREN, "')' after arrow parameters",
                    &params, parse_parameter)) return NULL;
    toad_type_t *returns = NULL;
    if (accept(parser, toad_TOKEN_COLON) && !(returns = parse_result_type(parser, &params, NULL))) return NULL;
    toad_token_t arrow = peek(parser, 0);
    if (!expect(parser, toad_TOKEN_ARROW, "'=>' after arrow parameters")) return NULL;
    return parse_arrow(parser, params, arrow, returns, generics, async);
}

static toad_node_t *parse_group(toad_parser_t *parser) {
    if (arrow_parameters(parser)) return parse_arrow_parameters(parser, 0, NULL);
    toad_node_t *first = parse_expr(parser);
    if (!first) return NULL;
    first->grouped = 1;
    return expect(parser, toad_TOKEN_RPAREN, "')' after the expression") ? first : NULL;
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
    toad_type_t *types = NULL;
    if (current(parser) == toad_TOKEN_LT && !(types = type_arguments(parser, 0))) return NULL;
    node_list_t args = {0};
    if (!name || !parse_args(parser, &args)) return NULL;
    toad_node_t *node = make_node(parser, TOAD_NODE_NEW, op);
    if (node) {
        node->type_args = types;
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
        body = parse_loop_body(parser);
        if (!body) return NULL;
        toad_node_t *node = make_node(parser, TOAD_NODE_WHILE, op);
        if (node) {
            node->data.while_loop.condition = condition;
            node->data.while_loop.body = body;
        }
        return node;
    }
    body = parse_loop_body(parser);
    if (!body) return NULL;
    if (body->type != TOAD_NODE_BLOCK) accept(parser, toad_TOKEN_SEMICOLON);
    if (!expect(parser, toad_TOKEN_WHILE, "while after the do body")) return NULL;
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
    if ((op.type == toad_TOKEN_BREAK || op.type == toad_TOKEN_CONTINUE) &&
        is_identifier(current(parser)) && peek(parser, 0).line == op.line) {
        toad_token_t name = take(parser);
        const jump_label_t *target = find_label(parser, name);
        if (!target || target->depth > parser->jump_depth) {
            expected(parser, name, "an enclosing loop or switch label");
            return NULL;
        }
        if (op.type == toad_TOKEN_CONTINUE && target->is_switch) {
            expected(parser, name, "a loop label for continue");
            return NULL;
        }
        /* Resolve a name to the number of intervening loops and switches.
         * The copied AST carries no references to the parser or source. */
        value = make_node(parser, TOAD_NODE_INTEGER, name);
        if (!value) return NULL;
        value->data.integer = (int64_t)(parser->jump_depth - target->depth);
    } else if (op.type == toad_TOKEN_THROW ||
        (op.type == toad_TOKEN_RETURN && current(parser) && current(parser) != toad_TOKEN_RBRACE &&
         current(parser) != toad_TOKEN_SEMICOLON && peek(parser, 0).line == op.line)) {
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

static int is_unary_prefix(int type) {
    return type == toad_TOKEN_NOT || type == toad_TOKEN_MINUS ||
           type == toad_TOKEN_PLUS || type == toad_TOKEN_AWAIT || type == toad_TOKEN_SPREAD;
}

/* Consume consecutive prefixes without a full Pratt frame per token. Charge
 * the same nesting depth and fold inside out after parsing postfix operators. */
static toad_node_t *parse_unary_chain(toad_parser_t *parser, toad_token_t first) {
    struct prefix {
        toad_token_t op;
        struct prefix *outer;
    } head = {first, NULL}, *top = &head;
    const unsigned depth = parser->depth;
    while (is_unary_prefix(current(parser))) {
        if (!enter_expression(parser)) {
            parser->depth = depth;
            return NULL;
        }
        struct prefix *next = mem_alloc(parser->ctx.arena, sizeof(*next));
        if (!next) {
            parser->depth = depth;
            toad_record_parse_error(&parser->ctx, 1, "Parser out of memory");
            return NULL;
        }
        next->op = take(parser);
        next->outer = top;
        top = next;
    }
    toad_node_t *node;
    toad_token_t operand = peek(parser, 0);
    if (top->op.type == toad_TOKEN_MINUS && operand.type == toad_TOKEN_INTEGER &&
        operand.int_value == INT64_MIN) {
        if (!enter_expression(parser)) {
            parser->depth = depth;
            return NULL;
        }
        take(parser);
        node = make_node(parser, TOAD_NODE_INTEGER, top->op);
        if (node) node->data.integer = INT64_MIN;
        top = top->outer;
    } else {
        node = parse_expression(parser, PREC_PREFIX);
    }
    parser->depth = depth;
    for (; node && top; top = top->outer) {
        toad_token_t *op = &top->op;
        if (op->type == toad_TOKEN_AWAIT) {
            node = toad_make_unary_call(&parser->ctx, "await", node, op);
        } else if (op->type == toad_TOKEN_SPREAD) {
            toad_node_t *spread = make_node(parser, TOAD_NODE_SPREAD, *op);
            if (spread) spread->data.spread.child = node;
            node = spread;
        } else {
            node = toad_fold_unary(&parser->ctx, op->type, node);
            if (node) toad_node_set_pos(node, op);
        }
    }
    return node;
}

static toad_node_t *parse_prefix(toad_parser_t *parser) {
    toad_token_t op = take(parser);
    toad_node_t *node;
    if (is_unary_prefix(op.type)) return parse_unary_chain(parser, op);
    switch (op.type) {
        case toad_TOKEN_NUMBER:
            node = make_node(parser, TOAD_NODE_NUMBER, op);
            if (node) node->data.number = op.num_value;
            return node;
        case toad_TOKEN_INTEGER:
            if (op.int_value == INT64_MIN) {
                toad_record_parse_error(&parser->ctx, 1,
                    "Integer literal overflow at line %d, col %d", op.line, op.column);
                return NULL;
            }
            node = make_node(parser, TOAD_NODE_INTEGER, op);
            if (node) node->data.integer = op.int_value;
            return node;
        case toad_TOKEN_STRING:
            node = make_node(parser, TOAD_NODE_STRING, op);
            if (node) {
                node->data.string.value = toad_unescape_to_arena(&parser->ctx, &op);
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
            if (is_identifier(current(parser)) && peek(parser, 1).type == toad_TOKEN_ARROW) {
                toad_node_t *param = make_variable(parser, take(parser));
                toad_token_t arrow = take(parser);
                return parse_arrow(parser, (node_list_t){&param, 1}, arrow, NULL, NULL, 1);
            }
            if (current(parser) == toad_TOKEN_LPAREN) {
                toad_parser_t cursor = *parser;
                take(&cursor);
                if (arrow_parameters(&cursor)) {
                    take(parser);
                    return parse_arrow_parameters(parser, 1, NULL);
                }
            }
            return make_variable(parser, op);
        case toad_TOKEN_LT: {
            /* The opening angle bracket was consumed by parse_expression. */
            toad_type_t *generics = read_type_arguments(parser, 1);
            if (!generics || !expect(parser, toad_TOKEN_LPAREN, "'(' after type parameters")) return NULL;
            return parse_arrow_parameters(parser, 0, generics);
        }
        case toad_TOKEN_MAP:
            if (accept(parser, toad_TOKEN_LBRACE)) return parse_map(parser, op, 0);
            return make_variable(parser, op);
        case toad_TOKEN_INCREMENT:
        case toad_TOKEN_DECREMENT: {
            toad_node_t *target = parse_expression(parser, PREC_POSTFIX);
            toad_node_t *one = make_node(parser, TOAD_NODE_INTEGER, op);
            if (!target || !one) return NULL;
            one->data.integer = 1;
            toad_node_t *update = toad_make_compound_assign(&parser->ctx, target,
                op.type == toad_TOKEN_INCREMENT ? toad_TOKEN_PLUS : toad_TOKEN_MINUS, one, &op);
            if (update) update->update = TOAD_UPDATE_PREFIX;
            return update;
        }
        case toad_TOKEN_VARIABLE:
            if (token_word(op, "yield")) {
                node = make_node(parser, TOAD_NODE_YIELD, op);
                if (!node) return NULL;
                toad_token_t next = peek(parser, 0);
                if (!next.type || next.type == toad_TOKEN_SEMICOLON || next.type == toad_TOKEN_RBRACE ||
                    next.type == toad_TOKEN_RPAREN || next.line != op.line) return node;
                node->data.yield_expr.delegate = accept(parser, toad_TOKEN_MULTIPLY);
                node->data.yield_expr.value = parse_expression(parser, PREC_ASSIGNMENT);
                return node->data.yield_expr.value ? node : NULL;
            }
            if (token_word(op, "declare") &&
                (current(parser) == toad_TOKEN_FUNC || current(parser) == toad_TOKEN_CONST))
                return parse_ambient_declaration(parser, op, take(parser).type == toad_TOKEN_CONST);
            if (token_word(op, "enum") && is_identifier(current(parser)))
                return parse_enum(parser, op, 0);
            if (token_word(op, "type") && is_identifier(current(parser)))
                return parse_alias(parser, op);
            if (op.length == 6 && memcmp(op.start, "typeof", 6) == 0 &&
                current(parser) != toad_TOKEN_LPAREN) {
                toad_node_t *operand = parse_expression(parser, PREC_POSTFIX);
                if (!operand) return NULL;
                return toad_make_unary_call(&parser->ctx, "typeof", operand, &op);
            }
            return make_variable(parser, op);
        case toad_TOKEN_LPAREN:
            return parse_group(parser);
        case toad_TOKEN_LBRACKET:
            return parse_vector(parser, op);
        case toad_TOKEN_LBRACE:
            return parse_map(parser, op, 1);
        case toad_TOKEN_VAR:
        case toad_TOKEN_LET:
        case toad_TOKEN_CONST:
            if (op.type == toad_TOKEN_CONST && token_word(peek(parser, 0), "enum") &&
                is_identifier(peek(parser, 1).type)) {
                take(parser);
                return parse_enum(parser, op, 1);
            }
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
        case toad_TOKEN_ASSIGN_MOD:
        case toad_TOKEN_ASSIGN_POWER:
        case toad_TOKEN_ASSIGN_NULLISH:
        case toad_TOKEN_ASSIGN_AND:
        case toad_TOKEN_ASSIGN_OR:
            return PREC_ASSIGNMENT;
        case toad_TOKEN_ARROW: return PREC_ARROW;
        case toad_TOKEN_QUESTION: return PREC_TERNARY;
        case toad_TOKEN_PIPE: return PREC_PIPE;
        case toad_TOKEN_NULLISH: return PREC_NULLISH;
        case toad_TOKEN_OR: return PREC_OR;
        case toad_TOKEN_AND: return PREC_AND;
        case toad_TOKEN_STRICT_EQ:
        case toad_TOKEN_STRICT_NE:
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
        case toad_TOKEN_INCREMENT:
        case toad_TOKEN_DECREMENT:
        case toad_TOKEN_LBRACKET:
            return PREC_POSTFIX;
        default:
            return 0;
    }
}

static toad_node_t *parse_call(toad_parser_t *parser, toad_node_t *callee, toad_token_t op) {
    int invoke = callee->type != TOAD_NODE_VARIABLE || op.type == toad_TOKEN_QUESTION_DOT;
    node_list_t args = {0};
    if (!parse_list(parser, toad_TOKEN_RPAREN, "')' after call arguments", &args, parse_expr)) {
        return NULL;
    }
    toad_node_t *node = make_node(parser, invoke ? TOAD_NODE_INVOKE : TOAD_NODE_FUNCTION_CALL, op);
    if (node) {
        if (invoke) node->data.function.callee = callee;
        else node->data.function.name = callee->data.variable.name;
        node->optional_chain = op.type == toad_TOKEN_QUESTION_DOT ||
                               (callee->optional_chain && !callee->grouped);
        node->data.function.args = args.items;
        node->data.function.arg_count = args.count;
        toad_node_copy_pos(node, callee);
    }
    return node;
}

static toad_node_t *parse_member(toad_parser_t *parser, toad_node_t *receiver, toad_token_t op) {
    int kind = current(parser);
    toad_token_t member = kind == toad_TOKEN_CATCH || kind == toad_TOKEN_FINALLY ||
                          kind == toad_TOKEN_RETURN || kind == toad_TOKEN_THROW
        ? take(parser) : identifier(parser, "a member name after '.'");
    if (!member.type) return NULL;
    toad_type_t *types = NULL;
    if (current(parser) == toad_TOKEN_LT && follows_type_arguments(parser) &&
        !(types = type_arguments(parser, 0))) return NULL;
    if (accept(parser, toad_TOKEN_LPAREN)) {
        node_list_t args = {0};
        if (!parse_list(parser, toad_TOKEN_RPAREN, "')' after call arguments", &args, parse_expr)) {
            return NULL;
        }
        toad_node_t *node = make_node(parser, TOAD_NODE_MEMBER_CALL, op);
        if (node) {
            node->optional_chain = op.type == toad_TOKEN_QUESTION_DOT ||
                                   (receiver->optional_chain && !receiver->grouped);
            node->type_args = types;
            node->data.member_call.object = receiver;
            node->data.member_call.method = name_from_token(parser, member);
            node->data.member_call.args = args.items;
            node->data.member_call.arg_count = args.count;
        }
        return node;
    }
    toad_node_t *node = make_node(parser, TOAD_NODE_MEMBER_ACCESS, op);
    if (node) {
        node->optional_chain = op.type == toad_TOKEN_QUESTION_DOT ||
                               (receiver->optional_chain && !receiver->grouped);
        node->data.member_access.object = receiver;
        node->data.member_access.member = name_from_token(parser, member);
        node->data.member_access.optional = op.type == toad_TOKEN_QUESTION_DOT;
    }
    return node;
}

static toad_node_t *parse_index(toad_parser_t *parser, toad_node_t *array, toad_token_t op) {
    toad_node_t *index = current(parser) == toad_TOKEN_DOTDOT
        ? make_node(parser, TOAD_NODE_INTEGER, op) : parse_expr(parser);
    if (!index) return NULL;
    if (accept(parser, toad_TOKEN_DOTDOT)) {
        toad_node_t *end = current(parser) == toad_TOKEN_RBRACKET ? NULL : parse_expr(parser);
        if (!expect(parser, toad_TOKEN_RBRACKET, "']' after the slice")) return NULL;
        toad_node_t *node = make_node(parser, TOAD_NODE_SLICE, op);
        if (node) {
            node->optional_chain = op.type == toad_TOKEN_QUESTION_DOT ||
                                   (array->optional_chain && !array->grouped);
            node->data.slice.array = array;
            node->data.slice.start = index;
            node->data.slice.end = end;
        }
        return node;
    }
    if (!expect(parser, toad_TOKEN_RBRACKET, "']' after the index")) return NULL;
    toad_node_t *node = make_node(parser, TOAD_NODE_INDEX, op);
    if (node) {
        node->optional_chain = op.type == toad_TOKEN_QUESTION_DOT ||
                               (array->optional_chain && !array->grouped);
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
        case toad_TOKEN_QUESTION_DOT:
            if (accept(parser, toad_TOKEN_LPAREN)) return parse_call(parser, left, op);
            if (accept(parser, toad_TOKEN_LBRACKET)) return parse_index(parser, left, op);
            return parse_member(parser, left, op);
        case toad_TOKEN_DOT:
            return parse_member(parser, left, op);
        case toad_TOKEN_INCREMENT:
        case toad_TOKEN_DECREMENT: {
            toad_node_t *one = make_node(parser, TOAD_NODE_INTEGER, op);
            if (!one) return NULL;
            one->data.integer = 1;
            toad_node_t *update = toad_make_compound_assign(&parser->ctx, left,
                op.type == toad_TOKEN_INCREMENT ? toad_TOKEN_PLUS : toad_TOKEN_MINUS, one, &op);
            if (update) update->update = TOAD_UPDATE_POSTFIX;
            return update;
        }
        case toad_TOKEN_ARROW: {
            node_list_t params = {&left, 1};
            return parse_arrow(parser, params, op, NULL, NULL, 0);
        }
        case toad_TOKEN_QUESTION: {
            toad_node_t *then_branch = parse_expr(parser);
            if (!then_branch || !expect(parser, toad_TOKEN_COLON, "':' in the conditional expression")) {
                return NULL;
            }
            toad_node_t *otherwise = parse_expr(parser);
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
        case toad_TOKEN_ASSIGN_MOD:
            return toad_make_compound_assign(&parser->ctx, left, toad_TOKEN_MOD, right, &op);
        case toad_TOKEN_ASSIGN_POWER:
            return toad_make_compound_assign(&parser->ctx, left, toad_TOKEN_POWER, right, &op);
        case toad_TOKEN_ASSIGN_NULLISH:
        case toad_TOKEN_ASSIGN_AND:
        case toad_TOKEN_ASSIGN_OR: {
            if ((!assignable_path(left) && !assignable_super(left)) || left->type == TOAD_NODE_THIS) {
                toad_record_parse_error(&parser->ctx, 1,
                    "Invalid conditional assignment target at line %d, col %d", op.line, op.column);
                return NULL;
            }
            /* Keep the RHS unevaluated. A computed path must be selected
             * exactly once, including the branch which performs no write. */
            toad_node_t *store = left->type == TOAD_NODE_MEMBER_ACCESS
                ? nested_property_set(&parser->ctx, left, 0, right)
                : make_assignment(parser, left, right, op, 0);
            if (store) store->update = op.type == toad_TOKEN_ASSIGN_NULLISH ? TOAD_UPDATE_NULLISH
                : op.type == toad_TOKEN_ASSIGN_AND ? TOAD_UPDATE_AND : TOAD_UPDATE_OR;
            return store;
        }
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
        if (current(parser) == toad_TOKEN_LT && node->type == TOAD_NODE_VARIABLE &&
            follows_type_arguments(parser)) {
            toad_type_t *types = type_arguments(parser, 0);
            if (!types) return NULL;
            toad_token_t open = take(parser);
            node = parse_call(parser, node, open);
            if (node) node->type_args = types;
            continue;
        }
        /* Keep as and satisfies contextual. A leading ! on the next line
         * begins a new statement, and the word "not" stays prefix-only. */
        toad_token_t token = peek(parser, 0);
        if (token.line == parser->last_line &&
            ((precedence <= PREC_POSTFIX && token.type == toad_TOKEN_NOT &&
              token_word(token, "!")) ||
             (precedence <= PREC_COMPARISON && is_identifier(token.type) &&
              (token_word(token, "as") || token_word(token, "satisfies"))))) {
            take(parser);
            toad_node_t *check = make_node(parser, TOAD_NODE_TYPE_ASSERTION, token);
            if (!check) break;
            check->data.type_assertion.expression = node;
            check->data.type_assertion.kind = token.type == toad_TOKEN_NOT ? TOAD_ASSERT_NON_NULL :
                token_word(token, "as") ? TOAD_ASSERT_AS : TOAD_ASSERT_SATISFIES;
            parser->check_types = 1;
            if (check->data.type_assertion.kind == TOAD_ASSERT_AS && accept(parser, toad_TOKEN_CONST))
                check->data.type_assertion.kind = TOAD_ASSERT_CONST;
            else if (token.type != toad_TOKEN_NOT && !(check->annotation = parse_type(parser))) {
                node = NULL;
                break;
            }
            node = check;
            continue;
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

static int accept_word(toad_parser_t *parser, const char *word) {
    if (!token_word(peek(parser, 0), word)) return 0;
    take(parser);
    return 1;
}

static int import_field(toad_parser_t *parser, toad_node_t *pattern, const char *name,
                        toad_token_t local) {
    if (!name || !local.type) return 0;
    toad_node_t *binding = make_variable(parser, local);
    return binding && toad_arena_push_map_entry(&parser->ctx, pattern, (char *)name, binding);
}

static int import_call(toad_parser_t *parser, node_list_t *imports, toad_token_t op,
                       toad_node_t *target, toad_node_t *path) {
    toad_node_t *call = toad_make_unary_call(&parser->ctx, TOAD_MODULE_IMPORT_NAME, path, &op);
    if (!call) return 0;
    if (!target) return push(parser, imports, call);
    if (target->type == TOAD_NODE_MAP_LITERAL) {
        node_list_t args = {0};
        if (!push(parser, &args, path)) return 0;
        for (size_t i = 0; i < target->data.map_literal.count; ++i) {
            const char *key = target->data.map_literal.keys[i];
            if (!push(parser, &args, toad_make_raw_string_node(&parser->ctx, key, strlen(key), &op)))
                return 0;
        }
        call->data.function.args = args.items;
        call->data.function.arg_count = args.count;
    }
    toad_node_t *binding = make_assignment(parser, target, call, op, 1);
    if (!binding) return 0;
    if (binding->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT)
        binding->data.destructuring.declaration = toad_TOKEN_CONST;
    else binding->data.assignment.declaration = toad_TOKEN_CONST;
    return push(parser, imports, binding);
}

static int parse_module_import(toad_parser_t *parser, node_list_t *imports) {
    toad_token_t op = take(parser);
    toad_node_t *pattern = make_node(parser, TOAD_NODE_MAP_LITERAL, op);
    toad_node_t *ns = NULL;
    if (!pattern) return 0;
    if (current(parser) != toad_TOKEN_STRING) {
        int more = 1;
        if (is_identifier(current(parser)) && !token_word(peek(parser, 0), "from")) {
            if (!import_field(parser, pattern, "default", take(parser))) return 0;
            more = accept(parser, toad_TOKEN_COMMA);
        }
        if (more && accept(parser, toad_TOKEN_MULTIPLY)) {
            if (!accept_word(parser, "as")) {
                expected(parser, peek(parser, 0), "'as' after '*'");
                return 0;
            }
            toad_token_t alias = identifier(parser, "a namespace name");
            if (!alias.type || !(ns = make_variable(parser, alias))) return 0;
        } else if (more) {
            if (!expect(parser, toad_TOKEN_LBRACE, "'{' before named imports")) return 0;
            while (current(parser) != toad_TOKEN_RBRACE) {
                toad_token_t key = current(parser) == toad_TOKEN_DEFAULT
                    ? take(parser) : identifier(parser, "an exported name");
                if (!key.type) return 0;
                toad_token_t local = key;
                if (accept_word(parser, "as")) local = identifier(parser, "a local name");
                else if (key.type == toad_TOKEN_DEFAULT) {
                    expected(parser, peek(parser, 0), "'as' after 'default'");
                    return 0;
                }
                if (!import_field(parser, pattern, name_from_token(parser, key), local)) return 0;
                if (!accept(parser, toad_TOKEN_COMMA)) break;
            }
            if (!expect(parser, toad_TOKEN_RBRACE, "'}' after named imports")) return 0;
        }
        if (!accept_word(parser, "from")) {
            expected(parser, peek(parser, 0), "'from' after imported names");
            return 0;
        }
    }
    if (current(parser) != toad_TOKEN_STRING) {
        expected(parser, peek(parser, 0), "a literal module path");
        return 0;
    }
    toad_node_t *path = parse_prefix(parser);
    if (!path || !end_statement(parser, 0)) return 0;
    if (pattern->data.map_literal.count) {
        if (!import_call(parser, imports, op, pattern, path)) return 0;
        if (!ns) return 1;
    }
    return import_call(parser, imports, op, ns, path);
}

static int export_call(toad_parser_t *parser, node_list_t *list, toad_token_t op,
                       const char *name, toad_node_t *value) {
    if (!name) return 0;
    toad_node_t *key = toad_make_raw_string_node(&parser->ctx, name, strlen(name), &op);
    toad_node_t *call = toad_make_unary_call(&parser->ctx, "export", key, &op);
    if (!call) return 0;
    if (value) {
        node_list_t args = {0};
        if (!push(parser, &args, key) || !push(parser, &args, value)) return 0;
        call->data.function.args = args.items;
        call->data.function.arg_count = args.count;
    }
    return push(parser, list, call);
}

typedef struct {
    toad_parser_t *parser;
    node_list_t *exports;
    toad_token_t op;
} export_bindings_t;

static int export_binding(void *context, const char *name) {
    export_bindings_t *out = context;
    return export_call(out->parser, out->exports, out->op, name, NULL);
}

/* Named exports are read after initialization, so forward references work.
 * A default expression runs at its source position, exactly once. */
static int parse_module_export(toad_parser_t *parser, node_list_t *body, node_list_t *exports) {
    toad_token_t op = take(parser);
    int is_default = accept(parser, toad_TOKEN_DEFAULT);
    if (!is_default && accept(parser, toad_TOKEN_LBRACE)) {
        while (current(parser) != toad_TOKEN_RBRACE) {
            toad_token_t local = identifier(parser, "a local export name");
            if (!local.type) return 0;
            toad_token_t public_name = local;
            toad_node_t *value = NULL;
            if (accept_word(parser, "as")) {
                public_name = current(parser) == toad_TOKEN_DEFAULT
                    ? take(parser) : identifier(parser, "an export alias");
                if (!public_name.type || !(value = make_variable(parser, local))) return 0;
            }
            if (!export_call(parser, exports, op, name_from_token(parser, public_name), value))
                return 0;
            if (!accept(parser, toad_TOKEN_COMMA)) break;
        }
        return expect(parser, toad_TOKEN_RBRACE, "'}' after named exports") && end_statement(parser, 0);
    }
    toad_token_t first = peek(parser, 0);
    toad_node_t *stmt = parse_expr(parser);
    if (!stmt) return 0;
    if (!is_default && declaration_keyword(first.type) && toad_declaration_kind(stmt) &&
        !self_delimited(stmt)) {
        size_t start = body->count;
        if (!push(parser, body, stmt) || !declaration_tail(parser, body, first.type)) return 0;
        export_bindings_t out = {parser, exports, op};
        for (size_t i = start; i < body->count; ++i)
            if (!toad_visit_binding_names(body->items[i], &out, export_binding)) return 0;
        return end_statement(parser, 0);
    }
    const char *name = NULL;
    if (stmt->type == TOAD_NODE_FUNCTION_DEFINITION || stmt->type == TOAD_NODE_GENERATOR_FUNCTION)
        name = stmt->data.func_def.name;
    else if (stmt->type == TOAD_NODE_CLASS_DEF)
        name = stmt->data.class_def.name;
    else if (stmt->type == TOAD_NODE_CONSTANT_DECL ||
             (stmt->type == TOAD_NODE_ASSIGNMENT && stmt->data.assignment.declaration))
        name = stmt->data.assignment.name;
    if (is_default && !name)
        return export_call(parser, body, op, "default", stmt) &&
               (stmt->type == TOAD_NODE_FUNCTION_EXPRESSION || end_statement(parser, 0));
    if (!name || (is_default && (stmt->type == TOAD_NODE_CONSTANT_DECL ||
                                 stmt->type == TOAD_NODE_ASSIGNMENT))) {
        expected(parser, first, "an exported declaration");
        return 0;
    }
    if (!push(parser, body, stmt)) return 0;
    toad_node_t *value = NULL;
    if (is_default) {
        value = make_node(parser, TOAD_NODE_VARIABLE, op);
        if (!value) return 0;
        value->data.variable.name = (char *)name;
    }
    return export_call(parser, exports, op, is_default ? "default" : name, value) &&
           (self_delimited(stmt) || end_statement(parser, 0));
}

void toad_parse_source(const char *input, size_t length, toad_parse_ctx_t *ctx) {
    toad_parser_t parser = {0};
    parser.ctx.arena = ctx->arena;
    toad_lexer_init(&parser.lexer, input, length);
    toad_node_t *root = parse_block_contents(&parser, 0);
    if (root && expect(&parser, 0, "end of input")) {
        root->data.block.is_program = 1;
        root->data.block.check_types = parser.check_types;
        parser.ctx.root = root;
    }
    if (!parser.ctx.root && !parser.ctx.error) {
        toad_record_parse_error(&parser.ctx, 1, "Parser out of memory");
    }
    *ctx = parser.ctx;
}
