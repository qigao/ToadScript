/**
 * @file eval.c
 * @brief core evaluation engine for engine AST
 */

#include <toad/engine.h>
#include "internal.h"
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

static int update_required(toad_update_t update, toad_value_t old) {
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
    if (!update_required(node->update, *old)) return 0;
    if (toad_env_binding_is_constant(env, name, 0)) {
        *old = throw_error(env, node, "Cannot reassign constant '%s'", name);
        return 0;
    }
    return 1;
}

int eval_condition(const toad_node_t *test, toad_env_t *env) {
    toad_value_t value = toad_eval(test, env);
    int truthy = (!env || (!env->aborted && env->flow == toad_FLOW_NORMAL)) &&
                 eval_value_truthy(value);
    if (value.ownership == TOAD_VALUE_OWNED) toad_value_destroy(&value);
    return truthy;
}

static int eval_value_is_owned_container(toad_value_t value) {
    return value.ownership == TOAD_VALUE_OWNED &&
           (value.type == TOAD_VAL_MAP || value.type == TOAD_VAL_OBJECT ||
            value.type == TOAD_VAL_LIST || value.type == TOAD_VAL_SET);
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
#if defined(_MSC_VER)
#define TOAD_EVAL_NOINLINE __declspec(noinline)
#elif defined(__GNUC__)
#define TOAD_EVAL_NOINLINE __attribute__((noinline))
#else
#define TOAD_EVAL_NOINLINE
#endif
static TOAD_EVAL_NOINLINE toad_value_t eval_application_node(const toad_node_t *node, toad_env_t *env);
static TOAD_EVAL_NOINLINE toad_value_t eval_dispatch_node(const toad_node_t *node, toad_env_t *env);
static TOAD_EVAL_NOINLINE toad_value_t eval_collection_node(const toad_node_t *node, toad_env_t *env);
static TOAD_EVAL_NOINLINE toad_value_t eval_member_node(const toad_node_t *node, toad_env_t *env);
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
             node->type == TOAD_NODE_MEMBER_CALL || node->type == TOAD_NODE_FUNCTION_CALL)) {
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
            int found = toad_env_lookup(env, name, &value);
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
        case TOAD_NODE_YIELD:
            return eval_generator_operand(env, node);
        case TOAD_NODE_SPREAD:
            return toad_eval(node->data.spread.child, env);
        case TOAD_NODE_DESTRUCTURING_ASSIGNMENT: {
            toad_value_t rhs = toad_eval(node->data.destructuring.value, env);
            if (env && (env->aborted || env->flow != toad_FLOW_NORMAL)) return rhs;
            return eval_store_pattern(node, env, rhs);
        }
        case TOAD_NODE_ASSIGNMENT:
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
            toad_gc_window_t window = toad_gc_begin(env);
            toad_value_t last_val = zero;
            while (1) {
                if (env && env->flow != toad_FLOW_NORMAL) break;

                if (!eval_condition(node->data.while_loop.condition, env)) break;

                if (env && !eval_loop_tick(env)) break;

                toad_value_destroy(&last_val);
                toad_gc_iteration(&window);
                last_val = toad_eval(node->data.while_loop.body, env);
                if (env && env->flow != toad_FLOW_NORMAL &&
                    eval_consume_jump(env, 1) != toad_FLOW_CONTINUE) break;
            }
            return last_val;
        }
        case TOAD_NODE_FOR:
            return eval_for(node, env);
        case TOAD_NODE_BLOCK:
            return eval_block(node, env);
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
        case TOAD_NODE_THIS:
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
            return lhs.data.function.body == rhs.data.function.body &&
                   lhs.data.function.closure_env == rhs.data.function.closure_env;
        default: return values_match(lhs, rhs);
    }
}

static toad_value_t eval_binary_values(const toad_node_t *node, toad_env_t *env, int op,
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
                    vstr_eq(l_val.data.enum_val.type_name, r_val.data.enum_val.type_name);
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

static TOAD_EVAL_NOINLINE toad_value_t eval_application_node(const toad_node_t *node, toad_env_t *env) {
    toad_value_t zero = toad_val_num(0.0);
    switch (node->type) {
        case TOAD_NODE_BINARY_OP: {
            if (node->data.binary.left == NULL) {
                toad_value_t operand = toad_eval(node->data.binary.right, env);
                if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) return operand;
                if (node->data.binary.op == toad_TOKEN_NOT) {
                    int truthy = eval_value_truthy(operand);
                    toad_value_destroy(&operand);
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
            toad_value_t l_val = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
            if (node->data.binary.left) {
                l_val = toad_eval(node->data.binary.left, env);
                if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) return l_val;
            }

            /* Nullish coalescing is null-only, value-preserving, and short-circuiting.
             * Do not evaluate the right-hand side when the left value is non-null. */
            if (node->data.binary.op == toad_TOKEN_NULLISH &&
                l_val.type != TOAD_VAL_NULL) {
                return l_val;
            }

            if (node->data.binary.op == toad_TOKEN_AND || node->data.binary.op == toad_TOKEN_OR) {
                int truthy = eval_value_truthy(l_val);
                toad_value_destroy(&l_val);
                if (truthy == (node->data.binary.op == toad_TOKEN_OR))
                    return toad_val_bool(truthy);
                toad_value_t rhs = toad_eval(node->data.binary.right, env);
                if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) return rhs;
                truthy = eval_value_truthy(rhs);
                toad_value_destroy(&rhs);
                return toad_val_bool(truthy);
            }
            if ((l_val.storage || l_val.storage_aux || toad_value_is_object_like(&l_val) ||
                 l_val.type == TOAD_VAL_LIST || l_val.type == TOAD_VAL_SET) &&
                eval_may_rebind(node->data.binary.right) && !eval_preserve_borrowed(&l_val, env))
                return zero;
            toad_value_t r_val = toad_eval(node->data.binary.right, env);
            if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) {
                toad_value_destroy(&l_val);
                return r_val;
            }
            if (node->data.binary.op == toad_TOKEN_NULLISH) return r_val;
            toad_value_t value = eval_binary_values(node, env, node->data.binary.op, l_val, r_val);
            if (l_val.ownership == TOAD_VALUE_OWNED) toad_value_destroy(&l_val);
            if (r_val.ownership == TOAD_VALUE_OWNED) toad_value_destroy(&r_val);
            return value;
        }
        case TOAD_NODE_INVOKE:
        case TOAD_NODE_FUNCTION_CALL: {
            toad_value_t callee = zero;
            if (node->type == TOAD_NODE_INVOKE) {
                callee = toad_eval(node->data.function.callee, env);
                if (env && (env->aborted || env->flow != toad_FLOW_NORMAL)) return callee;
                if (node->optional_chain && callee.type == TOAD_VAL_NULL) return callee;
                if (callee.type != TOAD_VAL_FUNCTION && callee.type != TOAD_VAL_BOUND_METHOD &&
                    callee.type != TOAD_VAL_CLASS) {
                    toad_value_destroy(&callee);
                    return throw_error(env, node, "Value is not callable");
                }
            } else if (toad_env_lookup(env, node->data.function.name, &callee) < 0) {
                return throw_error(env, node, "Cannot access '%s' before initialization",
                                   node->data.function.name);
            }
            if (callee.type == TOAD_VAL_CLASS) {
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
            if (callee.type == TOAD_VAL_FUNCTION && callee.ownership == TOAD_VALUE_BORROWED)
                callee = toad_value_retain(callee);
            size_t actual_count = 0;
            toad_value_t buffer[TOAD_INLINE_ARGS];
            toad_value_t *args = eval_call_args(node->data.function.args,
                node->data.function.arg_count, env, &actual_count, buffer);
            toad_value_t result = zero;
            if (args && (!env || (!env->aborted && env->flow == toad_FLOW_NORMAL)) &&
                (!node->annotation || eval_checked_arguments(node, env, args, actual_count))) {
                result = env && toad_ambient_signature(node->annotation)
                           ? eval_declared_call(node, env, callee, actual_count, args)
                           : eval_call_target(node, env, callee, actual_count, args);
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
            /* A registered namespace has no receiver value to evaluate.
             * Runtime receivers must be selected before evaluating arguments. */
            int qualified = eval_qualified_call(node, env, qualified_name, sizeof(qualified_name));
            toad_node_t *receiver_site = node->data.member_call.object;
            if (receiver_site->type == TOAD_NODE_YIELD && receiver_site->data.yield_expr.value)
                receiver_site = receiver_site->data.yield_expr.value;
            toad_value_t receiver = zero;
            uint64_t receiver_revision = 0;
            if (!qualified) {
                receiver = toad_eval(node->data.member_call.object, env);
                if (env && (env->aborted || env->flow != toad_FLOW_NORMAL)) return receiver;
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

            toad_value_t buffer[TOAD_INLINE_ARGS];
            toad_value_t *mc_args = eval_call_args(
                node->data.member_call.args, node->data.member_call.arg_count, env, &mc_argc, buffer);
            int check_call = node->annotation && !toad_sequence_contract(node);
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

            mc_ctx_t mc = {
                .method   = node->data.member_call.method,
                .obj      = toad_value_borrow(receiver),
                .args     = mc_args,
                .argc     = mc_argc,
                .obj_node = receiver_site,
                .env      = env,
                .receiver_revision = receiver_revision,
                .site = node,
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
            toad_values_destroy(mc_args, mc_argc);
            if (mc_args != buffer) free(mc_args);
            if (receiver.ownership == TOAD_VALUE_OWNED) toad_value_destroy(&receiver);
            return mc_result;
        }
        default:
            return zero;
    }
}

static toad_value_t eval_oop_member(const toad_node_t *node, toad_env_t *env, toad_value_t obj);

/* Missing optional tuple positions behave like absent optional fields.
 * Invalid numeric indices, unrelated arrays and writes still fail. */
static int optional_tuple_read(const toad_node_t *node, toad_env_t *env, toad_value_t array,
                               uint64_t index) {
    if (node->type != TOAD_NODE_INDEX ||
        (array.type != TOAD_VAL_LIST && array.type != TOAD_VAL_VECTOR)) return 0;
    const toad_type_t *type = node->annotation;
    const toad_node_t *source = node->data.index_access.array;
    if (!type && source && source->type == TOAD_NODE_VARIABLE)
        type = toad_env_annotation(env, source->data.variable.name);
    type = toad_active_type(type, array, env);
    if (!type || type->kind != TOAD_TYPE_TUPLE) return 0;
    const toad_type_t *slot = type->children;
    while (slot && index) {
        slot = slot->next;
        --index;
    }
    return slot && slot->optional;
}

static toad_value_t eval_index_value(const toad_node_t *node, toad_env_t *env,
                                     toad_value_t array, toad_value_t index) {
    if ((array.type == TOAD_VAL_INSTANCE || array.type == TOAD_VAL_CLASS) &&
        index.type == TOAD_VAL_STRING) {
        char *key = toad_copy_map_key(node, env, index.data.string);
        if (!key) return toad_val_num(0);
        toad_node_t read = {.type = TOAD_NODE_MEMBER_ACCESS, .line = node->line, .column = node->column};
        read.data.member_access.object = node->data.index_access.array;
        read.data.member_access.member = key;
        toad_value_t result = eval_oop_member(&read, env, array);
        free(key);
        return result;
    }
    if (toad_value_is_object_like(&array) &&
        (index.type == TOAD_VAL_STRING || toad_map_is_enum(&array))) {
        char *key = index.type == TOAD_VAL_STRING ? toad_copy_map_key(node, env, index.data.string)
                                                    : toad_property_key(index, env);
        if (!key) return toad_val_num(0);
        toad_value_t *slot = toad_map_get_ptr(&array, key);
        toad_value_t value = slot ? toad_value_borrow(*slot) : (toad_value_t){.type = TOAD_VAL_NULL};
        free(key);
        return value;
    }

    const char *kind = NULL;
    size_t count = 0;
    switch (array.type) {
        case TOAD_VAL_VECTOR:
            kind = "Array";
            count = array.data.vector.size;
            break;
        case TOAD_VAL_LIST:
        case TOAD_VAL_SET:
            kind = "List";
            count = array.data.list.count;
            break;
        case TOAD_VAL_TYPED_ARRAY:
            kind = "Typed array";
            count = array.data.typed_array.count;
            break;
        case TOAD_VAL_STRING:
            kind = "String";
            count = array.data.string.len;
            break;
        case TOAD_VAL_BYTES:
            kind = "Bytes";
            count = array.data.bytes.len;
            break;
        default:
            break;
    }
    if (!kind || (index.type != TOAD_VAL_NUMBER && index.type != TOAD_VAL_INTEGER))
        return throw_error(env, node, "Invalid indexing: expected vector[number], list[number], typed_array[number], or map[string], got %s[%s]",
                           type_name(array.type), type_name(index.type));

    /* Check before narrowing. Preserve numeric truncation for fractional indices. */
    size_t position;
    if (index.type == TOAD_VAL_INTEGER) {
        int64_t value = index.data.integer;
        if (value >= 0 && (uint64_t)value >= count &&
            optional_tuple_read(node, env, array, (uint64_t)value))
            return (toad_value_t){.type = TOAD_VAL_NULL};
        if (value < 0 || (uint64_t)value >= count)
            return throw_error(env, node, "%s index %lld out of bounds [0, %zu)",
                               kind, (long long)value, count);
        position = (size_t)value;
    } else {
        double value = trunc(index.data.number);
        if (value >= (double)count && value < 0x1p64 &&
            optional_tuple_read(node, env, array, (uint64_t)value))
            return (toad_value_t){.type = TOAD_VAL_NULL};
        if (!isfinite(value) || value < 0 || value >= (double)count)
            return throw_error(env, node, "%s index %.17g out of bounds [0, %zu)",
                               kind, value, count);
        position = (size_t)value;
    }

    switch (array.type) {
        case TOAD_VAL_VECTOR: return toad_val_num(array.data.vector.data[position]);
        case TOAD_VAL_TYPED_ARRAY: return toad_typed_array_get_value(array, position);
        case TOAD_VAL_STRING: {
            toad_value_t byte = toad_val_str((vstr){.data = array.data.string.data + position, .len = 1});
            return toad_value_clone_to_env(byte, env);
        }
        case TOAD_VAL_BYTES: return toad_val_int((unsigned char)array.data.bytes.data[position]);
        default: return toad_value_borrow(array.data.list.items[position]);
    }
}

static int write_index(toad_value_t *array, toad_value_t index, toad_value_t value,
                       const toad_node_t *node, toad_env_t *env, toad_value_t *out,
                       const char *binding) {
    if (toad_value_is_object_like(array)) {
        if (toad_map_is_enum(array)) {
            throw_error(env, node, "Cannot modify an enum");
            return 0;
        }
        if (index.type != TOAD_VAL_STRING) {
            throw_error(env, node, "Expected a string key");
            return 0;
        }
        char *key = toad_copy_map_key(node, env, index.data.string);
        if (!key) return 0;
        int ok = (!binding || toad_check_element(env, node, binding, key, 0, value)) &&
                 toad_map_set(array, key, value) == 0;
        if (ok && binding) toad_note_collection_write(env, (uintptr_t)array->data.map.htab, key, 0);
        if (ok) *out = toad_map_get(array, key);
        free(key);
        return ok;
    }
    size_t pos = index.type == TOAD_VAL_INTEGER ? (size_t)index.data.integer :
                                                  (size_t)trunc(index.data.number);
    if (binding && !toad_check_element(env, node, binding, NULL, pos, value)) return 0;
    if (array->type == TOAD_VAL_LIST) {
        if (toad_list_set(array, pos, value) != 0) return 0;
        if (binding) toad_note_collection_write(env, (uintptr_t)array->data.list.items, NULL, pos);
        *out = toad_value_borrow(array->data.list.items[pos]);
        return 1;
    }
    if (array->type != TOAD_VAL_VECTOR || pos >= array->data.vector.size) return 0;
    if (toad_fits_vector(value)) {
        array->data.vector.data[pos] = val_to_double(value);
        *out = toad_val_num(array->data.vector.data[pos]);
        return 1;
    }
    /* Commit a vector-to-list conversion only after every element is owned. */
    toad_value_t list = toad_val_list_empty();
    for (size_t i = 0; i < array->data.vector.size; ++i) {
        if (toad_list_push(&list, i == pos ? value : toad_val_num(array->data.vector.data[i])) != 0) {
            toad_value_destroy(&list);
            return 0;
        }
    }
    toad_value_destroy(array);
    *array = list;
    *out = toad_value_borrow(list.data.list.items[pos]);
    return 1;
}

static const toad_node_t *write_parent(const toad_node_t *step) {
    return step->type == TOAD_NODE_MEMBER_ACCESS
        ? step->data.member_access.object : step->data.index_access.array;
}

static uintptr_t write_identity(toad_value_t receiver) {
    switch (receiver.type) {
        case TOAD_VAL_VECTOR: return (uintptr_t)receiver.data.vector.data;
        case TOAD_VAL_LIST: return (uintptr_t)receiver.data.list.items;
        case TOAD_VAL_MAP:
        case TOAD_VAL_OBJECT: return (uintptr_t)receiver.data.map.htab;
        case TOAD_VAL_INSTANCE: return (uintptr_t)receiver.data.instance_val.instance;
        case TOAD_VAL_CLASS: return (uintptr_t)receiver.data.class_val.klass;
        default: return 0;
    }
}

/* Selection precedes the key. Its side effects must not redirect the
 * write to a replacement field, even when the root binding is unchanged. */
void eval_select_receiver(toad_write_step_t *step, toad_value_t receiver) {
    step->identity = write_identity(receiver);
    step->kind = receiver.type;
}

static int read_write_step(toad_write_path_t *path, size_t i, toad_value_t *receiver,
                           toad_env_t *env, int selecting) {
    toad_write_step_t *step = &path->steps[i];
    const toad_node_t *site = step->node;
    if (write_identity(*receiver) != step->identity || receiver->type != step->kind) {
        throw_error(env, site, "Nested receiver of '%s' was replaced", path->name);
        return 0;
    }
    toad_value_t value = {.type = TOAD_VAL_NULL};
    if (step->name && toad_value_is_object_like(receiver)) {
        const toad_value_t *slot = toad_map_get_ptr(receiver, step->name);
        if (slot) value = toad_value_borrow(*slot);
    } else if (step->name &&
               (receiver->type == TOAD_VAL_INSTANCE || receiver->type == TOAD_VAL_CLASS)) {
        int instance = receiver->type == TOAD_VAL_INSTANCE;
        toad_class_t *klass = instance ? receiver->data.instance_val.instance->klass
                                       : receiver->data.class_val.klass;
        toad_class_t *owner = NULL;
        int access = instance ? toad_class_get_instance_field_access(klass, step->name, &owner)
                              : toad_class_get_static_field_access(klass, step->name, &owner);
        if (!can_access_declared_field(env, owner, access, write_parent(site), step->name)) {
            throw_field_access_error(env, site, step->name, access);
            return 0;
        }
        const toad_property_t *property = toad_class_property(klass, step->name, !instance);
        if (property) {
            /* Resolving again after an index or RHS must not run a getter
             * twice. A direct assignment to a setter needs no old value. */
            if (selecting) {
                step->property = property;
                if (i + 1 < path->count || site->update || site->data.index_access.op) {
                    step->snapshot = toad_read_property(property, instance ?
                        receiver->data.instance_val.instance : NULL, env, write_parent(site));
                    if (env->aborted || env->flow != toad_FLOW_NORMAL ||
                        !eval_preserve_borrowed(&step->snapshot, env)) return 0;
                }
            }
            value = toad_value_borrow(step->snapshot);
        } else if (i + 1 < path->count) {
            const void *table;
            uint64_t revision = toad_read_field_revision(*receiver, step->name, &value, &table);
            if (selecting) {
                step->field_owner = (uintptr_t)table;
                step->field_revision = revision;
            } else if ((uintptr_t)table != step->field_owner || revision != step->field_revision) {
                throw_error(env, site, "Nested receiver of '%s' was replaced", path->name);
                return 0;
            }
        } else if (instance) toad_instance_get_field(receiver->data.instance_val.instance, step->name, &value);
        else toad_class_get_static_field(klass, step->name, &value);
        path->first = i + 1;
        path->field_owner = *receiver;
        path->declaring_class = owner ? owner : klass;
        path->container = value;
    } else if (!step->name && (receiver->type == TOAD_VAL_VECTOR || receiver->type == TOAD_VAL_LIST)) {
        value = eval_index_value(site, env, *receiver, toad_val_int((int64_t)step->index));
        if (env->aborted || env->flow != toad_FLOW_NORMAL) return 0;
    } else {
        throw_error(env, site, "Cannot write nested property of %s", type_name(receiver->type));
        return 0;
    }
    *receiver = value;
    return 1;
}

static int resolve_write_path(toad_write_path_t *path, size_t count, toad_env_t *env, toad_value_t *out,
                              const toad_value_t *write) {
    uint64_t revision;
    int status = toad_env_select_collection(env, path->name, &revision);
    if (!status || revision != path->revision || (path->watching && toad_collection_replaced(path))) {
        throw_error(env, path->steps[0].node, "Index receiver '%s' was replaced", path->name);
        return 0;
    }
    path->first = 0;
    *out = path->container = toad_env_get(env, path->name);
    const toad_type_t *type = write ? toad_env_annotation(env, path->name) : NULL;
    const toad_type_t *field = NULL;
    for (size_t i = 0; i < count; ++i) {
        const toad_write_step_t *step = &path->steps[i];
        if (type && !toad_project_element(env, step->node, path->name, &type, *out, step->name,
                                           step->index, i + 1 == count)) return 0;
        if (field && !toad_project_element(env, step->node, path->name, &field, *out, step->name,
                                            step->index, i + 1 == count)) return 0;
        if (!read_write_step(path, i, out, env, 0)) return 0;
        if (write && path->first == i + 1)
            field = toad_member_type(path->declaring_class, path->field_owner.type == TOAD_VAL_INSTANCE
                ? path->field_owner.data.instance_val.instance : NULL, step->name);
    }
    if (!write) return 1;
    const toad_node_t *site = path->steps[count - 1].node;
    return (!type || toad_check_value(type, *write, env, site, path->name)) &&
           (path->first == count || !field || toad_check_value(field, *write, env, site, path->name));
}

/* A resumed key takes the place of evaluating this index. Re-resolve the
 * selected prefix before using the receiver, without replaying getters. */
int eval_read_write_key(toad_write_path_t *path, size_t i, toad_env_t *env,
                        toad_value_t *value, toad_value_t *resumed_key) {
    toad_write_step_t *step = &path->steps[i];
    if (!resumed_key) eval_select_receiver(step, *value);
    if (step->node->type == TOAD_NODE_MEMBER_ACCESS) {
        step->name = step->node->data.member_access.member;
    } else {
        const toad_node_t *expr = step->node->data.index_access.index;
        toad_value_t key = resumed_key ? *resumed_key : toad_eval(expr, env);
        if (resumed_key) *resumed_key = (toad_value_t){.type = TOAD_VAL_NULL};
        int ok = !env->aborted && env->flow == toad_FLOW_NORMAL;
        if (ok && key.type == TOAD_VAL_STRING) {
            step->name = step->owned_key = toad_copy_map_key(expr, env, key.data.string);
            ok = step->name != NULL;
        } else if (ok && key.type == TOAD_VAL_INTEGER && key.data.integer >= 0 &&
                   (uint64_t)key.data.integer <= SIZE_MAX) {
            step->index = (size_t)key.data.integer;
        } else if (ok && key.type == TOAD_VAL_NUMBER && isfinite(key.data.number) &&
                   trunc(key.data.number) >= 0 && key.data.number < 0x1p63 &&
                   trunc(key.data.number) <= (double)SIZE_MAX) {
            step->index = (size_t)trunc(key.data.number);
        } else if (ok) {
            throw_error(env, expr, "Invalid nested index");
            ok = 0;
        }
        toad_value_destroy(&key);
        if (!ok) return 0;
        /* Restart from the root only after potentially effectful indices.
         * Never keep a pointer into a mutable table across script code. */
        if ((resumed_key || eval_may_rebind(expr)) && !resolve_write_path(path, i, env, value, NULL))
            return 0;
    }
    if (!read_write_step(path, i, value, env, 1)) return 0;
    if (!i && path->count > 1 && (step->kind == TOAD_VAL_MAP ||
        step->kind == TOAD_VAL_OBJECT || step->kind == TOAD_VAL_LIST))
        toad_watch_collection(env, path);
    return 1;
}

static int store_write_path(toad_write_path_t *path, toad_value_t *input, toad_env_t *env) {
    toad_value_t rhs = *input;
    toad_value_t current;
    if (!resolve_write_path(path, path->count, env, &current, &rhs)) return 0;
    const toad_node_t *site = path->steps[path->count - 1].node;
    toad_value_t changed = {.type = TOAD_VAL_NULL};
    int ok = 0;
    if (path->first < path->count) {
        toad_value_t source = path->container;
        if (source.type == TOAD_VAL_VECTOR)
            source = toad_val_vec(source.data.vector.data, source.data.vector.size);
        if (toad_value_copy_to_env(source, env, &changed) != 0) return 0;
        toad_value_t *dest = &changed;
        for (size_t i = path->first; i + 1 < path->count; ++i) {
            toad_write_step_t *part = &path->steps[i];
            dest = part->name ? toad_map_get_ptr(dest, part->name)
                              : &dest->data.list.items[part->index];
            if (!dest) goto done;
        }
        toad_write_step_t *last = &path->steps[path->count - 1];
        toad_value_t index = last->name ? toad_val_str(vstr_from_cstr(last->name))
                                        : toad_val_int((int64_t)last->index);
        if (!write_index(dest, index, rhs, site, env, &current, NULL)) goto done;
        rhs = changed;
    }
    if (!path->first) {
        ok = toad_env_assign(env, path->name, toad_value_borrow(rhs));
    } else {
        char error[256];
        const char *name = path->steps[path->first - 1].name;
        toad_value_t owner = path->field_owner;
        toad_value_t *stored = path->first == path->count ? input : &changed;
        if (!toad_check_class_write(path->declaring_class, name, owner.type == TOAD_VAL_INSTANCE
                                    ? owner.data.instance_val.instance : NULL,
                                    path->first == path->count, write_parent(site), env, stored)) goto done;
        const toad_write_step_t *field = &path->steps[path->first - 1];
        if (field->property) {
            ok = toad_write_property(field->property, owner.type == TOAD_VAL_INSTANCE
                ? owner.data.instance_val.instance : NULL, stored, env, write_parent(field->node));
            goto done;
        }
        ok = owner.type == TOAD_VAL_INSTANCE
            ? toad_instance_set_field_checked(owner.data.instance_val.instance, name, *stored, error, sizeof(error))
            : toad_class_set_static_field_checked(owner.data.class_val.klass, name, *stored, error, sizeof(error));
        if (!ok) throw_error(env, site, "%s", error);
    }
done:
    toad_value_destroy(&changed);
    if (!ok && !env->aborted && env->flow == toad_FLOW_NORMAL)
        throw_error(env, site, "Cannot update '%s'", path->name);
    return ok;
}

static int eval_index_rhs(const toad_node_t *node, toad_env_t *env,
                          toad_value_t *old, toad_value_t *rhs) {
    if ((node->update == TOAD_UPDATE_POSTFIX || node->update == TOAD_UPDATE_PREFIX) &&
        old->type != TOAD_VAL_INTEGER && old->type != TOAD_VAL_NUMBER) {
        throw_error(env, node, "Update requires a numeric item");
        return 0;
    }
    int op = node->data.index_access.op;
    if (op && !eval_preserve_borrowed(old, env)) return 0;
    *rhs = toad_eval(node->data.index_access.value, env);
    if (env->aborted || env->flow != toad_FLOW_NORMAL) return 0;
    if (op) {
        toad_value_t updated = eval_binary_values(node, env, op, *old, *rhs);
        toad_value_destroy(rhs);
        *rhs = updated;
    }
    return !env->aborted && env->flow == toad_FLOW_NORMAL;
}

/* Select before evaluating the RHS. The generator can keep this plan
 * across a suspension. Only keys, identities and owned getter snapshots
 * survive selection. Commit resolves the path again under its revision. */
int eval_begin_write(const toad_node_t *node, toad_env_t *env, toad_write_path_t *path, toad_value_t *value) {
    const toad_node_t *base = node;
    while (base && (base->type == TOAD_NODE_MEMBER_ACCESS || base->type == TOAD_NODE_INDEX ||
                    base->type == TOAD_NODE_INDEX_SET)) {
        if (++path->count > SIZE_MAX / sizeof(toad_write_step_t)) {
            throw_error(env, node, "Assignment path too long");
            return 0;
        }
        base = write_parent(base);
    }
    if (!base || (base->type != TOAD_NODE_VARIABLE && base->type != TOAD_NODE_THIS)) {
        throw_error(env, node, "Invalid nested assignment target");
        return 0;
    }
    path->name = base->type == TOAD_NODE_THIS ? "this" : base->data.variable.name;
    path->steps = calloc(path->count, sizeof(*path->steps));
    if (!path->steps) {
        throw_error(env, node, "Cannot allocate assignment path");
        return 0;
    }
    const toad_node_t *step = node;
    for (size_t i = path->count; i; --i) {
        path->steps[i - 1].node = step;
        step = write_parent(step);
    }
    int selected = toad_env_select_collection(env, path->name, &path->revision);
    if (!selected) {
        throw_error(env, path->steps[0].node, "Unknown or uninitialized binding '%s'", path->name);
        return 0;
    }
    *value = path->container = toad_env_get(env, path->name);
    int declared = toad_ambient_read(base);
    if (declared && !toad_check_value(base->annotation, *value, env, base, path->name))
        return 0;
    path->immutable = (selected < 0 || declared) && !toad_is_oop_value(value->type);
    if (path->immutable && !toad_conditional_update(path->steps[path->count - 1].node->update)) {
        throw_error(env, path->steps[0].node, "Cannot reassign constant '%s'", path->name);
        return 0;
    }
    return 1;
}

int eval_check_write(const toad_node_t *node, toad_env_t *env,
                     const toad_write_path_t *path, toad_value_t *old) {
    if (!update_required(node->update, *old))
        return eval_preserve_borrowed(old, env) ? 0 : -1;
    if (path->immutable) {
        throw_error(env, node, "Cannot reassign constant '%s'", path->name);
        return -1;
    }
    return 1;
}

void eval_release_write(toad_write_path_t *path) {
    if (!path->steps) return;
    if (path->watching) toad_unwatch_collection(path);
    for (size_t i = 0; i < path->count; ++i) {
        free(path->steps[i].owned_key);
        toad_value_destroy(&path->steps[i].snapshot);
    }
    free(path->steps);
    path->steps = NULL;
}

toad_value_t eval_commit_write(const toad_node_t *node, toad_env_t *env,
                               toad_write_path_t *path, toad_value_t *old) {
    toad_value_t result = toad_val_num(0), rhs = result;
    if (eval_index_rhs(node, env, old, &rhs) && eval_preserve_borrowed(&rhs, env) &&
        store_write_path(path, &rhs, env)) {
        toad_value_t *selected = node->update == TOAD_UPDATE_POSTFIX ? old : &rhs;
        result = *selected;
        *selected = toad_val_num(0);
    }
    toad_value_destroy(&rhs);
    return result;
}

static TOAD_EVAL_NOINLINE toad_value_t eval_nested_write(const toad_node_t *node, toad_env_t *env) {
    toad_write_path_t path = {0};
    toad_value_t old = toad_val_num(0), result = old;
    if (!eval_begin_write(node, env, &path, &old)) goto done;
    for (size_t i = 0; i < path.count; ++i)
        if (!eval_read_write_key(&path, i, env, &old, NULL)) goto done;
    int selected = eval_check_write(node, env, &path, &old);
    if (selected > 0) result = eval_commit_write(node, env, &path, &old);
    else if (!selected) {
        result = old;
        old = toad_val_num(0);
    }
done:
    toad_value_destroy(&old);
    eval_release_write(&path);
    return result;
}

static toad_value_t eval_index_set(const toad_node_t *node, toad_env_t *env) {
    const toad_node_t *target = node->data.index_access.array;
    if (!target || target->type != TOAD_NODE_VARIABLE || toad_conditional_update(node->update) ||
        toad_ambient_read(target))
        return eval_nested_write(node, env);
    const char *name = target->data.variable.name;
    uint64_t revision;
    toad_value_t array;
    int selected = toad_env_select_index(env, name, &revision, &array);
    if (selected && toad_is_oop_value(array.type))
        return eval_nested_write(node, env);
    if (selected <= 0)
        return throw_error(env, node, selected ? "Cannot reassign constant '%s'" :
                                               "Unknown or uninitialized binding '%s'", name);
    toad_value_t index = toad_eval(node->data.index_access.index, env);
    if (env->flow != toad_FLOW_NORMAL || env->aborted) return index;
    toad_value_t result = toad_val_num(0), old = result, rhs = result;
    if (!eval_preserve_borrowed(&index, env)) goto done;
    if (eval_may_rebind(node->data.index_access.index)) {
        uint64_t now;
        if (!toad_env_select_index(env, name, &now, &array) || now != revision) {
            throw_error(env, node, "Index receiver '%s' was replaced", name);
            goto done;
        }
    }
    if (array.type != TOAD_VAL_VECTOR && array.type != TOAD_VAL_LIST &&
        !toad_value_is_object_like(&array)) {
        throw_error(env, node, "Cannot write an index of %s", type_name(array.type));
        goto done;
    }
    /* A read validates type and bounds before the right side can run. */
    old = eval_index_value(node, env, array, index);
    if (env->flow != toad_FLOW_NORMAL || env->aborted) goto done;
    if (!eval_index_rhs(node, env, &old, &rhs)) goto done;
    toad_value_t *dest = toad_env_edit_collection(env, name, revision);
    if (!dest) {
        if (!env->aborted) throw_error(env, node, "Index receiver '%s' was replaced", name);
    } else if (!write_index(dest, index, rhs, node, env, &result, name)) {
        if (env->flow == toad_FLOW_NORMAL) throw_error(env, node, "Cannot write index of '%s'", name);
    } else if (node->update == TOAD_UPDATE_POSTFIX) result = old;
done:
    toad_value_destroy(&index);
    toad_value_destroy(&old);
    toad_value_destroy(&rhs);
    return result;
}

static TOAD_EVAL_NOINLINE toad_value_t eval_collection_node(const toad_node_t *node, toad_env_t *env) {
    toad_value_t zero = toad_val_num(0.0);
    switch (node->type) {
        case TOAD_NODE_VECTOR: {
            size_t actual_count = 0;
            toad_value_t *vals = eval_expand_args(node->data.vector.elements, node->data.vector.count, env, &actual_count);
            if (!vals && actual_count == 0) return zero;
            for (size_t i = 0; i < actual_count; ++i) {
                if (toad_fits_vector(vals[i])) continue;
                toad_value_t list = toad_val_list_empty();
                for (size_t j = 0; j < actual_count; ++j) {
                    if (toad_list_push(&list, vals[j]) != 0) {
                        toad_value_destroy(&list);
                        list = throw_error(env, node, "failed to build list literal");
                        break;
                    }
                }
                toad_values_destroy(vals, actual_count);
                free(vals);
                return list;
            }
            toad_value_t result = zero;
            if (env) {
                if (toad_alloc_vector(&env->arena, actual_count, actual_count, &result) != 0)
                    result = throw_error(env, node, "failed to allocate vector value");
            } else {
                double *data = actual_count ? mem_alloc_array(node->arena, sizeof(double), actual_count) : NULL;
                if (data || !actual_count) result = toad_val_vec(data, actual_count);
            }
            if (result.type == TOAD_VAL_VECTOR)
                for (size_t i = 0; i < actual_count; ++i)
                    result.data.vector.data[i] = val_to_double(vals[i]);
            toad_values_destroy(vals, actual_count);
            free(vals);
            return result;
        }
        case TOAD_NODE_INDEX_SET:
            return eval_index_set(node, env);
        case TOAD_NODE_INDEX: {
            toad_value_t array = toad_eval(node->data.index_access.array, env);
            if (env && (env->aborted || env->flow != toad_FLOW_NORMAL)) return array;
            if (node->optional_chain && array.type == TOAD_VAL_NULL) return array;
            if (eval_may_rebind(node->data.index_access.index) &&
                !eval_preserve_borrowed(&array, env)) return zero;

            toad_value_t index = toad_eval(node->data.index_access.index, env);
            if (env && (env->aborted || env->flow != toad_FLOW_NORMAL)) {
                toad_value_destroy(&array);
                return index;
            }
            toad_value_t item = eval_index_value(node, env, array, index);
            if (eval_value_is_owned_container(array) && env &&
                !env->aborted && env->flow == toad_FLOW_NORMAL) {
                /* The indexed child must survive the temporary owner. */
                toad_value_t copy;
                item = toad_value_copy_to_env(item, env, &copy) == 0 ? copy : zero;
            }
            toad_value_destroy(&index);
            toad_value_destroy(&array);
            return item;
        }
        case TOAD_NODE_SLICE: {
            toad_value_t source = toad_eval(node->data.slice.array, env);
            if ((env && (env->aborted || env->flow != toad_FLOW_NORMAL)) ||
                (node->optional_chain && source.type == TOAD_VAL_NULL)) return source;
            toad_node_t *bounds[] = {node->data.slice.start, node->data.slice.end};
            size_t count = bounds[1] ? 2 : 1;
            if (env && eval_last_rebinding_arg(bounds, count) && !eval_preserve_borrowed(&source, env))
                return zero;
            size_t argc = 0;
            toad_value_t buffer[TOAD_INLINE_ARGS];
            toad_value_t *args = eval_call_args(bounds, count, env, &argc, buffer);
            if (!args) {
                toad_value_destroy(&source);
                return zero;
            }
            mc_ctx_t mc = {.method = "slice", .obj = toad_value_borrow(source), .args = args,
                           .argc = argc, .obj_node = node->data.slice.array, .env = env};
            toad_value_t result;
            if (!env && (source.type == TOAD_VAL_VECTOR || source.type == TOAD_VAL_STRING)) {
                size_t size = source.type == TOAD_VAL_VECTOR ? source.data.vector.size : source.data.string.len;
                size_t start = 0, end = size;
                result = zero;
                if (argc >= 1 && argc <= 2 && eval_sequence_index(args[0], size, 1, &start) &&
                    (argc == 1 || eval_sequence_index(args[1], size, 1, &end))) {
                    if (end < start) end = start;
                    result = source.type == TOAD_VAL_VECTOR
                        ? toad_val_vec(end > start ? source.data.vector.data + start : NULL, end - start)
                        : toad_val_str(vstr_from_buf(end > start ? source.data.string.data + start : "",
                                                      end - start));
                }
            } else if (source.type == TOAD_VAL_STRING) result = eval_string_method(&mc);
            else if (env && (source.type == TOAD_VAL_VECTOR || source.type == TOAD_VAL_LIST ||
                             source.type == TOAD_VAL_SET || source.type == TOAD_VAL_TYPED_ARRAY))
                result = eval_sequence_method(&mc, TOAD_SEQ_SLICE);
            else result = throw_error(env, node, "Invalid slice on %s", type_name(source.type));
            toad_values_destroy(args, argc);
            if (args != buffer) free(args);
            toad_value_destroy(&source);
            return result;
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
        default:
            return zero;
    }
}

static toad_value_t eval_oop_member(const toad_node_t *node, toad_env_t *env, toad_value_t obj) {
    const char *member = node->data.member_access.member;
    if (toad_accessor_kind(member)) return throw_error(env, node, "Unknown property '%s'", member);
    toad_instance_t *self = obj.type == TOAD_VAL_INSTANCE ? obj.data.instance_val.instance : NULL;
    const toad_property_t *property = toad_class_property(self ? self->klass : obj.data.class_val.klass,
                                                         member, !self);
    if (property) return toad_read_property(property, self, env, node->data.member_access.object);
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
    {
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
            return eval_static_method_value(static_method);
        }
        return throw_error(env, node, "Class has no static field or method '%s'", member);
    }
}

static toad_value_t eval_member_set(const toad_node_t *node, toad_env_t *env) {
    const toad_node_t *target = node->data.member_set.object;
    const char *member = node->data.member_set.member;
    const char *name = NULL;
    toad_instance_t *instance = NULL;
    toad_class_t *klass = NULL;
    uint64_t revision = 0;
    int map = 0;
    toad_value_t zero = toad_val_num(0);
    if (!target || !member || !env)
        return throw_error(env, node, "Invalid member assignment");

    if (target->type == TOAD_NODE_SUPER) {
        if (!target->data.super_expr.member || target->data.super_expr.is_call)
            return throw_error(env, node, "super field assignment is only valid inside class methods");
        toad_class_t *owner = eval_current_class(env);
        if (!owner) return throw_error(env, node, "super is only valid inside class methods");
        klass = owner->prototype;
        if (!klass) return throw_error(env, node, "Class '%s' has no parent class",
                                      owner->name ? owner->name : "<unknown>");
        if (!env->current_method_is_static) {
            toad_value_t self = toad_env_get(env, "this");
            if (self.type != TOAD_VAL_INSTANCE)
                return throw_error(env, node, "super is only valid inside instance methods or constructors");
            instance = self.data.instance_val.instance;
        }
    } else if (target->type == TOAD_NODE_VARIABLE || target->type == TOAD_NODE_THIS) {
        name = target->type == TOAD_NODE_THIS ? "this" : target->data.variable.name;
        int selected = toad_env_select_collection(env, name, &revision);
        if (target->type == TOAD_NODE_THIS && (!selected || env->current_method_is_static))
            return throw_error(env, node, "this is only valid inside instance methods or constructors");
        if (!selected)
            return throw_error(env, node, "Unknown or uninitialized binding '%s'", name);
        toad_value_t obj = toad_env_get(env, name);
        int declared = toad_ambient_read(target);
        if (declared && !toad_check_value(target->annotation, obj, env, target, name))
            return zero;
        if (toad_value_is_object_like(&obj)) {
            if (selected < 0 || declared)
                return throw_error(env, node, "Cannot reassign constant '%s'", name);
            map = 1;
        } else if (obj.type == TOAD_VAL_INSTANCE) {
            instance = obj.data.instance_val.instance;
            klass = instance->klass;
        } else if (obj.type == TOAD_VAL_CLASS) {
            klass = obj.data.class_val.klass;
        } else {
            return throw_error(env, node, "Member assignment '%s' requires a map, instance, or class",
                               member);
        }
    } else {
        return throw_error(env, node, "Member assignment '%s' requires a variable receiver, this, or static super",
                           member);
    }

    toad_class_t *owner = NULL;
    const toad_property_t *property = map ? NULL : toad_class_property(klass, member, !instance);
    if (!map) {
        int access = instance ? toad_class_get_instance_field_access(klass, member, &owner)
                              : toad_class_get_static_field_access(klass, member, &owner);
        if (!can_access_declared_field(env, owner, access, target, member))
            return throw_field_access_error(env, node, member, access);
    }
    const toad_node_t *expr = node->data.member_set.value;
    toad_value_t old = zero;
    int increment = node->update == TOAD_UPDATE_PREFIX || node->update == TOAD_UPDATE_POSTFIX;
    if (toad_conditional_update(node->update)) {
        /* Ordinary conditional writes are lowered to indexed paths. */
        if (target->type != TOAD_NODE_SUPER)
            return throw_error(env, node, "Invalid conditional member assignment");
        toad_value_t current = toad_eval(target, env);
        if (env->aborted || env->flow != toad_FLOW_NORMAL ||
            !update_required(node->update, current)) return current;
        toad_value_destroy(&current);
    } else if (increment) {
        old = toad_eval(expr->data.binary.left, env);
        if (env->aborted || env->flow != toad_FLOW_NORMAL) return old;
        if (old.type != TOAD_VAL_INTEGER && old.type != TOAD_VAL_NUMBER) {
            toad_value_destroy(&old);
            return throw_error(env, node, "Update requires a numeric member");
        }
    }
    toad_value_t val = increment
        ? eval_binary_values(node, env, expr->data.binary.op, old, toad_val_int(1))
        : toad_eval(expr, env);
    if (env->aborted || env->flow != toad_FLOW_NORMAL) return val;

    if (map) {
        toad_value_t *dest = toad_env_edit_collection(env, name, revision);
        if (!dest) {
            toad_value_destroy(&val);
            if (env->aborted) return zero;
            return throw_error(env, node, "Member receiver '%s' was replaced", name);
        }
        if (!toad_check_element(env, node, name, member, 0, val)) {
            toad_value_destroy(&val);
            return zero;
        }
        int ok = toad_map_set(dest, member, val) == 0;
        if (ok) toad_note_collection_write(env, (uintptr_t)dest->data.map.htab, member, 0);
        toad_value_destroy(&val);
        if (!ok) return throw_error(env, node, "Cannot write map '%s'", name);
        return node->update == TOAD_UPDATE_POSTFIX ? old : toad_map_get(dest, member);
    }

    /* An effectful expression can replace the object. Check the binding
     * before using the selected instance or class again. */
    if (name && (property || (!node->update && eval_may_rebind(expr)))) {
        uint64_t now;
        if (!toad_env_select_collection(env, name, &now) || now != revision) {
            toad_value_destroy(&val);
            return throw_error(env, node, "Member receiver '%s' was replaced", name);
        }
    }
    if (name && !toad_check_element(env, node, name, member, 0, val)) {
        toad_value_destroy(&val);
        return zero;
    }
    if (!eval_preserve_borrowed(&val, env)) return zero;
    if (!toad_check_class_write(owner ? owner : klass, member, instance, 1, target, env, &val)) {
        toad_value_destroy(&val);
        return zero;
    }
    if (property) {
        if (!toad_write_property(property, instance, &val, env, target)) {
            toad_value_destroy(&val);
            return zero;
        }
        return node->update == TOAD_UPDATE_POSTFIX ? old : val;
    }
    char error[256];
    int ok = instance ? toad_instance_set_field_checked(instance, member, val, error, sizeof(error))
                      : toad_class_set_static_field_checked(klass, member, val, error, sizeof(error));
    if (!ok) {
        toad_value_destroy(&val);
        return throw_error(env, node, "%s", error);
    }
    return node->update == TOAD_UPDATE_POSTFIX ? old : val;
}

static TOAD_EVAL_NOINLINE toad_value_t eval_member_node(const toad_node_t *node, toad_env_t *env) {
    toad_value_t zero = toad_val_num(0.0);
    switch (node->type) {
        case TOAD_NODE_MEMBER_ACCESS: {
            toad_value_t obj = toad_eval(node->data.member_access.object, env);
            const char *member = node->data.member_access.member;
            if (env && (env->aborted || env->flow != toad_FLOW_NORMAL)) return obj;
            if ((node->optional_chain || node->data.member_access.optional) && obj.type == TOAD_VAL_NULL) {
                toad_value_t null_val = { .type = TOAD_VAL_NULL };
                return null_val;
            }

            if (obj.type == TOAD_VAL_INSTANCE || obj.type == TOAD_VAL_CLASS) {
                toad_value_t result = eval_oop_member(node, env, obj);
                if (obj.ownership == TOAD_VALUE_OWNED) {
                    if (env->flow == toad_FLOW_NORMAL && !env->aborted &&
                        !eval_preserve_borrowed(&result, env)) result = zero;
                    toad_value_destroy(&obj);
                }
                return result;
            }

            if (toad_value_is_object_like(&obj)) {
                toad_value_t *slot = toad_map_get_ptr(&obj, member);
                toad_value_t item = slot ? toad_value_borrow(*slot)
                                         : (toad_value_t){.type = TOAD_VAL_NULL};
                if (obj.ownership == TOAD_VALUE_OWNED) {
                    item = toad_value_clone_to_env(item, env);
                    toad_value_destroy(&obj);
                }
                return item;
            }
            if ((obj.type == TOAD_VAL_LIST || obj.type == TOAD_VAL_SET) &&
                strcmp(member, "length") == 0) {
                size_t count = obj.data.list.count;
                toad_value_destroy(&obj);
                return toad_val_num((double)count);
            }
            /* String property access */
            if ((obj.type == TOAD_VAL_STRING || obj.type == TOAD_VAL_BYTES ||
                 obj.type == TOAD_VAL_VECTOR) && strcmp(member, "length") == 0) {
                size_t length = obj.type == TOAD_VAL_VECTOR ? obj.data.vector.size :
                                obj.type == TOAD_VAL_BYTES ? obj.data.bytes.len : obj.data.string.len;
                toad_value_destroy(&obj);
                return toad_val_num((double)length);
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
                if (toad_enum_member_get(obj, member, &enum_member)) {
                    if (enum_member.type == TOAD_VAL_STRING)
                        enum_member = toad_value_clone_to_env(enum_member, env);
                    toad_value_destroy(&obj);
                    return enum_member;
                }
            }
            if (obj.type == TOAD_VAL_TYPED_ARRAY) {
                toad_value_t typed_array_member;
                if (toad_typed_array_member_get(obj, member, &typed_array_member)) {
                    toad_value_destroy(&obj);
                    return typed_array_member;
                }
            }
            const char *kind = type_name(obj.type);
            toad_value_destroy(&obj);
            return throw_error(env, node, "Member access '%s' is invalid for %s",
                               member ? member : "<null>", kind);
        }
        case TOAD_NODE_MEMBER_SET:
            return eval_member_set(node, env);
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
    if (node->annotation && !node->optional_parameter &&
        !toad_check_value(node->annotation,val,env,node,name)) {
        toad_value_destroy(&val);
        return zero;
    }
    toad_env_t *dst = node->data.assignment.declaration == toad_TOKEN_VAR
                          ? toad_env_function_scope(env) : env;
    /* A captured variable may live in a different arena. Bind a borrowed
     * view so both retention in the same pool and copying to another pool
     * leave exactly one evaluation temporary for us to release. */
    toad_value_t input = val.ownership == TOAD_VALUE_OWNED ? toad_value_borrow(val) : val;
    if (node->type == TOAD_NODE_CONSTANT_DECL) {
        if (node->type_args) toad_map_freeze_enum(&input);
        if (!toad_env_bind_constant(dst, name, input)) {
            toad_value_destroy(&val);
            if (env->aborted) return zero;
            return throw_error(env, node, "Cannot redeclare constant '%s'", name);
        }
    } else if (node->data.assignment.declaration) {
        if (toad_env_binding_is_constant(dst, name, 1)) {
            toad_value_destroy(&val);
            return throw_error(env, node, "Cannot redeclare constant '%s'", name);
        }
        if (node->data.assignment.declaration == toad_TOKEN_VAR && node->optional_parameter) {
            if (!toad_env_reserve_var(dst, name)) env->aborted |= dst->aborted;
            val = toad_env_get(dst, name);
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

static toad_value_t eval_block_contents(const toad_node_t *node, toad_env_t *env) {
    toad_value_t result = toad_val_num(0);
    if (!eval_prepare_block(node, env)) return result;
    for (size_t i = 0; i < node->data.block.count; ++i) {
        toad_value_destroy(&result);
        const toad_node_t *stmt = node->data.block.statements[i];
        result = env && env->parent && !node->data.block.is_program && eval_named_declaration(stmt)
                     ? toad_val_num(0) : toad_eval(stmt, env);
        if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) break;
    }
    return result;
}

static TOAD_EVAL_NOINLINE toad_value_t eval_scoped_block(const toad_node_t *node, toad_env_t *env) {
    toad_env_t child;
    eval_begin_scope(&child, env);
    toad_value_t result = eval_block_contents(node, &child);
    return eval_end_scope(env, &child, result);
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
    const toad_node_t *init_node = node->data.for_loop.init;
    int lexical = env && eval_for_lexical(init_node);
    toad_env_t child, *parent = env;
    toad_value_t zero = toad_val_num(0);
    if (lexical) {
        eval_begin_scope(&child, env);
        env = &child;
        if (!eval_for_bindings(init_node, env, 1))
            return eval_end_scope(parent, env, zero);
    }
    if (node->data.for_loop.init) {
        toad_value_t init = toad_eval(node->data.for_loop.init, env);
        toad_value_destroy(&init);
    }
    if (env && (env->flow != toad_FLOW_NORMAL || env->aborted))
        return lexical ? eval_end_scope(parent, env, zero) : zero;
    /* A closure made in the initializer observes the initial binding,
     * even if the first loop body changes that variable before its post. */
    if (lexical && !eval_for_bindings(init_node, env, 0))
        return eval_end_scope(parent, env, zero);

    toad_gc_window_t window = toad_gc_begin(env);
    toad_value_t last_val = zero;
    while (1) {
        if (node->data.for_loop.condition) {
            if (!eval_condition(node->data.for_loop.condition, env)) break;
        }

        if (env && !eval_loop_tick(env)) break;

        toad_value_destroy(&last_val);
        toad_gc_iteration(&window);
        last_val = toad_eval(node->data.for_loop.body, env);
        if (env && env->flow != toad_FLOW_NORMAL &&
            eval_consume_jump(env, 1) != toad_FLOW_CONTINUE) break;
        if (lexical && !eval_for_bindings(init_node, env, 0)) break;
        if (node->data.for_loop.post) {
            toad_value_t post = toad_eval(node->data.for_loop.post, env);
            toad_value_destroy(&post);
            if (env && env->flow != toad_FLOW_NORMAL) break;
        }
    }
    return lexical ? eval_end_scope(parent, env, last_val) : last_val;
}

static TOAD_EVAL_NOINLINE toad_value_t eval_for_in(const toad_node_t *node, toad_env_t *env) {
    toad_value_t collection = toad_eval(node->data.for_in.collection, env);
    if (!env || env->flow != toad_FLOW_NORMAL || env->aborted) return collection;
    toad_iterator_t it;
    if (!eval_iterator_init(&it, collection, node->data.for_in.of_values, node, env)) {
        eval_iterator_close(&it, env);
        return toad_val_num(0);
    }
    toad_value_t last = toad_val_num(0);
    int decl = node->data.for_in.declaration;
    int lexical = decl == toad_TOKEN_LET || decl == toad_TOKEN_CONST;
    toad_env_t child, *parent = env;
    if (lexical) {
        eval_begin_scope(&child, env);
        env = &child;
    }
    toad_gc_window_t window = toad_gc_begin(env);
    while (!env->aborted && env->flow == toad_FLOW_NORMAL) {
        toad_gc_iteration(&window);
        toad_value_t item;
        int rc = eval_iterator_next(&it, &item, env);
        if (rc <= 0 || !eval_loop_tick(env)) {
            toad_value_destroy(&item);
            break;
        }
        toad_value_destroy(&last);
        int bound = eval_iteration_bind(node, env, item);
        toad_value_destroy(&item);
        if (!bound) break;
        last = toad_eval(node->data.for_in.body, env);
        if (env && env->flow != toad_FLOW_NORMAL &&
            eval_consume_jump(env, 1) != toad_FLOW_CONTINUE) break;
    }
    if (!it.exhausted && it.collection.type == TOAD_VAL_COROUTINE &&
        !env->aborted && eval_preserve_borrowed(&last, env) && env->flow == toad_FLOW_RETURN)
        env->return_value = last;
    eval_iterator_close(&it, env);
    return lexical ? eval_end_scope(parent, env, last) : last;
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
            val.data.function.arg_count = definition->data.func_def.arg_count;
            val.data.function.body = definition->data.func_def.body;
            val.data.function.closure_env = scope;
            val.data.function.owner_class = NULL;
            val.data.function.is_static_method = 0;
            val.data.function.access_level = TOAD_ACCESS_PUBLIC;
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
