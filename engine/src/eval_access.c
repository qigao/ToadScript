/**
 * @file eval_access.c
 * @brief Collection indexing, member access, and nested write-path evaluation
 */

#include <toad/engine.h>
#include "internal.h"
#include "grammar/accessor.h"
#include "../parser/lexer.h"
#include <toad/detail/grammar_gen.h>
#include <toad/class.h>
#include <stdlib.h>
#include <string.h>

static int eval_value_is_owned_container(toad_value_t value) {
    return value.ownership == TOAD_VALUE_OWNED &&
           (value.type == TOAD_VAL_MAP || value.type == TOAD_VAL_OBJECT ||
            value.type == TOAD_VAL_LIST || value.type == TOAD_VAL_SET);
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

static const char *borrow_map_key(const toad_node_t *node, toad_env_t *env, vstr text,
                                  char *stack_buf, size_t stack_cap, char **heap_key) {
    *heap_key = NULL;
    if (text.len == SIZE_MAX || (text.len && (!text.data || memchr(text.data, 0, text.len)))) {
        throw_error(env, node, "Invalid map key");
        return NULL;
    }
    if (text.len < stack_cap) {
        if (text.len) memcpy(stack_buf, text.data, text.len);
        stack_buf[text.len] = '\0';
        return stack_buf;
    }
    char *owned = toad_copy_map_key(node, env, text);
    *heap_key = owned;
    return owned;
}

static toad_value_t eval_index_value(const toad_node_t *node, toad_env_t *env,
                                     toad_value_t array, toad_value_t index) {
    if ((array.type == TOAD_VAL_INSTANCE || array.type == TOAD_VAL_CLASS) &&
        index.type == TOAD_VAL_STRING) {
        char stack_key[64];
        char *heap_key = NULL;
        const char *key = borrow_map_key(node, env, index.data.string, stack_key,
                                         sizeof(stack_key), &heap_key);
        if (!key) return toad_val_num(0);
        toad_node_t read = {.type = TOAD_NODE_MEMBER_ACCESS, .line = node->line, .column = node->column};
        read.data.member_access.object = node->data.index_access.array;
        read.data.member_access.member = (char *)key;
        toad_value_t result = eval_oop_member(&read, env, array);
        free(heap_key);
        return result;
    }
    if (toad_value_is_object_like(&array) &&
        (index.type == TOAD_VAL_STRING || toad_map_is_enum(&array))) {
        char stack_key[64];
        char *heap_key = NULL;
        const char *key = index.type == TOAD_VAL_STRING
            ? borrow_map_key(node, env, index.data.string, stack_key, sizeof(stack_key), &heap_key)
            : (heap_key = toad_property_key(index, env));
        if (!key) return toad_val_num(0);
        toad_value_t *slot = toad_map_get_ptr(&array, key);
        toad_value_t value = slot ? toad_value_borrow(*slot) : (toad_value_t){.type = TOAD_VAL_NULL};
        free(heap_key);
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
        char stack_key[64];
        char *heap_key = NULL;
        const char *key = borrow_map_key(node, env, index.data.string, stack_key,
                                         sizeof(stack_key), &heap_key);
        if (!key) return 0;
        int ok = (!binding || toad_check_element(env, node, binding, key, 0, value)) &&
                 toad_map_set(array, key, value) == 0;
        if (ok && binding) toad_note_collection_write(env, (uintptr_t)array->data.map.htab, key, 0);
        if (ok) *out = toad_map_get(array, key);
        free(heap_key);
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
    if (!eval_update_required(node->update, *old))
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

toad_value_t eval_collection_node(const toad_node_t *node, toad_env_t *env) {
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
        toad_class_t *field_owner = NULL;
        int access = TOAD_ACCESS_PUBLIC;
        if (toad_instance_get_field_with_access(instance, member, &field_val,
                                                &access, &field_owner)) {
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
        toad_value_t obj;
        int selected = toad_env_select_index(env, name, &revision, &obj);
        if (target->type == TOAD_NODE_THIS && (!selected || env->current_method_is_static))
            return throw_error(env, node, "this is only valid inside instance methods or constructors");
        if (!selected)
            return throw_error(env, node, "Unknown or uninitialized binding '%s'", name);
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
    size_t field_index = 0;
    int has_field_index = 0;
    const char *declared_type = NULL;
    const toad_property_t *property = map ? NULL : toad_class_property(klass, member, !instance);
    if (!map) {
        int access = TOAD_ACCESS_PUBLIC;
        if (instance) {
            has_field_index = toad_class_get_instance_field_meta(
                klass, member, &field_index, &access, &owner, &declared_type);
        } else {
            access = toad_class_get_static_field_access(klass, member, &owner);
        }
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
            !eval_update_required(node->update, current)) return current;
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
    if (name && target->type != TOAD_NODE_THIS &&
        !toad_check_element(env, node, name, member, 0, val)) {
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
    int ok = instance
                 ? toad_instance_set_field_at_checked(instance, field_index, has_field_index,
                                                      member, declared_type, val,
                                                      error, sizeof(error))
                 : toad_class_set_static_field_checked(klass, member, val, error, sizeof(error));
    if (!ok) {
        toad_value_destroy(&val);
        return throw_error(env, node, "%s", error);
    }
    return node->update == TOAD_UPDATE_POSTFIX ? old : val;
}

toad_value_t eval_member_node(const toad_node_t *node, toad_env_t *env) {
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

