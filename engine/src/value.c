/**
 * @file value.c
 * @brief Ownership operations for view-backed scalar values.
 */

#include "internal.h"
#include <cstl.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int toad_copy_view(mem_pool_t *pool, vstr source, int nul_terminate,
                            mem_buffer_t **out_storage, vstr *out_view) {
    size_t capacity;
    mem_buffer_t *buffer;
    char *data;

    if (!pool || !out_storage || !out_view) return -1;
    if (!source.data && source.len != 0) return -1;
    if (source.len == 0) {
        *out_storage = NULL;
        *out_view = vstr_from_buf("", 0);
        return 0;
    }
    if (nul_terminate && source.len == SIZE_MAX) return -1;

    capacity = source.len + (nul_terminate ? 1U : 0U);
    buffer = mem_get_buffer(pool, capacity);
    if (!buffer) return -1;
    data = mem_buffer_data(buffer);
    memcpy(data, source.data, source.len);
    if (nul_terminate) data[source.len] = '\0';
    mem_set_used(buffer, capacity);
    *out_storage = buffer;
    *out_view = vstr_from_buf(data, source.len);
    return 0;
}

static int toad_copy_payload(mem_pool_t *pool, const void *source, size_t size,
                               mem_buffer_t **out_storage, void **out_data) {
    mem_buffer_t *buffer;
    void *data;

    if (!pool || !out_storage || !out_data || (!source && size != 0)) return -1;
    if (size == 0) {
        *out_storage = NULL;
        *out_data = NULL;
        return 0;
    }
    buffer = mem_get_buffer(pool, size);
    if (!buffer) return -1;
    data = mem_buffer_data(buffer);
    memcpy(data, source, size);
    mem_set_used(buffer, size);
    *out_storage = buffer;
    *out_data = data;
    return 0;
}

static int toad_value_uses_managed_payload(toad_value_type_t type) {
    switch (type) {
        case TOAD_VAL_STRING:
        case TOAD_VAL_BYTES:
        case TOAD_VAL_BIGINT:
        case TOAD_VAL_ENUM:
        case TOAD_VAL_FLAGS:
        case TOAD_VAL_VECTOR:
        case TOAD_VAL_TYPED_ARRAY:
        case TOAD_VAL_CLASS:
        case TOAD_VAL_INSTANCE:
        case TOAD_VAL_BOUND_METHOD:
            return 1;
        default:
            return 0;
    }
}

toad_value_t toad_value_retain(toad_value_t value) {
    if (value.type == TOAD_VAL_COROUTINE) {
        toad_generator_retain(value.data.coroutine.coro);
        value.ownership = TOAD_VALUE_OWNED;
        return value;
    }
    /* A function value is a reference holder: retaining the value must retain
     * the captured scope so copies stay alive independently of the source. */
    if (value.type == TOAD_VAL_FUNCTION) {
        if (value.data.function.closure_env) toad_env_retain(value.data.function.closure_env);
        value.ownership = TOAD_VALUE_OWNED;
        return value;
    }
    if (toad_is_oop_value(value.type) && !value.storage)
        value.storage = toad_object_storage(value);
    if (!toad_value_uses_managed_payload(value.type) ||
        (toad_is_oop_value(value.type) && !value.storage)) {
        value.storage = NULL;
        value.ownership = TOAD_VALUE_BORROWED;
        return value;
    }
    if (value.storage) mem_buffer_retain(value.storage);
    value.ownership = TOAD_VALUE_OWNED;
    return value;
}

toad_value_t toad_value_borrow(toad_value_t value) {
    if (value.type == TOAD_VAL_TYPED_ARRAY) value.data.typed_array.heap_owned = 0;
    if (!toad_value_uses_managed_payload(value.type)) {
        value.storage = NULL;
    }
    value.ownership = TOAD_VALUE_BORROWED;
    return value;
}

void toad_value_release_storage(toad_value_t *value) {
    if (!value) return;
    if (toad_value_uses_managed_payload(value->type) &&
        value->ownership == TOAD_VALUE_OWNED) {
        if (value->storage) mem_buffer_release(value->storage);
    }
    value->storage = NULL;
    value->ownership = TOAD_VALUE_BORROWED;
}

static int toad_copy_enum_strings(mem_pool_t *pool, toad_enum_value_t src,
                                  mem_buffer_t **out_storage, toad_enum_value_t *out) {
    size_t tlen = src.type_name_len;
    size_t slen = src.symbol_len;
    if ((tlen && !src.type_name) || (slen && !src.symbol)) return -1;
    out->value = src.value;
    out->type_name_len = src.type_name_len;
    out->symbol_len = src.symbol_len;
    if (tlen == 0 && slen == 0) {
        *out_storage = NULL;
        out->type_name = "";
        out->symbol = "";
        return 0;
    }
    if (tlen > SIZE_MAX - 2U || slen > SIZE_MAX - 2U - tlen) return -1;
    size_t total = tlen + 1U + slen + 1U;
    mem_buffer_t *buffer = mem_get_buffer(pool, total);
    if (!buffer) return -1;
    char *data = (char *)mem_buffer_data(buffer);
    if (tlen) memcpy(data, src.type_name, tlen);
    data[tlen] = '\0';
    if (slen) memcpy(data + tlen + 1U, src.symbol, slen);
    data[tlen + 1U + slen] = '\0';
    mem_set_used(buffer, total);
    *out_storage = buffer;
    out->type_name = data;
    out->symbol = data + tlen + 1U;
    return 0;
}

int toad_value_copy_to_pool(toad_value_t value, mem_pool_t *pool,
                              toad_value_t *out) {
    toad_value_t copied;
    size_t i;

    if (!pool || !out) return -1;
    copied = value;
    copied.storage = NULL;

    if (toad_value_uses_managed_payload(value.type) && value.storage &&
        mem_buffer_pool(value.storage) == pool) {
        *out = toad_value_retain(value);
        return 0;
    }

    switch (value.type) {
        case TOAD_VAL_STRING:
            if (toad_copy_view(pool, value.data.string, 1, &copied.storage,
                                 &copied.data.string) != 0)
                return -1;
            break;
        case TOAD_VAL_BYTES:
            if (toad_copy_view(pool, value.data.bytes, 0, &copied.storage,
                                 &copied.data.bytes) != 0)
                return -1;
            break;
        case TOAD_VAL_BIGINT:
            if (toad_copy_view(pool, value.data.bigint.text, 1, &copied.storage,
                                 &copied.data.bigint.text) != 0)
                return -1;
            break;
        case TOAD_VAL_ENUM:
        case TOAD_VAL_FLAGS:
            if (toad_copy_enum_strings(pool, value.data.enum_val,
                                       &copied.storage, &copied.data.enum_val) != 0)
                return -1;
            break;
        case TOAD_VAL_VECTOR:
            copied.data.vector.data = NULL;
            copied.data.vector.size = 0;
            if (value.data.vector.size > 0) {
                if (!value.data.vector.data) return -1;
                if (value.data.vector.size > SIZE_MAX / sizeof(double)) return -1;
                if (toad_copy_payload(
                        pool, value.data.vector.data,
                        value.data.vector.size * sizeof(double), &copied.storage,
                        (void **)&copied.data.vector.data) != 0)
                    return -1;
                copied.data.vector.size = value.data.vector.size;
            }
            break;
        case TOAD_VAL_TYPED_ARRAY: {
            size_t element_size;
            switch (value.data.typed_array.kind) {
                case TOAD_TYPED_I32: element_size = sizeof(int32_t); break;
                case TOAD_TYPED_I64: element_size = sizeof(int64_t); break;
                case TOAD_TYPED_F32: element_size = sizeof(float); break;
                case TOAD_TYPED_F64: element_size = sizeof(double); break;
                default: return -1;
            }
            copied.data.typed_array.data = NULL;
            copied.data.typed_array.heap_owned = 0;
            if (value.data.typed_array.count > 0) {
                if (!value.data.typed_array.data) return -1;
                if (value.data.typed_array.count > SIZE_MAX / element_size) return -1;
                if (toad_copy_payload(
                        pool, value.data.typed_array.data,
                        value.data.typed_array.count * element_size, &copied.storage,
                        &copied.data.typed_array.data) != 0)
                    return -1;
            }
            break;
        }
        case TOAD_VAL_LIST:
        case TOAD_VAL_SET:
            copied = value.type == TOAD_VAL_SET ? toad_val_set_empty()
                                                   : toad_val_list_empty();
            for (i = 0; i < value.data.list.count; ++i) {
                if (toad_list_push(&copied,
                                     toad_value_borrow(value.data.list.items[i])) != 0) {
                    toad_value_destroy(&copied);
                    return -1;
                }
            }
            break;
        case TOAD_VAL_MAP:
        case TOAD_VAL_OBJECT: {
            toad_map_iter_t iterator;
            const char *key;
            toad_value_t child;
            copied = value.type == TOAD_VAL_OBJECT ? toad_val_object()
                                                     : toad_val_map();
            if (!copied.data.map.htab) return -1;
            iterator = toad_map_iter_begin(&value);
            while (toad_map_iter_next(&iterator, &key, &child)) {
                if (toad_map_set(&copied, key, child) != 0) {
                    toad_value_destroy(&copied);
                    return -1;
                }
            }
            if (toad_map_is_enum(&value)) toad_map_freeze_enum(&copied);
            break;
        }
        default:
            copied = toad_value_retain(value);
            break;
    }

    if (copied.storage)
        copied.ownership = TOAD_VALUE_OWNED;

    *out = copied;
    return 0;
}

int toad_value_copy_to_env(toad_value_t value, toad_env_t *env,
                             toad_value_t *out) {
    if (!env || !out) return -1;
    if (toad_value_copy_to_pool(value, &env->arena, out) != 0) {
        env->aborted = 1;
        snprintf(env->error_msg, sizeof(env->error_msg),
                 "failed to allocate owned value payload");
        return -1;
    }
    return 0;
}

static mem_pool_t *toad_list_pool(toad_value_t *list) {
    mem_pool_t *pool;

    if (list->data.list.value_pool) return list->data.list.value_pool;
    pool = (mem_pool_t *)malloc(sizeof(*pool));
    if (!pool) return NULL;
    if (mem_init(pool, 0) != 0) {
        free(pool);
        return NULL;
    }
    list->data.list.value_pool = pool;
    return pool;
}

/* Vector capacity belongs to the managed buffer. Expose only initialized
 * elements through the value so aliases keep their original length. */
int toad_alloc_vector(mem_pool_t *pool, size_t length, size_t capacity, toad_value_t *out) {
    if (!pool || !out || capacity < length || capacity > SIZE_MAX / sizeof(double)) return -1;
    mem_buffer_t *buffer = capacity ? mem_get_buffer(pool, capacity * sizeof(double)) : NULL;
    if (capacity && !buffer) return -1;
    *out = toad_val_vec(buffer ? (double *)mem_buffer_data(buffer) : NULL, length);
    out->storage = buffer;
    out->ownership = TOAD_VALUE_OWNED;
    if (buffer) mem_set_used(buffer, length * sizeof(double));
    return 0;
}

int toad_list_set(toad_value_t *list, size_t index, toad_value_t value) {
    if (!list || list->type != TOAD_VAL_LIST || index >= list->data.list.count) return -1;
    mem_pool_t *pool = toad_list_pool(list);
    toad_value_t copy;
    if (!pool || toad_value_copy_to_pool(value, pool, &copy) != 0) return -1;
    toad_value_destroy(&list->data.list.items[index]);
    list->data.list.items[index] = copy;
    return 0;
}

static int toad_list_append_stored(toad_value_t *list, toad_value_t stored) {
    vec_t vec = {0};
    size_t new_capacity;

    if (list->data.list.count < list->data.list.capacity) {
        list->data.list.items[list->data.list.count++] = stored;
        return 0;
    }
    if (list->data.list.capacity > UINT32_C(0x3fffffff) ||
        (size_t)list->data.list.capacity > SIZE_MAX / 2U)
        return -1;
    new_capacity = list->data.list.capacity ? (size_t)list->data.list.capacity * 2U : 4U;

    if (list->data.list.heap_owned) {
        vec.data = list->data.list.items;
        vec.size = list->data.list.count;
        vec.capacity = list->data.list.capacity;
        vec.elem_size = sizeof(toad_value_t);
        vec.elem_stride = sizeof(toad_value_t);
        vec.elem_align = _Alignof(toad_value_t);
        vec.element_limit = SIZE_MAX / sizeof(toad_value_t);
        vec.initialized = true;
    } else {
        if (vec_init_bytes(&vec, sizeof(toad_value_t), _Alignof(toad_value_t),
                           SIZE_MAX / sizeof(toad_value_t)) != STL_OK)
            return -1;
        if (vec_reserve(&vec, new_capacity) != STL_OK) {
            vec_destroy(&vec);
            return -1;
        }
        if (list->data.list.items && list->data.list.count > 0) {
            memcpy(vec.data, list->data.list.items,
                   list->data.list.count * sizeof(toad_value_t));
            vec.size = list->data.list.count;
        }
    }

    if (vec_reserve(&vec, new_capacity) != STL_OK ||
        vec_push(&vec, &stored) != STL_OK) {
        if (!list->data.list.heap_owned) vec_destroy(&vec);
        return -1;
    }
    list->data.list.items = (toad_value_t *)vec.data;
    list->data.list.count = (uint32_t)vec.size;
    list->data.list.capacity = (uint32_t)vec.capacity;
    list->data.list.heap_owned = 1u;
    list->ownership = TOAD_VALUE_OWNED;
    return 0;
}

int toad_list_reserve(toad_value_t *list, size_t capacity) {
    vec_t vec = {0};

    if (!list || (list->type != TOAD_VAL_LIST && list->type != TOAD_VAL_SET))
        return -1;
    if (capacity <= list->data.list.capacity) return 0;
    if (capacity > UINT32_C(0x3fffffff) || capacity > SIZE_MAX / sizeof(toad_value_t))
        return -1;

    if (list->data.list.heap_owned) {
        vec.data = list->data.list.items;
        vec.size = list->data.list.count;
        vec.capacity = list->data.list.capacity;
        vec.elem_size = sizeof(toad_value_t);
        vec.elem_stride = sizeof(toad_value_t);
        vec.elem_align = _Alignof(toad_value_t);
        vec.element_limit = SIZE_MAX / sizeof(toad_value_t);
        vec.initialized = true;
    } else {
        if (vec_init_bytes(&vec, sizeof(toad_value_t), _Alignof(toad_value_t),
                           SIZE_MAX / sizeof(toad_value_t)) != STL_OK)
            return -1;
        if (vec_reserve(&vec, capacity) != STL_OK) {
            vec_destroy(&vec);
            return -1;
        }
        if (list->data.list.items && list->data.list.count > 0) {
            memcpy(vec.data, list->data.list.items,
                   list->data.list.count * sizeof(toad_value_t));
            vec.size = list->data.list.count;
        }
    }

    if (vec_reserve(&vec, capacity) != STL_OK) {
        if (!list->data.list.heap_owned) vec_destroy(&vec);
        return -1;
    }
    list->data.list.items = (toad_value_t *)vec.data;
    list->data.list.count = (uint32_t)vec.size;
    list->data.list.capacity = (uint32_t)vec.capacity;
    list->data.list.heap_owned = 1u;
    list->ownership = TOAD_VALUE_OWNED;
    return 0;
}

static inline int toad_list_is_inline_scalar(toad_value_type_t type) {
    return type == TOAD_VAL_NUMBER || type == TOAD_VAL_INTEGER ||
           type == TOAD_VAL_BOOL || type == TOAD_VAL_NULL;
}

int toad_list_push(toad_value_t *list, toad_value_t item) {
    toad_value_t stored;

    if (!list || (list->type != TOAD_VAL_LIST && list->type != TOAD_VAL_SET))
        return -1;
    if (toad_list_is_inline_scalar(item.type)) {
        stored = item;
        stored.storage = NULL;
        stored.ownership = TOAD_VALUE_BORROWED;
    } else {
        mem_pool_t *pool = toad_list_pool(list);
        if (!pool || toad_value_copy_to_pool(item, pool, &stored) != 0) return -1;
    }
    if (toad_list_append_stored(list, stored) != 0) {
        toad_value_destroy(&stored);
        return -1;
    }
    return 0;
}

int toad_list_push_owned(toad_value_t *list, toad_value_t *item) {
    if (!list || !item || (list->type != TOAD_VAL_LIST && list->type != TOAD_VAL_SET))
        return -1;
    if (toad_value_is_movable_container(item)) {
        toad_value_t moved = *item;
        moved.ownership = TOAD_VALUE_OWNED;
        if (toad_list_append_stored(list, moved) != 0) return -1;
        *item = (toad_value_t){.type = TOAD_VAL_NULL};
        return 0;
    }
    return toad_list_push(list, *item);
}

void toad_value_destroy(toad_value_t *value) {
    size_t i;

    if (!value) return;
    /* Hot fast path for inline scalars and borrowed non-owning handles. */
    if (value->type == TOAD_VAL_NUMBER || value->type == TOAD_VAL_INTEGER ||
        value->type == TOAD_VAL_BOOL || value->type == TOAD_VAL_NULL) {
        value->type = TOAD_VAL_NULL;
        value->ownership = TOAD_VALUE_BORROWED;
        value->storage = NULL;
        return;
    }
    if (value->ownership == TOAD_VALUE_BORROWED &&
        (value->type == TOAD_VAL_MAP || value->type == TOAD_VAL_OBJECT ||
         value->type == TOAD_VAL_LIST || value->type == TOAD_VAL_SET)) {
        value->type = TOAD_VAL_NULL;
        value->storage = NULL;
        return;
    }
    if (value->type == TOAD_VAL_COROUTINE) {
        if (value->ownership == TOAD_VALUE_OWNED)
            toad_generator_release(value->data.coroutine.coro);
        *value = (toad_value_t){.type = TOAD_VAL_NULL};
        return;
    }
    if (value->type == TOAD_VAL_FUNCTION) {
        if (value->ownership == TOAD_VALUE_OWNED && value->data.function.closure_env) {
            toad_env_release(value->data.function.closure_env);
            value->data.function.closure_env = NULL;
        }
        memset(value, 0, sizeof(*value));
        value->type = TOAD_VAL_NULL;
        return;
    }
    toad_value_release_storage(value);
    if (value->type == TOAD_VAL_MAP || value->type == TOAD_VAL_OBJECT) {
        toad_map_free(value);
    } else if (value->type == TOAD_VAL_LIST || value->type == TOAD_VAL_SET) {
        for (i = 0; i < value->data.list.count; ++i)
            toad_value_destroy(&value->data.list.items[i]);
        if (value->data.list.heap_owned) {
            vec_t vec = {
                .data = value->data.list.items,
                .size = value->data.list.count,
                .capacity = value->data.list.capacity,
                .elem_size = sizeof(toad_value_t),
                .elem_stride = sizeof(toad_value_t),
                .elem_align = _Alignof(toad_value_t),
                .element_limit = SIZE_MAX / sizeof(toad_value_t),
                .initialized = true,
            };
            vec_destroy(&vec);
        }
        if (value->data.list.value_pool) {
            mem_destroy(value->data.list.value_pool);
            free(value->data.list.value_pool);
        }
    } else if (value->type == TOAD_VAL_TYPED_ARRAY &&
               value->data.typed_array.heap_owned) {
        free(value->data.typed_array.data);
    }
    memset(value, 0, sizeof(*value));
    value->type = TOAD_VAL_NULL;
}

void toad_values_destroy(toad_value_t *values, size_t count) {
    if (!values) return;
    for (size_t i = 0; i < count; ++i)
        toad_value_destroy(&values[i]);
}
