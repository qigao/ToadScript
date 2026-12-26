/**
 * @file methods.c
 * @brief Built-in value member access and method dispatch helpers
 */

#include <toad/engine.h>
#include <toad/detail/grammar_gen.h>
#include "internal.h"
#include <toad/class.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * MEMBER_CALL dispatch helpers
 * ========================================================================= */



static toad_value_t *mc_prepare_call_args(mc_ctx_t *mc, toad_value_t *stack_args, size_t stack_cap) {
    size_t call_argc;
    if (!mc || !toad_size_add(mc->argc, 1, &call_argc)) return NULL;
    toad_value_t *call_args = stack_args;

    if (call_argc > stack_cap) {
        size_t bytes;
        if (!toad_size_mul(call_argc, sizeof(toad_value_t), &bytes)) return NULL;
        call_args = (toad_value_t*)malloc(bytes);
        if (!call_args) return NULL;
    }

    call_args[0] = mc->obj;
    for (size_t i = 0; i < mc->argc; ++i) {
        call_args[i + 1] = toad_value_borrow(mc->args[i]);
        if (call_args[i + 1].type == TOAD_VAL_INTEGER) {
            call_args[i + 1] = toad_val_num((double)call_args[i + 1].data.integer);
        }
    }
    return call_args;
}

static toad_value_t unknown_method_error(mc_ctx_t *mc, const char *type_name_str) {
    return throw_error(mc ? mc->env : NULL, mc ? mc->obj_node : NULL,
                       "Unknown %s method '%s'",
                       type_name_str ? type_name_str : "object",
                       (mc && mc->method) ? mc->method : "<null>");
}

int eval_callable_value(toad_value_t callee, const char *name, size_t argc,
                        toad_value_t *args, toad_env_t *env, const toad_node_t *site, toad_value_t *out) {
    if (!out) return 0;

    if (callee.type == TOAD_VAL_CLASS) {
        *out = toad_oop_instantiate_class_value(callee, name, argc, args, env);
        return 1;
    }
    if (callee.type == TOAD_VAL_BOUND_METHOD) {
        *out = eval_call_frame(callee.data.bound_method_val.method, argc, args, env, env,
                               callee.data.bound_method_val.instance, NULL, site);
        return 1;
    }
    if (callee.type == TOAD_VAL_FUNCTION && callee.data.function.body) {
        *out = eval_function_value(callee, argc, args, env, NULL, site);
        return 1;
    }

    return 0;
}

static int rt_dispatch_provider_method(mc_ctx_t *mc, toad_value_t *out) {
    toad_value_t provider;
    char full_name[160];
    toad_value_t stack_args[8];
    toad_value_t *call_args;
    size_t call_argc;

    if (!mc || !out || !mc->method || !mc->env ||
        !toad_value_is_object_like(&mc->obj) ||
        !toad_map_has(&mc->obj, "__ts_method_provider")) {
        return 0;
    }

    provider = toad_map_get(&mc->obj, "__ts_method_provider");
    if (provider.type != TOAD_VAL_STRING || !provider.data.string.data ||
        provider.data.string.len == 0) {
        return 0;
    }

    size_t method_len = strlen(mc->method);
    size_t full_len;
    if (!toad_size_add(provider.data.string.len, method_len, &full_len) ||
        !toad_size_add(full_len, 2, &full_len) || full_len >= sizeof(full_name)) return 0;

    snprintf(full_name, sizeof(full_name), "%.*s.%s",
             (int)provider.data.string.len, provider.data.string.data, mc->method);
    if (!toad_env_has_func(mc->env, full_name) && !toad_find_builtin(full_name, mc->env))
        return 0;

    call_argc = mc->argc + 1;
    call_args = mc_prepare_call_args(mc, stack_args, sizeof(stack_args) / sizeof(stack_args[0]));
    if (!call_args) return 0;

    *out = toad_call_internal(full_name, call_argc, call_args, mc->env);
    if (call_args != stack_args) free(call_args);
    return 1;
}

extern toad_value_t toad_stream_member_call(toad_value_t stream, const char *method,
                                           size_t argc, toad_value_t *args,
                                           toad_env_t *env);

static toad_value_t rt_stream_make(mc_ctx_t *mc, toad_value_t source) {
    toad_value_t stream = toad_val_map();
    if (toad_map_set(&stream, "__ts_stream_kind", toad_val_str(vstr_from_cstr("Toad.Stream.v1"))) ||
        toad_map_set(&stream, "source", source)) {
        toad_value_destroy(&stream);
        return throw_error(mc->env, mc->obj_node, "Failed to create stream");
    }
    return stream;
}

static int rt_stream_is_value(toad_value_t stream) {
    toad_value_t kind;
    const char *marker = "Toad.Stream.v1";
    size_t marker_len = strlen(marker);

    if (stream.type != TOAD_VAL_MAP || !toad_map_has(&stream, "__ts_stream_kind") ||
        !toad_map_has(&stream, "source")) {
        return 0;
    }
    kind = toad_map_get(&stream, "__ts_stream_kind");
    return kind.type == TOAD_VAL_STRING &&
           kind.data.string.len == marker_len &&
           memcmp(kind.data.string.data, marker, marker_len) == 0;
}

static toad_value_t rt_stream_collect(mc_ctx_t *mc) {
    toad_value_t items = toad_val_list_empty();
    if (toad_value_is_object_like(&mc->obj)) {
        toad_map_iter_t it = toad_map_iter_begin(&mc->obj);
        toad_value_t value;
        while (toad_map_iter_next(&it, NULL, &value)) {
            if (toad_list_push(&items, value) != 0) goto failed;
        }
    } else {
        vstr text = mc->obj.data.string;
        size_t start = 0;
        for (size_t i = 0;; ++i) {
            if (i < text.len && text.data[i] != '\n') continue;
            size_t end = i;
            if (end > start && text.data[end - 1] == '\r') --end;
            vstr line = vstr_from_buf(text.data ? text.data + start : "", end - start);
            if (toad_list_push(&items, toad_val_str(line)) != 0) goto failed;
            if (i == text.len) break;
            start = i + 1;
        }
    }
    toad_value_t stream = rt_stream_make(mc, items);
    toad_value_destroy(&items);
    return stream;
failed:
    toad_value_destroy(&items);
    return throw_error(mc->env, mc->obj_node, "Failed to collect stream input");
}

/* A later argument can alias the list or an earlier element. Snapshot a
 * batch before growing the array, and roll back its visible length on error. */
toad_value_t eval_list_method(mc_ctx_t *mc) {
    toad_sequence_op_t op = toad_sequence_op(mc->method);
    if (op != TOAD_SEQ_NONE) return eval_sequence_method(mc, op);
    const char *m = mc->method;
    toad_env_t *env = mc->env;

    if (strcmp(m, "stream") == 0)
        return rt_stream_make(mc, mc->obj);

    if (strcmp(m, "length") == 0 || strcmp(m, "size") == 0)
        return toad_val_num((double)mc->obj.data.list.count);

    if (mc->obj.type == TOAD_VAL_LIST && (strcmp(m, "push") == 0 || strcmp(m, "pop") == 0))
        return toad_env_array_mutate(mc, strcmp(m, "push") == 0);

    if (strcmp(m, "contains") == 0 && mc->argc > 0) {
        for (size_t i = 0; i < mc->obj.data.list.count; ++i) {
            toad_value_t item = mc->obj.data.list.items[i];
            if (values_match(item, mc->args[0]))
                return toad_val_num(1);
        }
        return toad_val_num(0.0);
    }

    if (strcmp(m, "reverse") == 0) {
        toad_value_t reversed = mc->obj.type == TOAD_VAL_SET
                                      ? toad_val_set_empty()
                                      : toad_val_list_empty();
        for (size_t i = 0; i < mc->obj.data.list.count; ++i) {
            if (toad_list_push(
                    &reversed,
                    toad_value_borrow(
                        mc->obj.data.list.items[mc->obj.data.list.count - 1 - i])) != 0) {
                toad_value_destroy(&reversed);
                return throw_error(env, mc->obj_node, "failed to reverse list");
            }
        }
        return reversed;
    }

    return unknown_method_error(mc, mc->obj.type == TOAD_VAL_SET ? "set" : "list");
}

toad_value_t eval_map_method(mc_ctx_t *mc) {
    const toad_node_t *site = mc->site;
    const char *m = mc->method;

    if (rt_stream_is_value(mc->obj))
        return toad_stream_member_call(mc->obj, m, mc->argc, mc->args, mc->env);

    if (strcmp(m, "stream") == 0)
        return rt_stream_collect(mc);

    if (toad_map_has(&mc->obj, m)) {
        toad_value_t callee = toad_map_get(&mc->obj, m);
        if (callee.type == TOAD_VAL_FUNCTION && callee.data.function.body &&
            callee.data.function.body->type == TOAD_NODE_BLOCK &&
            callee.data.function.body->data.block.bind_receiver)
            return eval_function_value(callee, mc->argc, mc->args, mc->env, mc, site);
        toad_value_t result = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
        if (eval_callable_value(callee, m, mc->argc, mc->args, mc->env, site, &result)) {
            return result;
        }
    }

    {
        toad_value_t result = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
        if (rt_dispatch_provider_method(mc, &result)) {
            return result;
        }
    }

    if (strcmp(m, "size") == 0 || strcmp(m, "length") == 0)
        return toad_val_num((double)toad_map_count(&mc->obj));

    toad_sequence_op_t op = toad_sequence_op(m);
    if (op == TOAD_SEQ_KEYS || op == TOAD_SEQ_VALUES || op == TOAD_SEQ_ENTRIES) {
        if (mc->argc)
            return throw_error(mc->env, mc->obj_node, "%s expects no arguments", m);
        return toad_enumerate_own(mc->obj, op, mc->env);
    }
    if (!strcmp(m, "has") || !strcmp(m, "delete")) {
        if (mc->argc != 1 || mc->args[0].type != TOAD_VAL_STRING)
            return throw_error(mc->env, mc->obj_node, "%s expects a string key", m);
        char *key = toad_copy_map_key(mc->obj_node, mc->env, mc->args[0].data.string);
        if (!key) return toad_val_num(0);
        toad_value_t result = !strcmp(m, "has")
            ? toad_val_num(toad_map_has(&mc->obj, key)) : toad_env_delete_map_entry(mc, key);
        free(key);
        return result;
    }

    return unknown_method_error(mc, "map");
}

toad_value_t eval_string_method(mc_ctx_t *mc) {
    const char *m = mc->method;
    toad_value_t stack_args[8];

    if (strcmp(m, "length") == 0 || strcmp(m, "size") == 0)
        return toad_val_num((double)mc->obj.data.string.len);

    if (strcmp(m, "stream") == 0)
        return rt_stream_collect(mc);

    char full_name[128];
    int written = snprintf(full_name, sizeof(full_name), "string.%s", m);
    if (written < 0 || (size_t)written >= sizeof(full_name))
        return unknown_method_error(mc, "string");
    toad_builtin_fn fn = toad_find_builtin(full_name, mc->env);
    if (!fn) fn = toad_string_intrinsic(m);
    if (!fn) fn = toad_registry_find(m);
    if (!fn) return unknown_method_error(mc, "string");
    toad_value_t *call_args = mc_prepare_call_args(mc, stack_args, 8);
    if (!call_args) return throw_error(mc->env, mc->obj_node, "Failed to allocate string arguments");
    toad_value_t result = toad_call_builtin(fn, mc->argc + 1, call_args, mc->env);
    if (call_args != stack_args) free(call_args);
    return result;
}

toad_value_t eval_bytes_method(mc_ctx_t *mc) {
    const char *m = mc->method;
    if (strcmp(m, "length") == 0 || strcmp(m, "size") == 0)
        return toad_val_num((double)mc->obj.data.bytes.len);
    return unknown_method_error(mc, "bytes");
}

static toad_value_t runtime_string_value(mc_ctx_t *mc, const char *text) {
    toad_value_t result = {.type = TOAD_VAL_NULL};
    if (toad_value_copy_to_env(toad_val_str(vstr_from_cstr(text ? text : "")), mc->env,
                               &result) != 0)
        return throw_error(mc->env, mc->obj_node, "Failed to allocate string result");
    return result;
}

toad_value_t eval_uuid_method(mc_ctx_t *mc) {
    char text[SALTS_UUID_STRING_SIZE];
    if (strcmp(mc->method, "toString") != 0 && strcmp(mc->method, "to_string") != 0)
        return unknown_method_error(mc, "uuid");
    if (uuid_format(mc->obj.data.uuid, text, sizeof(text)) != SALTS_OK)
        return throw_error(mc->env, mc->obj_node, "Failed to format UUID");
    return runtime_string_value(mc, text);
}

int toad_datetime_member_get(toad_value_t value, const char *member, toad_value_t *out) {
    const toad_datetime_t *dt;
    time_t ts;
    if (!out || value.type != TOAD_VAL_DATETIME || !member) return 0;
    dt = &value.data.datetime;
    if (strcmp(member, "year") == 0) *out = toad_val_int(dt->year);
    else if (strcmp(member, "month") == 0) *out = toad_val_int(dt->month);
    else if (strcmp(member, "day") == 0) *out = toad_val_int(dt->day);
    else if (strcmp(member, "hour") == 0) *out = toad_val_int(dt->hour);
    else if (strcmp(member, "minute") == 0) *out = toad_val_int(dt->minute);
    else if (strcmp(member, "second") == 0) *out = toad_val_int(dt->second);
    else if (strcmp(member, "millisecond") == 0) *out = toad_val_int(dt->millisecond);
    else if (strcmp(member, "tz_offset") == 0) *out = toad_val_int(dt->tz_offset);
    else if (strcmp(member, "has_tz") == 0) *out = toad_val_bool(dt->has_tz != 0);
    else if (strcmp(member, "day_of_week") == 0) *out = toad_val_int(dt->day_of_week);
    else if (strcmp(member, "timestamp") == 0) {
        datetime_t cdt = toad_datetime_to_c(*dt);
        ts = datetime_to_time(&cdt);
        *out = toad_val_num((double)ts);
    } else {
        return 0;
    }
    return 1;
}

toad_value_t eval_datetime_method(mc_ctx_t *mc) {
    const char *m = mc->method;
    time_t ts;
    char buf[64];
    if (strcmp(m, "timestamp") == 0 || strcmp(m, "to_time") == 0) {
        datetime_t cdt = toad_datetime_to_c(mc->obj.data.datetime);
        ts = datetime_to_time(&cdt);
        return toad_val_num((double)ts);
    }
    if (strcmp(m, "toString") == 0 || strcmp(m, "to_string") == 0 ||
        strcmp(m, "format_rfc822") == 0) {
        datetime_t cdt = toad_datetime_to_c(mc->obj.data.datetime);
        ts = datetime_to_time(&cdt);
        if (ts == (time_t)-1 || datetime_format_rfc822(ts, buf, sizeof(buf)) < 0)
            return toad_val_str(vstr_from_cstr(""));
        return runtime_string_value(mc, buf);
    }
    return unknown_method_error(mc, "datetime");
}

static int runtime_offset_datetime_text(toad_offset_datetime_t value,
                                        char *out, size_t out_size) {
    int offset = value.offset_minutes;
    char sign = '+';
    int hours;
    int minutes;

    if (!out || out_size == 0) return 0;
    if (offset < 0) {
        sign = '-';
        offset = -offset;
    }
    hours = offset / 60;
    minutes = offset % 60;
    return snprintf(out, out_size, "%04d-%02d-%02dT%02d:%02d:%02d%s%c%02d:%02d",
                    value.datetime.year, value.datetime.month, value.datetime.day,
                    value.datetime.hour, value.datetime.minute, value.datetime.second,
                    value.datetime.millisecond > 0 ? "" : "", sign, hours, minutes) > 0;
}

int toad_offset_datetime_member_get(toad_value_t value, const char *member,
                                      toad_value_t *out) {
    if (!out || value.type != TOAD_VAL_OFFSET_DATETIME || !member) return 0;
    if (strcmp(member, "offset_minutes") == 0 || strcmp(member, "tz_offset") == 0)
        *out = toad_val_int(value.data.offset_datetime.offset_minutes);
    else if (strcmp(member, "datetime") == 0)
        *out = toad_val_datetime(toad_datetime_to_c(value.data.offset_datetime.datetime));
    else {
        toad_value_t datetime_value =
            toad_val_datetime(toad_datetime_to_c(value.data.offset_datetime.datetime));
        return toad_datetime_member_get(datetime_value, member, out);
    }
    return 1;
}

toad_value_t eval_offset_datetime_method(mc_ctx_t *mc) {
    char buf[64];
    if (strcmp(mc->method, "timestamp") == 0 || strcmp(mc->method, "to_time") == 0) {
        datetime_t cdt = toad_datetime_to_c(mc->obj.data.offset_datetime.datetime);
        return toad_val_num((double)datetime_to_time(&cdt));
    }
    if (strcmp(mc->method, "toString") == 0 || strcmp(mc->method, "to_string") == 0) {
        if (!runtime_offset_datetime_text(mc->obj.data.offset_datetime, buf, sizeof(buf)))
            return toad_val_str(vstr_from_cstr(""));
        return runtime_string_value(mc, buf);
    }
    return unknown_method_error(mc, "offset_datetime");
}

static int runtime_date_text(toad_date_t date, char *out, size_t out_size) {
    return out && out_size > 0 &&
           snprintf(out, out_size, "%04d-%02d-%02d", date.year, date.month, date.day) > 0;
}

static int runtime_time_text(toad_time_t time, char *out, size_t out_size) {
    if (!out || out_size == 0) return 0;
    if (time.millisecond > 0)
        return snprintf(out, out_size, "%02d:%02d:%02d.%03d", time.hour, time.minute,
                        time.second, time.millisecond) > 0;
    return snprintf(out, out_size, "%02d:%02d:%02d", time.hour, time.minute,
                    time.second) > 0;
}

static int runtime_duration_text(int64_t ms, char *out, size_t out_size) {
    int64_t sign = ms < 0 ? -1 : 1;
    int64_t rem = ms < 0 ? -ms : ms;
    int64_t h = rem / 3600000;
    int64_t m;
    int64_t s;
    rem %= 3600000;
    m = rem / 60000;
    rem %= 60000;
    s = rem / 1000;
    rem %= 1000;
    if (!out || out_size == 0) return 0;
    return snprintf(out, out_size, "%s%lld:%02lld:%02lld.%03lld",
                    sign < 0 ? "-" : "", (long long)h, (long long)m,
                    (long long)s, (long long)rem) > 0;
}

static int runtime_decimal_text(toad_decimal_t value, char *out, size_t out_size) {
    char digits[32];
    char *p = digits + sizeof(digits);
    uint64_t mag;
    size_t digit_count;
    size_t pos = 0;
    int negative;

    if (!out || out_size == 0 || value.scale < 0) return 0;
    while (value.scale > 0 && value.mantissa % 10 == 0) {
        value.mantissa /= 10;
        value.scale--;
    }
    if (value.mantissa == 0) value.scale = 0;
    negative = value.mantissa < 0;
    mag = negative ? (uint64_t)(-(value.mantissa + 1)) + 1ULL : (uint64_t)value.mantissa;
    *--p = '\0';
    do {
        *--p = (char)('0' + (mag % 10ULL));
        mag /= 10ULL;
    } while (mag != 0);
    digit_count = strlen(p);
    if (negative) {
        if (pos + 1 >= out_size) return 0;
        out[pos++] = '-';
    }
    if (value.scale == 0) {
        if (pos + digit_count >= out_size) return 0;
        memcpy(out + pos, p, digit_count + 1);
        return 1;
    }
    if ((size_t)value.scale >= digit_count) {
        size_t zeros = (size_t)value.scale - digit_count;
        if (pos + 2 + zeros + digit_count >= out_size) return 0;
        out[pos++] = '0';
        out[pos++] = '.';
        while (zeros-- > 0) out[pos++] = '0';
        memcpy(out + pos, p, digit_count);
        pos += digit_count;
        out[pos] = '\0';
        return 1;
    }
    {
        size_t whole = digit_count - (size_t)value.scale;
        if (pos + digit_count + 1 >= out_size) return 0;
        memcpy(out + pos, p, whole);
        pos += whole;
        out[pos++] = '.';
        memcpy(out + pos, p + whole, (size_t)value.scale);
        pos += (size_t)value.scale;
        out[pos] = '\0';
        return 1;
    }
}

int toad_date_member_get(toad_value_t value, const char *member, toad_value_t *out) {
    if (!out || value.type != TOAD_VAL_DATE || !member) return 0;
    if (strcmp(member, "year") == 0) *out = toad_val_int(value.data.date.year);
    else if (strcmp(member, "month") == 0) *out = toad_val_int(value.data.date.month);
    else if (strcmp(member, "day") == 0) *out = toad_val_int(value.data.date.day);
    else return 0;
    return 1;
}

int toad_time_member_get(toad_value_t value, const char *member, toad_value_t *out) {
    if (!out || value.type != TOAD_VAL_TIME || !member) return 0;
    if (strcmp(member, "hour") == 0) *out = toad_val_int(value.data.time.hour);
    else if (strcmp(member, "minute") == 0) *out = toad_val_int(value.data.time.minute);
    else if (strcmp(member, "second") == 0) *out = toad_val_int(value.data.time.second);
    else if (strcmp(member, "millisecond") == 0) *out = toad_val_int(value.data.time.millisecond);
    else return 0;
    return 1;
}

int toad_duration_member_get(toad_value_t value, const char *member, toad_value_t *out) {
    if (!out || value.type != TOAD_VAL_DURATION || !member) return 0;
    if (strcmp(member, "milliseconds") == 0 || strcmp(member, "ms") == 0)
        *out = toad_val_int(value.data.duration_ms);
    else if (strcmp(member, "seconds") == 0)
        *out = toad_val_num((double)value.data.duration_ms / 1000.0);
    else return 0;
    return 1;
}

int toad_decimal_member_get(toad_value_t value, const char *member, toad_value_t *out) {
    if (!out || value.type != TOAD_VAL_DECIMAL || !member) return 0;
    if (strcmp(member, "mantissa") == 0)
        *out = toad_val_int(value.data.decimal.mantissa);
    else if (strcmp(member, "scale") == 0)
        *out = toad_val_int(value.data.decimal.scale);
    else return 0;
    return 1;
}

int toad_money_member_get(toad_value_t value, const char *member, toad_value_t *out) {
    if (!out || value.type != TOAD_VAL_MONEY || !member) return 0;
    if (strcmp(member, "amount") == 0) *out = toad_val_decimal(value.data.money.amount);
    else if (strcmp(member, "currency") == 0) {
        vstr sv;
        sv.data = value.data.money.currency;
        sv.len = 3;
        *out = toad_val_str(sv);
    } else return 0;
    return 1;
}

int toad_enum_member_get(toad_value_t value, const char *member, toad_value_t *out) {
    if (!out || (value.type != TOAD_VAL_ENUM && value.type != TOAD_VAL_FLAGS) || !member)
        return 0;
    if (strcmp(member, "value") == 0) *out = toad_val_int(value.data.enum_val.value);
    else if (strcmp(member, "name") == 0 || strcmp(member, "symbol") == 0)
        *out = toad_val_str(toad_enum_symbol(value));
    else if (strcmp(member, "type") == 0)
        *out = toad_val_str(toad_enum_type_name(value));
    else if (strcmp(member, "is_flags") == 0)
        *out = toad_val_bool(value.type == TOAD_VAL_FLAGS);
    else return 0;
    return 1;
}

static const char *runtime_typed_array_kind_name(toad_typed_array_kind_t kind) {
    switch (kind) {
        case TOAD_TYPED_I32: return "i32";
        case TOAD_TYPED_I64: return "i64";
        case TOAD_TYPED_F32: return "f32";
        case TOAD_TYPED_F64: return "f64";
        default: return "";
    }
}

toad_value_t toad_typed_array_get_value(toad_value_t value, size_t index) {
    if (value.type != TOAD_VAL_TYPED_ARRAY || !value.data.typed_array.data ||
        index >= value.data.typed_array.count)
        return toad_val_num(0);
    switch (value.data.typed_array.kind) {
        case TOAD_TYPED_I32:
            return toad_val_int(((const int32_t *)value.data.typed_array.data)[index]);
        case TOAD_TYPED_I64:
            return toad_val_int(((const int64_t *)value.data.typed_array.data)[index]);
        case TOAD_TYPED_F32:
            return toad_val_num((double)((const float *)value.data.typed_array.data)[index]);
        case TOAD_TYPED_F64:
            return toad_val_num(((const double *)value.data.typed_array.data)[index]);
        default:
            return toad_val_num(0);
    }
}

int toad_typed_array_member_get(toad_value_t value, const char *member,
                                  toad_value_t *out) {
    if (!out || value.type != TOAD_VAL_TYPED_ARRAY || !member) return 0;
    if (strcmp(member, "length") == 0 || strcmp(member, "size") == 0)
        *out = toad_val_int((int64_t)value.data.typed_array.count);
    else if (strcmp(member, "kind") == 0)
        *out = toad_val_str(vstr_from_cstr(runtime_typed_array_kind_name(value.data.typed_array.kind)));
    else return 0;
    return 1;
}

toad_value_t eval_typed_array_method(mc_ctx_t *mc) {
    toad_sequence_op_t op = toad_sequence_op(mc->method);
    if (op != TOAD_SEQ_NONE) return eval_sequence_method(mc, op);
    const char *m = mc->method;
    if (strcmp(m, "length") == 0 || strcmp(m, "size") == 0)
        return toad_val_int((int64_t)mc->obj.data.typed_array.count);
    if (strcmp(m, "kind") == 0)
        return runtime_string_value(mc,
                                    runtime_typed_array_kind_name(mc->obj.data.typed_array.kind));
    if (strcmp(m, "toList") == 0 || strcmp(m, "to_list") == 0) {
        toad_value_t list = toad_val_list_empty();
        for (size_t i = 0; i < mc->obj.data.typed_array.count; ++i) {
            if (toad_list_push(&list, toad_typed_array_get_value(mc->obj, i)) != 0) {
                toad_value_destroy(&list);
                return throw_error(mc->env, mc->obj_node, "Failed to convert typed array to list");
            }
        }
        return list;
    }
    if (strcmp(m, "toVector") == 0 || strcmp(m, "to_vector") == 0) {
        size_t count = mc->obj.data.typed_array.count;
        toad_value_t vector;
        if (!mc->env || toad_alloc_vector(&mc->env->arena, count, count, &vector) != 0)
            return throw_error(mc->env, mc->obj_node, "Failed to convert typed array to vector");
        for (size_t i = 0; i < count; ++i)
            vector.data.vector.data[i] = val_to_double(toad_typed_array_get_value(mc->obj, i));
        return vector;
    }
    return unknown_method_error(mc, "typed_array");
}

toad_value_t eval_date_method(mc_ctx_t *mc) {
    char buf[32];
    if (strcmp(mc->method, "toString") != 0 && strcmp(mc->method, "to_string") != 0)
        return unknown_method_error(mc, "date");
    if (!runtime_date_text(mc->obj.data.date, buf, sizeof(buf)))
        return toad_val_str(vstr_from_cstr(""));
    return runtime_string_value(mc, buf);
}

toad_value_t eval_time_method(mc_ctx_t *mc) {
    char buf[32];
    if (strcmp(mc->method, "toString") != 0 && strcmp(mc->method, "to_string") != 0)
        return unknown_method_error(mc, "time");
    if (!runtime_time_text(mc->obj.data.time, buf, sizeof(buf)))
        return toad_val_str(vstr_from_cstr(""));
    return runtime_string_value(mc, buf);
}

toad_value_t eval_duration_method(mc_ctx_t *mc) {
    char buf[64];
    if (strcmp(mc->method, "milliseconds") == 0 || strcmp(mc->method, "ms") == 0)
        return toad_val_int(mc->obj.data.duration_ms);
    if (strcmp(mc->method, "seconds") == 0)
        return toad_val_num((double)mc->obj.data.duration_ms / 1000.0);
    if (strcmp(mc->method, "toString") == 0 || strcmp(mc->method, "to_string") == 0) {
        if (!runtime_duration_text(mc->obj.data.duration_ms, buf, sizeof(buf)))
            return toad_val_str(vstr_from_cstr(""));
        return runtime_string_value(mc, buf);
    }
    return unknown_method_error(mc, "duration");
}

toad_value_t eval_decimal_method(mc_ctx_t *mc) {
    char buf[64];
    if (strcmp(mc->method, "mantissa") == 0)
        return toad_val_int(mc->obj.data.decimal.mantissa);
    if (strcmp(mc->method, "scale") == 0)
        return toad_val_int(mc->obj.data.decimal.scale);
    if (strcmp(mc->method, "toString") == 0 || strcmp(mc->method, "to_string") == 0) {
        if (!runtime_decimal_text(mc->obj.data.decimal, buf, sizeof(buf)))
            return toad_val_str(vstr_from_cstr(""));
        return runtime_string_value(mc, buf);
    }
    return unknown_method_error(mc, "decimal");
}

toad_value_t eval_vector_method(mc_ctx_t *mc) {
    toad_sequence_op_t op = toad_sequence_op(mc->method);
    if (op != TOAD_SEQ_NONE) return eval_sequence_method(mc, op);
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    const char *m = mc->method;
    toad_value_t stack_args[8];

    if (strcmp(m, "length") == 0 || strcmp(m, "size") == 0)
        return toad_val_num((double)mc->obj.data.vector.size);

    if (strcmp(m, "stream") == 0)
        return rt_stream_make(mc, mc->obj);

    if (strcmp(m, "push") == 0 || strcmp(m, "pop") == 0)
        return toad_env_array_mutate(mc, strcmp(m, "push") == 0);

    if (strcmp(m, "reverse") == 0) {
        size_t count = mc->obj.data.vector.size;
        toad_value_t result;
        if (toad_alloc_vector(&mc->env->arena, count, count, &result) != 0)
            return throw_error(mc->env, mc->obj_node, "Cannot allocate reversed vector");
        for (size_t i = 0; i < count; ++i)
            result.data.vector.data[i] = mc->obj.data.vector.data[count - 1 - i];
        return result;
    }

    /* Registry dispatch: try multiple namespace prefixes */
    size_t call_argc = mc->argc + 1;
    toad_value_t *call_args = mc_prepare_call_args(mc, stack_args, 8);
    if (!call_args) return zero;

    static const char *prefixes[] = { "vec_", "ta.", "ts.", "stats.", "math.", NULL };
    toad_builtin_fn fn = NULL;
    char full_name[128];

    for (const char **p = prefixes; *p && !fn; ++p) {
        snprintf(full_name, sizeof(full_name), "%s%s", *p, m);
        fn = toad_find_builtin(full_name, mc->env);
    }
    if (!fn) fn = toad_find_builtin(m, mc->env);

    toad_value_t result = zero;
    int handled = 0;
    if (fn) {
        result = toad_call_builtin(fn, call_argc, call_args, mc->env);
        handled = 1;
    } else {
        /* Inline implementations for basic vector ops */
        if (strcmp(m, "sum") == 0) {
            double sum = 0;
            for (size_t i = 0; i < mc->obj.data.vector.size; ++i) sum += mc->obj.data.vector.data[i];
            result = toad_val_num(sum);
            handled = 1;
        } else if (strcmp(m, "avg") == 0 || strcmp(m, "mean") == 0) {
            if (mc->obj.data.vector.size > 0) {
                double sum = 0;
                for (size_t i = 0; i < mc->obj.data.vector.size; ++i) sum += mc->obj.data.vector.data[i];
                result = toad_val_num(sum / (double)mc->obj.data.vector.size);
            } else {
                result = toad_val_num(0.0);
            }
            handled = 1;
        } else if (strcmp(m, "min") == 0 && mc->obj.data.vector.size > 0) {
            double v = mc->obj.data.vector.data[0];
            for (size_t i = 1; i < mc->obj.data.vector.size; ++i)
                if (mc->obj.data.vector.data[i] < v) v = mc->obj.data.vector.data[i];
            result = toad_val_num(v);
            handled = 1;
        } else if (strcmp(m, "max") == 0 && mc->obj.data.vector.size > 0) {
            double v = mc->obj.data.vector.data[0];
            for (size_t i = 1; i < mc->obj.data.vector.size; ++i)
                if (mc->obj.data.vector.data[i] > v) v = mc->obj.data.vector.data[i];
            result = toad_val_num(v);
            handled = 1;
        }
    }
    if (call_args != stack_args) free(call_args);
    if (!handled) return unknown_method_error(mc, "vector");
    return result;
}

toad_value_t eval_async_method(mc_ctx_t *mc) {
    if (!vstr_eq(toad_enum_type_name(mc->obj), vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE)))
        return unknown_method_error(mc, "enum");
    const char *name = NULL;
    if (strcmp(mc->method, "then") == 0) name = TOAD_ASYNC_THEN_NAME;
    if (strcmp(mc->method, "catch") == 0) name = TOAD_ASYNC_CATCH_NAME;
    if (strcmp(mc->method, "finally") == 0) name = TOAD_ASYNC_FINALLY_NAME;
    if (!name) return unknown_method_error(mc, "Promise");
    if (mc->argc > 2)
        return throw_error(mc->env, mc->obj_node, "Too many Promise callbacks");
    toad_value_t args[3] = {mc->obj};
    for (size_t i = 0; i < mc->argc; ++i) args[i + 1] = toad_value_borrow(mc->args[i]);
    return toad_call_promise(mc->env, mc->site, name, mc->argc + 1, args);
}

