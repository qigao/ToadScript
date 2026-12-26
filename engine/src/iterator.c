#include "internal.h"
#include <toad/detail/grammar_gen.h>

/* Take the evaluated collection. A borrowed container must survive writes to
 * its original binding while the iterator is suspended or the body executes. */
int eval_iterator_init(toad_iterator_t *it, toad_value_t collection, int values,
                       const toad_node_t *site, toad_env_t *env) {
    *it = (toad_iterator_t){.collection = collection, .values = values};
    if (env->flow != toad_FLOW_NORMAL || env->aborted) return 0;
    if (!eval_preserve_borrowed(&it->collection, env)) return 0;
    switch (collection.type) {
        case TOAD_VAL_MAP:
        case TOAD_VAL_OBJECT:
            it->map = toad_map_iter_begin(&it->collection);
            return 1;
        case TOAD_VAL_VECTOR:
        case TOAD_VAL_LIST:
        case TOAD_VAL_SET:
        case TOAD_VAL_TYPED_ARRAY:
        case TOAD_VAL_STRING:
            return 1;
        case TOAD_VAL_COROUTINE:
            if (values != TOAD_FOR_AWAIT && eval_generator_is_async(collection.data.coroutine.coro)) {
                it->exhausted = 1;
                throw_error(env, site, "An async generator requires for await...of");
                return 0;
            }
            if (values) return 1;
            throw_error(env, site, "A generator requires for...of");
            return 0;
        default:
            throw_error(env, site, "Value of type %s is not iterable", type_name(collection.type));
            return 0;
    }
}

/* Returns 1 for a value, 0 at exhaustion and -1 on error. The caller releases
 * out in all cases, including the return value of a completed generator. */
static int iterator_value(toad_iterator_t *it, toad_value_t *out, toad_env_t *env) {
    *out = (toad_value_t){.type = TOAD_VAL_NULL};
    if (it->exhausted) return 0;
    const toad_value_t *value = &it->collection;
    size_t i = it->offset;
    switch (value->type) {
        case TOAD_VAL_MAP:
        case TOAD_VAL_OBJECT: {
            const char *key;
            toad_value_t item;
            if (!toad_map_iter_next(&it->map, &key, &item)) break;
            *out = it->values ? toad_value_borrow(item) : toad_val_str(vstr_from_cstr(key));
            return 1;
        }
        case TOAD_VAL_VECTOR:
            if (i >= value->data.vector.size) break;
            *out = toad_val_num(value->data.vector.data[it->offset++]);
            return 1;
        case TOAD_VAL_LIST:
        case TOAD_VAL_SET:
            if (i >= value->data.list.count) break;
            *out = toad_list_get(value, it->offset++);
            return 1;
        case TOAD_VAL_TYPED_ARRAY:
            if (i >= value->data.typed_array.count) break;
            *out = toad_typed_array_get_value(*value, it->offset++);
            return 1;
        case TOAD_VAL_STRING: {
            vstr str = value->data.string;
            if (i >= str.len) break;
            ++it->offset;
            while (it->offset < str.len && ((unsigned char)str.data[it->offset] & 0xc0) == 0x80)
                ++it->offset;
            *out = toad_val_str((vstr){.data = str.data + i, .len = it->offset - i});
            return 1;
        }
        case TOAD_VAL_COROUTINE: {
            int rc = eval_generator_advance(*value, TOAD_GEN_NEXT,
                                            (toad_value_t){.type = TOAD_VAL_NULL}, env, out);
            it->exhausted = rc <= 0;
            return rc;
        }
        default:
            return -1;
    }
    it->exhausted = 1;
    return 0;
}

int eval_iterator_next_raw(toad_iterator_t *it, toad_value_t *out, toad_env_t *env) {
    return iterator_value(it, out, env);
}

int eval_iterator_next(toad_iterator_t *it, toad_value_t *out, toad_env_t *env) {
    int rc = iterator_value(it, out, env);
    if (rc > 0 && it->values == TOAD_FOR_AWAIT && !eval_await_handle(out, env)) return -1;
    return rc;
}

void eval_iterator_close(toad_iterator_t *it, toad_env_t *env) {
    if (!it->exhausted && it->values && it->collection.type == TOAD_VAL_COROUTINE &&
        env && !env->aborted) {
        /* A pending throw takes precedence over errors raised by IteratorClose. */
        toad_flow_t pending = env->flow;
        toad_value_t jump = eval_is_jump(pending) ? env->return_value : (toad_value_t){0};
        toad_value_t error = env->error_value;
        int line = env->error_line, column = env->error_column;
        char message[sizeof(env->error_msg)];
        memcpy(message, env->error_msg, sizeof(message));
        env->error_value = (toad_value_t){.type = TOAD_VAL_NULL};
        env->flow = toad_FLOW_NORMAL;
        toad_value_t ignored;
        eval_generator_advance(it->collection, TOAD_GEN_RETURN,
                               (toad_value_t){.type = TOAD_VAL_NULL}, env, &ignored);
        toad_value_destroy(&ignored);
        if (!env->aborted && (pending == toad_FLOW_THROW || env->flow == toad_FLOW_NORMAL)) {
            toad_value_destroy(&env->error_value);
            env->error_value = error;
            env->flow = pending;
            if (eval_is_jump(pending)) env->return_value = jump;
            env->error_line = line;
            env->error_column = column;
            memcpy(env->error_msg, message, sizeof(message));
        } else toad_value_destroy(&error);
    }
    it->exhausted = 1;
    toad_value_destroy(&it->collection);
}

int eval_iteration_bind(const toad_node_t *node, toad_env_t *env, toad_value_t item) {
    const char *name = node->data.for_in.var_name;
    int decl = node->data.for_in.declaration;
    item = toad_value_borrow(item);
    if (decl == toad_TOKEN_LET || decl == toad_TOKEN_CONST) {
        if (!toad_env_next_iteration(env, name, 0)) return 0;
        if (decl == toad_TOKEN_CONST) return toad_env_bind_constant(env, name, item);
        toad_env_set_local(env, name, item);
    } else if (decl == toad_TOKEN_VAR) {
        toad_env_t *scope = toad_env_function_scope(env);
        toad_env_set_local(scope, name, item);
        env->aborted |= scope->aborted;
    } else if (!toad_env_assign(env, name, item)) {
        if (!env->aborted && env->flow == toad_FLOW_NORMAL)
            throw_error(env, node, "Cannot reassign constant '%s'", name);
        return 0;
    }
    return !env->aborted && env->flow == toad_FLOW_NORMAL;
}
