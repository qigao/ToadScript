/* Shared array operations for numeric vectors, mixed lists and typed arrays. */
#include "internal.h"
#include "var_inline.h"

toad_sequence_op_t toad_sequence_op(const char *name) {
    static const struct {
        const char *name;
        toad_sequence_op_t op;
    } methods[] = {
        {"map", TOAD_SEQ_MAP}, {"filter", TOAD_SEQ_FILTER}, {"forEach", TOAD_SEQ_FOREACH},
        {"reduce", TOAD_SEQ_REDUCE}, {"reduceRight", TOAD_SEQ_REDUCE_RIGHT},
        {"every", TOAD_SEQ_EVERY}, {"some", TOAD_SEQ_SOME}, {"find", TOAD_SEQ_FIND},
        {"findIndex", TOAD_SEQ_FIND_INDEX}, {"includes", TOAD_SEQ_INCLUDES},
        {"at", TOAD_SEQ_AT}, {"slice", TOAD_SEQ_SLICE}, {"join", TOAD_SEQ_JOIN},
        {"flat", TOAD_SEQ_FLAT}, {"flatMap", TOAD_SEQ_FLAT_MAP}, {"concat", TOAD_SEQ_CONCAT},
        {"keys", TOAD_SEQ_KEYS}, {"values", TOAD_SEQ_VALUES}, {"entries", TOAD_SEQ_ENTRIES},
        {"toReversed", TOAD_SEQ_TO_REVERSED}, {"findLast", TOAD_SEQ_FIND_LAST},
        {"findLastIndex", TOAD_SEQ_FIND_LAST_INDEX}, {"indexOf", TOAD_SEQ_INDEX_OF},
        {"lastIndexOf", TOAD_SEQ_LAST_INDEX_OF}, {"sort", TOAD_SEQ_SORT}, {"toSorted", TOAD_SEQ_SORT}
    };
    if (name)
        for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); ++i)
            if (*name == *methods[i].name && !strcmp(name, methods[i].name))
                return methods[i].op;
    return TOAD_SEQ_NONE;
}

static toad_value_t copy_result(toad_value_t value, toad_env_t *env) {
    toad_value_t result;
    if (toad_value_copy_to_env(value, env, &result) != 0)
        return (toad_value_t){.type = TOAD_VAL_NULL};
    return result;
}

/* The destination is exclusively owned and the batch is already stable.
 * Converting the dense prefix to a list commits only after every copy succeeds. */
int toad_vector_extend(toad_value_t *vec, const toad_value_t *args, size_t argc,
                       mem_pool_t *arena, int pack_integers) {
    size_t old = vec->data.vector.size, length;
    if (!argc) return 1;
    if (!toad_size_add(old, argc, &length)) return 0;
    for (size_t i = 0; i < argc; ++i) {
        if (args[i].type == TOAD_VAL_NUMBER || (pack_integers && toad_fits_vector(args[i])))
            continue;
        toad_value_t list = toad_val_list_empty();
        for (size_t j = 0; j < length; ++j) {
            toad_value_t value = j < old ? toad_val_num(vec->data.vector.data[j]) : args[j - old];
            if (toad_list_push(&list, value) != 0) {
                toad_value_destroy(&list);
                return 0;
            }
        }
        toad_value_destroy(vec);
        *vec = list;
        return 1;
    }
    if (length > SIZE_MAX / sizeof(double)) return 0;
    if (!vec->storage || mem_buffer_capacity(vec->storage) / sizeof(double) < length) {
        size_t capacity = length;
        if (old <= SIZE_MAX / (2 * sizeof(double)) && old * 2 > length) capacity = old * 2;
        toad_value_t replacement;
        if (toad_alloc_vector(arena, length, capacity, &replacement) != 0) return 0;
        if (old) memcpy(replacement.data.vector.data, vec->data.vector.data, old * sizeof(double));
        toad_value_destroy(vec);
        *vec = replacement;
    }
    for (size_t i = 0; i < argc; ++i)
        vec->data.vector.data[old + i] = val_to_double(args[i]);
    vec->data.vector.size = length;
    mem_set_used(vec->storage, length * sizeof(double));
    return 1;
}

static int append_result(toad_value_t *out, toad_value_t item, toad_env_t *env, int pack) {
    if (out->type == TOAD_VAL_VECTOR)
        return toad_vector_extend(out, &item, 1, &env->arena, pack);
    return toad_list_push(out, item) == 0;
}

static int append_result_owned(toad_value_t *out, toad_value_t *item, toad_env_t *env, int pack) {
    if (out->type == TOAD_VAL_VECTOR) {
        if (item->type == TOAD_VAL_NUMBER || (pack && toad_fits_vector(*item)))
            return toad_vector_extend(out, item, 1, &env->arena, pack);
        size_t old = out->data.vector.size;
        toad_value_t list = toad_val_list_empty();
        if (old > 0) {
            (void)toad_list_reserve(&list, old + 1);
            for (size_t j = 0; j < old; ++j) {
                if (toad_list_push(&list, toad_val_num(out->data.vector.data[j])) != 0) {
                    toad_value_destroy(&list);
                    return 0;
                }
            }
        }
        if (toad_list_push_owned(&list, item) != 0) {
            toad_value_destroy(&list);
            return 0;
        }
        toad_value_destroy(out);
        *out = list;
        return 1;
    }
    return toad_list_push_owned(out, item) == 0;
}

static int is_sequence(toad_value_t value) {
    return value.type == TOAD_VAL_VECTOR || value.type == TOAD_VAL_LIST ||
           value.type == TOAD_VAL_TYPED_ARRAY;
}

/* Object helpers use string keys, including the enumeration of array
 * indices. Array.entries() deliberately keeps the numeric index instead. */
toad_value_t toad_enumerate_own(toad_value_t source, toad_sequence_op_t op, toad_env_t *env) {
    int record = toad_value_is_object_like(&source);
    if (!record && !is_sequence(source))
        return throw_error(env, NULL, "Expected an object or array");
    toad_value_t out = toad_val_list_empty();
    size_t count = record ? toad_map_count(&source) : toad_sequence_length(source);
    toad_map_iter_t it = toad_map_iter_begin(&source);
    for (size_t i = 0; i < count; ++i) {
        if (!eval_loop_tick(env)) goto failed;
        char digits[32];
        const char *name = NULL;
        toad_value_t value;
        if (record) {
            if (!toad_map_iter_next(&it, &name, &value)) goto failed;
        } else {
            if (op != TOAD_SEQ_VALUES) {
                int n = snprintf(digits, sizeof(digits), "%zu", i);
                if (n < 0 || (size_t)n >= sizeof(digits)) goto failed;
                name = digits;
            }
            value = toad_sequence_get(source, i);
        }
        toad_value_t pair[2];
        if (op != TOAD_SEQ_VALUES) {
            pair[0] = toad_val_str(vstr_from_cstr(name));
            pair[1] = value;
            value = op == TOAD_SEQ_KEYS ? pair[0] : toad_value_borrow(toad_val_list_ex(pair, 2, 0));
        }
        if (toad_list_push(&out, value) != 0) goto failed;
    }
    return out;
failed:
    toad_value_destroy(&out);
    if (env->aborted) return toad_val_num(0);
    return throw_error(env, NULL, "Cannot enumerate object properties");
}

/* Numeric keys are accepted only when an exact integer can be named. */
char *toad_property_key(toad_value_t value, toad_env_t *env) {
    if (value.type == TOAD_VAL_STRING)
        return toad_copy_map_key(NULL, env, value.data.string);
    if (value.type == TOAD_VAL_INTEGER ||
        (value.type == TOAD_VAL_NUMBER &&
         value.data.number >= -9007199254740991.0 && value.data.number <= 9007199254740991.0 &&
         trunc(value.data.number) == value.data.number)) {
        int64_t index = value.type == TOAD_VAL_INTEGER ? value.data.integer : (int64_t)value.data.number;
        char text[32];
        int n = snprintf(text, sizeof(text), "%lld", (long long)index);
        if (n > 0 && (size_t)n < sizeof(text))
            return toad_copy_map_key(NULL, env, vstr_from_cstr(text));
    }
    throw_error(env, NULL, "Object key must be a string or exact integer");
    return NULL;
}

toad_value_t toad_object_has_own(toad_value_t source, toad_value_t key, toad_env_t *env) {
    if (!toad_value_is_object_like(&source) && !is_sequence(source))
        return throw_error(env, NULL, "Object.hasOwn expects an object or array");
    char *name = toad_property_key(key, env);
    if (!name) return toad_val_bool(0);
    int found = 0;
    if (toad_value_is_object_like(&source)) found = toad_map_has(&source, name);
    else if (!strcmp(name, "length")) found = source.type != TOAD_VAL_TYPED_ARRAY;
    else if (*name && (name[0] != '0' || !name[1])) {
        size_t index = 0;
        const char *p = name;
        for (; *p >= '0' && *p <= '9'; ++p) {
            unsigned digit = (unsigned)(*p - '0');
            if (index > (SIZE_MAX - digit) / 10) break;
            index = index * 10 + digit;
        }
        found = !*p && index < toad_sequence_length(source);
    }
    free(name);
    return toad_val_bool(found);
}

/* For at(), too-negative indices are absent. Slice and includes clamp
 * them to the start. Check the float range before any conversion. */
int eval_sequence_index(toad_value_t value, size_t length, int clamp, size_t *out) {
    int64_t n;
    if (value.type == TOAD_VAL_INTEGER) n = value.data.integer;
    else if (value.type == TOAD_VAL_NUMBER && isfinite(value.data.number)) {
        if (value.data.number >= 0x1p63) { *out = length; return 1; }
        if (value.data.number < -0x1p63) { *out = clamp ? 0 : length; return 1; }
        n = (int64_t)value.data.number;
    } else return 0;
    if (n >= 0) *out = (uint64_t)n >= length ? length : (size_t)n;
    else {
        uint64_t back = (uint64_t)(-(n + 1)) + 1;
        *out = back > length ? (clamp ? 0 : length) : length - (size_t)back;
    }
    return 1;
}

static toad_value_t sequence_join(mc_ctx_t *mc, size_t count) {
    if (mc->argc > 1 || (mc->argc && mc->args[0].type != TOAD_VAL_STRING))
        return throw_error(mc->env, mc->obj_node, "join expects an optional string separator");
    vstr sep = mc->argc ? mc->args[0].data.string : vstr_from_cstr(",");
    tstr text = tstr_new();
    if (!text) goto failed;
    for (size_t i = 0; i < count; ++i) {
        if (!eval_loop_tick(mc->env)) {
            tstr_free(text);
            return toad_val_num(0);
        }
        if (i) {
            tstr next = tstr_cat_len(text, sep.data, sep.len);
            if (!next) goto failed;
            text = next;
        }
        toad_value_t item = toad_sequence_get(mc->obj, i);
        if (item.type != TOAD_VAL_NULL && !append_template_value(&text, item)) goto failed;
    }
    return eval_promote_string(text, mc->obj_node, mc->env);
failed:
    tstr_free(text);
    return throw_error(mc->env, mc->obj_node, "Failed to join array elements");
}

static toad_value_t sequence_indexed(mc_ctx_t *mc, toad_sequence_op_t op, size_t count) {
    size_t start = 0, end = count;
    if (op == TOAD_SEQ_AT) {
        if (mc->argc != 1 || !eval_sequence_index(mc->args[0], count, 0, &start))
            return throw_error(mc->env, mc->obj_node, "at expects one numeric index");
        if (start == count) return (toad_value_t){.type = TOAD_VAL_NULL};
        return copy_result(toad_sequence_get(mc->obj, start), mc->env);
    }
    if (op == TOAD_SEQ_LAST_INDEX_OF) {
        if (!mc->argc || mc->argc > 2 ||
            (mc->argc == 2 && !eval_sequence_index(mc->args[1], count, 0, &start)))
            return throw_error(mc->env, mc->obj_node, "lastIndexOf expects a value and optional start");
        if (mc->argc == 2) {
            if (start < count) end = start + 1;
            else if (val_to_double(mc->args[1]) < 0) end = 0;
        }
        while (end) {
            if (!eval_loop_tick(mc->env)) return toad_val_num(0);
            if (eval_strict_equal(toad_sequence_get(mc->obj, --end), mc->args[0]))
                return toad_val_int((int64_t)end);
        }
        return toad_val_int(-1);
    }
    if (op == TOAD_SEQ_INCLUDES || op == TOAD_SEQ_INDEX_OF) {
        if (!mc->argc || mc->argc > 2 ||
            (mc->argc == 2 && !eval_sequence_index(mc->args[1], count, 1, &start)))
            return throw_error(mc->env, mc->obj_node, "%s expects a value and optional start", mc->method);
        toad_value_t needle = mc->args[0];
        for (size_t i = start; i < count; ++i) {
            if (!eval_loop_tick(mc->env)) return toad_val_num(0);
            toad_value_t item = toad_sequence_get(mc->obj, i);
            if (eval_strict_equal(item, needle) ||
                (op == TOAD_SEQ_INCLUDES && needle.type == TOAD_VAL_NUMBER && item.type == TOAD_VAL_NUMBER &&
                 isnan(needle.data.number) && isnan(item.data.number)))
                return op == TOAD_SEQ_INDEX_OF ? toad_val_num((double)i) : toad_val_bool(1);
        }
        return op == TOAD_SEQ_INDEX_OF ? toad_val_num(-1) : toad_val_bool(0);
    }
    if (mc->argc > 2 || (mc->argc && !eval_sequence_index(mc->args[0], count, 1, &start)) ||
        (mc->argc == 2 && !eval_sequence_index(mc->args[1], count, 1, &end)))
        return throw_error(mc->env, mc->obj_node, "slice expects optional numeric bounds");
    if (end < start) end = start;
    toad_value_t out;
    if (toad_alloc_vector(&mc->env->arena, 0, end - start, &out) != 0)
        return throw_error(mc->env, mc->obj_node, "Failed to allocate slice");
    for (size_t i = start; i < end; ++i) {
        if (!eval_loop_tick(mc->env) || !append_result(&out, toad_sequence_get(mc->obj, i), mc->env, 0)) {
            toad_value_destroy(&out);
            if (mc->env->aborted) return toad_val_num(0);
            return throw_error(mc->env, mc->obj_node, "Failed to copy slice");
        }
    }
    return out;
}

/* Depth describes the number of nested array boundaries to remove. The
 * receiver and children stay pinned by the caller. Grow by actual nesting,
 * never by a user-provided depth. Work is linear in the visited entries. */
typedef struct {
    const toad_value_t *array;
    size_t index;
} flat_frame_t;

static int append_sequence(toad_value_t *out, const toad_value_t *input, size_t depth,
                           toad_env_t *env) {
    enum { INLINE_DEPTH = 4 };
    flat_frame_t local[INLINE_DEPTH] = {{input, 0}}, *frames = local;
    size_t top = 0, capacity = INLINE_DEPTH;
    int ok = 0;
    for (;;) {
        flat_frame_t *frame = &frames[top];
        const toad_value_t *array = frame->array;
        if (frame->index == toad_sequence_length(*array)) {
            if (!top) { ok = 1; break; }
            --top;
            continue;
        }
        if (!eval_loop_tick(env)) break;
        size_t i = frame->index++;
        if (top < depth && array->type == TOAD_VAL_LIST && is_sequence(array->data.list.items[i])) {
            if (top + 1 == capacity) {
                size_t next, bytes;
                if (!toad_size_mul(capacity, 2, &next) ||
                    !toad_size_mul(next, sizeof(*frames), &bytes)) break;
                int inline_frames = frames == local;
                flat_frame_t *grown = inline_frames ? malloc(bytes) : realloc(frames, bytes);
                if (!grown) break;
                if (inline_frames) memcpy(grown, local, sizeof(local));
                frames = grown;
                capacity = next;
            }
            frames[++top] = (flat_frame_t){&array->data.list.items[i], 0};
        } else if (!append_result(out, toad_sequence_get(*array, i), env, 0)) break;
    }
    if (frames != local) free(frames);
    return ok;
}

static int append_expanded(toad_value_t *out, const toad_value_t *item, toad_env_t *env) {
    return is_sequence(*item) ? append_sequence(out, item, 0, env)
                              : append_result(out, *item, env, 0);
}

static int flat_depth(toad_value_t arg, size_t *depth) {
    if (arg.type == TOAD_VAL_INTEGER) {
        if (arg.data.integer < 0 || (uint64_t)arg.data.integer > SIZE_MAX) return 0;
        *depth = (size_t)arg.data.integer;
        return 1;
    }
    if (arg.type != TOAD_VAL_NUMBER || !isfinite(arg.data.number) || arg.data.number < 0 ||
        trunc(arg.data.number) != arg.data.number || arg.data.number >= 0x1p64 ||
        (uint64_t)arg.data.number > SIZE_MAX) return 0;
    *depth = (size_t)arg.data.number;
    return 1;
}

static toad_value_t sequence_copy(mc_ctx_t *mc, toad_sequence_op_t op, size_t count) {
    toad_env_t *env = mc->env;
    size_t depth = 1;
    if (op == TOAD_SEQ_FLAT) {
        if (mc->argc > 1 || (mc->argc && !flat_depth(mc->args[0], &depth)))
            return throw_error(env, mc->obj_node, "flat expects a nonnegative integer depth");
    } else if (op != TOAD_SEQ_CONCAT && mc->argc)
        return throw_error(env, mc->obj_node, "%s expects no arguments", mc->method);

    toad_value_t out;
    if (op == TOAD_SEQ_ENTRIES) out = toad_val_list_empty();
    else if (toad_alloc_vector(&env->arena, 0, count, &out) != 0)
        return throw_error(env, mc->obj_node, "Cannot allocate array result");
    if (op == TOAD_SEQ_FLAT || op == TOAD_SEQ_CONCAT || op == TOAD_SEQ_VALUES) {
        if (!append_sequence(&out, &mc->obj, op == TOAD_SEQ_FLAT ? depth : 0, env)) goto failed;
        for (size_t i = 0; op == TOAD_SEQ_CONCAT && i < mc->argc; ++i)
            if (!append_expanded(&out, &mc->args[i], env)) goto failed;
        return out;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!eval_loop_tick(env)) goto failed;
        toad_value_t item;
        if (op == TOAD_SEQ_ENTRIES) {
            toad_value_t pair[] = {toad_val_int((int64_t)i), toad_sequence_get(mc->obj, i)};
            if (toad_list_push(&out, toad_value_borrow(toad_val_list_ex(pair, 2, 0))) != 0)
                goto failed;
            continue;
        }
        item = op == TOAD_SEQ_KEYS ? toad_val_num((double)i) : toad_sequence_get(mc->obj, count - i - 1);
        if (!append_result(&out, item, env, 0)) goto failed;
    }
    return out;
failed:
    toad_value_destroy(&out);
    if (env->aborted) return (toad_value_t){.type = TOAD_VAL_NULL};
    return throw_error(env, mc->obj_node, "Failed to copy array elements for %s", mc->method);
}

static size_t callback_arity(toad_value_t callback, size_t available) {
    size_t arity;
    toad_node_t **params;
    if (callback.type == TOAD_VAL_FUNCTION) {
        arity = toad_func_arg_count(callback);
        params = callback.data.function.arg_params;
    } else {
        toad_func_t *method = callback.data.bound_method_val.method;
        arity = method->data.script.arg_count;
        params = method->data.script.arg_params;
    }
    if (arity && params && params[arity - 1]->type == TOAD_NODE_SPREAD) return available;
    return arity < available ? arity : available;
}

static int sequence_callable(toad_value_t value) {
    return (value.type == TOAD_VAL_FUNCTION && value.data.function.body) ||
           (value.type == TOAD_VAL_BOUND_METHOD && value.data.bound_method_val.method);
}

static toad_value_t sequence_call(toad_value_t callback, size_t arity, toad_value_t *values,
                                  toad_env_t *env, const toad_node_t *site) {
    toad_value_t result;
    if (!eval_callable_value(callback, NULL, arity, values, env, site, &result))
        return throw_error(env, site, "Invalid sequence callback");
    return result;
}

static int put_entry(toad_value_t *out, toad_value_t pair, toad_env_t *env) {
    if (!is_sequence(pair) || toad_sequence_length(pair) != 2) {
        throw_error(env, NULL, "Object.fromEntries expects [key, value] pairs");
        return 0;
    }
    char *name = toad_property_key(toad_sequence_get(pair, 0), env);
    if (!name) return 0;
    int ok = toad_map_set(out, name, toad_sequence_get(pair, 1)) == 0;
    free(name);
    return ok;
}

/* Consume iterators in lockstep with the mapper. Materializing all values
 * first would run later generator side effects after a rejected element. */
toad_value_t toad_collect_iterable(toad_value_t source, const toad_value_t *mapper, int entries,
                                   toad_env_t *env, const toad_node_t *site) {
    if (mapper && !sequence_callable(*mapper))
        return throw_error(env, NULL, "Array.from expects a callable mapper");
    toad_value_t out = entries ? toad_val_object() : toad_val_list_empty();
    if (entries && !out.data.map.htab)
        return throw_error(env, NULL, "Cannot allocate object result");
    if (!entries && (is_sequence(source) || source.type == TOAD_VAL_SET)) {
        size_t hint = toad_sequence_length(source);
        if (hint > 0 && hint <= 65536u) (void)toad_list_reserve(&out, hint);
    }
    toad_value_t fn = mapper ? toad_value_retain(*mapper) : (toad_value_t){.type = TOAD_VAL_NULL};
    size_t arity = mapper ? callback_arity(fn, 2) : 0;
    const toad_type_t *contract = toad_sequence_contract(site);
    toad_iterator_t it;
    int ok = eval_iterator_init(&it, toad_value_borrow(source), 1, NULL, env);
    toad_seq_fast_frame_t fast_frame;
    int fast_ready = (ok && mapper) ? toad_seq_fast_begin(&fast_frame, fn, arity, env, site) : 0;
    toad_gc_window_t window = toad_gc_begin(env);
    while (ok && !env->aborted && env->flow == toad_FLOW_NORMAL) {
        toad_gc_iteration(&window);
        toad_value_t item;
        int next = eval_iterator_next(&it, &item, env);
        if (next <= 0) {
            toad_value_destroy(&item);
            ok = next == 0;
            break;
        }
        ok = eval_loop_tick(env);
        if (ok && contract) {
            if (source.type == TOAD_VAL_VECTOR)
                item = toad_restore_packed_integer(contract->children, item, env);
            ok = toad_check_value(contract->children, item, env, site, "Array.from input");
        }
        if (ok && mapper) {
            toad_value_t args[] = {toad_value_borrow(item), toad_val_int((int64_t)out.data.list.count)};
            toad_value_t mapped;
            if (!fast_ready || !toad_seq_fast_call(&fast_frame, args, &mapped))
                mapped = sequence_call(fn, arity, args, env, site);
            toad_value_destroy(&item);
            item = mapped;
            ok = !env->aborted && env->flow == toad_FLOW_NORMAL;
            if (ok && contract)
                ok = toad_check_value(contract->result, item, env, site, "Array.from result");
        }
        if (ok) ok = entries ? put_entry(&out, item, env) : toad_list_push_owned(&out, &item) == 0;
        toad_value_destroy(&item);
        if (!ok && !env->aborted && env->flow == toad_FLOW_NORMAL)
            throw_error(env, NULL, "Failed to collect iterable element");
    }
    if (fast_ready) toad_seq_fast_end(&fast_frame);
    eval_iterator_close(&it, env);
    toad_value_destroy(&fn);
    if (!ok || env->aborted || env->flow != toad_FLOW_NORMAL) toad_value_destroy(&out);
    return out;
}

/* Converting both operands to double would alias distinct large int64s.
 * Put NaNs after all numbers, preserving their order within the final group. */
static int order_integer_double(int64_t x, double y) {
    if (isnan(y) || y >= 0x1p63) return -1;
    if (y < -0x1p63) return 1;
    int64_t whole = (int64_t)y;
    if (x != whole) return x < whole ? -1 : 1;
    return ((double)whole > y) - ((double)whole < y);
}

static int natural_order(toad_value_t x, toad_value_t y, int *order) {
    if (x.type == TOAD_VAL_STRING && y.type == TOAD_VAL_STRING) {
        vstr a = x.data.string, b = y.data.string;
        size_t size = a.len < b.len ? a.len : b.len;
        int cmp = size ? memcmp(a.data, b.data, size) : 0;
        *order = cmp ? cmp : (a.len > b.len) - (a.len < b.len);
        return 1;
    }
    if ((x.type != TOAD_VAL_NUMBER && x.type != TOAD_VAL_INTEGER) ||
        (y.type != TOAD_VAL_NUMBER && y.type != TOAD_VAL_INTEGER)) return 0;
    if (x.type == TOAD_VAL_INTEGER && y.type == TOAD_VAL_INTEGER) {
        *order = (x.data.integer > y.data.integer) - (x.data.integer < y.data.integer);
    } else if (x.type == TOAD_VAL_INTEGER) {
        *order = order_integer_double(x.data.integer, y.data.number);
    } else if (y.type == TOAD_VAL_INTEGER) {
        *order = -order_integer_double(y.data.integer, x.data.number);
    } else {
        double a = x.data.number, b = y.data.number;
        *order = isnan(a) || isnan(b) ? !!isnan(a) - !!isnan(b) : (a > b) - (a < b);
    }
    return 1;
}

typedef struct {
    mc_ctx_t *call;
    toad_value_t source;
    toad_value_t fn;
    size_t arity;
    toad_gc_window_t window;
    toad_seq_fast_frame_t fast_frame;
    int fast_ready;
} sort_state_t;

static int compare_indices(sort_state_t *sort, size_t left, size_t right, int *order) {
    toad_env_t *env = sort->call->env;
    if (!eval_loop_tick(env)) return 0;
    toad_value_t pair[] = {toad_sequence_get(sort->source, left), toad_sequence_get(sort->source, right)};
    if (!sort->call->argc) {
        if (natural_order(pair[0], pair[1], order)) return 1;
        throw_error(env, sort->call->obj_node, "Expected numbers, strings or a comparison function");
        return 0;
    }
    toad_gc_iteration(&sort->window);
    toad_value_t result;
    if (!sort->fast_ready || !toad_seq_fast_call(&sort->fast_frame, pair, &result))
        result = sequence_call(sort->fn, sort->arity, pair, env, sort->call->site);
    int ok = !env->aborted && env->flow == toad_FLOW_NORMAL;
    if (ok && result.type != TOAD_VAL_INTEGER &&
        (result.type != TOAD_VAL_NUMBER || !isfinite(result.data.number))) {
        throw_error(env, sort->call->obj_node, "Comparator must return a finite number");
        ok = 0;
    }
    if (ok) {
        double n = val_to_double(result);
        *order = (n > 0) - (n < 0);
    }
    toad_value_destroy(&result);
    return ok;
}

/* Merge indices, keeping left ties. Iterative O(n log n) comparisons and
 * O(n) indices avoid both recursion and repeated ownership transfers. */
static toad_value_t sequence_sorted(mc_ctx_t *mc, size_t count) {
    toad_env_t *env = mc->env;
    if (mc->argc > 1 || (mc->argc && !sequence_callable(mc->args[0])))
        return throw_error(env, mc->obj_node, "%s expects an optional comparator", mc->method);
    if (!count) return toad_val_vec(NULL, 0);
    size_t bytes;
    size_t *buffer;
    if (!toad_size_mul(count, 2 * sizeof(*buffer), &bytes) || !(buffer = malloc(bytes)))
        return throw_error(env, mc->obj_node, "Cannot allocate sort indices");
    toad_value_t out = {.type = TOAD_VAL_NULL};
    sort_state_t state = {.call = mc, .source = toad_value_borrow(mc->obj),
                          .fn.type = TOAD_VAL_NULL, .window = toad_gc_begin(env)};
    size_t *indices = buffer, *next = buffer + count;
    int vm_sorted = 0;
    if (mc->argc && count >= 2 && mc->args[0].type == TOAD_VAL_FUNCTION) {
        size_t *vm_indices = NULL;
        vm_sorted = toad_vm_exec_sort_indices(mc->obj, mc->args[0],
                                              callback_arity(mc->args[0], 2), count,
                                              buffer, &vm_indices, mc->obj_node, mc->site, env);
        if (vm_sorted) {
            if (env->aborted || env->flow != toad_FLOW_NORMAL) goto done;
            indices = vm_indices;
        }
    }
    if (!vm_sorted) {
        if (mc->argc) {
            if (!mc->receiver_owned) {
                state.source = copy_result(mc->obj, env);
                if (env->aborted) goto done;
            }
            state.fn = toad_value_retain(mc->args[0]);
            state.arity = callback_arity(state.fn, 2);
            state.fast_ready = toad_seq_fast_begin(&state.fast_frame, state.fn, state.arity, env, mc->site);
        }
        for (size_t i = 0; i < count; ++i) indices[i] = i;
        for (size_t width = 1; width < count; width *= 2) {
            for (size_t base = 0; base < count; base += 2 * width) {
                size_t mid = base + width < count ? base + width : count;
                size_t end = mid + width < count ? mid + width : count;
                size_t a = base, b = mid;
                for (size_t i = base; i < end; ++i) {
                    int cmp = 0;
                    if (a < mid && b < end && !compare_indices(&state, indices[a], indices[b], &cmp))
                        goto done;
                    next[i] = b == end || (a < mid && cmp <= 0) ? indices[a++] : indices[b++];
                }
            }
            size_t *tmp = next;
            next = indices;
            indices = tmp;
        }
    }
    int list_out = state.source.type == TOAD_VAL_LIST &&
                   state.source.data.list.items[indices[0]].type != TOAD_VAL_NUMBER;
    if (list_out) {
        int move_list = state.source.ownership == TOAD_VALUE_OWNED;
        out = toad_val_list_empty();
        if (toad_list_reserve(&out, count) != 0) {
            throw_error(env, mc->obj_node, "Cannot allocate sorted array");
            goto done;
        }
        for (size_t i = 0; i < count; ++i) {
            if (!eval_loop_tick(env)) break;
            int rc = move_list
                         ? toad_list_push_owned(&out, &state.source.data.list.items[indices[i]])
                         : toad_list_push(&out, state.source.data.list.items[indices[i]]);
            if (rc != 0) {
                throw_error(env, mc->obj_node, "Cannot copy sorted array element");
                break;
            }
        }
    } else {
        if (toad_alloc_vector(&env->arena, 0, count, &out) != 0) {
            throw_error(env, mc->obj_node, "Cannot allocate sorted array");
            goto done;
        }
        for (size_t i = 0; i < count; ++i) {
            if (!eval_loop_tick(env)) break;
            if (!append_result(&out, toad_sequence_get(state.source, indices[i]), env, 0)) {
                throw_error(env, mc->obj_node, "Cannot copy sorted array element");
                break;
            }
        }
    }
done:
    if (state.fast_ready) toad_seq_fast_end(&state.fast_frame);
    free(buffer);
    toad_value_destroy(&state.fn);
    toad_value_destroy(&state.source);
    if (env->aborted || env->flow != toad_FLOW_NORMAL) toad_value_destroy(&out);
    return out;
}

toad_value_t eval_sequence_method(mc_ctx_t *mc, toad_sequence_op_t op) {
    toad_env_t *env = mc->env;
    size_t count = toad_sequence_length(mc->obj);
    if (op == TOAD_SEQ_JOIN) return sequence_join(mc, count);
    if (op == TOAD_SEQ_SORT) return sequence_sorted(mc, count);
    if (op == TOAD_SEQ_AT || op == TOAD_SEQ_INCLUDES || op == TOAD_SEQ_SLICE ||
        op == TOAD_SEQ_INDEX_OF || op == TOAD_SEQ_LAST_INDEX_OF)
        return sequence_indexed(mc, op, count);
    if (op == TOAD_SEQ_CONCAT || op == TOAD_SEQ_FLAT || op == TOAD_SEQ_ENTRIES ||
        op == TOAD_SEQ_KEYS || op == TOAD_SEQ_VALUES || op == TOAD_SEQ_TO_REVERSED)
        return sequence_copy(mc, op, count);

    int reduce = op == TOAD_SEQ_REDUCE || op == TOAD_SEQ_REDUCE_RIGHT;
    if (mc->argc < 1 || mc->argc > (reduce ? 2u : 1u) ||
        !sequence_callable(mc->args[0]))
        return throw_error(env, mc->obj_node, "%s expects a callback%s", mc->method,
                           reduce ? " and optional initial value" : "");
    if (reduce && !count && mc->argc == 1)
        return throw_error(env, mc->obj_node, "Cannot reduce an empty array without an initial value");

    const toad_type_t *contract = toad_sequence_contract(mc->site);
    if (contract && reduce) {
        if (mc->argc != 2) return throw_error(env, mc->site, "Typed %s requires an initial value", mc->method);
        if (!toad_check_value(contract->children, mc->args[1], env, mc->site, "Initial value"))
            return toad_val_num(0);
    }

    if ((mc->obj.type == TOAD_VAL_VECTOR || mc->obj.type == TOAD_VAL_LIST) &&
        count > 0 && mc->args[0].type == TOAD_VAL_FUNCTION) {
        const toad_node_t *cb_body = mc->args[0].data.function.body;
        int vm_pack = op == TOAD_SEQ_MAP && mc->obj.type == TOAD_VAL_VECTOR &&
                      !(cb_body && toad_type_wants_integer(cb_body->annotation)) &&
                      !(contract && toad_type_wants_integer(contract->result));
        toad_value_t vm_out = {.type = TOAD_VAL_NULL};
        if (toad_vm_exec_vector_seq(op, mc->obj, mc->args[0],
                                    callback_arity(mc->args[0], reduce ? 4 : 3),
                                    reduce && mc->argc == 2,
                                    (reduce && mc->argc == 2) ? mc->args[1] : (toad_value_t){.type = TOAD_VAL_NULL},
                                    vm_pack, contract, mc->site, env, &vm_out))
            return vm_out;
    }

    /* Callbacks may append, replace or clear the source binding. Pin a
     * snapshot before the first callback unless the receiver is already an
     * unaliased owned expression temporary. The caller still owns mc->obj. */
    toad_value_t source = mc->receiver_owned ? toad_value_borrow(mc->obj) : copy_result(mc->obj, env);
    if (env->aborted) return source;
    /* The callback itself may replace its own binding on the first call. */
    toad_value_t callback = toad_value_retain(mc->args[0]);
    size_t arity = callback_arity(callback, reduce ? 4 : 3);
    const toad_node_t *body = callback.type == TOAD_VAL_FUNCTION ? callback.data.function.body
        : callback.data.bound_method_val.method->data.script.body;
    int pack = op == TOAD_SEQ_MAP && mc->obj.type == TOAD_VAL_VECTOR &&
               !(body && toad_type_wants_integer(body->annotation)) &&
               !(contract && toad_type_wants_integer(contract->result));
    int backwards = op == TOAD_SEQ_REDUCE_RIGHT || op == TOAD_SEQ_FIND_LAST ||
                    op == TOAD_SEQ_FIND_LAST_INDEX;
    int find_value = op == TOAD_SEQ_FIND || op == TOAD_SEQ_FIND_LAST;
    int find_index = op == TOAD_SEQ_FIND_INDEX || op == TOAD_SEQ_FIND_LAST_INDEX;
    toad_value_t out = {.type = TOAD_VAL_NULL};
    size_t first = 0;
    if (reduce) {
        if (mc->argc == 2) out = copy_result(mc->args[1], env);
        else {
            out = copy_result(toad_sequence_get(source, op == TOAD_SEQ_REDUCE_RIGHT ? count - 1 : 0), env);
            first = 1;
        }
    } else if (op == TOAD_SEQ_MAP || op == TOAD_SEQ_FILTER || op == TOAD_SEQ_FLAT_MAP) {
        if (toad_alloc_vector(&env->arena, 0, count, &out) != 0) {
            throw_error(env, mc->obj_node, "Failed to allocate array result");
            goto done;
        }
    } else if (op == TOAD_SEQ_EVERY || op == TOAD_SEQ_SOME) {
        out = toad_val_bool(op == TOAD_SEQ_EVERY);
    } else if (find_index) out = toad_val_int(-1);

    toad_gc_window_t window = toad_gc_begin(env);
    toad_seq_fast_frame_t fast_frame;
    int fast_ready = toad_seq_fast_begin(&fast_frame, callback, arity, env, mc->site);
    for (size_t step = first; !env->aborted && step < count; ++step) {
        toad_gc_iteration(&window);
        if (!eval_loop_tick(env)) break;
        size_t i = backwards ? count - 1 - step : step;
        toad_value_t item = toad_sequence_get(source, i);
        toad_value_t args[] = {toad_value_borrow(out), item, toad_val_int((int64_t)i),
                               toad_value_borrow(source)};
        toad_value_t *values = reduce ? args : args + 1;
        toad_value_t value;
        if (!fast_ready || !toad_seq_fast_call(&fast_frame, values, &value))
            value = sequence_call(callback, arity, values, env, mc->site);
        if (env->aborted || env->flow != toad_FLOW_NORMAL) {
            toad_value_destroy(&value);
            break;
        }
        if (contract) {
            int valid = 1;
            if (op == TOAD_SEQ_FLAT_MAP && is_sequence(value)) {
                for (size_t j = 0; valid && j < toad_sequence_length(value); ++j) {
                    toad_value_t part = toad_sequence_get(value, j);
                    if (value.type == TOAD_VAL_VECTOR)
                        part = toad_restore_packed_integer(contract->result, part, env);
                    valid = toad_check_value(contract->result, part, env, mc->site, "flatMap item");
                }
            } else {
                valid = toad_check_value(contract->result, value, env, mc->site,
                                         reduce ? "Accumulator" : "Array callback result");
            }
            if (!valid) {
                toad_value_destroy(&value);
                break;
            }
        }
        if (reduce) {
            toad_value_destroy(&out);
            out = value;
            continue;
        }
        int match = eval_value_truthy(value);
        int stop = 0;
        if (op == TOAD_SEQ_MAP || op == TOAD_SEQ_FLAT_MAP || (op == TOAD_SEQ_FILTER && match)) {
            int ok = op == TOAD_SEQ_FLAT_MAP ? append_expanded(&out, &value, env)
                : (op == TOAD_SEQ_MAP ? append_result_owned(&out, &value, env, pack)
                                      : append_result(&out, item, env, pack));
            if (!ok) {
                if (!env->aborted) throw_error(env, mc->obj_node, "Failed to store array result");
                stop = 1;
            }
        } else if ((op == TOAD_SEQ_SOME && match) || (op == TOAD_SEQ_EVERY && !match)) {
            out = toad_val_bool(match);
            stop = 1;
        } else if (match && (find_value || find_index)) {
            out = find_value ? copy_result(item, env) : toad_val_int((int64_t)i);
            stop = 1;
        }
        toad_value_destroy(&value);
        if (stop) break;
    }
    if (fast_ready) toad_seq_fast_end(&fast_frame);
done:
    toad_value_destroy(&callback);
    toad_value_destroy(&source);
    if (env->aborted || env->flow != toad_FLOW_NORMAL) toad_value_destroy(&out);
    return out;
}
