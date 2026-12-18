/**
 * @file eval.c
 * @brief core evaluation engine for engine AST
 */

#include <toad/engine.h>
#include "internal.h"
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

static int eval_value_truthy(toad_value_t value) {
    if (value.type == TOAD_VAL_BOOL) return value.data.boolean != 0;
    if (value.type == TOAD_VAL_INTEGER) return value.data.integer != 0;
    if (value.type == TOAD_VAL_NUMBER) return fabs(value.data.number) > 1e-9;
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
    if (value.type == TOAD_VAL_FUNCTION || value.type == TOAD_VAL_CLASS ||
        value.type == TOAD_VAL_INSTANCE || value.type == TOAD_VAL_BOUND_METHOD)
        return 1;
    return 0;
}

static int eval_value_is_owned_container(toad_value_t value) {
    return value.ownership == TOAD_VALUE_OWNED &&
           (value.type == TOAD_VAL_MAP || value.type == TOAD_VAL_OBJECT ||
            value.type == TOAD_VAL_LIST || value.type == TOAD_VAL_SET);
}

static toad_value_t eval_promote_string(tstr text, const toad_node_t *node,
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

static int eval_value_text(toad_value_t value, char *buf, size_t buf_size,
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
        time_t ts = datetime_to_time(&value.data.datetime);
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
        if (value.data.enum_val.symbol.data && value.data.enum_val.symbol.len > 0) {
            *out_data = value.data.enum_val.symbol.data;
            *out_len = value.data.enum_val.symbol.len;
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

static int eval_loop_tick(toad_env_t *env) {
    if (!env) return 1;
    if (env->safe_point) return eval_safe_point(env, TOAD_SAFE_POINT_LOOP, 1);
    env->curr_loop_iterations++;
    if (env->curr_loop_iterations > env->max_loop_iterations) {
        env->aborted = 1;
        return 0;
    }
    return 1;
}

static int append_template_value(tstr *result, toad_value_t value) {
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
             node->type == TOAD_NODE_MEMBER_CALL || node->type == TOAD_NODE_FUNCTION_CALL)) {
            int handled = 0;
            toad_value_t fast = env->try_fast_expr(node, env, &handled);
            if (handled) return fast;
        }

        if (env->safe_point) {
            if (!eval_safe_point(env, TOAD_SAFE_POINT_STEP, 1)) return zero;
        } else {
            // Node Count Limit
            env->curr_nodes++;
            if (env->curr_nodes > env->max_nodes) {
                env->aborted = 1;
                return zero;
            }
        }
    }

    switch (node->type) {
        case TOAD_NODE_NUMBER:
            return toad_val_num(node->data.number);
        case TOAD_NODE_INTEGER:
            return toad_val_int(node->data.integer);
        case TOAD_NODE_STRING:
            return toad_val_str(node->data.string.value);
        case TOAD_NODE_TEMPLATE_STRING:
            return eval_template(node, env);
        case TOAD_NODE_VARIABLE: {
            const char *name = node->data.variable.name;
            toad_value_t value = toad_env_get(env, name);
            if (env && name && !toad_env_has(env, name)) {
                toad_env_t *curr = env;
                int followed_root = 0;
                while (curr) {
                    for (toad_func_t *f = curr->funcs; f; f = f->next) {
                        if (f->is_script && f->name && strcmp(f->name, name) == 0 &&
                            f->data.script.body) {
                            toad_value_t fn = {0};
                            fn.type = TOAD_VAL_FUNCTION;
                            fn.data.function.arg_params = f->data.script.arg_params;
                            fn.data.function.arg_count = f->data.script.arg_count;
                            fn.data.function.body = f->data.script.body;
                            fn.data.function.closure_env = f->closure_env;
                            if (f->closure_env) toad_env_retain(f->closure_env);
                            fn.data.function.owner_class = f->owner_class;
                            fn.data.function.is_static_method = 0;
                            fn.data.function.access_level = f->access_level;
                            return fn;
                        }
                    }
                    if (curr->parent) {
                        curr = curr->parent;
                    } else if (!followed_root && curr->closure_root &&
                               curr->closure_root != curr) {
                        followed_root = 1;
                        curr = curr->closure_root;
                    } else {
                        curr = NULL;
                    }
                }
            }
            return value;
        }
        case TOAD_NODE_SPREAD:
            return toad_eval(node->data.spread.child, env);
        case TOAD_NODE_DESTRUCTURING_ASSIGNMENT: {
            toad_value_t rhs = toad_eval(node->data.destructuring.value, env);
            eval_destructure(node->data.destructuring.targets, rhs, env, node->data.destructuring.is_constant);
            return rhs;
        }
        case TOAD_NODE_ASSIGNMENT: {
            toad_value_t val = toad_eval(node->data.assignment.value, env);
            toad_env_set(env, node->data.assignment.name, val);
            if (eval_value_is_owned_container(val)) toad_value_destroy(&val);
            return toad_env_get(env, node->data.assignment.name);
        }
        case TOAD_NODE_CONSTANT_DECL: {
            toad_value_t val = toad_eval(node->data.assignment.value, env);
            toad_env_set_constant(env, node->data.assignment.name, val);
            if (eval_value_is_owned_container(val)) toad_value_destroy(&val);
            return toad_env_get(env, node->data.assignment.name);
        }
        case TOAD_NODE_IF: {
            toad_value_t cond_val = toad_eval(node->data.if_stmt.condition, env);
            if (env && env->flow != toad_FLOW_NORMAL) return zero;

            if (eval_value_truthy(cond_val)) {
                if (node->data.if_stmt.if_branch) return toad_eval(node->data.if_stmt.if_branch, env);
            } else {
                if (node->data.if_stmt.else_branch) return toad_eval(node->data.if_stmt.else_branch, env);
            }
            return zero;
        }
        case TOAD_NODE_WHILE: {
            toad_value_t last_val = zero;
            while (1) {
                if (env && env->flow != toad_FLOW_NORMAL && env->flow != toad_FLOW_CONTINUE) break;
                if (env && env->flow == toad_FLOW_CONTINUE) env->flow = toad_FLOW_NORMAL;

                toad_value_t cond_val = toad_eval(node->data.while_loop.condition, env);
                if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) break;

                if (!eval_value_truthy(cond_val)) break;

                if (env && !eval_loop_tick(env)) break;

                last_val = toad_eval(node->data.while_loop.body, env);
                if (env && env->flow == toad_FLOW_BREAK) {
                    env->flow = toad_FLOW_NORMAL;
                    break;
                }
                if (env && env->flow == toad_FLOW_RETURN) break;
            }
            return last_val;
        }
        case TOAD_NODE_FOR: {
            if (node->data.for_loop.init) toad_eval(node->data.for_loop.init, env);
            if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) return zero;

            toad_value_t last_val = zero;
            while (1) {
                if (node->data.for_loop.condition) {
                    toad_value_t cond_val = toad_eval(node->data.for_loop.condition, env);
                    if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) break;
                    if (!eval_value_truthy(cond_val)) break;
                }

                if (env && !eval_loop_tick(env)) break;

                last_val = toad_eval(node->data.for_loop.body, env);
                if (env && env->flow == toad_FLOW_BREAK) {
                    env->flow = toad_FLOW_NORMAL;
                    break;
                }
                if (env && env->flow == toad_FLOW_RETURN) break;
                if (env && env->flow == toad_FLOW_CONTINUE) env->flow = toad_FLOW_NORMAL;
                if (env && env->flow != toad_FLOW_NORMAL) break;

                if (node->data.for_loop.post) {
                    toad_eval(node->data.for_loop.post, env);
                    if (env && (env->flow != toad_FLOW_NORMAL && env->flow != toad_FLOW_CONTINUE)) break;
                    if (env && env->flow == toad_FLOW_CONTINUE) env->flow = toad_FLOW_NORMAL;
                }
            }
            return last_val;
        }
        case TOAD_NODE_BLOCK: {
            toad_value_t last_val = zero;
            for (size_t i = 0; i < node->data.block.count; ++i) {
                last_val = toad_eval(node->data.block.statements[i], env);
                if (env && env->flow != toad_FLOW_NORMAL) break;
                if (env && env->aborted) break;
            }
            return last_val;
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
                } else if (node->data.flow.type == toad_TOKEN_BREAK) {
                    env->flow = toad_FLOW_BREAK;
                } else if (node->data.flow.type == toad_TOKEN_CONTINUE) {
                    env->flow = toad_FLOW_CONTINUE;
                }
            }
            return zero;
        }
        case TOAD_NODE_BINARY_OP: {
            if (node->data.binary.left == NULL) {
                toad_value_t operand = toad_eval(node->data.binary.right, env);
                if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) return zero;
                if (node->data.binary.op == toad_TOKEN_NOT)
                    return toad_val_num(eval_value_truthy(operand) ? 0.0 : 1.0);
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
            toad_value_t l_val = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
            if (node->data.binary.left) {
                l_val = toad_eval(node->data.binary.left, env);
                if (env && env->flow != toad_FLOW_NORMAL) return zero;
            }

            /* Nullish coalescing is null-only, value-preserving, and short-circuiting.
             * Do not evaluate the right-hand side when the left value is non-null. */
            if (node->data.binary.op == toad_TOKEN_NULLISH &&
                l_val.type != TOAD_VAL_NULL) {
                return l_val;
            }

            if (node->data.binary.op == toad_TOKEN_AND) {
                if (!eval_value_truthy(l_val)) return toad_val_num(0.0);
                toad_value_t r_val = toad_eval(node->data.binary.right, env);
                if (env && env->flow != toad_FLOW_NORMAL) return zero;
                return toad_val_num(eval_value_truthy(r_val) ? 1.0 : 0.0);
            }
            if (node->data.binary.op == toad_TOKEN_OR) {
                if (eval_value_truthy(l_val)) return toad_val_num(1.0);
                toad_value_t r_val = toad_eval(node->data.binary.right, env);
                if (env && env->flow != toad_FLOW_NORMAL) return zero;
                return toad_val_num(eval_value_truthy(r_val) ? 1.0 : 0.0);
            }

            toad_value_t r_val = toad_eval(node->data.binary.right, env);
            if (env && env->flow != toad_FLOW_NORMAL) return zero;
            if (node->data.binary.op == toad_TOKEN_NULLISH) return r_val;

            /* Arithmetic and ordering coerce null to zero; equality keeps the
             * explicit null type rules below, and string concatenation renders
             * null through the text conversion path. */
            if ((l_val.type == TOAD_VAL_NULL || r_val.type == TOAD_VAL_NULL) &&
                node->data.binary.op != toad_TOKEN_EQ &&
                node->data.binary.op != toad_TOKEN_NE &&
                !(node->data.binary.op == toad_TOKEN_PLUS &&
                  (l_val.type == TOAD_VAL_STRING || r_val.type == TOAD_VAL_STRING))) {
                if (l_val.type == TOAD_VAL_NULL) l_val = toad_val_num(0.0);
                if (r_val.type == TOAD_VAL_NULL) r_val = toad_val_num(0.0);
            }

            // INTEGER + INTEGER → INTEGER
            if (l_val.type == TOAD_VAL_INTEGER && r_val.type == TOAD_VAL_INTEGER) {
                int64_t l = l_val.data.integer;
                int64_t r = r_val.data.integer;
                switch (node->data.binary.op) {
                    case toad_TOKEN_PLUS:     return toad_val_int(l + r);
                    case toad_TOKEN_MINUS:    return toad_val_int(l - r);
                    case toad_TOKEN_MULTIPLY: return toad_val_int(l * r);
                    case toad_TOKEN_DIVIDE:
                        if (r == 0) return throw_error(env, node, "Division by zero");
                        if (l % r == 0) return toad_val_int(l / r);
                        return toad_val_num((double)l / (double)r);
                    case toad_TOKEN_MOD:
                        if (r == 0) return throw_error(env, node, "Modulo by zero");
                        return toad_val_int(l % r);
                    case toad_TOKEN_POWER:    return toad_val_num(pow((double)l, (double)r));
                    case toad_TOKEN_EQ:       return toad_val_int(l == r);
                    case toad_TOKEN_NE:       return toad_val_int(l != r);
                    case toad_TOKEN_LT:       return toad_val_int(l < r);
                    case toad_TOKEN_LE:       return toad_val_int(l <= r);
                    case toad_TOKEN_GT:       return toad_val_int(l > r);
                    case toad_TOKEN_GE:       return toad_val_int(l >= r);
                    case toad_TOKEN_AND:      return toad_val_int(l && r);
                    case toad_TOKEN_OR:       return toad_val_int(l || r);
                }
            }

            // (INTEGER | NUMBER | BOOL) + (INTEGER | NUMBER | BOOL) -> NUMBER
            if ((l_val.type == TOAD_VAL_INTEGER || l_val.type == TOAD_VAL_NUMBER ||
                 l_val.type == TOAD_VAL_BOOL) &&
                (r_val.type == TOAD_VAL_INTEGER || r_val.type == TOAD_VAL_NUMBER ||
                 r_val.type == TOAD_VAL_BOOL)) {
                double l = val_to_double(l_val);
                double r = val_to_double(r_val);
                switch (node->data.binary.op) {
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
                    case toad_TOKEN_EQ:       return toad_val_num(fabs(l - r) < 1e-9);
                    case toad_TOKEN_NE:       return toad_val_num(fabs(l - r) >= 1e-9);
                    case toad_TOKEN_LT:       return toad_val_num(l < r);
                    case toad_TOKEN_LE:       return toad_val_num(l <= r);
                    case toad_TOKEN_GT:       return toad_val_num(l > r);
                    case toad_TOKEN_GE:       return toad_val_num(l >= r);
                    case toad_TOKEN_AND:      return toad_val_num(fabs(l) > 1e-9 && fabs(r) > 1e-9);
                    case toad_TOKEN_OR:       return toad_val_num(fabs(l) > 1e-9 || fabs(r) > 1e-9);
                }
            }

            // STRING + ANY → STRING (concatenation)
            if (node->data.binary.op == toad_TOKEN_PLUS &&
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
                toad_value_destroy(&l_val);
                toad_value_destroy(&r_val);
                return result;
            }

            // STRING == STRING
            if (l_val.type == TOAD_VAL_STRING && r_val.type == TOAD_VAL_STRING) {
                if (node->data.binary.op == toad_TOKEN_EQ) {
                    return toad_val_num(vstr_eq(l_val.data.string, r_val.data.string) ? 1.0 : 0.0);
                }
                if (node->data.binary.op == toad_TOKEN_NE) {
                    return toad_val_num(!vstr_eq(l_val.data.string, r_val.data.string) ? 1.0 : 0.0);
                }
            }

            if (l_val.type == TOAD_VAL_BOOL && r_val.type == TOAD_VAL_BOOL) {
                if (node->data.binary.op == toad_TOKEN_EQ)
                    return toad_val_num(l_val.data.boolean == r_val.data.boolean ? 1.0 : 0.0);
                if (node->data.binary.op == toad_TOKEN_NE)
                    return toad_val_num(l_val.data.boolean != r_val.data.boolean ? 1.0 : 0.0);
            }

            if (l_val.type == TOAD_VAL_BYTES && r_val.type == TOAD_VAL_BYTES) {
                int equal = l_val.data.bytes.len == r_val.data.bytes.len &&
                            (l_val.data.bytes.len == 0 ||
                             memcmp(l_val.data.bytes.data, r_val.data.bytes.data,
                                    l_val.data.bytes.len) == 0);
                if (node->data.binary.op == toad_TOKEN_EQ) return toad_val_num(equal ? 1.0 : 0.0);
                if (node->data.binary.op == toad_TOKEN_NE) return toad_val_num(!equal ? 1.0 : 0.0);
            }

            if (l_val.type == TOAD_VAL_UUID && r_val.type == TOAD_VAL_UUID) {
                int equal = memcmp(l_val.data.uuid, r_val.data.uuid,
                                   sizeof(l_val.data.uuid)) == 0;
                if (node->data.binary.op == toad_TOKEN_EQ) return toad_val_num(equal ? 1.0 : 0.0);
                if (node->data.binary.op == toad_TOKEN_NE) return toad_val_num(!equal ? 1.0 : 0.0);
            }

            if (l_val.type == TOAD_VAL_DATETIME && r_val.type == TOAD_VAL_DATETIME) {
                int equal = memcmp(&l_val.data.datetime, &r_val.data.datetime,
                                   sizeof(l_val.data.datetime)) == 0;
                if (node->data.binary.op == toad_TOKEN_EQ) return toad_val_num(equal ? 1.0 : 0.0);
                if (node->data.binary.op == toad_TOKEN_NE) return toad_val_num(!equal ? 1.0 : 0.0);
            }

            if (l_val.type == TOAD_VAL_OFFSET_DATETIME &&
                r_val.type == TOAD_VAL_OFFSET_DATETIME) {
                int equal = l_val.data.offset_datetime.offset_minutes ==
                                r_val.data.offset_datetime.offset_minutes &&
                            memcmp(&l_val.data.offset_datetime.datetime,
                                   &r_val.data.offset_datetime.datetime,
                                   sizeof(l_val.data.offset_datetime.datetime)) == 0;
                if (node->data.binary.op == toad_TOKEN_EQ) return toad_val_num(equal ? 1.0 : 0.0);
                if (node->data.binary.op == toad_TOKEN_NE) return toad_val_num(!equal ? 1.0 : 0.0);
            }

            if (l_val.type == TOAD_VAL_DATE && r_val.type == TOAD_VAL_DATE) {
                int equal = l_val.data.date.year == r_val.data.date.year &&
                            l_val.data.date.month == r_val.data.date.month &&
                            l_val.data.date.day == r_val.data.date.day;
                if (node->data.binary.op == toad_TOKEN_EQ) return toad_val_num(equal ? 1.0 : 0.0);
                if (node->data.binary.op == toad_TOKEN_NE) return toad_val_num(!equal ? 1.0 : 0.0);
            }

            if (l_val.type == TOAD_VAL_TIME && r_val.type == TOAD_VAL_TIME) {
                int equal = l_val.data.time.hour == r_val.data.time.hour &&
                            l_val.data.time.minute == r_val.data.time.minute &&
                            l_val.data.time.second == r_val.data.time.second &&
                            l_val.data.time.millisecond == r_val.data.time.millisecond;
                if (node->data.binary.op == toad_TOKEN_EQ) return toad_val_num(equal ? 1.0 : 0.0);
                if (node->data.binary.op == toad_TOKEN_NE) return toad_val_num(!equal ? 1.0 : 0.0);
            }

            if (l_val.type == TOAD_VAL_DURATION && r_val.type == TOAD_VAL_DURATION) {
                int equal = l_val.data.duration_ms == r_val.data.duration_ms;
                if (node->data.binary.op == toad_TOKEN_EQ) return toad_val_num(equal ? 1.0 : 0.0);
                if (node->data.binary.op == toad_TOKEN_NE) return toad_val_num(!equal ? 1.0 : 0.0);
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
                if (node->data.binary.op == toad_TOKEN_EQ) return toad_val_num(equal ? 1.0 : 0.0);
                if (node->data.binary.op == toad_TOKEN_NE) return toad_val_num(!equal ? 1.0 : 0.0);
            }

            if (l_val.type == TOAD_VAL_BIGINT && r_val.type == TOAD_VAL_BIGINT) {
                int equal = vstr_eq(l_val.data.bigint.text, r_val.data.bigint.text);
                if (node->data.binary.op == toad_TOKEN_EQ) return toad_val_num(equal ? 1.0 : 0.0);
                if (node->data.binary.op == toad_TOKEN_NE) return toad_val_num(!equal ? 1.0 : 0.0);
            }

            if (l_val.type == TOAD_VAL_MONEY && r_val.type == TOAD_VAL_MONEY) {
                int equal = l_val.data.money.amount.mantissa == r_val.data.money.amount.mantissa &&
                            l_val.data.money.amount.scale == r_val.data.money.amount.scale &&
                            memcmp(l_val.data.money.currency, r_val.data.money.currency, 4) == 0;
                if (node->data.binary.op == toad_TOKEN_EQ) return toad_val_num(equal ? 1.0 : 0.0);
                if (node->data.binary.op == toad_TOKEN_NE) return toad_val_num(!equal ? 1.0 : 0.0);
            }

            if ((l_val.type == TOAD_VAL_ENUM || l_val.type == TOAD_VAL_FLAGS) &&
                l_val.type == r_val.type) {
                int equal = l_val.data.enum_val.value == r_val.data.enum_val.value &&
                            vstr_eq(l_val.data.enum_val.type_name, r_val.data.enum_val.type_name);
                if (node->data.binary.op == toad_TOKEN_EQ) return toad_val_num(equal ? 1.0 : 0.0);
                if (node->data.binary.op == toad_TOKEN_NE) return toad_val_num(!equal ? 1.0 : 0.0);
            }

            // NULL == NULL
            if (l_val.type == TOAD_VAL_NULL && r_val.type == TOAD_VAL_NULL) {
                if (node->data.binary.op == toad_TOKEN_EQ) return toad_val_num(1.0);
                if (node->data.binary.op == toad_TOKEN_NE) return toad_val_num(0.0);
            }

            // NULL == ANY (not NULL) → false
            if ((l_val.type == TOAD_VAL_NULL || r_val.type == TOAD_VAL_NULL) &&
                (node->data.binary.op == toad_TOKEN_EQ || node->data.binary.op == toad_TOKEN_NE)) {
                return toad_val_num(node->data.binary.op == toad_TOKEN_NE ? 1.0 : 0.0);
            }

            // Type error: unsupported operation
            const char *op_name = "unknown";
            switch (node->data.binary.op) {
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
        case TOAD_NODE_FUNCTION_CALL: {
            if (!node->data.function.name) return zero;

            toad_value_t callee = toad_env_get(env, node->data.function.name);
            if (callee.type == TOAD_VAL_CLASS) {
                return eval_class_value_instantiation(callee.data.class_val.klass,
                                                      node->data.function.name,
                                                      node->data.function.args,
                                                      node->data.function.arg_count,
                                                      env);
            }

            // Regular function call
            size_t actual_count = 0;
            toad_value_t *args = eval_expand_args(node->data.function.args, node->data.function.arg_count, env, &actual_count);
            if (!args && actual_count == 0) return zero;
            if (callee.type == TOAD_VAL_BOUND_METHOD) {
                toad_value_t result = eval_instance_script_method(
                    callee.data.bound_method_val.instance,
                    callee.data.bound_method_val.method,
                    actual_count, args, env);
                toad_values_destroy(args, actual_count);
                free(args);
                return result;
            }
            if (callee.type == TOAD_VAL_FUNCTION && callee.data.function.body) {
                toad_value_t result =
                    toad_call_function_value(callee, actual_count, args, env);
                toad_values_destroy(args, actual_count);
                free(args);
                return result;
            }

            toad_value_t result = toad_call_internal(node->data.function.name, actual_count, args, env);
            toad_values_destroy(args, actual_count);
            free(args);
            return result;
        }
        case TOAD_NODE_NEW:
            return eval_class_instantiation(node->data.new_expr.class_name,
                                            node->data.new_expr.args,
                                            node->data.new_expr.arg_count,
                                            env);
        case TOAD_NODE_FUNCTION_DEFINITION: {
            const char *name = node->data.func_def.name;
            if (!name) return zero;

            toad_func_t *curr = env->funcs;
            while (curr) {
                if (curr->name && strcmp(curr->name, name) == 0) break;
                curr = curr->next;
            }
            if (!curr) {
                curr = (toad_func_t*)calloc(1, sizeof(toad_func_t));
                curr->name = strdup(name);
                curr->next = env->funcs;
                env->funcs = curr;
            }
            env->structure_epoch++;
            curr->is_script = 1;
            curr->access_level = TOAD_ACCESS_PUBLIC;
            curr->data.script.arg_count = node->data.func_def.arg_count;
            if (curr->data.script.arg_count > 0) {
                curr->data.script.arg_params = (toad_node_t**)calloc(curr->data.script.arg_count, sizeof(toad_node_t*));
                for (size_t i = 0; i < curr->data.script.arg_count; ++i) {
                    curr->data.script.arg_params[i] = toad_node_copy(node->data.func_def.arg_params[i], &env->arena);
                }
            } else {
                curr->data.script.arg_params = NULL;
            }
            curr->data.script.body = toad_node_copy(node->data.func_def.body, &env->arena);
            return zero;
        }
        case TOAD_NODE_MEMBER_CALL: {
            size_t mc_argc = 0;
            char qualified_name[256];
            const char *qualified_root = NULL;
            toad_value_t *mc_args = eval_expand_args(
                node->data.member_call.args, node->data.member_call.arg_count, env, &mc_argc);
            if (!mc_args && mc_argc == 0) return zero;

            /*
             * Native/plugin functions may use multi-segment qualified IDs
             * such as Image.Codec.Decode. Resolve the pure syntax namespace
             * chain directly only when its root is not a runtime value; real
             * object/map/class receivers keep the normal member semantics.
             */
            if (eval_qualified_member_call_name(
                    node, qualified_name, sizeof(qualified_name),
                    &qualified_root) &&
                qualified_root &&
                !toad_env_has(env, qualified_root) &&
                toad_env_has_func(env, qualified_name)) {
                toad_value_t result =
                    toad_call_internal(qualified_name, mc_argc, mc_args, env);
                toad_values_destroy(mc_args, mc_argc);
                free(mc_args);
                return result;
            }

            mc_ctx_t mc = {
                .method   = node->data.member_call.method,
                .obj      = toad_eval(node->data.member_call.object, env),
                .args     = mc_args,
                .argc     = mc_argc,
                .obj_node = node->data.member_call.object,
                .env      = env,
                .arena    = node->arena,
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
                        mc_result = eval_instance_script_method(instance, method,
                                                                mc_argc, mc_args, env);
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
                        mc_result = eval_script_function(method, mc_argc, mc_args, env, env);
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
            toad_values_destroy(mc_args, mc_argc);
            free(mc_args);
            return mc_result;
        }
        case TOAD_NODE_DO_WHILE: {
            toad_value_t last_val = zero;
            while (1) {
                last_val = toad_eval(node->data.do_while.body, env);
                if (env && env->flow == toad_FLOW_BREAK) {
                    env->flow = toad_FLOW_NORMAL;
                    break;
                }
                if (env && env->flow == toad_FLOW_RETURN) break;
                if (env && env->flow == toad_FLOW_CONTINUE) {
                    env->flow = toad_FLOW_NORMAL;
                }

                toad_value_t cond_val = toad_eval(node->data.do_while.condition, env);
                if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) break;

                if (!eval_value_truthy(cond_val)) break;

                if (env && !eval_loop_tick(env)) break;
            }
            return last_val;
        }
        case TOAD_NODE_VECTOR: {
            size_t actual_count = 0;
            toad_value_t *vals = eval_expand_args(node->data.vector.elements, node->data.vector.count, env, &actual_count);
            if (!vals && actual_count == 0) return zero;
            if (actual_count == 0) {
                toad_value_t empty = zero;
                toad_value_t borrowed_empty = toad_val_vec(NULL, 0);
                free(vals);
                if (toad_value_copy_to_env(borrowed_empty, env, &empty) != 0) return zero;
                return empty;
            }

            vec_t vector_data = {0};
            if (vec_init_bytes(&vector_data, sizeof(double), _Alignof(double),
                               actual_count) != STL_OK) {
                toad_values_destroy(vals, actual_count);
                free(vals);
                return throw_error(env, node, "failed to allocate vector value");
            }
            if (vec_reserve(&vector_data, actual_count) != STL_OK) {
                vec_destroy(&vector_data);
                toad_values_destroy(vals, actual_count);
                free(vals);
                return throw_error(env, node, "failed to allocate vector value");
            }
            for (size_t i = 0; i < actual_count; ++i) {
                double element = val_to_double(vals[i]);
                if (vec_push(&vector_data, &element) != STL_OK) {
                    vec_destroy(&vector_data);
                    toad_values_destroy(vals, actual_count);
                    free(vals);
                    return throw_error(env, node, "failed to build vector value");
                }
            }
            toad_value_t result = zero;
            toad_value_t borrowed = toad_val_vec(
                (double *)vector_data.data, vector_data.size);
            if (toad_value_copy_to_env(borrowed, env, &result) != 0) {
                vec_destroy(&vector_data);
                toad_values_destroy(vals, actual_count);
                free(vals);
                return zero;
            }
            vec_destroy(&vector_data);
            toad_values_destroy(vals, actual_count);
            free(vals);
            return result;
        }
        case TOAD_NODE_INDEX: {
            toad_value_t arr = toad_eval(node->data.index_access.array, env);
            toad_value_t idx_val = toad_eval(node->data.index_access.index, env);

            if (arr.type == TOAD_VAL_VECTOR && (idx_val.type == TOAD_VAL_NUMBER || idx_val.type == TOAD_VAL_INTEGER)) {
                int idx = (idx_val.type == TOAD_VAL_INTEGER) ? (int)idx_val.data.integer : (int)idx_val.data.number;
                if (idx < 0 || idx >= (int)arr.data.vector.size) {
                    return throw_error(env, node, "Array index %d out of bounds [0, %zu)", idx, arr.data.vector.size);
                }
                return toad_val_num(arr.data.vector.data[idx]);
            }
            /* List index: l[i] → any value */
            if ((arr.type == TOAD_VAL_LIST || arr.type == TOAD_VAL_SET) &&
                (idx_val.type == TOAD_VAL_NUMBER || idx_val.type == TOAD_VAL_INTEGER)) {
                int idx = (idx_val.type == TOAD_VAL_INTEGER) ? (int)idx_val.data.integer : (int)idx_val.data.number;
                if (idx < 0 || idx >= (int)arr.data.list.count) {
                    return throw_error(env, node, "List index %d out of bounds [0, %zu)", idx, arr.data.list.count);
                }
                return toad_value_borrow(arr.data.list.items[idx]);
            }
            if (arr.type == TOAD_VAL_TYPED_ARRAY &&
                (idx_val.type == TOAD_VAL_NUMBER || idx_val.type == TOAD_VAL_INTEGER)) {
                int idx = (idx_val.type == TOAD_VAL_INTEGER) ? (int)idx_val.data.integer : (int)idx_val.data.number;
                if (idx < 0 || idx >= (int)arr.data.typed_array.count) {
                    return throw_error(env, node, "Typed array index %d out of bounds [0, %zu)",
                                       idx, arr.data.typed_array.count);
                }
                return toad_typed_array_get_value(arr, (size_t)idx);
            }
            /* Bytes index: b[i] -> byte value */
            if (arr.type == TOAD_VAL_BYTES && (idx_val.type == TOAD_VAL_NUMBER || idx_val.type == TOAD_VAL_INTEGER)) {
                int idx = (idx_val.type == TOAD_VAL_INTEGER) ? (int)idx_val.data.integer : (int)idx_val.data.number;
                if (idx < 0 || idx >= (int)arr.data.bytes.len) {
                    return throw_error(env, node, "Bytes index %d out of bounds [0, %zu)", idx, arr.data.bytes.len);
                }
                return toad_val_int((unsigned char)arr.data.bytes.data[idx]);
            }
            /* Dynamic map index: m["key"] */
            if (toad_value_is_object_like(&arr) && idx_val.type == TOAD_VAL_STRING) {
                return toad_map_get(&arr, idx_val.data.string.data);
            }

            // Type error
            return throw_error(env, node, "Invalid indexing: expected vector[number], list[number], typed_array[number], or map[string], got %s[%s]",
                             type_name(arr.type), type_name(idx_val.type));
        }
        case TOAD_NODE_SLICE: {
            toad_value_t arr = toad_eval(node->data.slice.array, env);
            toad_value_t start_val = toad_eval(node->data.slice.start, env);
            toad_value_t end_val = toad_eval(node->data.slice.end, env);
            if (arr.type != TOAD_VAL_VECTOR ||
                (start_val.type != TOAD_VAL_NUMBER && start_val.type != TOAD_VAL_INTEGER) ||
                (end_val.type != TOAD_VAL_NUMBER && end_val.type != TOAD_VAL_INTEGER)) {
                return throw_error(env, node,
                                   "Invalid slice: expected vector[number:number], got %s[%s:%s]",
                                   type_name(arr.type), type_name(start_val.type), type_name(end_val.type));
            }
            int start = (start_val.type == TOAD_VAL_INTEGER) ? (int)start_val.data.integer : (int)start_val.data.number;
            int end = (end_val.type == TOAD_VAL_INTEGER) ? (int)end_val.data.integer : (int)end_val.data.number;
            if (start < 0) start = 0;
            if (end > (int)arr.data.vector.size) end = (int)arr.data.vector.size;
            if (start > end) return throw_error(env, node, "Invalid slice range [%d:%d]", start, end);
            size_t count = (size_t)(end - start);
            toad_value_t slice = toad_val_vec(
                count ? arr.data.vector.data + start : NULL, count);
            if (env) {
                toad_value_t owned = { .type = TOAD_VAL_NULL };
                if (toad_value_copy_to_env(slice, env, &owned) != 0)
                    return throw_error(env, node, "Out of memory creating slice");
                toad_value_destroy(&arr);
                return owned;
            }
            double *data = (double*)mem_alloc(node->arena, count * sizeof(double));
            if (!data) return throw_error(env, node, "Out of memory creating slice");
            memcpy(data, slice.data.vector.data, count * sizeof(double));
            return toad_val_vec(data, count);
        }
        case TOAD_NODE_MAP_LITERAL: {
            toad_value_t map = toad_val_map();
            for (size_t i = 0; i < node->data.map_literal.count; ++i) {
                if (node->data.map_literal.keys[i] == NULL) {
                    /* Spread operator */
                    toad_value_t other = toad_eval(node->data.map_literal.values[i], env);
                    if (toad_value_is_object_like(&other)) {
                        toad_map_iter_t it = toad_map_iter_begin(&other);
                        const char *k;
                        toad_value_t v;
                        while (toad_map_iter_next(&it, &k, &v)) {
                            if (toad_map_set(&map, k, v) != 0) {
                                toad_value_destroy(&other);
                                toad_value_destroy(&map);
                                return throw_error(env, node, "failed to spread map value");
                            }
                        }
                    }
                    toad_value_destroy(&other);
                } else {
                    toad_value_t val = toad_eval(node->data.map_literal.values[i], env);
                    if (env && env->flow != toad_FLOW_NORMAL) return map;
                    if (toad_map_set(&map, node->data.map_literal.keys[i], val) != 0) {
                        toad_value_destroy(&val);
                        toad_value_destroy(&map);
                        return throw_error(env, node, "failed to store map value");
                    }
                    toad_value_destroy(&val);
                }
            }
            return map;
        }
        case TOAD_NODE_MEMBER_ACCESS: {
            toad_value_t obj = toad_eval(node->data.member_access.object, env);
            const char *member = node->data.member_access.member;
            if (env && env->aborted) return zero;
            if (node->data.member_access.optional && obj.type == TOAD_VAL_NULL) {
                toad_value_t null_val = { .type = TOAD_VAL_NULL };
                return null_val;
            }

            // OOP: Instance field/method access
            if (obj.type == TOAD_VAL_INSTANCE) {
                toad_instance_t *instance = obj.data.instance_val.instance;

                // Try field first
                toad_value_t field_val;
                if (toad_instance_get_field(instance, member, &field_val)) {
                    toad_class_t *field_owner = NULL;
                    int access = toad_class_get_instance_field_access(instance->klass, member,
                                                                        &field_owner);
                    if (!can_access_declared_field(env, field_owner, access,
                                                   node->data.member_access.object, member)) {
                        return throw_field_access_error(env, node, member, access);
                    }
                    return field_val;
                }

                // Try method
                toad_func_t *method = toad_instance_get_method(instance, member);
                if (method) {
                    if (!can_access_method(env, method, node->data.member_access.object)) {
                        return throw_method_access_error(env, node, member, method);
                    }
                    return toad_val_bound_method(instance, method);
                }

                return throw_error(env, node, "Instance has no field or method '%s'", member);
            }

            // OOP: Class static field/method access
            if (obj.type == TOAD_VAL_CLASS) {
                toad_class_t *klass = obj.data.class_val.klass;

                toad_value_t static_field;
                if (toad_class_get_static_field(klass, member, &static_field)) {
                    toad_class_t *field_owner = NULL;
                    int access = toad_class_get_static_field_access(klass, member,
                                                                      &field_owner);
                    if (!can_access_declared_field(env, field_owner, access,
                                                   node->data.member_access.object, member)) {
                        return throw_field_access_error(env, node, member, access);
                    }
                    return static_field;
                }

                toad_func_t *static_method = toad_class_lookup_method(klass, member, 1);
                if (static_method) {
                    if (!can_access_method(env, static_method, node->data.member_access.object)) {
                        return throw_method_access_error(env, node, member, static_method);
                    }
                    // For static methods, we don't bind 'this'
                    toad_value_t func_val = {0};
                    func_val.type = TOAD_VAL_FUNCTION;
                    func_val.data.function.arg_params = static_method->data.script.arg_params;
                    func_val.data.function.arg_count = static_method->data.script.arg_count;
                    func_val.data.function.body = static_method->data.script.body;
                    func_val.data.function.closure_env = static_method->closure_env;
                    toad_env_retain(static_method->closure_env);
                    func_val.data.function.owner_class = static_method->owner_class;
                    func_val.data.function.is_static_method = static_method->is_static_method;
                    func_val.data.function.access_level = static_method->access_level;
                    return func_val;
                }
                return throw_error(env, node, "Class has no static field or method '%s'", member);
            }

            if (toad_value_is_object_like(&obj)) {
                return toad_map_get(&obj, member);
            }
            /* String property access */
            if (obj.type == TOAD_VAL_STRING) {
                if (strcmp(member, "length") == 0) return toad_val_num((double)obj.data.string.len);
            }
            if (obj.type == TOAD_VAL_BYTES) {
                if (strcmp(member, "length") == 0) return toad_val_num((double)obj.data.bytes.len);
            }
            if (obj.type == TOAD_VAL_DATETIME) {
                toad_value_t datetime_member;
                if (toad_datetime_member_get(obj, member, &datetime_member)) return datetime_member;
            }
            if (obj.type == TOAD_VAL_OFFSET_DATETIME) {
                toad_value_t offset_datetime_member;
                if (toad_offset_datetime_member_get(obj, member, &offset_datetime_member))
                    return offset_datetime_member;
            }
            if (obj.type == TOAD_VAL_DATE) {
                toad_value_t date_member;
                if (toad_date_member_get(obj, member, &date_member)) return date_member;
            }
            if (obj.type == TOAD_VAL_TIME) {
                toad_value_t time_member;
                if (toad_time_member_get(obj, member, &time_member)) return time_member;
            }
            if (obj.type == TOAD_VAL_DURATION) {
                toad_value_t duration_member;
                if (toad_duration_member_get(obj, member, &duration_member)) return duration_member;
            }
            if (obj.type == TOAD_VAL_DECIMAL) {
                toad_value_t decimal_member;
                if (toad_decimal_member_get(obj, member, &decimal_member)) return decimal_member;
            }
            if (obj.type == TOAD_VAL_MONEY) {
                toad_value_t money_member;
                if (toad_money_member_get(obj, member, &money_member)) return money_member;
            }
            if (obj.type == TOAD_VAL_ENUM || obj.type == TOAD_VAL_FLAGS) {
                toad_value_t enum_member;
                if (toad_enum_member_get(obj, member, &enum_member)) return enum_member;
            }
            if (obj.type == TOAD_VAL_TYPED_ARRAY) {
                toad_value_t typed_array_member;
                if (toad_typed_array_member_get(obj, member, &typed_array_member))
                    return typed_array_member;
            }
            /* Vector property access */
            if (obj.type == TOAD_VAL_VECTOR) {
                if (strcmp(member, "length") == 0) return toad_val_num((double)obj.data.vector.size);
            }
            return throw_error(env, node, "Member access '%s' is invalid for %s",
                               member ? member : "<null>", type_name(obj.type));
        }
        case TOAD_NODE_MEMBER_SET: {
            toad_node_t *object_node = node->data.member_set.object;
            if (!object_node ||
                (object_node->type != TOAD_NODE_VARIABLE &&
                 object_node->type != TOAD_NODE_THIS &&
                 object_node->type != TOAD_NODE_SUPER)) {
                return throw_error(env, node,
                                   "Member assignment '%s' requires a variable receiver, this, or static super",
                                   node->data.member_set.member ? node->data.member_set.member : "<null>");
            }

            if (object_node->type == TOAD_NODE_SUPER) {
                if (!object_node->data.super_expr.member ||
                    object_node->data.super_expr.is_call ||
                    !env) {
                    return throw_error(env, node,
                                       "super field assignment is only valid inside class methods");
                }

                toad_class_t *owner_class = eval_current_class(env);
                if (!owner_class) {
                    return throw_error(env, node, "super is only valid inside class methods");
                }

                toad_class_t *parent = owner_class->prototype;
                if (!parent) {
                    return throw_error(env, node, "Class '%s' has no parent class",
                                       owner_class->name ? owner_class->name : "<unknown>");
                }

                if (env->current_method_is_static) {
                    toad_class_t *field_owner = NULL;
                    int access = toad_class_get_static_field_access(
                        parent, node->data.member_set.member, &field_owner);
                    if (!can_access_declared_field(env, field_owner, access, object_node,
                                                   node->data.member_set.member)) {
                        return throw_field_access_error(env, node,
                                                        node->data.member_set.member,
                                                        access);
                    }
                    toad_value_t val = toad_eval(node->data.member_set.value, env);
                    if (env && env->flow != toad_FLOW_NORMAL) return zero;
                    {
                        char field_error[256];
                        if (!toad_class_set_static_field_checked(
                                parent, node->data.member_set.member, val,
                                field_error, sizeof(field_error)))
                            return throw_error(env, node, "%s", field_error);
                    }
                    return val;
                }

                toad_value_t this_val = toad_env_get(env, "this");
                if (this_val.type != TOAD_VAL_INSTANCE) {
                    return throw_error(env, node, "super is only valid inside instance methods or constructors");
                }

                toad_value_t val = toad_eval(node->data.member_set.value, env);
                if (env && env->flow != toad_FLOW_NORMAL) return zero;
                toad_class_t *field_owner = NULL;
                int access = toad_class_get_instance_field_access(
                    parent, node->data.member_set.member, &field_owner);
                if (!can_access_declared_field(env, field_owner, access, object_node,
                                               node->data.member_set.member)) {
                    return throw_field_access_error(env, node,
                                                    node->data.member_set.member,
                                                    access);
                }
                {
                    char field_error[256];
                    if (!toad_instance_set_field_checked(
                            this_val.data.instance_val.instance,
                            node->data.member_set.member, val,
                            field_error, sizeof(field_error)))
                        return throw_error(env, node, "%s", field_error);
                }
                return val;
            }

            /* Evaluate the new value only after the receiver shape is accepted. */
            toad_value_t val = toad_eval(node->data.member_set.value, env);
            if (env && env->flow != toad_FLOW_NORMAL) return zero;
            if (object_node->type == TOAD_NODE_VARIABLE) {
                const char *var_name = object_node->data.variable.name;
                /* Get the variable from hash table */
                toad_value_t var_val = toad_env_get(env, var_name);
                if (toad_value_is_object_like(&var_val)) {
                    toad_map_set(&var_val, node->data.member_set.member, val);
                    /* Update the variable in hash table */
                    toad_env_set(env, var_name, var_val);
                    return val;
                }
                // OOP: Instance field assignment
                if (var_val.type == TOAD_VAL_INSTANCE) {
                    toad_instance_t *instance = var_val.data.instance_val.instance;
                    toad_class_t *field_owner = NULL;
                    int access = toad_class_get_instance_field_access(
                        instance->klass, node->data.member_set.member, &field_owner);
                    if (!can_access_declared_field(env, field_owner, access,
                                                   node->data.member_set.object,
                                                   node->data.member_set.member)) {
                        return throw_field_access_error(env, node,
                                                        node->data.member_set.member,
                                                        access);
                    }

                    {
                        char field_error[256];
                        if (!toad_instance_set_field_checked(
                                instance, node->data.member_set.member, val,
                                field_error, sizeof(field_error)))
                            return throw_error(env, node, "%s", field_error);
                    }
                    return val;
                }
                if (var_val.type == TOAD_VAL_CLASS) {
                    toad_class_t *klass = var_val.data.class_val.klass;
                    toad_class_t *field_owner = NULL;
                    int access = toad_class_get_static_field_access(
                        klass, node->data.member_set.member, &field_owner);
                    if (!can_access_declared_field(env, field_owner, access,
                                                   node->data.member_set.object,
                                                   node->data.member_set.member)) {
                        return throw_field_access_error(env, node,
                                                        node->data.member_set.member,
                                                        access);
                    }

                    {
                        char field_error[256];
                        if (!toad_class_set_static_field_checked(
                                klass, node->data.member_set.member, val,
                                field_error, sizeof(field_error)))
                            return throw_error(env, node, "%s", field_error);
                    }
                    return val;
                }
            }

            if (object_node->type == TOAD_NODE_THIS) {
                toad_value_t this_val = toad_eval(object_node, env);
                if (env && env->flow != toad_FLOW_NORMAL) return zero;
                if (this_val.type != TOAD_VAL_INSTANCE) {
                    return throw_error(env, node, "this is only valid inside instance methods or constructors");
                }

                toad_instance_t *instance = this_val.data.instance_val.instance;
                toad_class_t *field_owner = NULL;
                int access = toad_class_get_instance_field_access(
                    instance->klass, node->data.member_set.member, &field_owner);
                if (!can_access_declared_field(env, field_owner, access, object_node,
                                               node->data.member_set.member)) {
                    return throw_field_access_error(env, node,
                                                    node->data.member_set.member,
                                                    access);
                }

                {
                    char field_error[256];
                    if (!toad_instance_set_field_checked(
                            instance, node->data.member_set.member, val,
                            field_error, sizeof(field_error)))
                        return throw_error(env, node, "%s", field_error);
                }
                return val;
            }

            return throw_error(env, node, "Member assignment '%s' requires a map, instance, or class",
                               node->data.member_set.member ? node->data.member_set.member : "<null>");
        }
        case TOAD_NODE_NULL: {
            toad_value_t null_val;
            memset(&null_val, 0, sizeof(null_val));
            null_val.type = TOAD_VAL_NULL;
            return null_val;
        }
        case TOAD_NODE_FOR_IN: {
            toad_value_t collection = toad_eval(node->data.for_in.collection, env);
            if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) return zero;
            toad_value_t last_val = zero;

            if (collection.type == TOAD_VAL_VECTOR) {
                for (size_t i = 0; i < collection.data.vector.size; ++i) {
                    if (env && !eval_loop_tick(env)) break;
                    toad_env_set(env, node->data.for_in.var_name, toad_val_num(collection.data.vector.data[i]));
                    last_val = toad_eval(node->data.for_in.body, env);
                    if (env && env->flow == toad_FLOW_BREAK) { env->flow = toad_FLOW_NORMAL; break; }
                    if (env && env->flow == toad_FLOW_CONTINUE) env->flow = toad_FLOW_NORMAL;
                    if (env && env->flow == toad_FLOW_RETURN) break;
                }
            } else if (toad_value_is_object_like(&collection)) {
                toad_map_iter_t it = toad_map_iter_begin(&collection);
                const char *key;
                while (toad_map_iter_next(&it, &key, NULL)) {
                    if (env && !eval_loop_tick(env)) break;
                    vstr sv;
                    sv.data = (char*)key;
                    sv.len = strlen(key);
                    toad_env_set(env, node->data.for_in.var_name, toad_val_str(sv));
                    last_val = toad_eval(node->data.for_in.body, env);
                    if (env && env->flow == toad_FLOW_BREAK) { env->flow = toad_FLOW_NORMAL; break; }
                    if (env && env->flow == toad_FLOW_CONTINUE) env->flow = toad_FLOW_NORMAL;
                    if (env && env->flow == toad_FLOW_RETURN) break;
                }
            } else if (collection.type == TOAD_VAL_LIST || collection.type == TOAD_VAL_SET) {
                for (size_t i = 0; i < collection.data.list.count; ++i) {
                    if (env && !eval_loop_tick(env)) break;
                    toad_env_set(env, node->data.for_in.var_name, collection.data.list.items[i]);
                    last_val = toad_eval(node->data.for_in.body, env);
                    if (env && env->flow == toad_FLOW_BREAK) { env->flow = toad_FLOW_NORMAL; break; }
                    if (env && env->flow == toad_FLOW_CONTINUE) env->flow = toad_FLOW_NORMAL;
                    if (env && env->flow == toad_FLOW_RETURN) break;
                }
            } else if (collection.type == TOAD_VAL_TYPED_ARRAY) {
                for (size_t i = 0; i < collection.data.typed_array.count; ++i) {
                    if (env && !eval_loop_tick(env)) break;
                    toad_env_set(env, node->data.for_in.var_name,
                                   toad_typed_array_get_value(collection, i));
                    last_val = toad_eval(node->data.for_in.body, env);
                    if (env && env->flow == toad_FLOW_BREAK) { env->flow = toad_FLOW_NORMAL; break; }
                    if (env && env->flow == toad_FLOW_CONTINUE) env->flow = toad_FLOW_NORMAL;
                    if (env && env->flow == toad_FLOW_RETURN) break;
                }
            }
            return last_val;
        }

        case TOAD_NODE_THROW: {
            toad_value_t thrown = zero;
            if (node->data.throw_stmt.value) {
                thrown = toad_eval(node->data.throw_stmt.value, env);
            }
            if (env) {
                env->flow = toad_FLOW_THROW;
                env->error_value = thrown;
            }
            return thrown;
        }

        case TOAD_NODE_TRY_CATCH: {
            /* Evaluate try body */
            toad_value_t result = toad_eval(node->data.try_catch.try_body, env);

            /* If a throw occurred, handle catch */
            if (env && env->flow == toad_FLOW_THROW) {
                env->flow = toad_FLOW_NORMAL;

                toad_env_t catch_env;
                toad_env_init_child(&catch_env, env);
                catch_env.eval_node = env->eval_node;
                catch_env.exec_script_body = env->exec_script_body;
                catch_env.try_fast_expr = env->try_fast_expr;
                catch_env.try_fast_expr_user_data = env->try_fast_expr_user_data;
                catch_env.max_recursion = env->max_recursion;
                catch_env.curr_recursion = env->curr_recursion;
                catch_env.max_loop_iterations = env->max_loop_iterations;
                catch_env.curr_loop_iterations = env->curr_loop_iterations;
                catch_env.max_nodes = env->max_nodes;
                catch_env.curr_nodes = env->curr_nodes;

                /* Bind error value to catch variable if one was declared */
                if (node->data.try_catch.catch_var) {
                    toad_env_set_local(&catch_env, node->data.try_catch.catch_var, env->error_value);
                }

                /* Evaluate catch body */
                result = toad_eval(node->data.try_catch.catch_body, &catch_env);
                result = toad_value_clone_to_env(result, env);

                env->curr_nodes = catch_env.curr_nodes;
                env->curr_loop_iterations = catch_env.curr_loop_iterations;
                env->aborted = catch_env.aborted;
                if (catch_env.flow != toad_FLOW_NORMAL) {
                    env->flow = catch_env.flow;
                    env->return_value = toad_value_clone_to_env(catch_env.return_value, env);
                    env->error_value = toad_value_clone_to_env(catch_env.error_value, env);
                }

                toad_env_free(&catch_env);
            }

            return result;
        }

        case TOAD_NODE_FUNCTION_EXPRESSION: {
            /* Create a function value that captures the current environment */
            toad_value_t val = {0};
            val.type = TOAD_VAL_FUNCTION;
            val.data.function.arg_params = node->data.func_def.arg_params;
            val.data.function.arg_count  = node->data.func_def.arg_count;
            val.data.function.body       = node->data.func_def.body;
            {
                /* Capture only the free variables of the closure body so
                 * repeated closure assignment does not chain-capture the
                 * previous closure value (which would pin it forever). */
                char **free_vars = toad_collect_closure_free_vars(
                    node->data.func_def.body, node->data.func_def.arg_params,
                    node->data.func_def.arg_count, &env->arena);
                size_t fv_count = 0;
                while (free_vars && free_vars[fv_count]) fv_count++;
                val.data.function.closure_env = free_vars
                    ? toad_env_snapshot_names(env, (const char *const *)free_vars, fv_count)
                    : toad_env_snapshot(env);
            }
            val.data.function.owner_class = NULL;
            val.data.function.is_static_method = 0;
            val.data.function.access_level = TOAD_ACCESS_PUBLIC;
            return val;
        }

        case TOAD_NODE_SWITCH: {
            toad_value_t switch_val = toad_eval(node->data.switch_stmt.value, env);
            if (env && env->flow != toad_FLOW_NORMAL) return zero;

            for (size_t i = 0; i < node->data.switch_stmt.case_count; ++i) {
                toad_value_t case_val = toad_eval(node->data.switch_stmt.cases[i * 2], env);
                if (env && env->flow != toad_FLOW_NORMAL) return zero;

                int match = 0;
                if ((switch_val.type == TOAD_VAL_NUMBER || switch_val.type == TOAD_VAL_INTEGER ||
                     switch_val.type == TOAD_VAL_BOOL || switch_val.type == TOAD_VAL_STRING ||
                     switch_val.type == TOAD_VAL_BYTES || switch_val.type == TOAD_VAL_UUID ||
                     switch_val.type == TOAD_VAL_NULL) &&
                    (case_val.type == TOAD_VAL_NUMBER || case_val.type == TOAD_VAL_INTEGER ||
                     case_val.type == TOAD_VAL_BOOL || case_val.type == TOAD_VAL_STRING ||
                     case_val.type == TOAD_VAL_BYTES || case_val.type == TOAD_VAL_UUID ||
                     case_val.type == TOAD_VAL_NULL))
                    match = values_match(switch_val, case_val);

                if (match)
                    return toad_eval(node->data.switch_stmt.cases[i * 2 + 1], env);
            }

            if (node->data.switch_stmt.default_case)
                return toad_eval(node->data.switch_stmt.default_case, env);

            return zero;
        }

        // ====================================================================
        // OOP (Object-Oriented Programming) Node Evaluation
        // ====================================================================

        case TOAD_NODE_CLASS_DEF: {
            return eval_class_def_node(node, env);
        }

        case TOAD_NODE_THIS: {
            // 'this' keyword - lookup in environment
            if (env && env->current_method_is_static) {
                return throw_error(env, node, "this is only valid inside instance methods or constructors");
            }

            toad_value_t this_val = toad_env_get(env, "this");
            if (this_val.type != TOAD_VAL_INSTANCE) {
                return throw_error(env, node, "this is only valid inside instance methods or constructors");
            }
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

                if (node->data.super_expr.is_call) {
                    size_t actual_count = 0;
                    toad_value_t *args = eval_expand_args(node->data.super_expr.args,
                                                            node->data.super_expr.arg_count,
                                                            env, &actual_count);
                    if (env->flow != toad_FLOW_NORMAL || env->aborted) {
                        toad_values_destroy(args, actual_count);
                        free(args);
                        return zero;
                    }

                    toad_func_t *method = toad_class_lookup_method_typed(
                        parent, node->data.super_expr.member, 1, actual_count, args);
                    if (!method) {
                        toad_values_destroy(args, actual_count);
                        free(args);
                        return throw_error(env, node, "Parent class has no static method '%s'",
                                           node->data.super_expr.member);
                    }
                    if (!can_access_method(env, method, node)) {
                        toad_values_destroy(args, actual_count);
                        free(args);
                        return throw_method_access_error(env, node,
                                                         node->data.super_expr.member,
                                                         method);
                    }

                    toad_value_t result = eval_script_function(method, actual_count, args, env, env);
                    toad_values_destroy(args, actual_count);
                    free(args);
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

                toad_value_t func_val = {0};
                func_val.type = TOAD_VAL_FUNCTION;
                func_val.data.function.arg_params = method->data.script.arg_params;
                func_val.data.function.arg_count = method->data.script.arg_count;
                func_val.data.function.body = method->data.script.body;
                func_val.data.function.closure_env = method->closure_env;
                toad_env_retain(method->closure_env);
                func_val.data.function.owner_class = method->owner_class;
                func_val.data.function.is_static_method = method->is_static_method;
                func_val.data.function.access_level = method->access_level;
                return func_val;
            }

            // Get 'this' from environment
            toad_value_t this_val = toad_env_get(env, "this");
            if (this_val.type != TOAD_VAL_INSTANCE) {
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
                toad_value_t *args = eval_expand_args(node->data.super_expr.args,
                                                        node->data.super_expr.arg_count,
                                                        env, &actual_count);
                if (env->flow != toad_FLOW_NORMAL || env->aborted) {
                    toad_values_destroy(args, actual_count);
                    free(args);
                    return zero;
                }

                toad_func_t *constructor =
                    eval_find_constructor_typed(parent, actual_count, args);
                if (!constructor) {
                    toad_values_destroy(args, actual_count);
                    free(args);
                    return zero;
                }

                toad_value_t result =
                    eval_script_function(constructor, actual_count, args, env, env);
                toad_values_destroy(args, actual_count);
                free(args);
                return result;
            } else {
                if (node->data.super_expr.is_call) {
                    size_t actual_count = 0;
                    toad_value_t *args = eval_expand_args(node->data.super_expr.args,
                                                            node->data.super_expr.arg_count,
                                                            env, &actual_count);
                    if (env->flow != toad_FLOW_NORMAL || env->aborted) {
                        toad_values_destroy(args, actual_count);
                        free(args);
                        return zero;
                    }

                    // super.method(...) - lookup method in parent class
                    toad_func_t *method = toad_class_lookup_method_typed(
                        parent, node->data.super_expr.member, 0, actual_count, args);
                    if (!method) {
                        toad_values_destroy(args, actual_count);
                        free(args);
                        return throw_error(env, node, "Parent class has no method '%s'",
                                           node->data.super_expr.member);
                    }
                    if (!can_access_method(env, method, node)) {
                        toad_values_destroy(args, actual_count);
                        free(args);
                        return throw_method_access_error(env, node,
                                                         node->data.super_expr.member,
                                                         method);
                    }

                    toad_value_t result = eval_script_function(method, actual_count, args, env, env);
                    toad_values_destroy(args, actual_count);
                    free(args);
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
            // obj instanceof ClassName
            toad_value_t obj = toad_eval(node->data.instanceof_expr.object, env);
            if (env->flow != toad_FLOW_NORMAL) return zero;

            if (obj.type != TOAD_VAL_INSTANCE) {
                return toad_val_num(0.0); // Not an instance
            }

            toad_class_t *klass = NULL;
            toad_value_t class_value;
            if (node->data.instanceof_expr.class_expr) {
                class_value = toad_eval(node->data.instanceof_expr.class_expr, env);
                if (env->flow != toad_FLOW_NORMAL) return zero;
            } else {
                class_value = toad_env_get(env, node->data.instanceof_expr.class_name);
            }
            if (class_value.type == TOAD_VAL_CLASS)
                klass = class_value.data.class_val.klass;
            if (!klass) return toad_val_num(0.0);

            int is_instance = toad_instance_of(obj.data.instance_val.instance, klass);
            return toad_val_num(is_instance ? 1.0 : 0.0);
        }

        default:
            return zero;
    }
}
