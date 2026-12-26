/**
 * @file eval.c
 * @brief core evaluation engine for engine AST
 */

#include <toad/engine.h>
#include "internal.h"
#include "var_inline.h"
#include "grammar/accessor.h"
#include "../parser/lexer.h"
#include <toad/detail/grammar_gen.h>
#include <toad/module.h>
#include <toad/class.h>
#include "core/tstr.h"
#include <cstl.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>

static int eval_qualified_receiver_name(
    const toad_node_t *node, char *out, size_t out_size,
    size_t *used, const char **root_name) {
    const char *segment = NULL;
    size_t segment_len;

    if (!node || !out || out_size == 0 || !used || *used >= out_size)
        return 0;

    if (node->type == TOAD_NODE_VARIABLE) {
        if (toad_ambient_read(node)) return 0;
        segment = node->data.variable.name;
        if (!segment || !*segment) return 0;
        if (root_name && !*root_name) *root_name = segment;
    } else if (node->type == TOAD_NODE_MEMBER_ACCESS) {
        if (!eval_qualified_receiver_name(
                node->data.member_access.object, out, out_size,
                used, root_name) ||
            !node->data.member_access.member ||
            !*node->data.member_access.member)
            return 0;
        if (*used + 1 >= out_size) return 0;
        out[(*used)++] = '.';
        segment = node->data.member_access.member;
    } else {
        return 0;
    }

    segment_len = strlen(segment);
    if (segment_len >= out_size - *used) return 0;
    memcpy(out + *used, segment, segment_len);
    *used += segment_len;
    out[*used] = '\0';
    return 1;
}

static int eval_qualified_member_call_name(
    const toad_node_t *node, char *out, size_t out_size,
    const char **root_name) {
    size_t used = 0;
    size_t method_len;

    if (root_name) *root_name = NULL;
    if (!node || node->type != TOAD_NODE_MEMBER_CALL ||
        !node->data.member_call.object ||
        !node->data.member_call.method ||
        !*node->data.member_call.method ||
        !out || out_size == 0)
        return 0;

    out[0] = '\0';
    if (!eval_qualified_receiver_name(
            node->data.member_call.object, out, out_size,
            &used, root_name))
        return 0;

    method_len = strlen(node->data.member_call.method);
    if (used + 1 >= out_size ||
        method_len >= out_size - used - 1)
        return 0;

    out[used++] = '.';
    memcpy(out + used, node->data.member_call.method, method_len);
    used += method_len;
    out[used] = '\0';
    return 1;
}

int eval_qualified_call(const toad_node_t *node, toad_env_t *env, char *name, size_t size) {
    const char *root = NULL;
    return !node->optional_chain && eval_qualified_member_call_name(node, name, size, &root) &&
           root && !toad_env_has(env, root) && !toad_env_has_func(env, root);
}

int eval_value_truthy(toad_value_t value) {
    if (value.type == TOAD_VAL_BOOL) return value.data.boolean != 0;
    if (value.type == TOAD_VAL_INTEGER) return value.data.integer != 0;
    if (value.type == TOAD_VAL_NUMBER) return value.data.number != 0 && !isnan(value.data.number);
    if (value.type == TOAD_VAL_STRING) return value.data.string.len > 0;
    if (value.type == TOAD_VAL_BYTES) return value.data.bytes.len > 0;
    if (value.type == TOAD_VAL_UUID) return 1;
    if (value.type == TOAD_VAL_DATETIME) return 1;
    if (value.type == TOAD_VAL_DATE || value.type == TOAD_VAL_TIME ||
        value.type == TOAD_VAL_DURATION || value.type == TOAD_VAL_DECIMAL) return 1;
    if (value.type == TOAD_VAL_BIGINT) return value.data.bigint.text.len > 0;
    if (value.type == TOAD_VAL_MONEY || value.type == TOAD_VAL_ENUM ||
        value.type == TOAD_VAL_FLAGS || value.type == TOAD_VAL_OFFSET_DATETIME)
        return 1;
    if (value.type == TOAD_VAL_TYPED_ARRAY) return value.data.typed_array.count > 0;
    if (value.type == TOAD_VAL_VECTOR) return value.data.vector.size > 0;
    if (value.type == TOAD_VAL_LIST) return value.data.list.count > 0;
    if (value.type == TOAD_VAL_SET) return value.data.list.count > 0;
    if (toad_value_is_object_like(&value)) return toad_map_count(&value) > 0;
    if (value.type == TOAD_VAL_COROUTINE || value.type == TOAD_VAL_FUNCTION || value.type == TOAD_VAL_CLASS ||
        value.type == TOAD_VAL_INSTANCE || value.type == TOAD_VAL_BOUND_METHOD)
        return 1;
    return 0;
}

int eval_update_required(toad_update_t update, toad_value_t old) {
    switch (update) {
        case TOAD_UPDATE_NULLISH: return old.type == TOAD_VAL_NULL;
        case TOAD_UPDATE_AND: return eval_value_truthy(old);
        case TOAD_UPDATE_OR: return !eval_value_truthy(old);
        default: return 1;
    }
}

int eval_conditional_binding(const toad_node_t *node, toad_env_t *env, toad_value_t *old) {
    const char *name = node->data.assignment.name;
    int found = toad_env_lookup(env, name, old);
    if (found <= 0) {
        *old = throw_error(env, node, found ? "Cannot access '%s' before initialization" :
                                             "Undefined variable '%s'", name);
        return 0;
    }
    if (!eval_update_required(node->update, *old)) return 0;
    if (toad_env_binding_is_constant(env, name, 0)) {
        *old = throw_error(env, node, "Cannot reassign constant '%s'", name);
        return 0;
    }
    return 1;
}

static inline void eval_drop_value(toad_value_t *v) {
    if (v->type != TOAD_VAL_NUMBER && v->type != TOAD_VAL_INTEGER &&
        v->type != TOAD_VAL_BOOL && v->type != TOAD_VAL_NULL)
        toad_value_destroy(v);
}

/* Fast syntactic guard before crossing into Script's CFlow hook. When no map
 * anywhere has ever carried "__ts_stream_kind", only expressions mentioning
 * "stream" can possibly construct or consume a CFlow stream pipeline. */
static int eval_expr_mentions_stream(const toad_node_t *expr, unsigned depth) {
    if (!expr || depth > 32u) return 0;
    if (expr->type == TOAD_NODE_MEMBER_CALL) {
        const char *m = expr->data.member_call.method;
        if (m && m[0] == 's' && strcmp(m, "stream") == 0) return 1;
        const toad_node_t *obj = expr->data.member_call.object;
        if (obj && obj->type == TOAD_NODE_VARIABLE) {
            const char *n = obj->data.variable.name;
            if (n && n[0] == 's' && strcmp(n, "stream") == 0) return 1;
        } else if (eval_expr_mentions_stream(obj, depth + 1u)) {
            return 1;
        }
        for (size_t i = 0; i < expr->data.member_call.arg_count; ++i)
            if (eval_expr_mentions_stream(expr->data.member_call.args[i], depth + 1u)) return 1;
        return 0;
    }
    if (expr->type == TOAD_NODE_FUNCTION_CALL) {
        const char *n = expr->data.function.name;
        if (n && n[0] == 's' && strncmp(n, "stream.", 7u) == 0) return 1;
        for (size_t i = 0; i < expr->data.function.arg_count; ++i)
            if (eval_expr_mentions_stream(expr->data.function.args[i], depth + 1u)) return 1;
        return 0;
    }
    if (expr->type == TOAD_NODE_BINARY_OP)
        return eval_expr_mentions_stream(expr->data.binary.left, depth + 1u) ||
               eval_expr_mentions_stream(expr->data.binary.right, depth + 1u);
    return 0;
}

static inline int eval_may_try_fast_expr(const toad_node_t *node) {
    const toad_node_t *expr = node;
    if (node->type == TOAD_NODE_ASSIGNMENT || node->type == TOAD_NODE_CONSTANT_DECL) {
        if (toad_conditional_update(node->update)) return 0;
        expr = node->data.assignment.value;
    }
    if (!expr || (expr->type != TOAD_NODE_MEMBER_CALL && expr->type != TOAD_NODE_FUNCTION_CALL))
        return 0;
    return toad_has_any_stream_map() || eval_expr_mentions_stream(expr, 0u);
}

static inline const toad_node_t *eval_unwrap_simple_block(const toad_node_t *node) {
    if (node && node->type == TOAD_NODE_BLOCK &&
        !node->data.block.is_program &&
        !node->data.block.has_var &&
        !node->data.block.has_lexical_declarations &&
        !node->data.block.has_named_functions &&
        node->data.block.count == 1)
        return node->data.block.statements[0];
    return NULL;
}

int eval_condition(const toad_node_t *test, toad_env_t *env) {
    if (env && !env->aborted && env->flow == toad_FLOW_NORMAL && !env->safe_point &&
        test && test->type == TOAD_NODE_BINARY_OP &&
        env->max_nodes >= 3 && env->curr_nodes <= env->max_nodes - 3) {
        const toad_node_t *lhs = test->data.binary.left;
        const toad_node_t *rhs = test->data.binary.right;
        int op = test->data.binary.op;
        if (lhs && rhs && lhs->type == TOAD_NODE_VARIABLE && !toad_ambient_read(lhs) &&
            (op == toad_TOKEN_LT || op == toad_TOKEN_LE || op == toad_TOKEN_GT ||
             op == toad_TOKEN_GE || op == toad_TOKEN_EQ || op == toad_TOKEN_NE ||
             op == toad_TOKEN_STRICT_EQ || op == toad_TOKEN_STRICT_NE)) {
            toad_value_t r_val;
            int have_r = 0;
            if (rhs->type == TOAD_NODE_INTEGER) {
                r_val = toad_val_int(rhs->data.integer);
                have_r = 1;
            } else if (rhs->type == TOAD_NODE_NUMBER && rhs->inferred_type != TOAD_VAL_BOOL) {
                r_val = toad_val_num(rhs->data.number);
                have_r = 1;
            } else if (rhs->type == TOAD_NODE_VARIABLE && !toad_ambient_read(rhs)) {
                have_r = toad_fast_lookup(env, rhs, rhs->data.variable.name, &r_val) > 0 &&
                         (r_val.type == TOAD_VAL_INTEGER || r_val.type == TOAD_VAL_NUMBER);
            }
            if (have_r) {
                toad_value_t l_val;
                if (toad_fast_lookup(env, lhs, lhs->data.variable.name, &l_val) > 0) {
                    if (l_val.type == TOAD_VAL_INTEGER && r_val.type == TOAD_VAL_INTEGER) {
                        int64_t l = l_val.data.integer, r = r_val.data.integer;
                        if (test->line > 0) {
                            env->last_line = test->line;
                            env->last_column = test->column;
                        }
                        env->curr_nodes += 3;
                        switch (op) {
                            case toad_TOKEN_LT: return l < r;
                            case toad_TOKEN_LE: return l <= r;
                            case toad_TOKEN_GT: return l > r;
                            case toad_TOKEN_GE: return l >= r;
                            case toad_TOKEN_EQ:
                            case toad_TOKEN_STRICT_EQ: return l == r;
                            case toad_TOKEN_NE:
                            case toad_TOKEN_STRICT_NE: return l != r;
                            default: break;
                        }
                    } else if ((l_val.type == TOAD_VAL_NUMBER || l_val.type == TOAD_VAL_INTEGER) &&
                               (op == toad_TOKEN_LT || op == toad_TOKEN_LE ||
                                op == toad_TOKEN_GT || op == toad_TOKEN_GE)) {
                        double l = l_val.type == TOAD_VAL_NUMBER
                                       ? l_val.data.number : (double)l_val.data.integer;
                        double r = r_val.type == TOAD_VAL_NUMBER
                                       ? r_val.data.number : (double)r_val.data.integer;
                        if (test->line > 0) {
                            env->last_line = test->line;
                            env->last_column = test->column;
                        }
                        env->curr_nodes += 3;
                        switch (op) {
                            case toad_TOKEN_LT: return l < r;
                            case toad_TOKEN_LE: return l <= r;
                            case toad_TOKEN_GT: return l > r;
                            case toad_TOKEN_GE: return l >= r;
                            default: break;
                        }
                    }
                }
            }
        }
    }
    toad_value_t value = toad_eval(test, env);
    int truthy = (!env || (!env->aborted && env->flow == toad_FLOW_NORMAL)) &&
                 eval_value_truthy(value);
    eval_drop_value(&value);
    return truthy;
}

toad_value_t eval_promote_string(tstr text, const toad_node_t *node,
                                          toad_env_t *env) {
    toad_value_t result = { .type = TOAD_VAL_NULL };
    size_t len;

    if (!text) return throw_error(env, node, "failed to allocate string value");
    len = tstr_len(text);
    if (env) {
        if (toad_value_copy_to_env(
                toad_val_str(vstr_from_buf(text, len)), env, &result) != 0) {
            tstr_free(text);
            return result;
        }
    } else {
        char *copy = (char *)mem_alloc(node->arena, len + 1U);
        if (!copy) {
            tstr_free(text);
            return result;
        }
        memcpy(copy, text, len + 1U);
        result = toad_val_str(vstr_from_buf(copy, len));
    }
    tstr_free(text);
    return result;
}

int eval_value_text(toad_value_t value, char *buf, size_t buf_size,
                           const char **out_data, size_t *out_len) {
    int n;
    if (!out_data || !out_len) return 0;
    if (value.type == TOAD_VAL_STRING) {
        *out_data = value.data.string.data;
        *out_len = value.data.string.len;
        return 1;
    }
    if (value.type == TOAD_VAL_INTEGER) {
        n = snprintf(buf, buf_size, "%lld", (long long)value.data.integer);
    } else if (value.type == TOAD_VAL_NUMBER) {
        n = snprintf(buf, buf_size, "%g", value.data.number);
    } else if (value.type == TOAD_VAL_BOOL) {
        *out_data = value.data.boolean ? "true" : "false";
        *out_len = value.data.boolean ? 4 : 5;
        return 1;
    } else if (value.type == TOAD_VAL_BYTES) {
        n = snprintf(buf, buf_size, "bytes(%zu)", value.data.bytes.len);
    } else if (value.type == TOAD_VAL_UUID) {
        if (uuid_format(value.data.uuid, buf, buf_size) != SALTS_OK) return 0;
        *out_data = buf;
        *out_len = strlen(buf);
        return 1;
    } else if (value.type == TOAD_VAL_DATETIME) {
        datetime_t dt = toad_datetime_to_c(value.data.datetime);
        time_t ts = datetime_to_time(&dt);
        if (ts == (time_t)-1 || datetime_format_rfc822(ts, buf, buf_size) < 0) return 0;
        *out_data = buf;
        *out_len = strlen(buf);
        return 1;
    } else if (value.type == TOAD_VAL_OFFSET_DATETIME) {
        int offset = value.data.offset_datetime.offset_minutes;
        char sign = '+';
        if (offset < 0) {
            sign = '-';
            offset = -offset;
        }
        n = snprintf(buf, buf_size, "%04d-%02d-%02dT%02d:%02d:%02d%c%02d:%02d",
                     value.data.offset_datetime.datetime.year,
                     value.data.offset_datetime.datetime.month,
                     value.data.offset_datetime.datetime.day,
                     value.data.offset_datetime.datetime.hour,
                     value.data.offset_datetime.datetime.minute,
                     value.data.offset_datetime.datetime.second,
                     sign, offset / 60, offset % 60);
    } else if (value.type == TOAD_VAL_DATE) {
        n = snprintf(buf, buf_size, "%04d-%02d-%02d", value.data.date.year,
                     value.data.date.month, value.data.date.day);
    } else if (value.type == TOAD_VAL_TIME) {
        if (value.data.time.millisecond > 0)
            n = snprintf(buf, buf_size, "%02d:%02d:%02d.%03d", value.data.time.hour,
                         value.data.time.minute, value.data.time.second,
                         value.data.time.millisecond);
        else
            n = snprintf(buf, buf_size, "%02d:%02d:%02d", value.data.time.hour,
                         value.data.time.minute, value.data.time.second);
    } else if (value.type == TOAD_VAL_DURATION) {
        int64_t rem = value.data.duration_ms < 0 ? -value.data.duration_ms
                                                 : value.data.duration_ms;
        int64_t h = rem / 3600000;
        int64_t m;
        int64_t s;
        rem %= 3600000;
        m = rem / 60000;
        rem %= 60000;
        s = rem / 1000;
        rem %= 1000;
        n = snprintf(buf, buf_size, "%s%lld:%02lld:%02lld.%03lld",
                     value.data.duration_ms < 0 ? "-" : "", (long long)h,
                     (long long)m, (long long)s, (long long)rem);
    } else if (value.type == TOAD_VAL_DECIMAL) {
        toad_decimal_t dec = value.data.decimal;
        char digits[32];
        char *p = digits + sizeof(digits);
        uint64_t mag;
        size_t digit_count;
        size_t pos = 0;
        int negative;
        while (dec.scale > 0 && dec.mantissa % 10 == 0) {
            dec.mantissa /= 10;
            dec.scale--;
        }
        if (dec.mantissa == 0) dec.scale = 0;
        negative = dec.mantissa < 0;
        mag = negative ? (uint64_t)(-(dec.mantissa + 1)) + 1ULL : (uint64_t)dec.mantissa;
        *--p = '\0';
        do {
            *--p = (char)('0' + (mag % 10ULL));
            mag /= 10ULL;
        } while (mag != 0);
        digit_count = strlen(p);
        if (negative) buf[pos++] = '-';
        if (dec.scale == 0) {
            if (pos + digit_count >= buf_size) return 0;
            memcpy(buf + pos, p, digit_count + 1);
        } else if ((size_t)dec.scale >= digit_count) {
            size_t zeros = (size_t)dec.scale - digit_count;
            if (pos + 2 + zeros + digit_count >= buf_size) return 0;
            buf[pos++] = '0';
            buf[pos++] = '.';
            while (zeros-- > 0) buf[pos++] = '0';
            memcpy(buf + pos, p, digit_count);
            pos += digit_count;
            buf[pos] = '\0';
        } else {
            size_t whole = digit_count - (size_t)dec.scale;
            if (pos + digit_count + 1 >= buf_size) return 0;
            memcpy(buf + pos, p, whole);
            pos += whole;
            buf[pos++] = '.';
            memcpy(buf + pos, p + whole, (size_t)dec.scale);
            pos += (size_t)dec.scale;
            buf[pos] = '\0';
        }
        *out_data = buf;
        *out_len = strlen(buf);
        return 1;
    } else if (value.type == TOAD_VAL_BIGINT) {
        *out_data = value.data.bigint.text.data ? value.data.bigint.text.data : "";
        *out_len = value.data.bigint.text.len;
        return 1;
    } else if (value.type == TOAD_VAL_MONEY) {
        toad_decimal_t dec = value.data.money.amount;
        char digits[32];
        char *p = digits + sizeof(digits);
        uint64_t mag;
        size_t digit_count;
        size_t pos = 0;
        int negative;
        while (dec.scale > 0 && dec.mantissa % 10 == 0) {
            dec.mantissa /= 10;
            dec.scale--;
        }
        if (dec.mantissa == 0) dec.scale = 0;
        negative = dec.mantissa < 0;
        mag = negative ? (uint64_t)(-(dec.mantissa + 1)) + 1ULL : (uint64_t)dec.mantissa;
        *--p = '\0';
        do {
            *--p = (char)('0' + (mag % 10ULL));
            mag /= 10ULL;
        } while (mag != 0);
        digit_count = strlen(p);
        if (pos + 4 >= buf_size) return 0;
        memcpy(buf + pos, value.data.money.currency, 3);
        pos += 3;
        buf[pos++] = ' ';
        if (negative) buf[pos++] = '-';
        if (dec.scale == 0) {
            if (pos + digit_count >= buf_size) return 0;
            memcpy(buf + pos, p, digit_count + 1);
        } else if ((size_t)dec.scale >= digit_count) {
            size_t zeros = (size_t)dec.scale - digit_count;
            if (pos + 2 + zeros + digit_count >= buf_size) return 0;
            buf[pos++] = '0';
            buf[pos++] = '.';
            while (zeros-- > 0) buf[pos++] = '0';
            memcpy(buf + pos, p, digit_count);
            pos += digit_count;
            buf[pos] = '\0';
        } else {
            size_t whole = digit_count - (size_t)dec.scale;
            if (pos + digit_count + 1 >= buf_size) return 0;
            memcpy(buf + pos, p, whole);
            pos += whole;
            buf[pos++] = '.';
            memcpy(buf + pos, p + whole, (size_t)dec.scale);
            pos += (size_t)dec.scale;
            buf[pos] = '\0';
        }
        *out_data = buf;
        *out_len = strlen(buf);
        return 1;
    } else if (value.type == TOAD_VAL_ENUM || value.type == TOAD_VAL_FLAGS) {
        if (value.data.enum_val.symbol && value.data.enum_val.symbol_len > 0) {
            *out_data = value.data.enum_val.symbol;
            *out_len = value.data.enum_val.symbol_len;
            return 1;
        }
        n = snprintf(buf, buf_size, "%lld", (long long)value.data.enum_val.value);
    } else if (value.type == TOAD_VAL_NULL) {
        *out_data = "null";
        *out_len = 4;
        return 1;
    } else {
        return 0;
    }
    if (n < 0) return 0;
    *out_data = buf;
    *out_len = (size_t)n;
    return 1;
}

static int eval_safe_point(toad_env_t *env, toad_safe_point_kind_t kind,
                           size_t cost) {
    if (!env || !env->safe_point) return 1;
    if (env->safe_point(env->safe_point_user_data, kind, cost) == 0) return 1;
    env->aborted = 1;
    return 0;
}

int eval_node_tick(toad_env_t *env) {
    if (env->safe_point) return eval_safe_point(env, TOAD_SAFE_POINT_STEP, 1);
    if (env->curr_nodes >= env->max_nodes) {
        env->aborted = 1;
        snprintf(env->error_msg, sizeof(env->error_msg), "Node limit exceeded");
        return 0;
    }
    ++env->curr_nodes;
    return 1;
}

int eval_loop_tick(toad_env_t *env) {
    if (!env) return 1;
    if (env->safe_point) return eval_safe_point(env, TOAD_SAFE_POINT_LOOP, 1);
    if (env->curr_loop_iterations >= env->max_loop_iterations) {
        env->aborted = 1;
        snprintf(env->error_msg, sizeof(env->error_msg), "Loop iteration limit exceeded");
        return 0;
    }
    ++env->curr_loop_iterations;
    return 1;
}

int append_template_value(tstr *result, toad_value_t value) {
    char buffer[64];
    const char *text;
    size_t length;
    switch (value.type) {
        case TOAD_VAL_NULL:   text = "null";     length = 4; break;
        case TOAD_VAL_VECTOR: text = "[vector]"; length = 8; break;
        case TOAD_VAL_MAP:    text = "[map]";    length = 5; break;
        case TOAD_VAL_OBJECT: text = "[object]"; length = 8; break;
        case TOAD_VAL_LIST:   text = "[list]";   length = 6; break;
        case TOAD_VAL_INTEGER:
        case TOAD_VAL_BOOL:
        case TOAD_VAL_NUMBER:
        case TOAD_VAL_STRING:
        case TOAD_VAL_BYTES:
        case TOAD_VAL_UUID:
        case TOAD_VAL_DATE:
        case TOAD_VAL_TIME:
        case TOAD_VAL_DURATION:
        case TOAD_VAL_DECIMAL:
            if (!eval_value_text(value, buffer, sizeof(buffer), &text, &length)) return 1;
            break;
        default:
            return 1;
    }
    tstr next = tstr_cat_len(*result, text, length);
    if (!next) return 0;
    *result = next;
    return 1;
}

static int append_template_node(tstr *result, const toad_node_t *part, toad_env_t *env) {
    toad_value_t value = part->type == TOAD_NODE_STRING ?
        toad_val_str(part->data.string.value) : toad_eval(part, env);
    int ok = env->flow == toad_FLOW_NORMAL && !env->aborted &&
        append_template_value(result, value);
    toad_value_destroy(&value);
    return ok;
}

// A caller can still construct a template node directly with only the public raw fields.
static int append_raw_template(tstr *result, const toad_node_t *node, toad_env_t *env) {
    const char *text = node->data.template_string.template_str;
    size_t length = node->data.template_string.len;
    for (size_t i = 0; i < length;) {
        if (text[i] != '$' || length - i < 2 || text[i + 1] != '{') {
            tstr next = tstr_cat_len(*result, text + i++, 1);
            if (!next) return 0;
            *result = next;
            continue;
        }
        i += 2;
        size_t start = i;
        size_t depth = 1;
        while (i < length && depth) {
            if (text[i] == '{') ++depth;
            if (text[i] == '}') --depth;
            ++i;
        }
        if (!depth && i - start > 1) {
            size_t size = i - start - 1;
            char *source = malloc(size + 1);
            if (!source) return 0;
            memcpy(source, text + start, size);
            source[size] = '\0';
            toad_node_t *expr = toad_parse(source, size);
            free(source);
            if (expr) {
                int ok = append_template_node(result, expr, env);
                toad_free(expr);
                if (!ok) return 0;
            }
        }
    }
    return 1;
}

static toad_value_t eval_template(const toad_node_t *node, toad_env_t *env) {
    tstr result = tstr_new();
    if (!result) return throw_error(env, node, "failed to allocate template string");

    int ok = 1;
    if (node->data.template_string.parts) {
        for (size_t i = 0; i < node->data.template_string.part_count && ok; ++i) {
            ok = append_template_node(&result, node->data.template_string.parts[i], env);
        }
    } else {
        ok = append_raw_template(&result, node, env);
    }
    if (!ok) {
        tstr_free(result);
        if (env->flow != toad_FLOW_NORMAL || env->aborted) {
            return (toad_value_t){.type = TOAD_VAL_NULL};
        }
        return throw_error(env, node, "failed to grow template string");
    }
    return eval_promote_string(result, node, env);
}

/* Keep uncommon node temporaries out of recursive block and return frames.
 * ASan allocates distinct stack slots for each switch arm. Prevent the
 * optimizer from moving these unrelated temporaries back into toad_eval. */
static TOAD_EVAL_NOINLINE toad_value_t eval_binary_node(const toad_node_t *node, toad_env_t *env);
static TOAD_EVAL_NOINLINE toad_value_t eval_application_node(const toad_node_t *node, toad_env_t *env);
static TOAD_EVAL_NOINLINE toad_value_t eval_dispatch_node(const toad_node_t *node, toad_env_t *env);
static TOAD_EVAL_NOINLINE toad_value_t eval_control_node(const toad_node_t *node, toad_env_t *env);
static TOAD_EVAL_NOINLINE toad_value_t eval_class_node(const toad_node_t *node, toad_env_t *env);

static TOAD_EVAL_NOINLINE toad_value_t eval_block(const toad_node_t *node, toad_env_t *env);
static TOAD_EVAL_NOINLINE toad_value_t eval_for(const toad_node_t *node, toad_env_t *env);
static TOAD_EVAL_NOINLINE toad_value_t eval_for_in(const toad_node_t *node, toad_env_t *env);

static TOAD_EVAL_NOINLINE toad_value_t eval_assertion(const toad_node_t *node, toad_env_t *env) {
    toad_value_t value = toad_eval(node->data.type_assertion.expression, env);
    if (!env || env->aborted || env->flow != toad_FLOW_NORMAL) return value;
    if (node->data.type_assertion.kind == TOAD_ASSERT_NON_NULL) {
        if (value.type == TOAD_VAL_NULL)
            return throw_error(env, node, "Non-null assertion on null");
        return value;
    }
    const char *where = node->data.type_assertion.kind == TOAD_ASSERT_SATISFIES ? "satisfies" : "as";
    if (!node->annotation) {
        toad_value_destroy(&value);
        return throw_error(env, node, "Type assertion requires a resolved annotation");
    }
    if (toad_check_value(node->annotation, value, env, node, where)) {
        /* A structural check leaves its source untouched. Only 'as' promises
         * a new representation, for example packed numbers read as int64[]. */
        if (node->data.type_assertion.kind == TOAD_ASSERT_SATISFIES ||
            (value.type != TOAD_VAL_VECTOR && value.type != TOAD_VAL_LIST &&
             !toad_value_is_object_like(&value))) return value;
        if (eval_preserve_borrowed(&value, env) &&
            toad_materialize_elements(node->annotation, &value, env)) return value;
    }
    toad_value_destroy(&value);
    return (toad_value_t){.type = TOAD_VAL_NULL};
}

toad_value_t toad_eval(const toad_node_t *node, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!node || (env && env->aborted)) return zero;

    if (env) {
        // Track last evaluated node position for error reporting
        if (node->line > 0) {
            env->last_line = node->line;
            env->last_column = node->column;
        }

        if (env->try_fast_expr &&
            (node->type == TOAD_NODE_ASSIGNMENT || node->type == TOAD_NODE_CONSTANT_DECL ||
             node->type == TOAD_NODE_MEMBER_CALL || node->type == TOAD_NODE_FUNCTION_CALL) &&
            eval_may_try_fast_expr(node)) {
            int handled = 0;
            toad_value_t fast = env->try_fast_expr(node, env, &handled);
            if (handled) {
                if (!env->aborted && env->flow == toad_FLOW_NORMAL &&
                    node->type == TOAD_NODE_ASSIGNMENT &&
                    toad_env_binding_is_constant(env, node->data.assignment.name, 0)) {
                    toad_value_destroy(&fast);
                    return throw_error(env, node, "Cannot reassign constant '%s'",
                                       node->data.assignment.name);
                }
                return fast;
            }
        }

        if (!eval_node_tick(env)) return zero;
    }

    switch (node->type) {
        case TOAD_NODE_TYPE_ALIAS:
            return zero;
        case TOAD_NODE_TYPE_ASSERTION:
            return eval_assertion(node, env);
        case TOAD_NODE_NUMBER:
            if (node->inferred_type == TOAD_VAL_BOOL) return toad_val_bool(node->data.number != 0);
            return toad_val_num(node->data.number);
        case TOAD_NODE_INTEGER:
            return toad_val_int(node->data.integer);
        case TOAD_NODE_STRING:
            return toad_val_str(node->data.string.value);
        case TOAD_NODE_TEMPLATE_STRING:
            return eval_template(node, env);
        case TOAD_NODE_VARIABLE: {
            const char *name = node->data.variable.name;
            toad_value_t value = zero;
            int found = toad_fast_lookup(env, node, name, &value);
            if (found < 0)
                return throw_error(env, node, "Cannot access '%s' before initialization", name);
            if (env && name && !found) {
                toad_func_t *f = toad_registered_function(env, name, 1);
                if (!f) return throw_error(env, node, "Undefined variable '%s'", name);
                value = eval_static_method_value(f);
            }
            if (toad_ambient_read(node) &&
                !toad_check_value(node->annotation, value, env, node, name)) {
                toad_value_destroy(&value);
                return zero;
            }
            return value;
        }
        case TOAD_NODE_THIS: {
            if (env && env->current_method_is_static)
                return throw_error(env, node, "this is only valid inside instance methods or constructors");
            toad_value_t this_val = zero;
            int found = toad_fast_lookup(env, node, "this", &this_val);
            if (found <= 0 ||
                (this_val.type != TOAD_VAL_INSTANCE && !toad_value_is_object_like(&this_val)))
                return throw_error(env, node, "this is only valid inside instance methods or constructors");
            return this_val;
        }
        case TOAD_NODE_YIELD:
            return eval_generator_operand(env, node);
        case TOAD_NODE_SPREAD:
            return toad_eval(node->data.spread.child, env);
        case TOAD_NODE_DESTRUCTURING_ASSIGNMENT: {
            toad_value_t rhs = toad_eval(node->data.destructuring.value, env);
            if (env && (env->aborted || env->flow != toad_FLOW_NORMAL)) return rhs;
            return eval_store_pattern(node, env, rhs);
        }
        case TOAD_NODE_ASSIGNMENT: {
            if (env && !env->safe_point && !node->annotation &&
                !node->data.assignment.declaration && !toad_conditional_update(node->update) &&
                env->max_nodes >= 3 && env->curr_nodes <= env->max_nodes - 3) {
                const toad_node_t *rhs_expr = node->data.assignment.value;
                if (rhs_expr && rhs_expr->type == TOAD_NODE_BINARY_OP) {
                    int op = rhs_expr->data.binary.op;
                    const toad_node_t *lhs = rhs_expr->data.binary.left;
                    const toad_node_t *rhs = rhs_expr->data.binary.right;
                    if ((op == toad_TOKEN_PLUS || op == toad_TOKEN_MINUS ||
                         op == toad_TOKEN_MULTIPLY) &&
                        lhs && rhs && lhs->type == TOAD_NODE_VARIABLE && !toad_ambient_read(lhs) &&
                        strcmp(lhs->data.variable.name, node->data.assignment.name) == 0) {
                        toad_value_t r_val;
                        int have_r = 0;
                        if (rhs->type == TOAD_NODE_INTEGER) {
                            r_val = toad_val_int(rhs->data.integer);
                            have_r = 1;
                        } else if (rhs->type == TOAD_NODE_NUMBER &&
                                   rhs->inferred_type != TOAD_VAL_BOOL) {
                            r_val = toad_val_num(rhs->data.number);
                            have_r = 1;
                        } else if (rhs->type == TOAD_NODE_VARIABLE && !toad_ambient_read(rhs)) {
                            have_r = toad_fast_lookup(env, rhs, rhs->data.variable.name, &r_val) > 0 &&
                                     (r_val.type == TOAD_VAL_INTEGER ||
                                      r_val.type == TOAD_VAL_NUMBER);
                        }
                        if (have_r) {
                            toad_value_t out;
                            if (toad_fast_update_scalar(env, node, node->data.assignment.name,
                                                        op, r_val,
                                                        node->update == TOAD_UPDATE_POSTFIX, &out)) {
                                env->curr_nodes += 3;
                                return out;
                            }
                        }
                    }
                }
            }
        }
        /* fall through */
        case TOAD_NODE_CONSTANT_DECL: {
            toad_value_t old = zero;
            if (toad_conditional_update(node->update)) {
                if (!eval_conditional_binding(node, env, &old)) return old;
            } else if (node->update) {
                old = toad_env_get(env, node->data.assignment.name);
                if (old.type != TOAD_VAL_INTEGER && old.type != TOAD_VAL_NUMBER)
                    return throw_error(env, node, "Update requires a numeric binding");
            }
            toad_value_t val = toad_eval(node->data.assignment.value, env);
            if (!env || env->aborted || env->flow != toad_FLOW_NORMAL) return val;
            toad_value_t stored = eval_store_assignment(node, env, val);
            return node->update == TOAD_UPDATE_POSTFIX && !env->aborted && env->flow == toad_FLOW_NORMAL ? old : stored;
        }
        case TOAD_NODE_IF: {
            int truthy = eval_condition(node->data.if_stmt.condition, env);
            if (env && (env->aborted || env->flow != toad_FLOW_NORMAL)) return zero;

            if (truthy) {
                if (node->data.if_stmt.if_branch) return toad_eval(node->data.if_stmt.if_branch, env);
            } else {
                if (node->data.if_stmt.else_branch) return toad_eval(node->data.if_stmt.else_branch, env);
            }
            return zero;
        }
        case TOAD_NODE_WHILE: {
            if (node->data.while_loop.bytecode && env) {
                toad_value_t vm_out;
                if (toad_vm_exec_loop(node->data.while_loop.bytecode, env, &vm_out))
                    return vm_out;
            }
            toad_gc_window_t window = toad_gc_begin(env);
            toad_value_t last_val = zero;
            const toad_node_t *body = node->data.while_loop.body;
            const toad_node_t *single_body = eval_unwrap_simple_block(body);
            while (1) {
                if (env && env->flow != toad_FLOW_NORMAL) break;

                if (!eval_condition(node->data.while_loop.condition, env)) break;

                if (env && !eval_loop_tick(env)) break;

                eval_drop_value(&last_val);
                toad_gc_iteration(&window);
                if (single_body && env && !env->safe_point && env->curr_nodes < env->max_nodes) {
                    ++env->curr_nodes;
                    last_val = toad_eval(single_body, env);
                } else {
                    last_val = toad_eval(body, env);
                }
                if (env && env->flow != toad_FLOW_NORMAL &&
                    eval_consume_jump(env, 1) != toad_FLOW_CONTINUE) break;
            }
            return last_val;
        }
        case TOAD_NODE_FOR:
            return eval_for(node, env);
        case TOAD_NODE_BLOCK: {
            const toad_node_t *single = eval_unwrap_simple_block(node);
            if (single) return toad_eval(single, env);
            return eval_block(node, env);
        }
        case TOAD_NODE_FLOW: {
            if (env) {
                if (node->data.flow.type == toad_TOKEN_RETURN) {
                    if (node->data.flow.value) {
                        env->return_value = toad_eval(node->data.flow.value, env);
                        if (env->flow != toad_FLOW_NORMAL || env->aborted) {
                            return env->return_value;
                        }
                    } else {
                        env->return_value = zero;
                    }
                    env->flow = toad_FLOW_RETURN;
                    return env->return_value;
                } else if (node->data.flow.type == toad_TOKEN_BREAK ||
                           node->data.flow.type == toad_TOKEN_CONTINUE) {
                    const toad_node_t *distance = node->data.flow.value;
                    if (distance && (distance->type != TOAD_NODE_INTEGER || distance->data.integer < 0))
                        return throw_error(env, node, "Invalid jump distance");
                    env->return_value = toad_val_int(distance ? distance->data.integer : 0);
                    env->flow = node->data.flow.type == toad_TOKEN_BREAK
                                  ? toad_FLOW_BREAK : toad_FLOW_CONTINUE;
                }
            }
            return zero;
        }
        case TOAD_NODE_BINARY_OP:
            return eval_binary_node(node, env);
        case TOAD_NODE_INVOKE:
        case TOAD_NODE_FUNCTION_CALL:
            return eval_application_node(node, env);
        case TOAD_NODE_NEW:
        case TOAD_NODE_GENERATOR_FUNCTION:
        case TOAD_NODE_FUNCTION_DEFINITION:
        case TOAD_NODE_MEMBER_CALL:
            return eval_dispatch_node(node, env);
        case TOAD_NODE_VECTOR:
        case TOAD_NODE_INDEX_SET:
        case TOAD_NODE_INDEX:
        case TOAD_NODE_SLICE:
        case TOAD_NODE_MAP_LITERAL:
            return eval_collection_node(node, env);
        case TOAD_NODE_MEMBER_ACCESS:
        case TOAD_NODE_MEMBER_SET:
            return eval_member_node(node, env);
        case TOAD_NODE_DO_WHILE:
        case TOAD_NODE_NULL:
        case TOAD_NODE_FOR_IN:
        case TOAD_NODE_THROW:
        case TOAD_NODE_TRY_CATCH:
        case TOAD_NODE_FUNCTION_EXPRESSION:
        case TOAD_NODE_SWITCH:
            return eval_control_node(node, env);
        case TOAD_NODE_CLASS_DEF:
        case TOAD_NODE_SUPER:
        case TOAD_NODE_INSTANCEOF:
            return eval_class_node(node, env);
        default:
            return zero;
    }
}

int eval_strict_equal(toad_value_t lhs, toad_value_t rhs) {
    if (lhs.type != rhs.type) {
        if (rhs.type == TOAD_VAL_INTEGER && lhs.type == TOAD_VAL_NUMBER)
            return eval_strict_equal(rhs, lhs);
        if (lhs.type != TOAD_VAL_INTEGER || rhs.type != TOAD_VAL_NUMBER) return 0;
        double n = rhs.data.number;
        return n >= -0x1p63 && n < 0x1p63 && trunc(n) == n && (int64_t)n == lhs.data.integer;
    }
    switch (lhs.type) {
        case TOAD_VAL_NUMBER: return lhs.data.number == rhs.data.number;
        case TOAD_VAL_INTEGER: return lhs.data.integer == rhs.data.integer;
        case TOAD_VAL_NULL: return 1;
        case TOAD_VAL_CLASS: return lhs.data.class_val.klass == rhs.data.class_val.klass;
        case TOAD_VAL_INSTANCE: return lhs.data.instance_val.instance == rhs.data.instance_val.instance;
        case TOAD_VAL_MAP:
        case TOAD_VAL_OBJECT: return lhs.data.map.htab == rhs.data.map.htab;
        case TOAD_VAL_LIST:
        case TOAD_VAL_SET: return lhs.data.list.items == rhs.data.list.items;
        case TOAD_VAL_VECTOR: return lhs.data.vector.data == rhs.data.vector.data;
        case TOAD_VAL_COROUTINE:
            return lhs.data.coroutine.coro == rhs.data.coroutine.coro;
        case TOAD_VAL_FUNCTION:
            if ((lhs.flags & TOAD_FUNC_FLAG_PROMISE_SETTLER) ||
                (rhs.flags & TOAD_FUNC_FLAG_PROMISE_SETTLER)) {
                return ((lhs.flags & (TOAD_FUNC_FLAG_PROMISE_SETTLER | TOAD_FUNC_FLAG_PROMISE_REJECT)) ==
                        (rhs.flags & (TOAD_FUNC_FLAG_PROMISE_SETTLER | TOAD_FUNC_FLAG_PROMISE_REJECT))) &&
                       lhs.data.function.promise_ticket == rhs.data.function.promise_ticket;
            }
            return lhs.data.function.body == rhs.data.function.body &&
                   lhs.data.function.closure_env == rhs.data.function.closure_env;
        default: return values_match(lhs, rhs);
    }
}

toad_value_t eval_binary_values(const toad_node_t *node, toad_env_t *env, int op,
                                       toad_value_t l_val, toad_value_t r_val) {
    if (op == toad_TOKEN_STRICT_EQ || op == toad_TOKEN_STRICT_NE)
        return toad_val_bool(eval_strict_equal(l_val, r_val) == (op == toad_TOKEN_STRICT_EQ));
    /* Arithmetic and ordering coerce null to zero; equality keeps the
     * explicit null type rules below, and string concatenation renders
     * null through the text conversion path. */
    if ((l_val.type == TOAD_VAL_NULL || r_val.type == TOAD_VAL_NULL) &&
        op != toad_TOKEN_EQ &&
        op != toad_TOKEN_NE &&
        !(op == toad_TOKEN_PLUS &&
          (l_val.type == TOAD_VAL_STRING || r_val.type == TOAD_VAL_STRING))) {
        if (l_val.type == TOAD_VAL_NULL) l_val = toad_val_num(0.0);
        if (r_val.type == TOAD_VAL_NULL) r_val = toad_val_num(0.0);
    }

    // INTEGER + INTEGER → INTEGER
    if (l_val.type == TOAD_VAL_INTEGER && r_val.type == TOAD_VAL_INTEGER) {
        int64_t l = l_val.data.integer;
        int64_t r = r_val.data.integer;
        switch (op) {
            case toad_TOKEN_PLUS:
                if ((r > 0 && l > INT64_MAX - r) || (r < 0 && l < INT64_MIN - r))
                    return throw_error(env, node, "int64 addition overflow");
                return toad_val_int(l + r);
            case toad_TOKEN_MINUS:
                if ((r > 0 && l < INT64_MIN + r) || (r < 0 && l > INT64_MAX + r))
                    return throw_error(env, node, "int64 subtraction overflow");
                return toad_val_int(l - r);
            case toad_TOKEN_MULTIPLY:
                if (l > 0 ? (r > INT64_MAX / l || r < INT64_MIN / l)
                          : l < 0 && ((r > 0 && l < INT64_MIN / r) ||
                                      (r < 0 && l < INT64_MAX / r)))
                    return throw_error(env, node, "int64 multiplication overflow");
                return toad_val_int(l * r);
            case toad_TOKEN_DIVIDE:
                if (r == 0) return throw_error(env, node, "Division by zero");
                if (l == INT64_MIN && r == -1)
                    return throw_error(env, node, "int64 division overflow");
                if (l % r == 0) return toad_val_int(l / r);
                return toad_val_num((double)l / (double)r);
            case toad_TOKEN_MOD:
                if (r == 0) return throw_error(env, node, "Modulo by zero");
                if (r == -1) return toad_val_int(0);
                return toad_val_int(l % r);
            case toad_TOKEN_POWER:    return toad_val_num(pow((double)l, (double)r));
            case toad_TOKEN_EQ:       return toad_val_bool(l == r);
            case toad_TOKEN_NE:       return toad_val_bool(l != r);
            case toad_TOKEN_LT:       return toad_val_bool(l < r);
            case toad_TOKEN_LE:       return toad_val_bool(l <= r);
            case toad_TOKEN_GT:       return toad_val_bool(l > r);
            case toad_TOKEN_GE:       return toad_val_bool(l >= r);
            case toad_TOKEN_AND:      return toad_val_bool(l && r);
            case toad_TOKEN_OR:       return toad_val_bool(l || r);
        }
    }

    // (INTEGER | NUMBER | BOOL) + (INTEGER | NUMBER | BOOL) -> NUMBER
    if ((l_val.type == TOAD_VAL_INTEGER || l_val.type == TOAD_VAL_NUMBER ||
         l_val.type == TOAD_VAL_BOOL) &&
        (r_val.type == TOAD_VAL_INTEGER || r_val.type == TOAD_VAL_NUMBER ||
         r_val.type == TOAD_VAL_BOOL)) {
        double l = val_to_double(l_val);
        double r = val_to_double(r_val);
        switch (op) {
            case toad_TOKEN_PLUS:     return toad_val_num(l + r);
            case toad_TOKEN_MINUS:    return toad_val_num(l - r);
            case toad_TOKEN_MULTIPLY: return toad_val_num(l * r);
            case toad_TOKEN_DIVIDE:
                if (fabs(r) < 1e-15) return throw_error(env, node, "Division by zero");
                return toad_val_num(l / r);
            case toad_TOKEN_MOD:
                if (fabs(r) < 1e-15) return throw_error(env, node, "Modulo by zero");
                return toad_val_num(fmod(l, r));
            case toad_TOKEN_POWER:    return toad_val_num(pow(l, r));
            case toad_TOKEN_EQ:       return toad_val_bool(fabs(l - r) < 1e-9);
            case toad_TOKEN_NE:       return toad_val_bool(fabs(l - r) >= 1e-9);
            case toad_TOKEN_LT:       return toad_val_bool(l < r);
            case toad_TOKEN_LE:       return toad_val_bool(l <= r);
            case toad_TOKEN_GT:       return toad_val_bool(l > r);
            case toad_TOKEN_GE:       return toad_val_bool(l >= r);
            case toad_TOKEN_AND:      return toad_val_bool(fabs(l) > 1e-9 && fabs(r) > 1e-9);
            case toad_TOKEN_OR:       return toad_val_bool(fabs(l) > 1e-9 || fabs(r) > 1e-9);
        }
    }

    // STRING + ANY → STRING (concatenation)
    if (op == toad_TOKEN_PLUS &&
        (l_val.type == TOAD_VAL_STRING || r_val.type == TOAD_VAL_STRING)) {
        char n_buf[64], r_buf[64];
        const char *l_data, *r_data;
        size_t l_len, r_len;

        if (!eval_value_text(l_val, n_buf, sizeof(n_buf), &l_data, &l_len) ||
            !eval_value_text(r_val, r_buf, sizeof(r_buf), &r_data, &r_len))
            return throw_error(env, node, "Type error: cannot stringify %s and %s",
                               type_name(l_val.type), type_name(r_val.type));

        if (l_len > SIZE_MAX - r_len)
            return throw_error(env, node, "String concatenation is too large");
        size_t new_len = l_len + r_len;
        tstr joined = tstr_new_len(NULL, new_len);
        if (!joined)
            return throw_error(env, node, "failed to allocate concatenated string");
        memcpy(joined, l_data, l_len);
        memcpy(joined + l_len, r_data, r_len);
        joined[new_len] = '\0';
        toad_value_t result = eval_promote_string(joined, node, env);
        return result;
    }

    // STRING == STRING
    if (l_val.type == TOAD_VAL_STRING && r_val.type == TOAD_VAL_STRING) {
        if (op == toad_TOKEN_EQ) {
            return toad_val_bool(vstr_eq(l_val.data.string, r_val.data.string));
        }
        if (op == toad_TOKEN_NE) {
            return toad_val_bool(!vstr_eq(l_val.data.string, r_val.data.string));
        }
    }

    if (l_val.type == TOAD_VAL_BOOL && r_val.type == TOAD_VAL_BOOL) {
        if (op == toad_TOKEN_EQ)
            return toad_val_bool(l_val.data.boolean == r_val.data.boolean);
        if (op == toad_TOKEN_NE)
            return toad_val_bool(l_val.data.boolean != r_val.data.boolean);
    }

    if (l_val.type == TOAD_VAL_BYTES && r_val.type == TOAD_VAL_BYTES) {
        int equal = l_val.data.bytes.len == r_val.data.bytes.len &&
                    (l_val.data.bytes.len == 0 ||
                     memcmp(l_val.data.bytes.data, r_val.data.bytes.data,
                            l_val.data.bytes.len) == 0);
        if (op == toad_TOKEN_EQ) return toad_val_bool(equal);
        if (op == toad_TOKEN_NE) return toad_val_bool(!equal);
    }

    if (l_val.type == TOAD_VAL_UUID && r_val.type == TOAD_VAL_UUID) {
        int equal = memcmp(l_val.data.uuid, r_val.data.uuid,
                           sizeof(l_val.data.uuid)) == 0;
        if (op == toad_TOKEN_EQ) return toad_val_bool(equal);
        if (op == toad_TOKEN_NE) return toad_val_bool(!equal);
    }

    if (l_val.type == TOAD_VAL_DATETIME && r_val.type == TOAD_VAL_DATETIME) {
        int equal = memcmp(&l_val.data.datetime, &r_val.data.datetime,
                           sizeof(l_val.data.datetime)) == 0;
        if (op == toad_TOKEN_EQ) return toad_val_bool(equal);
        if (op == toad_TOKEN_NE) return toad_val_bool(!equal);
    }

    if (l_val.type == TOAD_VAL_OFFSET_DATETIME &&
        r_val.type == TOAD_VAL_OFFSET_DATETIME) {
        int equal = l_val.data.offset_datetime.offset_minutes ==
                        r_val.data.offset_datetime.offset_minutes &&
                    memcmp(&l_val.data.offset_datetime.datetime,
                           &r_val.data.offset_datetime.datetime,
                           sizeof(l_val.data.offset_datetime.datetime)) == 0;
        if (op == toad_TOKEN_EQ) return toad_val_bool(equal);
        if (op == toad_TOKEN_NE) return toad_val_bool(!equal);
    }

    if (l_val.type == TOAD_VAL_DATE && r_val.type == TOAD_VAL_DATE) {
        int equal = l_val.data.date.year == r_val.data.date.year &&
                    l_val.data.date.month == r_val.data.date.month &&
                    l_val.data.date.day == r_val.data.date.day;
        if (op == toad_TOKEN_EQ) return toad_val_bool(equal);
        if (op == toad_TOKEN_NE) return toad_val_bool(!equal);
    }

    if (l_val.type == TOAD_VAL_TIME && r_val.type == TOAD_VAL_TIME) {
        int equal = l_val.data.time.hour == r_val.data.time.hour &&
                    l_val.data.time.minute == r_val.data.time.minute &&
                    l_val.data.time.second == r_val.data.time.second &&
                    l_val.data.time.millisecond == r_val.data.time.millisecond;
        if (op == toad_TOKEN_EQ) return toad_val_bool(equal);
        if (op == toad_TOKEN_NE) return toad_val_bool(!equal);
    }

    if (l_val.type == TOAD_VAL_DURATION && r_val.type == TOAD_VAL_DURATION) {
        int equal = l_val.data.duration_ms == r_val.data.duration_ms;
        if (op == toad_TOKEN_EQ) return toad_val_bool(equal);
        if (op == toad_TOKEN_NE) return toad_val_bool(!equal);
    }

    if (l_val.type == TOAD_VAL_DECIMAL && r_val.type == TOAD_VAL_DECIMAL) {
        toad_decimal_t l = l_val.data.decimal;
        toad_decimal_t r = r_val.data.decimal;
        while (l.scale > 0 && l.mantissa % 10 == 0) {
            l.mantissa /= 10;
            l.scale--;
        }
        while (r.scale > 0 && r.mantissa % 10 == 0) {
            r.mantissa /= 10;
            r.scale--;
        }
        if (l.mantissa == 0) l.scale = 0;
        if (r.mantissa == 0) r.scale = 0;
        int equal = l.mantissa == r.mantissa && l.scale == r.scale;
        if (op == toad_TOKEN_EQ) return toad_val_bool(equal);
        if (op == toad_TOKEN_NE) return toad_val_bool(!equal);
    }

    if (l_val.type == TOAD_VAL_BIGINT && r_val.type == TOAD_VAL_BIGINT) {
        int equal = vstr_eq(l_val.data.bigint.text, r_val.data.bigint.text);
        if (op == toad_TOKEN_EQ) return toad_val_bool(equal);
        if (op == toad_TOKEN_NE) return toad_val_bool(!equal);
    }

    if (l_val.type == TOAD_VAL_MONEY && r_val.type == TOAD_VAL_MONEY) {
        int equal = l_val.data.money.amount.mantissa == r_val.data.money.amount.mantissa &&
                    l_val.data.money.amount.scale == r_val.data.money.amount.scale &&
                    memcmp(l_val.data.money.currency, r_val.data.money.currency, 4) == 0;
        if (op == toad_TOKEN_EQ) return toad_val_bool(equal);
        if (op == toad_TOKEN_NE) return toad_val_bool(!equal);
    }

    if ((l_val.type == TOAD_VAL_ENUM || l_val.type == TOAD_VAL_FLAGS) &&
        l_val.type == r_val.type) {
        int equal = l_val.data.enum_val.value == r_val.data.enum_val.value &&
                    vstr_eq(toad_enum_type_name(l_val), toad_enum_type_name(r_val));
        if (op == toad_TOKEN_EQ) return toad_val_bool(equal);
        if (op == toad_TOKEN_NE) return toad_val_bool(!equal);
    }

    // NULL == NULL
    if (l_val.type == TOAD_VAL_NULL && r_val.type == TOAD_VAL_NULL) {
        if (op == toad_TOKEN_EQ) return toad_val_bool(1);
        if (op == toad_TOKEN_NE) return toad_val_bool(0);
    }

    // NULL == ANY (not NULL) → false
    if ((l_val.type == TOAD_VAL_NULL || r_val.type == TOAD_VAL_NULL) &&
        (op == toad_TOKEN_EQ || op == toad_TOKEN_NE)) {
        return toad_val_bool(op == toad_TOKEN_NE);
    }

    // Type error: unsupported operation
    const char *op_name = "unknown";
    switch (op) {
        case toad_TOKEN_PLUS: op_name = "+"; break;
        case toad_TOKEN_MINUS: op_name = "-"; break;
        case toad_TOKEN_MULTIPLY: op_name = "*"; break;
        case toad_TOKEN_DIVIDE: op_name = "/"; break;
        case toad_TOKEN_MOD: op_name = "%"; break;
        case toad_TOKEN_POWER: op_name = "**"; break;
        case toad_TOKEN_LT: op_name = "<"; break;
        case toad_TOKEN_LE: op_name = "<="; break;
        case toad_TOKEN_GT: op_name = ">"; break;
        case toad_TOKEN_GE: op_name = ">="; break;
        case toad_TOKEN_AND: op_name = "&&"; break;
        case toad_TOKEN_OR: op_name = "||"; break;
        default: break;
    }
    return throw_error(env, node, "Type error: cannot apply '%s' to %s and %s",
                     op_name, type_name(l_val.type), type_name(r_val.type));
}

int eval_checked_arguments(const toad_node_t *node, toad_env_t *env,
                           const toad_value_t *args, size_t count) {
    const toad_type_t *param = node->annotation->children;
    int declared = toad_ambient_signature(node->annotation);
    for (size_t i = 0; i < count; ++i) {
        if (!param) {
            if (!declared) return 1;
            throw_error(env, node, "Type error: too many arguments");
            return 0;
        }
        const toad_type_t *type = param->optional == 2 ? param->children : param;
        if (!(declared && param->optional == 1 && args[i].type == TOAD_VAL_NULL) &&
            !toad_check_value(type, args[i], env, node, param->key ? param->key : "Argument"))
            return 0;
        if (param->optional != 2) param = param->next;
    }
    if (declared && param && !param->optional) {
        throw_error(env, node, "Type error: missing required argument '%s'", param->key);
        return 0;
    }
    return 1;
}

static inline toad_value_t eval_call_target(const toad_node_t *node, toad_env_t *env,
                                            toad_value_t callee, size_t count, toad_value_t *args) {
    if (callee.type == TOAD_VAL_BOUND_METHOD)
        return eval_call_frame(callee.data.bound_method_val.method, count, args, env, env,
                               callee.data.bound_method_val.instance, NULL, node);
    if (callee.type == TOAD_VAL_FUNCTION && callee.data.function.body)
        return eval_function_value(callee, count, args, env, NULL, node);
    return eval_named_call(node->data.function.name, count, args, env, node);
}

/* A declaration contributes a contract at this site. It never installs a
 * runtime binding or changes the registered function's calling convention. */
static TOAD_EVAL_NOINLINE toad_value_t eval_declared_call(const toad_node_t *node, toad_env_t *env,
                                                         toad_value_t callee, size_t count,
                                                         toad_value_t *args) {
    const toad_type_t *type = node->annotation->result;
    toad_value_t subject = {.type = TOAD_VAL_NULL};
    int matches = 0;
    if (toad_is_guard(type)) {
        size_t index = (size_t)type->result->literal.integer;
        if (index < count) subject = toad_value_retain(args[index]);
        if (toad_is_predicate(type)) matches = toad_type_accepts(type->children, subject, env);
    }
    toad_value_t result = eval_call_target(node, env, callee, count, args);
    if (!env->aborted && env->flow == toad_FLOW_NORMAL) {
        if (type && type->name && !strcmp(type->name, "void")) {
            toad_value_destroy(&result);
            result = (toad_value_t){.type = TOAD_VAL_NULL};
            if (toad_is_assertion(type) &&
                !(type->children ? toad_type_accepts(type->children, subject, env)
                                 : eval_value_truthy(subject)))
                throw_error(env, node, "Assertion failed for parameter '%s'", type->result->key);
        } else if (toad_is_predicate(type) && result.type == TOAD_VAL_BOOL &&
                   matches != !!result.data.boolean) {
            toad_value_destroy(&result);
            result = throw_error(env, node, "Type predicate disagrees with parameter '%s'",
                                 type->result->key);
        }
    }
    toad_value_destroy(&subject);
    return result;
}

static TOAD_EVAL_NOINLINE toad_value_t eval_binary_node(const toad_node_t *node, toad_env_t *env) {
    toad_value_t zero = toad_val_num(0.0);
    if (node->data.binary.left == NULL) {
        toad_value_t operand = toad_eval(node->data.binary.right, env);
        if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) return operand;
        if (node->data.binary.op == toad_TOKEN_NOT) {
            int truthy = eval_value_truthy(operand);
            eval_drop_value(&operand);
            return toad_val_bool(!truthy);
        }
        if (node->data.binary.op == toad_TOKEN_MINUS) {
            if (operand.type == TOAD_VAL_INTEGER) {
                if (operand.data.integer == INT64_MIN)
                    return toad_val_num(-(double)operand.data.integer);
                return toad_val_int(-operand.data.integer);
            }
            if (operand.type == TOAD_VAL_NUMBER || operand.type == TOAD_VAL_BOOL ||
                operand.type == TOAD_VAL_NULL) {
                double v = operand.type == TOAD_VAL_NUMBER
                               ? operand.data.number
                               : (operand.type == TOAD_VAL_BOOL
                                      ? (operand.data.boolean ? 1.0 : 0.0)
                                      : 0.0);
                return toad_val_num(-v);
            }
            return throw_error(env, node, "Type error: cannot apply unary '-' to %s",
                               type_name(operand.type));
        }
        if (node->data.binary.op == toad_TOKEN_PLUS) {
            if (operand.type == TOAD_VAL_NULL) return toad_val_num(0.0);
            if (operand.type == TOAD_VAL_BOOL)
                return toad_val_num(operand.data.boolean ? 1.0 : 0.0);
            if (operand.type == TOAD_VAL_INTEGER || operand.type == TOAD_VAL_NUMBER)
                return operand;
            return throw_error(env, node, "Type error: cannot apply unary '+' to %s",
                               type_name(operand.type));
        }
        return operand;
    }
    toad_value_t l_val = toad_eval(node->data.binary.left, env);
    if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) return l_val;

    /* Nullish coalescing is null-only, value-preserving, and short-circuiting.
     * Do not evaluate the right-hand side when the left value is non-null. */
    if (node->data.binary.op == toad_TOKEN_NULLISH &&
        l_val.type != TOAD_VAL_NULL) {
        return l_val;
    }

    if (node->data.binary.op == toad_TOKEN_AND || node->data.binary.op == toad_TOKEN_OR) {
        int truthy = eval_value_truthy(l_val);
        eval_drop_value(&l_val);
        if (truthy == (node->data.binary.op == toad_TOKEN_OR))
            return toad_val_bool(truthy);
        toad_value_t rhs = toad_eval(node->data.binary.right, env);
        if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) return rhs;
        truthy = eval_value_truthy(rhs);
        eval_drop_value(&rhs);
        return toad_val_bool(truthy);
    }
    if (l_val.type == TOAD_VAL_INTEGER || l_val.type == TOAD_VAL_NUMBER ||
        l_val.type == TOAD_VAL_BOOL) {
        toad_value_t r_val = toad_eval(node->data.binary.right, env);
        if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) return r_val;
        if (node->data.binary.op == toad_TOKEN_NULLISH) return r_val;
        if (l_val.type == TOAD_VAL_INTEGER && r_val.type == TOAD_VAL_INTEGER) {
            int64_t l = l_val.data.integer, r = r_val.data.integer;
            switch (node->data.binary.op) {
                case toad_TOKEN_LT: return toad_val_bool(l < r);
                case toad_TOKEN_LE: return toad_val_bool(l <= r);
                case toad_TOKEN_GT: return toad_val_bool(l > r);
                case toad_TOKEN_GE: return toad_val_bool(l >= r);
                case toad_TOKEN_EQ:
                case toad_TOKEN_STRICT_EQ: return toad_val_bool(l == r);
                case toad_TOKEN_NE:
                case toad_TOKEN_STRICT_NE: return toad_val_bool(l != r);
                case toad_TOKEN_PLUS:
                    if (!((r > 0 && l > INT64_MAX - r) || (r < 0 && l < INT64_MIN - r)))
                        return toad_val_int(l + r);
                    break;
                case toad_TOKEN_MINUS:
                    if (!((r > 0 && l < INT64_MIN + r) || (r < 0 && l > INT64_MAX + r)))
                        return toad_val_int(l - r);
                    break;
                case toad_TOKEN_MULTIPLY:
                    if (!(l > 0 ? (r > INT64_MAX / l || r < INT64_MIN / l)
                                : l < 0 && ((r > 0 && l < INT64_MIN / r) ||
                                            (r < 0 && l < INT64_MAX / r))))
                        return toad_val_int(l * r);
                    break;
                case toad_TOKEN_DIVIDE:
                    if (r != 0 && !(l == INT64_MIN && r == -1))
                        return (l % r == 0) ? toad_val_int(l / r)
                                            : toad_val_num((double)l / (double)r);
                    break;
                case toad_TOKEN_MOD:
                    if (r != 0) return toad_val_int(r == -1 ? 0 : l % r);
                    break;
                default: break;
            }
        } else if (l_val.type == TOAD_VAL_NUMBER && r_val.type == TOAD_VAL_NUMBER) {
            double l = l_val.data.number, r = r_val.data.number;
            switch (node->data.binary.op) {
                case toad_TOKEN_PLUS: return toad_val_num(l + r);
                case toad_TOKEN_MINUS: return toad_val_num(l - r);
                case toad_TOKEN_MULTIPLY: return toad_val_num(l * r);
                case toad_TOKEN_DIVIDE:
                    if (fabs(r) >= 1e-15) return toad_val_num(l / r);
                    break;
                case toad_TOKEN_LT: return toad_val_bool(l < r);
                case toad_TOKEN_LE: return toad_val_bool(l <= r);
                case toad_TOKEN_GT: return toad_val_bool(l > r);
                case toad_TOKEN_GE: return toad_val_bool(l >= r);
                default: break;
            }
        }
        toad_value_t value = eval_binary_values(node, env, node->data.binary.op, l_val, r_val);
        eval_drop_value(&r_val);
        return value;
    }
    if ((l_val.storage || toad_value_is_object_like(&l_val) ||
         l_val.type == TOAD_VAL_LIST || l_val.type == TOAD_VAL_SET ||
         l_val.type == TOAD_VAL_FUNCTION || l_val.type == TOAD_VAL_COROUTINE ||
         toad_is_oop_value(l_val.type)) &&
        eval_may_rebind(node->data.binary.right) && !eval_preserve_borrowed(&l_val, env))
        return zero;
    toad_value_t r_val = toad_eval(node->data.binary.right, env);
    if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) {
        eval_drop_value(&l_val);
        return r_val;
    }
    if (node->data.binary.op == toad_TOKEN_NULLISH) return r_val;
    toad_value_t value = eval_binary_values(node, env, node->data.binary.op, l_val, r_val);
    eval_drop_value(&l_val);
    eval_drop_value(&r_val);
    return value;
}

static TOAD_EVAL_NOINLINE toad_value_t eval_application_node(const toad_node_t *node, toad_env_t *env) {
    toad_value_t zero = toad_val_num(0.0);
    switch (node->type) {
        case TOAD_NODE_INVOKE:
        case TOAD_NODE_FUNCTION_CALL: {
            toad_value_t callee = zero;
            toad_func_t *cached_fn = NULL;
            if (node->type == TOAD_NODE_INVOKE) {
                callee = toad_eval(node->data.function.callee, env);
                if (env && (env->aborted || env->flow != toad_FLOW_NORMAL)) return callee;
                if (node->optional_chain && callee.type == TOAD_VAL_NULL) return callee;
                if (callee.type != TOAD_VAL_FUNCTION && callee.type != TOAD_VAL_BOUND_METHOD &&
                    callee.type != TOAD_VAL_CLASS) {
                    toad_value_destroy(&callee);
                    return throw_error(env, node, "Value is not callable");
                }
            } else {
                if (eval_last_rebinding_arg(node->data.function.args,
                                            node->data.function.arg_count) == 0) {
                    cached_fn = toad_call_cache_lookup_func(env, node->data.function.name);
                    if (cached_fn && !cached_fn->is_script) cached_fn = NULL;
                }
                if (!cached_fn && toad_env_lookup(env, node->data.function.name, &callee) < 0) {
                    return throw_error(env, node, "Cannot access '%s' before initialization",
                                       node->data.function.name);
                }
            }
            if (!cached_fn && callee.type == TOAD_VAL_CLASS) {
                if (toad_ambient_signature(node->annotation)) {
                    toad_value_destroy(&callee);
                    return throw_error(env, node, "A declared function cannot be a class");
                }
                toad_value_t instance = eval_class_value_instantiation(callee.data.class_val.klass,
                    node->data.function.name, node->data.function.args, node->data.function.arg_count,
                    node, env);
                toad_value_destroy(&callee);
                return instance;
            }

            /* Evaluate the callee before its arguments. An argument can
             * replace the variable from which the callee was borrowed. */
            if (!cached_fn && callee.type == TOAD_VAL_FUNCTION &&
                callee.ownership == TOAD_VALUE_BORROWED)
                callee = toad_value_retain(callee);
            size_t actual_count = 0;
            toad_value_t buffer[TOAD_INLINE_ARGS];
            toad_value_t *args = eval_call_args(node->data.function.args,
                node->data.function.arg_count, env, &actual_count, buffer);
            toad_value_t result = zero;
            if (args && (!env || (!env->aborted && env->flow == toad_FLOW_NORMAL)) &&
                (!node->annotation || eval_checked_arguments(node, env, args, actual_count))) {
                if (cached_fn && (!env || !toad_ambient_signature(node->annotation))) {
                    result = eval_call_frame(cached_fn, actual_count, args, env, env,
                                             NULL, NULL, node);
                } else {
                    result = env && toad_ambient_signature(node->annotation)
                               ? eval_declared_call(node, env, callee, actual_count, args)
                               : eval_call_target(node, env, callee, actual_count, args);
                }
            }
            if (node->annotation && env && !env->aborted && env->flow == toad_FLOW_NORMAL &&
                !toad_check_value(node->annotation->result, result, env, node, "Return value")) {
                toad_value_destroy(&result);
                result = zero;
            }
            if (callee.type == TOAD_VAL_FUNCTION || callee.type == TOAD_VAL_BOUND_METHOD)
                toad_value_destroy(&callee);
            toad_values_destroy(args, actual_count);
            if (args != buffer) free(args);
            return result;
        }
        default:
            return zero;
    }
}

/* The getter ran before any argument. Keep its result alive until the
 * call completes, even if an argument replaces the original receiver. */
static toad_value_t eval_property_call(const toad_node_t *node, toad_env_t *env,
                                       const char *name, toad_value_t callee,
                                       toad_node_t **expressions, size_t count) {
    if (env->aborted || env->flow != toad_FLOW_NORMAL) return callee;
    if (callee.type != TOAD_VAL_CLASS && callee.type != TOAD_VAL_BOUND_METHOD &&
        callee.type != TOAD_VAL_FUNCTION) {
        toad_value_destroy(&callee);
        return throw_error(env, node, "Property '%s' is not callable", name);
    }
    toad_value_t buffer[TOAD_INLINE_ARGS];
    size_t argc = 0;
    toad_value_t *args = eval_call_args(expressions, count, env, &argc, buffer);
    toad_value_t result = toad_val_num(0);
    if (args && !env->aborted && env->flow == toad_FLOW_NORMAL &&
        !eval_callable_value(callee, name, argc, args, env, node, &result))
        result = throw_error(env, node, "Property '%s' is not callable", name);
    toad_values_destroy(args, argc);
    if (args != buffer) free(args);
    toad_value_destroy(&callee);
    return result;
}

static toad_value_t eval_member_call_body(const toad_node_t *node, toad_value_t receiver,
                                          const toad_node_t *receiver_site,
                                          uint64_t receiver_revision,
                                          size_t mc_argc, toad_value_t *mc_args,
                                          int check_call, toad_env_t *env) {
    toad_value_t zero = toad_val_num(0.0);
    mc_ctx_t mc = {
        .method   = node->data.member_call.method,
        .obj      = toad_value_borrow(receiver),
        .args     = mc_args,
        .argc     = mc_argc,
        .obj_node = (toad_node_t *)receiver_site,
        .env      = env,
        .receiver_revision = receiver_revision,
        .site = node,
        .receiver_owned = (receiver.ownership == TOAD_VALUE_OWNED),
    };

    toad_value_t mc_result;
    switch (mc.obj.type) {
        case TOAD_VAL_LIST:
        case TOAD_VAL_SET:    mc_result = eval_list_method(&mc);   break;
        case TOAD_VAL_MAP:
        case TOAD_VAL_OBJECT: mc_result = eval_map_method(&mc);    break;
        case TOAD_VAL_BYTES:  mc_result = eval_bytes_method(&mc);  break;
        case TOAD_VAL_UUID:   mc_result = eval_uuid_method(&mc);   break;
        case TOAD_VAL_DATETIME: mc_result = eval_datetime_method(&mc); break;
        case TOAD_VAL_DATE:   mc_result = eval_date_method(&mc);   break;
        case TOAD_VAL_TIME:   mc_result = eval_time_method(&mc);   break;
        case TOAD_VAL_DURATION: mc_result = eval_duration_method(&mc); break;
        case TOAD_VAL_DECIMAL: mc_result = eval_decimal_method(&mc); break;
        case TOAD_VAL_OFFSET_DATETIME: mc_result = eval_offset_datetime_method(&mc); break;
        case TOAD_VAL_TYPED_ARRAY: mc_result = eval_typed_array_method(&mc); break;
        case TOAD_VAL_STRING: mc_result = eval_string_method(&mc); break;
        case TOAD_VAL_VECTOR: mc_result = eval_vector_method(&mc); break;
        case TOAD_VAL_ENUM: mc_result = eval_async_method(&mc); break;
        case TOAD_VAL_COROUTINE: mc_result = eval_generator_method(&mc); break;
        // OOP: Instance method call
        case TOAD_VAL_INSTANCE: {
            toad_instance_t *instance = mc.obj.data.instance_val.instance;
            toad_func_t *method =
                toad_class_lookup_method_typed(instance->klass, mc.method, 0,
                                                 mc_argc, mc_args);
            if (!method) {
                mc_result = throw_error(env, node, "Instance has no method '%s'", mc.method);
            } else if (!can_access_method(env, method, mc.obj_node)) {
                mc_result = throw_method_access_error(env, node, mc.method, method);
            } else {
                mc_result = eval_call_frame(method, mc_argc, mc_args, env, env,
                                            instance, NULL, node);
            }
            break;
        }
        // OOP: Bound method call (when method was stored in a variable)
        case TOAD_VAL_BOUND_METHOD: {
            toad_instance_t *instance = mc.obj.data.bound_method_val.instance;
            toad_func_t *method = mc.obj.data.bound_method_val.method;

            mc_result = eval_instance_script_method(instance, method,
                                                    mc_argc, mc_args, env);
            break;
        }
        // OOP: Static class method call
        case TOAD_VAL_CLASS: {
            toad_class_t *klass = mc.obj.data.class_val.klass;
            toad_func_t *method =
                toad_class_lookup_method_typed(klass, mc.method, 1, mc_argc, mc_args);
            if (!method) {
                mc_result = throw_error(env, node, "Class has no static method '%s'", mc.method);
            } else if (!can_access_method(env, method, mc.obj_node)) {
                mc_result = throw_method_access_error(env, node, mc.method, method);
            } else {
                mc_result = eval_call_frame(method, mc_argc, mc_args, env, env, NULL, NULL, node);
            }
            break;
        }
        default:
            if (mc.obj_node->type == TOAD_NODE_VARIABLE) {
                char full_name[256];
                snprintf(full_name, sizeof(full_name), "%s.%s",
                         mc.obj_node->data.variable.name, mc.method);
                mc_result = toad_call_internal(full_name, mc_argc, mc_args, env);
            } else {
                mc_result = throw_error(env, node, "Method call '%s' is invalid for %s",
                                        mc.method ? mc.method : "<null>",
                                        type_name(mc.obj.type));
            }
            break;
    }
    if (check_call && !env->aborted && env->flow == toad_FLOW_NORMAL &&
        !toad_check_value(node->annotation->result, mc_result, env, node, "Return value")) {
        toad_value_destroy(&mc_result);
        mc_result = zero;
    }
    if (receiver.ownership == TOAD_VALUE_OWNED &&
        mc_result.ownership == TOAD_VALUE_BORROWED && env &&
        !env->aborted && env->flow == toad_FLOW_NORMAL) {
        toad_value_t copy;
        mc_result = toad_value_copy_to_env(mc_result, env, &copy) == 0 ? copy : zero;
    }
    return mc_result;
}

toad_value_t eval_vm_await_target(const toad_node_t *expr, size_t argc,
                                  toad_value_t *args, toad_env_t *env) {
    toad_value_t zero = toad_val_num(0.0);
    if (!expr || !env) return zero;
    if (expr->type == TOAD_NODE_VARIABLE) {
        return toad_eval(expr, env);
    }
    if (expr->type == TOAD_NODE_FUNCTION_CALL) {
        toad_value_t callee = zero;
        if (toad_env_lookup(env, expr->data.function.name, &callee) < 0) {
            return throw_error(env, expr, "Cannot access '%s' before initialization",
                               expr->data.function.name);
        }
        if (callee.type == TOAD_VAL_CLASS) {
            toad_value_destroy(&callee);
            return throw_error(env, expr, "Class constructor cannot be called without 'new'");
        }
        if (callee.type == TOAD_VAL_FUNCTION && callee.ownership == TOAD_VALUE_BORROWED)
            callee = toad_value_retain(callee);
        toad_value_t result = zero;
        if ((!env->aborted && env->flow == toad_FLOW_NORMAL) &&
            (!expr->annotation || eval_checked_arguments(expr, env, args, argc))) {
            result = toad_ambient_signature(expr->annotation)
                         ? eval_declared_call(expr, env, callee, argc, args)
                         : eval_call_target(expr, env, callee, argc, args);
        }
        if (expr->annotation && !env->aborted && env->flow == toad_FLOW_NORMAL &&
            !toad_check_value(expr->annotation->result, result, env, expr, "Return value")) {
            toad_value_destroy(&result);
            result = zero;
        }
        if (callee.type == TOAD_VAL_FUNCTION || callee.type == TOAD_VAL_BOUND_METHOD)
            toad_value_destroy(&callee);
        return result;
    }
    if (expr->type == TOAD_NODE_MEMBER_CALL) {
        const toad_node_t *obj_node = expr->data.member_call.object;
        const toad_node_t *receiver_site = obj_node;
        char qualified_name[256];
        int qualified = 0;
        toad_value_t receiver = zero;
        uint64_t receiver_revision = 0;
        int check_call = expr->annotation && !toad_sequence_contract(expr);

        int have_receiver = 0;
        if (obj_node && obj_node->type == TOAD_NODE_VARIABLE && !toad_ambient_read(obj_node)) {
            int found = toad_fast_lookup(env, obj_node, obj_node->data.variable.name, &receiver);
            if (found < 0)
                return throw_error(env, obj_node, "Cannot access '%s' before initialization",
                                   obj_node->data.variable.name);
            if (found > 0) have_receiver = 1;
            else qualified = eval_qualified_call(expr, env, qualified_name, sizeof(qualified_name));
        } else {
            qualified = eval_qualified_call(expr, env, qualified_name, sizeof(qualified_name));
        }

        if (qualified) {
            if (check_call && !eval_checked_arguments(expr, env, args, argc))
                return zero;
            return eval_named_call(qualified_name, argc, args, env, expr);
        }

        if (!have_receiver) {
            receiver = toad_eval(obj_node, env);
            if (env->aborted || env->flow != toad_FLOW_NORMAL) return receiver;
        }
        toad_value_t callee;
        if ((receiver.type == TOAD_VAL_INSTANCE || receiver.type == TOAD_VAL_CLASS) &&
            toad_select_callable_member(receiver, expr->data.member_call.method,
                                        receiver_site, env, &callee)) {
            toad_value_destroy(&receiver);
            if (callee.type != TOAD_VAL_CLASS && callee.type != TOAD_VAL_BOUND_METHOD &&
                callee.type != TOAD_VAL_FUNCTION) {
                toad_value_destroy(&callee);
                return throw_error(env, expr, "Property '%s' is not callable",
                                   expr->data.member_call.method);
            }
            toad_value_t result = zero;
            if (!eval_callable_value(callee, expr->data.member_call.method, argc, args,
                                     env, expr, &result))
                result = throw_error(env, expr, "Property '%s' is not callable",
                                     expr->data.member_call.method);
            toad_value_destroy(&callee);
            return result;
        }
        if (toad_value_is_object_like(&receiver) && receiver_site &&
            (receiver_site->type == TOAD_NODE_VARIABLE || receiver_site->type == TOAD_NODE_THIS)) {
            toad_env_select_collection(env, receiver_site->type == TOAD_NODE_THIS ? "this" :
                                       receiver_site->data.variable.name, &receiver_revision);
        }
        if (check_call && !eval_checked_arguments(expr, env, args, argc)) {
            if (receiver.ownership == TOAD_VALUE_OWNED) toad_value_destroy(&receiver);
            return zero;
        }
        toad_value_t res = eval_member_call_body(expr, receiver, receiver_site, receiver_revision,
                                                 argc, args, check_call, env);
        if (receiver.ownership == TOAD_VALUE_OWNED) toad_value_destroy(&receiver);
        return res;
    }
    return toad_eval(expr, env);
}

static TOAD_EVAL_NOINLINE toad_value_t eval_dispatch_node(const toad_node_t *node, toad_env_t *env) {
    toad_value_t zero = toad_val_num(0.0);
    switch (node->type) {
        case TOAD_NODE_NEW:
            return eval_class_instantiation(node, env);
        case TOAD_NODE_GENERATOR_FUNCTION:
        case TOAD_NODE_FUNCTION_DEFINITION: {
            const char *name = node->data.func_def.name;
            if (!name) return zero;

            toad_func_t *curr = env->funcs;
            while (curr) {
                if (curr->name && strcmp(curr->name, name) == 0) break;
                curr = curr->next;
            }
            /* A definition owns its syntax independently of the parsed program.
             * Rebinding drops only the registry reference. Previously published
             * function values can still hold the old snapshot. */
            toad_env_t *scope = toad_capture_function(env, node);
            if (!scope) return throw_error(env, node, "failed to allocate function scope");
            toad_node_t *definition = toad_node_copy(node, &scope->arena);
            if (!definition || !definition->data.func_def.body)
                return throw_error(env, node, "failed to copy function definition");
            toad_vm_compile_tree(definition);
            if (!curr) {
                curr = (toad_func_t*)calloc(1, sizeof(toad_func_t));
                if (!curr || !(curr->name = strdup(name))) {
                    free(curr);
                    return throw_error(env, node, "failed to register function");
                }
                curr->next = env->funcs;
                env->funcs = curr;
            }
            toad_env_retain(scope);
            toad_release_function_binding(curr->closure_env);
            curr->closure_env = scope;
            env->structure_epoch++;
            curr->is_script = 1;
            curr->access_level = TOAD_ACCESS_PUBLIC;
            curr->data.script.arg_count = definition->data.func_def.arg_count;
            curr->data.script.arg_params = definition->data.func_def.arg_params;
            curr->data.script.body = definition->data.func_def.body;
            return zero;
        }
        case TOAD_NODE_MEMBER_CALL: {
            size_t mc_argc = 0;
            char qualified_name[256];
            toad_node_t *obj_node = node->data.member_call.object;
            toad_node_t *receiver_site = obj_node;
            if (receiver_site->type == TOAD_NODE_YIELD && receiver_site->data.yield_expr.value)
                receiver_site = receiver_site->data.yield_expr.value;
            toad_value_t receiver = zero;
            uint64_t receiver_revision = 0;
            int qualified = 0;
            int have_receiver = 0;
            /* Fast path: when the receiver is a plain variable, a single
             * lookup resolves both namespace detection and the receiver value. */
            if (obj_node->type == TOAD_NODE_VARIABLE && !toad_ambient_read(obj_node) &&
                env && !env->safe_point && env->curr_nodes < env->max_nodes) {
                int found = toad_fast_lookup(env, obj_node, obj_node->data.variable.name, &receiver);
                if (found < 0)
                    return throw_error(env, obj_node, "Cannot access '%s' before initialization",
                                       obj_node->data.variable.name);
                if (found > 0) {
                    if (obj_node->line > 0) {
                        env->last_line = obj_node->line;
                        env->last_column = obj_node->column;
                    }
                    ++env->curr_nodes;
                    have_receiver = 1;
                } else {
                    qualified = eval_qualified_call(node, env, qualified_name, sizeof(qualified_name));
                }
            } else {
                /* A registered namespace has no receiver value to evaluate.
                 * Runtime receivers must be selected before evaluating arguments. */
                qualified = eval_qualified_call(node, env, qualified_name, sizeof(qualified_name));
            }
            if (!qualified) {
                if (!have_receiver) {
                    receiver = toad_eval(obj_node, env);
                    if (env && (env->aborted || env->flow != toad_FLOW_NORMAL)) return receiver;
                }
                if (node->optional_chain && receiver.type == TOAD_VAL_NULL) return receiver;
                toad_value_t callee;
                if ((receiver.type == TOAD_VAL_INSTANCE || receiver.type == TOAD_VAL_CLASS) &&
                    toad_select_callable_member(receiver, node->data.member_call.method,
                                                receiver_site, env, &callee)) {
                    toad_value_destroy(&receiver);
                    return eval_property_call(node, env, node->data.member_call.method, callee,
                                              node->data.member_call.args,
                                              node->data.member_call.arg_count);
                }
                if (toad_value_is_object_like(&receiver)) {
                    const toad_node_t *target = receiver_site;
                    if (target->type == TOAD_NODE_VARIABLE || target->type == TOAD_NODE_THIS)
                        toad_env_select_collection(env, target->type == TOAD_NODE_THIS ? "this" :
                                                   target->data.variable.name, &receiver_revision);
                }
                if (receiver.ownership == TOAD_VALUE_BORROWED &&
                    eval_last_rebinding_arg(node->data.member_call.args,
                                            node->data.member_call.arg_count)) {
                    if ((receiver.type == TOAD_VAL_LIST || receiver.type == TOAD_VAL_VECTOR) &&
                        receiver_site->type == TOAD_NODE_VARIABLE &&
                        strcmp(node->data.member_call.method, "push") == 0) {
                        /* push uses the binding after argument evaluation. Only
                         * the selected receiver type is needed for dispatch. */
                        receiver = (toad_value_t){ .type = receiver.type };
                    } else if (!eval_preserve_borrowed(&receiver, env)) {
                        return zero;
                    }
                }
            }

            int check_call = node->annotation && !toad_sequence_contract(node);
            int borrow_fn_idx = -1;
            if (!check_call && env && !toad_env_type_arguments(env)) {
                if (qualified) {
                    if (strcmp(qualified_name, "Array.from") == 0 &&
                        !toad_registered_function(env, "Array.from", 0))
                        borrow_fn_idx = 1;
                } else if (receiver.type == TOAD_VAL_VECTOR || receiver.type == TOAD_VAL_LIST ||
                           receiver.type == TOAD_VAL_SET || receiver.type == TOAD_VAL_TYPED_ARRAY) {
                    switch (toad_sequence_op(node->data.member_call.method)) {
                        case TOAD_SEQ_MAP:
                        case TOAD_SEQ_FILTER:
                        case TOAD_SEQ_FOREACH:
                        case TOAD_SEQ_REDUCE:
                        case TOAD_SEQ_REDUCE_RIGHT:
                        case TOAD_SEQ_EVERY:
                        case TOAD_SEQ_SOME:
                        case TOAD_SEQ_FIND:
                        case TOAD_SEQ_FIND_INDEX:
                        case TOAD_SEQ_FLAT_MAP:
                        case TOAD_SEQ_FIND_LAST:
                        case TOAD_SEQ_FIND_LAST_INDEX:
                        case TOAD_SEQ_SORT:
                            borrow_fn_idx = 0;
                            break;
                        default:
                            break;
                    }
                }
            }
            toad_value_t buffer[TOAD_INLINE_ARGS];
            toad_value_t *mc_args = eval_call_args_borrow(
                node->data.member_call.args, node->data.member_call.arg_count, env,
                &mc_argc, buffer, borrow_fn_idx);
            if (!mc_args || (env && (env->aborted || env->flow != toad_FLOW_NORMAL)) ||
                (check_call && !eval_checked_arguments(node, env, mc_args, mc_argc))) {
                toad_values_destroy(mc_args, mc_argc);
                if (mc_args != buffer) free(mc_args);
                if (receiver.ownership == TOAD_VALUE_OWNED) toad_value_destroy(&receiver);
                return zero;
            }
            if (qualified) {
                toad_value_t result = eval_named_call(qualified_name, mc_argc, mc_args, env, node);
                toad_values_destroy(mc_args, mc_argc);
                if (mc_args != buffer) free(mc_args);
                return result;
            }

            toad_value_t mc_result = eval_member_call_body(
                node, receiver, receiver_site, receiver_revision,
                mc_argc, mc_args, check_call, env);
            toad_values_destroy(mc_args, mc_argc);
            if (mc_args != buffer) free(mc_args);
            if (receiver.ownership == TOAD_VALUE_OWNED) toad_value_destroy(&receiver);
            return mc_result;
        }
        default:
            return zero;
    }
}

void eval_begin_scope(toad_env_t *child, toad_env_t *parent) {
    toad_env_init_block(child, parent);
    child->current_class = parent->current_class;
    child->current_method_is_constructor = parent->current_method_is_constructor;
    child->current_method_is_static = parent->current_method_is_static;
    child->curr_recursion = parent->curr_recursion;
    child->curr_loop_iterations = parent->curr_loop_iterations;
    child->curr_nodes = parent->curr_nodes;
}

toad_value_t eval_end_scope(toad_env_t *env, toad_env_t *child, toad_value_t value) {
    toad_value_t result = toad_val_num(0);
    env->curr_nodes = child->curr_nodes;
    env->curr_loop_iterations = child->curr_loop_iterations;
    env->aborted |= child->aborted;
    env->flow = child->flow;
    env->last_line = child->last_line;
    env->last_column = child->last_column;
    if (child->flow == toad_FLOW_THROW || child->aborted) {
        memcpy(env->error_msg, child->error_msg, sizeof(env->error_msg));
        env->error_line = child->error_line;
        env->error_column = child->error_column;
        if (child->flow == toad_FLOW_THROW) {
            env->error_value = toad_value_clone_to_env(child->error_value, env);
            toad_value_destroy(&child->error_value);
        }
    } else {
        result = toad_value_clone_to_env(value, env);
        if (child->flow == toad_FLOW_RETURN) env->return_value = result;
        else if (eval_is_jump(child->flow)) env->return_value = child->return_value;
    }
    toad_value_destroy(&value);
    toad_env_free(child);
    return result;
}

toad_value_t eval_store_assignment(const toad_node_t *node, toad_env_t *env, toad_value_t val) {
    toad_value_t zero = toad_val_num(0);
    const char *name = node->data.assignment.name;
    if (!node->annotation && node->type == TOAD_NODE_ASSIGNMENT &&
        !node->data.assignment.declaration) {
        if (val.type == TOAD_VAL_INTEGER || val.type == TOAD_VAL_NUMBER ||
            val.type == TOAD_VAL_BOOL || val.type == TOAD_VAL_NULL) {
            if (toad_fast_assign_scalar(env, node, name, val)) return val;
            if (env->aborted || env->flow != toad_FLOW_NORMAL) return zero;
            return throw_error(env, node, "Cannot reassign constant '%s'", name);
        }
        if (!node->type_args && toad_value_is_movable_container(&val)) {
            toad_value_t moved;
            if (toad_env_move_object(env, name, &val, &moved)) return moved;
        }
    }
    if (node->annotation && !node->optional_parameter &&
        !toad_check_value(node->annotation,val,env,node,name)) {
        eval_drop_value(&val);
        return zero;
    }
    toad_env_t *dst = node->data.assignment.declaration == toad_TOKEN_VAR
                          ? toad_env_function_scope(env) : env;
    /* A captured variable may live in a different arena. Bind a borrowed
     * view so both retention in the same pool and copying to another pool
     * leave exactly one evaluation temporary for us to release. Self-contained
     * heap-owned containers can transfer ownership directly without cloning. */
    toad_value_t input = val.ownership == TOAD_VALUE_OWNED ? toad_value_borrow(val) : val;
    if (node->type == TOAD_NODE_CONSTANT_DECL) {
        if (toad_value_is_movable_container(&val)) {
            if (node->type_args) toad_map_freeze_enum(&val);
            if (!toad_env_bind_local_move(dst, name, &val, 1)) {
                toad_value_destroy(&val);
                if (env->aborted) return zero;
                return throw_error(env, node, "Cannot redeclare constant '%s'", name);
            }
        } else {
            if (node->type_args) toad_map_freeze_enum(&input);
            if (!toad_env_bind_constant(dst, name, input)) {
                toad_value_destroy(&val);
                if (env->aborted) return zero;
                return throw_error(env, node, "Cannot redeclare constant '%s'", name);
            }
        }
    } else if (node->data.assignment.declaration) {
        if (toad_env_binding_is_constant(dst, name, 1)) {
            toad_value_destroy(&val);
            return throw_error(env, node, "Cannot redeclare constant '%s'", name);
        }
        if (node->data.assignment.declaration == toad_TOKEN_VAR && node->optional_parameter) {
            if (!toad_env_reserve_var(dst, name)) env->aborted |= dst->aborted;
            val = toad_env_get(dst, name);
        } else if (toad_value_is_movable_container(&val)) {
            (void)toad_env_bind_local_move(dst, name, &val, 0);
        } else {
            toad_env_set_local(dst, name, input);
        }
        env->aborted |= dst->aborted;
    } else if (!toad_env_assign(env, name, input)) {
        toad_value_destroy(&val);
        if (env->aborted || env->flow != toad_FLOW_NORMAL) return zero;
        return throw_error(env, node, "Cannot reassign constant '%s'", name);
    }
    if (node->annotation && !toad_env_annotate(dst,name,node->annotation))
        env->aborted = 1;
    if (val.type == TOAD_VAL_INTEGER || val.type == TOAD_VAL_NUMBER ||
        val.type == TOAD_VAL_BOOL) return val;
    toad_value_destroy(&val);
    return toad_env_get(dst, name);
}

/* Only statement positions contribute declarations. In particular, never
 * reserve variables belonging to nested functions or class methods. */
int toad_visit_var_names(const toad_node_t *node, void *context, toad_binding_visitor_t visit) {
    if (!node) return 1;
    switch (node->type) {
        case TOAD_NODE_BLOCK:
            if (!node->data.block.has_var) return 1;
            for (size_t i = 0; i < node->data.block.count; ++i)
                if (!toad_visit_var_names(node->data.block.statements[i], context, visit)) return 0;
            break;
        case TOAD_NODE_ASSIGNMENT:
            return node->data.assignment.declaration != toad_TOKEN_VAR ||
                   visit(context, node->data.assignment.name);
        case TOAD_NODE_DESTRUCTURING_ASSIGNMENT:
            return node->data.destructuring.declaration != toad_TOKEN_VAR ||
                   toad_visit_pattern_names(node->data.destructuring.targets, context, visit);
        case TOAD_NODE_IF:
            return toad_visit_var_names(node->data.if_stmt.if_branch, context, visit) &&
                   toad_visit_var_names(node->data.if_stmt.else_branch, context, visit);
        case TOAD_NODE_FOR:
            return toad_visit_var_names(node->data.for_loop.init, context, visit) &&
                   toad_visit_var_names(node->data.for_loop.body, context, visit);
        case TOAD_NODE_FOR_IN:
            if (node->data.for_in.declaration == toad_TOKEN_VAR &&
                !visit(context, node->data.for_in.var_name)) return 0;
            return toad_visit_var_names(node->data.for_in.body, context, visit);
        case TOAD_NODE_WHILE:
            return toad_visit_var_names(node->data.while_loop.body, context, visit);
        case TOAD_NODE_DO_WHILE:
            return toad_visit_var_names(node->data.do_while.body, context, visit);
        case TOAD_NODE_SWITCH:
            for (size_t i = 0; i < node->data.switch_stmt.case_count; ++i)
                if (!toad_visit_var_names(node->data.switch_stmt.cases[i * 2 + 1], context, visit)) return 0;
            return toad_visit_var_names(node->data.switch_stmt.default_case, context, visit);
        case TOAD_NODE_TRY_CATCH:
            return toad_visit_var_names(node->data.try_catch.try_body, context, visit) &&
                   toad_visit_var_names(node->data.try_catch.catch_body, context, visit) &&
                   toad_visit_var_names(node->data.try_catch.finally_body, context, visit);
        default: break;
    }
    return 1;
}

int toad_visit_lexical_names(const toad_node_t *node, void *context, toad_binding_visitor_t visit) {
    if (!node || node->type != TOAD_NODE_BLOCK)
        return !toad_lexical_binding(node) || toad_visit_binding_names(node, context, visit);
    for (size_t i = 0; i < node->data.block.count; ++i) {
        const toad_node_t *stmt = node->data.block.statements[i];
        if (toad_lexical_binding(stmt) && !toad_visit_binding_names(stmt, context, visit)) return 0;
    }
    return 1;
}

static int reserve_var(void *env, const char *name) {
    return toad_env_reserve_var(env, name);
}

static int reserve_lexical(void *env, const char *name) {
    return toad_env_reserve_lexical(env, name);
}

static int advance_lexical(void *env, const char *name) {
    return toad_env_next_iteration(env, name, 1);
}

/* An initializer list shares the scope owned by its for statement. Reserve
 * all names before evaluating any RHS. Copy only escaped cells on advance. */
int eval_for_bindings(const toad_node_t *init, toad_env_t *env, int first) {
    if (env->aborted) return 0;
    if (!first) {
        /* Recheck after each body. A closure may first escape on an
         * arbitrary iteration, including after a generator resumes. */
        if (!toad_env_has_captured_locals(env)) return 1;
        const toad_node_t *binding = init->type == TOAD_NODE_BLOCK ? init->data.block.statements[0] : init;
        if (toad_declaration_kind(binding) != toad_TOKEN_LET) return 1;
    }
    if (init->type == TOAD_NODE_ASSIGNMENT || init->type == TOAD_NODE_CONSTANT_DECL)
        return first ? toad_env_reserve_lexical(env, init->data.assignment.name)
                     : toad_env_next_iteration(env, init->data.assignment.name, 1);
    return toad_visit_lexical_names(init, env, first ? reserve_lexical : advance_lexical);
}

int eval_hoist_vars(const toad_node_t *node, toad_env_t *env) {
    return toad_visit_var_names(node, env, reserve_var);
}

int eval_prepare_block(const toad_node_t *node, toad_env_t *env) {
    if (env && node->data.block.is_program && node->data.block.has_var &&
        !eval_hoist_vars(node, env)) return 0;
    if (env && node->data.block.has_lexical_declarations &&
        !toad_visit_lexical_names(node, env, reserve_lexical)) return 0;
    if (env && node->data.block.has_named_functions) {
        if (!node->data.block.is_program && env->parent)
            return toad_bind_local_functions(env, node);
        for (size_t i = 0; i < node->data.block.count; ++i) {
            const toad_node_t *stmt = node->data.block.statements[i];
            if (!eval_named_declaration(stmt)) continue;
            const char *name = stmt->data.func_def.name;
            if (toad_env_has(env, name) || toad_env_has_func(env, name)) continue;
            toad_value_t definition = toad_eval(stmt, env);
            toad_value_destroy(&definition);
            if (env->aborted || env->flow != toad_FLOW_NORMAL) return 0;
        }
    }
    return 1;
}

static toad_value_t eval_end_block_scope(toad_env_t *env, toad_env_t *child, toad_value_t value) {
    toad_value_t result = toad_val_num(0);
    env->curr_nodes = child->curr_nodes;
    env->curr_loop_iterations = child->curr_loop_iterations;
    env->aborted |= child->aborted;
    env->flow = child->flow;
    env->last_line = child->last_line;
    env->last_column = child->last_column;
    if (child->flow == toad_FLOW_THROW || child->aborted) {
        memcpy(env->error_msg, child->error_msg, sizeof(env->error_msg));
        env->error_line = child->error_line;
        env->error_column = child->error_column;
        if (child->flow == toad_FLOW_THROW) {
            env->error_value = toad_value_clone_to_env(child->error_value, env);
            toad_value_destroy(&child->error_value);
        }
    } else {
        result = toad_value_clone_to_env(value, env);
        if (child->flow == toad_FLOW_RETURN) env->return_value = result;
        else if (eval_is_jump(child->flow)) env->return_value = child->return_value;
    }
    eval_drop_value(&value);
    eval_free_block_scope(env, child);
    return result;
}

static toad_value_t eval_block_contents(const toad_node_t *node, toad_env_t *env) {
    toad_value_t result = toad_val_num(0);
    if (!node->data.block.has_var && !node->data.block.has_lexical_declarations &&
        !node->data.block.has_named_functions) {
        for (size_t i = 0; i < node->data.block.count; ++i) {
            eval_drop_value(&result);
            result = toad_eval(node->data.block.statements[i], env);
            if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) break;
        }
        return result;
    }
    if (!eval_prepare_block(node, env)) return result;
    for (size_t i = 0; i < node->data.block.count; ++i) {
        eval_drop_value(&result);
        const toad_node_t *stmt = node->data.block.statements[i];
        result = env && env->parent && !node->data.block.is_program && eval_named_declaration(stmt)
                     ? toad_val_num(0) : toad_eval(stmt, env);
        if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) break;
    }
    return result;
}

static TOAD_EVAL_NOINLINE toad_value_t eval_scoped_block(const toad_node_t *node, toad_env_t *env) {
    toad_env_t *child = eval_alloc_block_scope(env);
    if (!child) return throw_error(env, node, "failed to allocate block scope");
    toad_value_t result = eval_block_contents(node, child);
    return eval_end_block_scope(env, child, result);
}

static TOAD_EVAL_NOINLINE toad_value_t eval_block(const toad_node_t *node, toad_env_t *env) {
    /* Plain top-level loops historically publish their definitions in
     * the context. A lexical block or function frame owns its own group. */
    if (env && !node->data.block.is_program &&
        (node->data.block.has_lexical_declarations ||
         (env->parent && node->data.block.has_named_functions)))
        return eval_scoped_block(node, env);
    return eval_block_contents(node, env);
}

static TOAD_EVAL_NOINLINE toad_value_t eval_for(const toad_node_t *node, toad_env_t *env) {
    if (node->data.for_loop.bytecode && env) {
        toad_value_t vm_out;
        if (toad_vm_exec_loop(node->data.for_loop.bytecode, env, &vm_out))
            return vm_out;
    }
    const toad_node_t *init_node = node->data.for_loop.init;
    int lexical = env && eval_for_lexical(init_node);
    toad_env_t *child = NULL, *parent = env;
    toad_value_t zero = toad_val_num(0);
    if (lexical) {
        child = eval_alloc_block_scope(env);
        if (!child) return throw_error(env, node, "failed to allocate loop scope");
        env = child;
        if (!eval_for_bindings(init_node, env, 1))
            return eval_end_block_scope(parent, env, zero);
    }
    if (node->data.for_loop.init) {
        toad_value_t init = toad_eval(node->data.for_loop.init, env);
        eval_drop_value(&init);
    }
    if (env && (env->flow != toad_FLOW_NORMAL || env->aborted))
        return lexical ? eval_end_block_scope(parent, env, zero) : zero;
    /* A closure made in the initializer observes the initial binding,
     * even if the first loop body changes that variable before its post. */
    if (lexical && toad_env_has_captured_locals(env) && !eval_for_bindings(init_node, env, 0))
        return eval_end_block_scope(parent, env, zero);

    toad_gc_window_t window = toad_gc_begin(env);
    toad_value_t last_val = zero;
    const toad_node_t *body = node->data.for_loop.body;
    const toad_node_t *single_body = eval_unwrap_simple_block(body);
    const toad_node_t *cond = node->data.for_loop.condition;
    const toad_node_t *post = node->data.for_loop.post;
    while (1) {
        if (cond && !eval_condition(cond, env)) break;

        if (env && !eval_loop_tick(env)) break;

        eval_drop_value(&last_val);
        toad_gc_iteration(&window);
        if (single_body && env && !env->safe_point && env->curr_nodes < env->max_nodes) {
            ++env->curr_nodes;
            last_val = toad_eval(single_body, env);
        } else {
            last_val = toad_eval(body, env);
        }
        if (env && env->flow != toad_FLOW_NORMAL &&
            eval_consume_jump(env, 1) != toad_FLOW_CONTINUE) break;
        if (lexical && toad_env_has_captured_locals(env) && !eval_for_bindings(init_node, env, 0)) break;
        if (post) {
            toad_value_t post_val = toad_eval(post, env);
            eval_drop_value(&post_val);
            if (env && env->flow != toad_FLOW_NORMAL) break;
        }
    }
    return lexical ? eval_end_block_scope(parent, env, last_val) : last_val;
}

static TOAD_EVAL_NOINLINE toad_value_t eval_for_in(const toad_node_t *node, toad_env_t *env) {
    toad_value_t collection = toad_eval(node->data.for_in.collection, env);
    if (!env || env->flow != toad_FLOW_NORMAL || env->aborted) return collection;
    if (node->data.for_in.bytecode) {
        toad_value_t vm_out;
        if (toad_vm_exec_for_of(node->data.for_in.bytecode, &collection, env, &vm_out))
            return vm_out;
        if (env->flow != toad_FLOW_NORMAL || env->aborted) return toad_val_num(0);
    }
    toad_iterator_t it;
    if (!eval_iterator_init(&it, collection, node->data.for_in.of_values, node, env)) {
        eval_iterator_close(&it, env);
        return toad_val_num(0);
    }
    toad_value_t last = toad_val_num(0);
    int decl = node->data.for_in.declaration;
    int lexical = decl == toad_TOKEN_LET || decl == toad_TOKEN_CONST;
    toad_env_t *child = NULL, *parent = env;
    if (lexical) {
        child = eval_alloc_block_scope(env);
        if (!child) {
            eval_iterator_close(&it, env);
            return throw_error(env, node, "failed to allocate loop scope");
        }
        env = child;
    }
    toad_gc_window_t window = toad_gc_begin(env);
    while (!env->aborted && env->flow == toad_FLOW_NORMAL) {
        toad_gc_iteration(&window);
        toad_value_t item;
        int rc = eval_iterator_next(&it, &item, env);
        if (rc <= 0 || !eval_loop_tick(env)) {
            eval_drop_value(&item);
            break;
        }
        eval_drop_value(&last);
        int bound = eval_iteration_bind(node, env, item);
        eval_drop_value(&item);
        if (!bound) break;
        last = toad_eval(node->data.for_in.body, env);
        if (env && env->flow != toad_FLOW_NORMAL &&
            eval_consume_jump(env, 1) != toad_FLOW_CONTINUE) break;
    }
    if (!it.exhausted && it.collection.type == TOAD_VAL_COROUTINE &&
        !env->aborted && eval_preserve_borrowed(&last, env) && env->flow == toad_FLOW_RETURN)
        env->return_value = last;
    eval_iterator_close(&it, env);
    return lexical ? eval_end_block_scope(parent, env, last) : last;
}

/* A completion is either a result (including return), or a thrown value.
 * Preserve it before cleanup can replace its source binding or diagnostics.
 * Host interrupts and hard resource limits always stop script execution. */
static TOAD_EVAL_NOINLINE toad_value_t eval_finally(const toad_node_t *cleanup,
                                                    toad_env_t *env, toad_value_t result) {
    toad_flow_t flow = env->flow;
    toad_value_t jump = eval_is_jump(flow) ? env->return_value : (toad_value_t){0};
    int line = env->error_line, column = env->error_column;
    char message[sizeof(env->error_msg)];
    memcpy(message, env->error_msg, sizeof(message));
    toad_value_t pending = flow == toad_FLOW_THROW ? env->error_value : result;
    if (flow == toad_FLOW_THROW) toad_value_destroy(&result);
    if (pending.ownership == TOAD_VALUE_BORROWED)
        pending = toad_value_clone_to_env(pending, env);
    env->return_value = toad_val_num(0);
    env->error_value = toad_val_num(0);
    env->flow = toad_FLOW_NORMAL;
    env->error_msg[0] = '\0';
    env->error_line = env->error_column = 0;
    toad_value_t final = toad_eval(cleanup, env);
    if (env->flow != toad_FLOW_NORMAL || env->aborted) {
        toad_value_destroy(&pending);
        return final;
    }
    toad_value_destroy(&final);
    env->flow = flow;
    if (flow == toad_FLOW_THROW) {
        env->error_value = pending;
        memcpy(env->error_msg, message, sizeof(message));
        env->error_line = line;
        env->error_column = column;
        return toad_val_num(0);
    }
    if (flow == toad_FLOW_RETURN) env->return_value = pending;
    else if (eval_is_jump(flow)) env->return_value = jump;
    return pending;
}

const toad_node_t *eval_switch_body(const toad_node_t *node, toad_env_t *env) {
    toad_value_t subject = toad_eval(node->data.switch_stmt.value, env);
    const toad_node_t *body = node->data.switch_stmt.default_case;
    if (env && !env->aborted && env->flow == toad_FLOW_NORMAL &&
        !eval_preserve_borrowed(&subject, env)) return NULL;
    for (size_t i = 0; i < node->data.switch_stmt.case_count; ++i) {
        if (env && (env->aborted || env->flow != toad_FLOW_NORMAL)) break;
        toad_value_t option = toad_eval(node->data.switch_stmt.cases[i * 2], env);
        int match = values_match(subject, option);
        toad_value_destroy(&option);
        if (match) {
            body = node->data.switch_stmt.cases[i * 2 + 1];
            break;
        }
    }
    toad_value_destroy(&subject);
    return env && (env->aborted || env->flow != toad_FLOW_NORMAL) ? NULL : body;
}

static TOAD_EVAL_NOINLINE toad_value_t eval_control_node(const toad_node_t *node, toad_env_t *env) {
    toad_value_t zero = toad_val_num(0.0);
    switch (node->type) {
        case TOAD_NODE_DO_WHILE: {
            toad_gc_window_t window = toad_gc_begin(env);
            toad_value_t last_val = zero;
            while (1) {
                toad_value_destroy(&last_val);
                toad_gc_iteration(&window);
                last_val = toad_eval(node->data.do_while.body, env);
                if (env && env->flow != toad_FLOW_NORMAL &&
                    eval_consume_jump(env, 1) != toad_FLOW_CONTINUE) break;
                if (!eval_condition(node->data.do_while.condition, env)) break;

                if (env && !eval_loop_tick(env)) break;
            }
            return last_val;
        }
        case TOAD_NODE_NULL: {
            toad_value_t null_val;
            memset(&null_val, 0, sizeof(null_val));
            null_val.type = TOAD_VAL_NULL;
            return null_val;
        }
        case TOAD_NODE_FOR_IN:
            return eval_for_in(node, env);

        case TOAD_NODE_THROW: {
            toad_value_t thrown = zero;
            if (node->data.throw_stmt.value) {
                thrown = toad_eval(node->data.throw_stmt.value, env);
                if (env && (env->aborted || env->flow != toad_FLOW_NORMAL)) return thrown;
            }
            if (env) {
                env->flow = toad_FLOW_THROW;
                env->error_value = thrown;
                return zero; /* error_value owns the payload until catch or propagation */
            }
            return thrown;
        }

        case TOAD_NODE_TRY_CATCH: {
            toad_value_t result = toad_eval(node->data.try_catch.try_body, env);
            if (!env || env->aborted) return result;
            if (env->flow == toad_FLOW_THROW && node->data.try_catch.catch_body) {
                env->flow = toad_FLOW_NORMAL;
                toad_env_t child;
                eval_begin_scope(&child, env);
                if (node->data.try_catch.catch_var)
                    toad_env_set_local(&child, node->data.try_catch.catch_var, env->error_value);
                toad_value_destroy(&env->error_value);
                toad_value_destroy(&result);
                env->error_msg[0] = '\0';
                env->error_line = env->error_column = 0;
                toad_value_t caught = toad_eval(node->data.try_catch.catch_body, &child);
                result = eval_end_scope(env, &child, caught);
            }
            if (node->data.try_catch.finally_body && !env->aborted)
                return eval_finally(node->data.try_catch.finally_body, env, result);
            return result;
        }

        case TOAD_NODE_FUNCTION_EXPRESSION: {
            /* Create a function value that captures the current environment */
            toad_value_t val = {0};
            val.type = TOAD_VAL_FUNCTION;
            toad_env_t *scope = toad_capture_function(env, node);
            if (!scope) return throw_error(env, node, "failed to capture closure");
            toad_node_t *definition = toad_node_copy(node, &scope->arena);
            if (!definition || !definition->data.func_def.body)
                return throw_error(env, node, "failed to copy closure definition");
            val.data.function.arg_params = definition->data.func_def.arg_params;
            val.data.function.body = definition->data.func_def.body;
            val.data.function.closure_env = scope;
            val.data.function.owner_class = NULL;
            toad_func_set_meta(&val, definition->data.func_def.arg_count,
                               TOAD_ACCESS_PUBLIC, 0);
            return val;
        }

        case TOAD_NODE_SWITCH: {
            const toad_node_t *body = eval_switch_body(node, env);
            toad_value_t result = body ? toad_eval(body, env) : zero;
            if (env && eval_is_jump(env->flow)) eval_consume_jump(env, 0);
            return result;
        }

        // ====================================================================
        // OOP (Object-Oriented Programming) Node Evaluation
        // ====================================================================
        default:
            return zero;
    }
}

static TOAD_EVAL_NOINLINE toad_value_t eval_class_node(const toad_node_t *node, toad_env_t *env) {
    toad_value_t zero = toad_val_num(0.0);
    switch (node->type) {
        case TOAD_NODE_CLASS_DEF: {
            return eval_class_def_node(node, env);
        }

        case TOAD_NODE_THIS: {
            // 'this' keyword - lookup in environment
            if (env && env->current_method_is_static) {
                return throw_error(env, node, "this is only valid inside instance methods or constructors");
            }

            toad_value_t this_val = toad_env_get(env, "this");
            if (this_val.type != TOAD_VAL_INSTANCE && !toad_value_is_object_like(&this_val))
                return throw_error(env, node, "this is only valid inside instance methods or constructors");
            return this_val;
        }

        case TOAD_NODE_SUPER: {
            // super() or super.method
            toad_class_t *owner_class = eval_current_class(env);
            if (env && env->current_method_is_static) {
                if (!owner_class) {
                    return throw_error(env, node, "super is only valid inside class methods");
                }

                toad_class_t *parent = owner_class->prototype;
                if (!parent) {
                    return throw_error(env, node, "Class '%s' has no parent class",
                                       owner_class->name ? owner_class->name : "<unknown>");
                }

                if (node->data.super_expr.member == NULL) {
                    return throw_error(env, node, "super() is only valid inside instance constructors");
                }

                const toad_property_t *property =
                    toad_class_property(parent, node->data.super_expr.member, 1);
                if (property) {
                    toad_value_t value = toad_read_property(property, NULL, env, node);
                    if (!node->data.super_expr.is_call) return value;
                    return eval_property_call(node, env, node->data.super_expr.member, value,
                                              node->data.super_expr.args, node->data.super_expr.arg_count);
                }
                if (node->data.super_expr.is_call) {
                    size_t actual_count = 0;
                    toad_value_t buffer[TOAD_INLINE_ARGS];
                    toad_value_t *args = eval_call_args(node->data.super_expr.args,
                                                            node->data.super_expr.arg_count,
                                                            env, &actual_count, buffer);
                    if (env->flow != toad_FLOW_NORMAL || env->aborted) {
                        toad_values_destroy(args, actual_count);
                        if (args != buffer) free(args);
                        return zero;
                    }

                    toad_func_t *method = toad_class_lookup_method_typed(
                        parent, node->data.super_expr.member, 1, actual_count, args);
                    if (!method) {
                        toad_values_destroy(args, actual_count);
                        if (args != buffer) free(args);
                        return throw_error(env, node, "Parent class has no static method '%s'",
                                           node->data.super_expr.member);
                    }
                    if (!can_access_method(env, method, node)) {
                        toad_values_destroy(args, actual_count);
                        if (args != buffer) free(args);
                        return throw_method_access_error(env, node,
                                                         node->data.super_expr.member,
                                                         method);
                    }

                    toad_value_t result = eval_script_function(method, actual_count, args, env, env);
                    toad_values_destroy(args, actual_count);
                    if (args != buffer) free(args);
                    return result;
                }

                toad_value_t static_field;
                if (toad_class_get_static_field(parent, node->data.super_expr.member,
                                                  &static_field)) {
                    toad_class_t *field_owner = NULL;
                    int access = toad_class_get_static_field_access(
                        parent, node->data.super_expr.member, &field_owner);
                    if (!can_access_declared_field(env, field_owner, access, node,
                                                   node->data.super_expr.member)) {
                        return throw_field_access_error(env, node,
                                                        node->data.super_expr.member,
                                                        access);
                    }
                    return static_field;
                }

                toad_func_t *method =
                    toad_class_lookup_method(parent, node->data.super_expr.member, 1);
                if (!method) {
                    return throw_error(env, node, "Parent class has no static field or method '%s'",
                                       node->data.super_expr.member);
                }
                if (!can_access_method(env, method, node)) {
                    return throw_method_access_error(env, node, node->data.super_expr.member,
                                                     method);
                }

                return eval_static_method_value(method);
            }

            // Get 'this' from environment
            toad_value_t this_val = zero;
            int found_this = toad_fast_lookup(env, node, "this", &this_val);
            if (found_this <= 0 || this_val.type != TOAD_VAL_INSTANCE) {
                return throw_error(env, node, "super is only valid inside instance methods or constructors");
            }

            toad_instance_t *instance = this_val.data.instance_val.instance;
            toad_class_t *parent = owner_class ? owner_class->prototype : instance->klass->prototype;
            if (!parent) {
                const char *owner_name = owner_class ? owner_class->name : instance->klass->name;
                return throw_error(env, node, "Class '%s' has no parent class",
                                   owner_name ? owner_name : "<unknown>");
            }

            if (node->data.super_expr.member == NULL) {
                if (!env || !env->current_method_is_constructor) {
                    return throw_error(env, node, "super() is only valid inside instance constructors");
                }

                size_t actual_count = 0;
                toad_value_t buffer[TOAD_INLINE_ARGS];
                toad_value_t *args = eval_call_args(node->data.super_expr.args,
                                                        node->data.super_expr.arg_count,
                                                        env, &actual_count, buffer);
                if (env->flow != toad_FLOW_NORMAL || env->aborted) {
                    toad_values_destroy(args, actual_count);
                    if (args != buffer) free(args);
                    return zero;
                }

                toad_func_t *constructor =
                    eval_find_constructor_typed(parent, actual_count, args);
                if (!constructor) {
                    toad_values_destroy(args, actual_count);
                    if (args != buffer) free(args);
                    return zero;
                }

                toad_value_t result =
                    eval_instance_script_method(instance, constructor, actual_count, args, env);
                toad_values_destroy(args, actual_count);
                if (args != buffer) free(args);
                return result;
            } else {
                const toad_property_t *property =
                    toad_class_property(parent, node->data.super_expr.member, 0);
                if (property) {
                    toad_value_t value = toad_read_property(property, instance, env, node);
                    if (!node->data.super_expr.is_call) return value;
                    return eval_property_call(node, env, node->data.super_expr.member, value,
                                              node->data.super_expr.args, node->data.super_expr.arg_count);
                }
                if (node->data.super_expr.is_call) {
                    size_t actual_count = 0;
                    toad_value_t buffer[TOAD_INLINE_ARGS];
                    toad_value_t *args = eval_call_args(node->data.super_expr.args,
                                                            node->data.super_expr.arg_count,
                                                            env, &actual_count, buffer);
                    if (env->flow != toad_FLOW_NORMAL || env->aborted) {
                        toad_values_destroy(args, actual_count);
                        if (args != buffer) free(args);
                        return zero;
                    }

                    // super.method(...) - lookup method in parent class
                    toad_func_t *method = toad_class_lookup_method_typed(
                        parent, node->data.super_expr.member, 0, actual_count, args);
                    if (!method) {
                        toad_values_destroy(args, actual_count);
                        if (args != buffer) free(args);
                        return throw_error(env, node, "Parent class has no method '%s'",
                                           node->data.super_expr.member);
                    }
                    if (!can_access_method(env, method, node)) {
                        toad_values_destroy(args, actual_count);
                        if (args != buffer) free(args);
                        return throw_method_access_error(env, node,
                                                         node->data.super_expr.member,
                                                         method);
                    }

                    toad_value_t result = eval_instance_script_method(instance, method, actual_count, args, env);
                    toad_values_destroy(args, actual_count);
                    if (args != buffer) free(args);
                    return result;
                }

                // super.method - lookup method in parent class
                toad_func_t *method = toad_class_lookup_method(parent, node->data.super_expr.member, 0);
                if (method) {
                    if (!can_access_method(env, method, node)) {
                        return throw_method_access_error(env, node,
                                                         node->data.super_expr.member,
                                                         method);
                    }
                    // Return bound method
                    return toad_val_bound_method(instance, method);
                }

                toad_value_t field_value;
                if (toad_instance_get_field(instance, node->data.super_expr.member, &field_value)) {
                    toad_class_t *field_owner = NULL;
                    int access = toad_class_get_instance_field_access(
                        parent, node->data.super_expr.member, &field_owner);
                    if (!can_access_declared_field(env, field_owner, access, node,
                                                   node->data.super_expr.member)) {
                        return throw_field_access_error(env, node,
                                                        node->data.super_expr.member,
                                                        access);
                    }
                    return field_value;
                }

                return throw_error(env, node, "Parent class has no method or instance field '%s'",
                                   node->data.super_expr.member);
            }
        }

        case TOAD_NODE_INSTANCEOF: {
            toad_value_t obj = toad_eval(node->data.instanceof_expr.object, env);
            if (env->flow != toad_FLOW_NORMAL || env->aborted) return obj;
            if (obj.type != TOAD_VAL_INSTANCE) {
                toad_value_destroy(&obj);
                return toad_val_bool(0);
            }
            toad_value_t class_value = node->data.instanceof_expr.class_expr
                ? toad_eval(node->data.instanceof_expr.class_expr, env)
                : toad_env_get(env, node->data.instanceof_expr.class_name);
            int is_instance = env->flow == toad_FLOW_NORMAL && !env->aborted &&
                class_value.type == TOAD_VAL_CLASS &&
                toad_instance_of(obj.data.instance_val.instance, class_value.data.class_val.klass);
            toad_value_destroy(&obj);
            toad_value_destroy(&class_value);
            return toad_val_bool(is_instance);
        }
        default:
            return zero;
    }
}
